// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_BIND_PLAN (boot, default 0 = off): a draw's addresses and sizes worked out before the
// buffer cache is touched.
//
// Today the cache translates and stores in one go (BindGraphicsStorageBuffer, UpdateVertexBuffer,
// UpdateIndexBuffer, UpdateDrawIndirect). A thread that is to own the cache's tables some draws
// behind GPUBack needs the two apart: GPUBack works out which game memory a draw uses (it must
// know that before it writes the next constants), the other thread writes it down. Here both
// halves still run on the same thread at the same place, one after the other.
//
//   1 use:   the storage bindings, vertex streams, index buffer and indirect words come from the
//            plan; the cache only looks up its buffers and stores.
//   2 check: the plan is made, then today's code runs and is used; each value it finds is compared
//            with the plan's. The uniform buffers, which are bound outside the draw, are worked
//            out from the engine's state and compared too. "differ" must be 0.
//
// Only draws GPUBack fills into its ring. Everything here is used with the cache's lock held.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>

#include "common/common_types.h"
#include "common/logging.h"

namespace Headchii::BindPlan {

inline constexpr int Off = 0;
inline constexpr int Use = 1;
inline constexpr int Check = 2;

[[nodiscard]] constexpr int ParseMode(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0' || value[1] != '\0') {
        return Off;
    }
    return value[0] == '1' ? Use : value[0] == '2' ? Check : Off;
}

[[nodiscard]] inline int Mode() noexcept {
    static const int mode = ParseMode(std::getenv("HEADCHI_BIND_PLAN"));
    return mode;
}

inline constexpr u32 Streams = 32;
inline constexpr u32 Stages = 5;
inline constexpr u32 Uniforms = 18;

/// Device memory a draw uses; {0, 0}: nothing bound.
struct Range {
    DAddr device_addr{};
    u32 size{};
    bool operator==(const Range&) const = default;
};

/// What the vertex, index and indirect half of a draw uses. Kept from draw to draw: a stream the
/// draw did not change is still what it was.
struct Geometry {
    std::array<Range, Streams> vertex{};
    Range index{};
    Range indirect{};
    Range count{};
    bool check{}; ///< mode 2: the cache works out its own and compares
};

using UniformRanges = std::array<std::array<Range, Uniforms>, Stages>;

/// The kinds of value compared in mode 2.
enum Kind : u32 { Storage, Vertex, Index, Indirect, Uniform, Kinds };
inline constexpr std::array<const char*, Kinds> KindNames{"storage", "vertex", "index", "indirect",
                                                          "uniform"};

struct Stats {
    u64 draws{};
    u64 whole{};   ///< draws whose streams were all worked out again (a map change, a lent draw)
    u64 streams{}; ///< vertex streams worked out
    u64 storages{};
    u64 timed{}; ///< every 64th draw
    u64 timed_ns{};
    std::array<u64, Kinds> compared{};
    std::array<u64, Kinds> differ{};
    u64 written_between{}; ///< storage words a game thread changed between the two readings
};

inline Stats g_stats;
inline u64 g_differ_session{};

/// Mode 2: one comparison. Returns whether to log it (the first 16 differences).
inline bool Compare(Kind kind, bool same) noexcept {
    ++g_stats.compared[kind];
    if (same) [[likely]] {
        return false;
    }
    ++g_stats.differ[kind];
    return ++g_differ_session <= 16;
}

/// Mode 2: the range today's code found for vertex stream or stage slot `slot`.
inline void CompareRange(Kind kind, u32 slot, const Range& plan, const Range& today) {
    if (Compare(kind, plan == today)) [[unlikely]] {
        LOG_ERROR(HW_GPU, "Bind plan: {} {} planned {:#x}+{:#x}, today's code gives {:#x}+{:#x}",
                  KindNames[kind], slot, plan.device_addr, plan.size, today.device_addr,
                  today.size);
    }
}

[[nodiscard]] inline std::string Describe(const Stats& stats, int mode, double seconds) {
    const double draws = static_cast<double>(stats.draws != 0 ? stats.draws : 1);
    std::string out;
    const auto add = [&out](const char* format, auto... values) {
        char text[256];
        std::snprintf(text, sizeof(text), format, values...);
        out += text;
    };
    const auto number = [](u64 value) { return static_cast<unsigned long long>(value); };
    add("Bind plan (HEADCHI_BIND_PLAN=%d) %.1f s: %llu draws, a draw %.2f vertex streams and %.2f "
        "storage buffers worked out, all streams again in %llu draws; working out %.0f ns a draw "
        "(%llu timed, clock included)",
        mode, seconds, number(stats.draws), static_cast<double>(stats.streams) / draws,
        static_cast<double>(stats.storages) / draws, number(stats.whole),
        static_cast<double>(stats.timed_ns) /
            static_cast<double>(stats.timed != 0 ? stats.timed : 1),
        number(stats.timed));
    if (mode == Check) {
        out += "; compared/differ (must be 0):";
        for (u32 kind = 0; kind < Kinds; ++kind) {
            add(" %s %llu/%llu", KindNames[kind], number(stats.compared[kind]),
                number(stats.differ[kind]));
        }
        add("; this session %llu; storage words written in between %llu",
            number(g_differ_session), number(stats.written_between));
    }
    return out;
}

/// After a planned draw: the line every 10 s.
inline void MaybeReport(int mode) {
    static std::chrono::steady_clock::time_point last{};
    if ((g_stats.draws & 0x3FF) != 0) [[likely]] {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (last == std::chrono::steady_clock::time_point{}) {
        last = now;
        return;
    }
    if (now - last < std::chrono::seconds{10}) {
        return;
    }
    LOG_INFO(HW_GPU, "{}",
             Describe(g_stats, mode, std::chrono::duration<double>(now - last).count()));
    last = now;
    g_stats = {};
}

/// Works the ranges out from the engine's registers and the page tables. It keeps its own address
/// memos and reads the dirty flags without clearing them: the cache clears them when it stores.
/// `Memory` is Tegra::MemoryManager, `Inputs` VideoCommon::CacheInputs.
template <typename Memory>
class Planner {
public:
    /// The cache updated its bindings without a plan and cleared flags this has not seen.
    void Forget() noexcept {
        owner = nullptr;
    }

    /// The draw's vertex streams, index buffer and indirect words into `out`, as
    /// UpdateVertexBuffer, UpdateIndexBuffer and UpdateDrawIndirect find them. `flag`: the number
    /// of VertexBuffer0 in the dirty flags.
    template <typename Inputs>
    void WorkOutGeometry(const Inputs& inputs, const Memory& memory, u32 flag, bool is_indexed,
                         Geometry& out) {
        // The flags tell the engines (and a thread's view of one) apart.
        const auto& flags = inputs.Dirty();
        // Before the lookups: a map change during them works everything out again next time.
        const u64 map_serial = memory.MapSerial();
        const bool whole =
            owner != &flags || serial != map_serial || address_space != memory.GetID();
        g_stats.whole += whole ? 1 : 0;
        const bool native = inputs.NativeTuring();
        for (u32 index = 0; index < Streams; ++index) {
            if (whole || flags[flag + index]) {
                out.vertex[index] = VertexRange(inputs, memory, index, native);
            }
        }
        owner = &flags;
        serial = map_serial;
        address_space = memory.GetID();
        // The index count changes without its flag: worked out for every indexed draw, so that the
        // cache finds the right size whenever it looks.
        if (is_indexed) {
            out.index = IndexRange(inputs, memory);
        }
        if (const auto* const indirect = inputs.DrawIndirect()) {
            const auto range = [&memory](GPUVAddr address, size_t size) {
                const std::optional<DAddr> device = memory.GpuToCpuAddress(address);
                return device ? Range{*device, static_cast<u32>(size)} : Range{};
            };
            out.count = indirect->include_count ? range(indirect->count_start_address, sizeof(u32))
                                                : Range{};
            out.indirect = range(indirect->indirect_start_address, indirect->buffer_size);
        }
    }

    /// The enabled uniform buffers of `stage` as the engine has them bound.
    template <typename Inputs>
    void WorkOutUniforms(const Inputs& inputs, const Memory& memory, u32 stage, u32 enabled,
                         UniformRanges& out) {
        for (u32 index = 0; index < Uniforms; ++index) {
            if (((enabled >> index) & 1) == 0) {
                continue;
            }
            const auto& bound = inputs.StageConstBuffer(stage, index);
            const std::optional<DAddr> device =
                bound.enabled ? Translate(memory, bound.address, uniform_memos[stage][index])
                              : std::nullopt;
            out[stage][index] = device ? Range{*device, bound.size} : Range{};
        }
    }

private:
    using Memo = typename Memory::TranslationMemo;

    std::optional<DAddr> Translate(const Memory& memory, GPUVAddr address, Memo& memo) {
        return memory.GpuToCpuAddressMemo(address, memo, memo_stats);
    }

    template <typename Inputs>
    Range VertexRange(const Inputs& inputs, const Memory& memory, u32 index, bool native) {
        const auto& stream = inputs.VertexStream(index);
        if (stream.enable == 0) {
            return {};
        }
        ++g_stats.streams;
        const GPUVAddr begin = stream.Address();
        const GPUVAddr end = native ? begin + inputs.NativeVertexStreamSize(index)
                                    : inputs.VertexStreamLimit(index).Address() + 1;
        u32 size = static_cast<u32>(end - begin);
        const std::optional<DAddr> device = Translate(memory, begin, vertex_memos[index]);
        if (size == 0 || !device) {
            return {};
        }
        if (!memory.IsWithinGPUAddressRange(end) || size >= (u32{64} << 20)) {
            size = static_cast<u32>(memory.MaxContinuousRange(begin, size));
        }
        return {*device, size};
    }

    template <typename Inputs>
    Range IndexRange(const Inputs& inputs, const Memory& memory) {
        const auto& draw = inputs.DrawState();
        if (!draw.inline_index_draw_indexes.empty()) {
            return {}; // the cache's own buffer, no game memory
        }
        const auto& buffer = draw.index_buffer;
        const GPUVAddr begin = buffer.StartAddress();
        const u32 bound = static_cast<u32>(buffer.EndAddress() - begin);
        const u32 used =
            (buffer.count + buffer.first) * static_cast<u32>(buffer.FormatSizeInBytes());
        const u32 size = bound < used ? bound : used;
        const std::optional<DAddr> device = Translate(memory, begin, index_memo);
        return size != 0 && device ? Range{*device, size} : Range{};
    }

    const void* owner{}; ///< whose streams the ranges are; null: nothing known
    u64 serial{};
    size_t address_space{};
    std::array<Memo, Streams> vertex_memos{};
    Memo index_memo{};
    std::array<std::array<Memo, Uniforms>, Stages> uniform_memos{};
    typename Memory::TranslationMemoStats memo_stats{};
};

} // namespace Headchii::BindPlan
