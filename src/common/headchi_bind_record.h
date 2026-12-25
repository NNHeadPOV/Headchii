// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_BIND_RECORD=1 (boot, default 0 = off): what handing a draw or a dispatch to a second
// thread costs GPUBack.
//
// A thread that does GPUBack's buffer work some draws behind can not read the constants from game
// memory: GPUBack writes the next ones over them. It needs them by value, with the addresses
// GPUBack worked out and the texture handle values. This builds that part of the record for every
// draw and dispatch GPUBack fills, gives it to a real thread that reads all of it, and times both
// ends. The draw itself is filled as always, from what it always used: nothing reads the record's
// result, so the picture can not change. The frame rate falls and means nothing.
//
// GPUBack's waits, timed one by one and apart from the building:
//   landing: before it copies constants it asks what today's upload asks (OneFollower::
//            BeforeEngineRead): a page with a report the render thread has still to write is waited
//            for. The fill does not wait for that page again.
//   full:    all slots hold records the thread has not read. This thread only reads. One that also
//            fills is slower: HEADCHI_BIND_SIM prices that wait, not this.
//
// Not in the numbers:
//   - the changed registers and bindings (FRITCHII_ESPLIT_COUNT=2 builds and times those);
//   - working out a draw's storage, vertex and index addresses (HEADCHI_BIND_PLAN=1, needed here,
//     times it) and a dispatch's storage addresses (the cache does that today, not timed alone);
//   - the filling itself, on either thread.
//
// Checked, 1 record in 16 of each kind (must be 0): the uniform buffers' addresses against the
// ones the cache has bound; the bytes the thread read against the ones GPUBack wrote; the vertex
// streams the thread knows (only changed ones are sent) against all of the draw's. Not checked:
// that the fill uploads the same constants. A game thread may write them in between.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "common/common_types.h"
#include "common/headchi_fill_core.h"
#include "common/logging.h"

namespace Headchii::BindRecord {

namespace FillCore = Headchii::FillCore;

inline constexpr u64 Slots = 64;
inline constexpr size_t SlotBytes = 32 * 1024;
inline constexpr u32 Streams = 32;
/// Stage * 32 + index, for the uniform and storage buffers. Stage 5 is compute.
inline constexpr u32 ComputeStage = 5;
inline constexpr u32 UniformSlots = 6 * 32;
inline constexpr u64 ReportNs = 10'000'000'000;
/// Of each kind one record in 16 is timed, another one in 16 checked.
inline constexpr u64 SampleMask = 15;
inline constexpr u64 TimedAt = 1;
inline constexpr u64 CheckedAt = 9;

/// The boot switch. Anything but "1" is off.
[[nodiscard]] inline bool Wanted() noexcept {
    const char* const value = std::getenv("HEADCHI_BIND_RECORD");
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

/// What a record is for.
enum Unit : u32 { Draw = 0, Dispatch = 1 };
inline constexpr size_t Units = 2;

enum class Kind : u32 { Stream, Index, Indirect, Count, Storage, Uniform, Handles, View };

/// A piece of a record; `bytes` bytes follow it, filled up with zeros to a multiple of 8.
struct Part {
    Kind kind;
    u32 slot;
    u64 address;
    u32 size; ///< of the game's buffer
    u32 bytes;
};
static_assert(sizeof(Part) == 24);

struct Range {
    u64 address{};
    u64 size{};
    bool operator==(const Range&) const = default;
};
using StreamRanges = std::array<Range, Streams>;

[[nodiscard]] constexpr size_t Padded(size_t bytes) noexcept {
    return (bytes + 7) & ~size_t{7};
}

/// Of whole 8-byte words. Quick, and any one changed word changes it.
[[nodiscard]] inline u64 Hash(const void* data, size_t bytes, u64 seed = 0) noexcept {
    const u8* at = static_cast<const u8*>(data);
    u64 hash = seed ^ 0xcbf29ce484222325ULL;
    for (; bytes >= sizeof(u64); bytes -= sizeof(u64), at += sizeof(u64)) {
        u64 word;
        std::memcpy(&word, at, sizeof(word));
        hash = (hash ^ word) * 0x9e3779b97f4a7c15ULL;
        hash ^= hash >> 32;
    }
    return hash;
}

/// GPUBack's counts.
struct Sent {
    struct PerUnit {
        u64 records{};
        u64 bytes{};
        u64 timed{};
        /// Of the timed ones: working out the uniform buffers, all copies, posting. No waits.
        u64 build_ticks{};
        u64 inner{}; ///< landing questions inside those: one more clock reading each
        u64 checked{};
    };
    std::array<PerUnit, Units> units{};
    // Every one, not a sample.
    u64 full{};
    u64 full_ticks{};
    u64 landings{}; ///< uniform buffers asked about while a report was still to land
    u64 landing_ticks{};
    u64 big{}; ///< no record: over SlotBytes
    u64 wakes{};
    u64 differ_range{}; ///< must be 0
};
/// The thread's counts.
struct Taken {
    struct PerUnit {
        u64 records{};
        u64 timed{};
        u64 read_ticks{};
        u64 checked{};
    };
    std::array<PerUnit, Units> units{};
    u64 streams{};
    u64 storages{};
    u64 uniforms{};
    u64 uniform_bytes{};
    u64 same_bytes{}; ///< of them, in uniform buffers equal to the last record's at that slot
    u64 handles{};
    u64 differ_bytes{};   ///< must be 0
    u64 differ_streams{}; ///< must be 0
    u64 order{};          ///< must be 0: not the next record, or one that can not be read
};

class Ring {
public:
    Ring() : slots{std::make_unique<Slot[]>(Slots)} {}
    ~Ring() {
        Stop();
    }
    Ring(const Ring&) = delete;
    Ring& operator=(const Ring&) = delete;

    void Start(void (*enter)()) {
        thread = std::thread{[this, enter] {
            enter();
            Loop();
        }};
    }
    void Stop() {
        if (!thread.joinable()) {
            return;
        }
        stop.store(true, std::memory_order_relaxed);
        posted.fetch_add(1, std::memory_order_seq_cst);
        posted.notify_one();
        thread.join();
    }

    // GPUBack: Begin, then Add for each piece, then Post.

    /// Waits while the thread is Slots behind: it needs nothing from anybody to go on.
    void Begin(Unit unit_) noexcept {
        next = posted.load(std::memory_order_relaxed);
        if (!HasRoom()) [[unlikely]] {
            const u64 begin = FillCore::Ticks();
            while (!HasRoom()) {
                FillCore::Pause();
            }
            ++sent.full;
            sent.full_ticks += FillCore::Ticks() - begin;
        }
        unit = unit_;
        const u64 number = ++begun[unit];
        timed = (number & SampleMask) == TimedAt;
        checked = (number & SampleMask) == CheckedAt;
        inner = 0;
        inner_ticks = 0;
        slot = &slots[next % Slots];
        used = 0;
        fits = true;
        start = timed ? FillCore::Ticks() : 0;
    }
    /// Where the piece's bytes go; null when it has none or the record is too big.
    u8* Add(Kind kind, u32 index, u64 address, u32 size, u32 bytes = 0) noexcept {
        const size_t room = sizeof(Part) + Padded(bytes);
        if (!fits || SlotBytes - used < room) {
            fits = false;
            return nullptr;
        }
        const Part part{kind, index, address, size, bytes};
        u8* const at = slot->data.data() + used;
        std::memcpy(at, &part, sizeof(part));
        used += room;
        if (bytes == 0) {
            return nullptr;
        }
        const u64 zero = 0;
        std::memcpy(at + room - sizeof(zero), &zero, sizeof(zero));
        return at + sizeof(part);
    }
    void AddBytes(Kind kind, const void* data, size_t bytes) noexcept {
        if (u8* const to = Add(kind, 0, 0, 0, static_cast<u32>(bytes))) {
            std::memcpy(to, data, bytes);
        }
    }
    /// The constants of one uniform buffer: `read(to)` copies them. `landing`: a report may still
    /// have to land in game memory; then `wait()` first, timed apart.
    template <typename Wait, typename Read>
    void AddUniform(u32 index, const Range& range, u32 bytes, bool landing, Wait&& wait,
                    Read&& read) {
        u8* const to =
            Add(Kind::Uniform, index, range.address, static_cast<u32>(range.size), bytes);
        if (to == nullptr) {
            return;
        }
        if (landing) [[unlikely]] {
            const u64 begin = FillCore::Ticks();
            wait();
            const u64 ticks = FillCore::Ticks() - begin;
            ++sent.landings;
            sent.landing_ticks += ticks;
            ++inner;
            inner_ticks += ticks;
        }
        read(to);
    }
    /// Sent when it is not what the thread knows.
    void AddStream(u32 index, const Range& range) noexcept {
        if (all_streams || known[index] != range) {
            known[index] = range;
            Add(Kind::Stream, index, range.address, static_cast<u32>(range.size));
        }
    }
    /// The record begun last is a checked one.
    [[nodiscard]] bool Checked() const noexcept {
        return checked;
    }
    /// Of a checked record: how many of its uniform buffers are not where the cache has them.
    void NoteRanges(u64 differ) noexcept {
        sent.differ_range += differ;
    }
    void Post() noexcept {
        if (!fits) {
            ++sent.big;
            all_streams = true;
            return;
        }
        // A dispatch has no streams: what was not sent before it still has to be.
        all_streams = all_streams && unit == Dispatch;
        slot->number = next;
        slot->unit = unit;
        slot->bytes = static_cast<u32>(used);
        slot->timed = timed;
        slot->checked = checked;
        Sent::PerUnit& counts = sent.units[unit];
        if (checked) {
            slot->hash = Hash(slot->data.data(), used);
            slot->streams_hash = Hash(known.data(), sizeof(known));
            slot->streams_whole = !all_streams;
            ++counts.checked;
        }
        ++counts.records;
        counts.bytes += used;
        posted.store(next + 1, std::memory_order_seq_cst);
        // The thread sets `sleeping` before it looks at `posted` a last time (both seq_cst).
        if (sleeping.load(std::memory_order_seq_cst)) [[unlikely]] {
            ++sent.wakes;
            posted.notify_one();
        }
        if (timed) {
            ++counts.timed;
            counts.build_ticks += FillCore::Ticks() - start - inner_ticks;
            counts.inner += inner;
        }
    }

    /// GPUBack, when the thread has read everything: both sides' counts since the last call. The
    /// thread touches its own only after the next Post.
    [[nodiscard]] bool TakeCounts(Sent& sent_out, Taken& taken_out) noexcept {
        if (done.load(std::memory_order_acquire) != posted.load(std::memory_order_relaxed)) {
            return false;
        }
        sent_out = std::exchange(sent, {});
        taken_out = std::exchange(taken, {});
        return true;
    }

private:
    struct alignas(64) Slot {
        u64 number;
        u64 hash;
        u64 streams_hash;
        u32 bytes;
        Unit unit;
        bool timed;
        bool checked;
        bool streams_whole; ///< the thread was sent every stream of `streams_hash`
        alignas(64) std::array<u8, SlotBytes> data;
    };

    [[nodiscard]] bool HasRoom() const noexcept {
        return next - done.load(std::memory_order_acquire) < Slots;
    }

    void Loop() noexcept {
        for (u64 seen = 0;; ++seen) {
            for (u32 spins = 0; posted.load(std::memory_order_acquire) == seen; ++spins) {
                if (spins < FillCore::SpinLimit) {
                    FillCore::Pause();
                    continue;
                }
                sleeping.store(true, std::memory_order_seq_cst);
                posted.wait(seen, std::memory_order_seq_cst);
                sleeping.store(false, std::memory_order_relaxed);
            }
            if (stop.load(std::memory_order_relaxed)) {
                return;
            }
            Read(slots[seen % Slots], seen);
            done.store(seen + 1, std::memory_order_release);
        }
    }

    void Read(const Slot& record, u64 number) noexcept {
        const u64 begin = record.timed ? FillCore::Ticks() : 0;
        bool good =
            record.number == number && record.bytes <= SlotBytes && record.unit <= Dispatch;
        Taken::PerUnit& counts = taken.units[good ? record.unit : Draw];
        ++counts.records;
        const u8* const data = record.data.data();
        for (size_t at = 0; good && at < record.bytes;) {
            Part part;
            if (record.bytes - at < sizeof(part)) {
                good = false;
                break;
            }
            std::memcpy(&part, data + at, sizeof(part));
            at += sizeof(part);
            if (record.bytes - at < Padded(part.bytes)) {
                good = false;
                break;
            }
            good = ReadPart(part, data + at);
            at += Padded(part.bytes);
        }
        taken.order += good ? 0 : 1;
        if (record.timed) {
            ++counts.timed;
            counts.read_ticks += FillCore::Ticks() - begin;
        }
        if (good && record.checked) {
            ++counts.checked;
            taken.differ_bytes += Hash(data, record.bytes) == record.hash ? 0 : 1;
            taken.differ_streams += !record.streams_whole || Hash(streams.data(), sizeof(streams)) ==
                                                                 record.streams_hash
                                        ? 0
                                        : 1;
        }
    }

    [[nodiscard]] bool ReadPart(const Part& part, const u8* bytes) noexcept {
        switch (part.kind) {
        case Kind::Stream:
            if (part.slot >= Streams) {
                return false;
            }
            streams[part.slot] = {part.address, part.size};
            ++taken.streams;
            return true;
        case Kind::Index:
        case Kind::Indirect:
        case Kind::Count:
            return true;
        case Kind::Storage:
            ++taken.storages;
            return true;
        case Kind::Uniform: {
            if (part.slot >= UniformSlots) {
                return false;
            }
            // Reads every byte, as an upload would.
            const u64 hash = Hash(bytes, Padded(part.bytes), part.bytes);
            taken.same_bytes += std::exchange(uniforms[part.slot], hash) == hash ? part.bytes : 0;
            ++taken.uniforms;
            taken.uniform_bytes += part.bytes;
            return true;
        }
        case Kind::Handles:
            taken.handles += part.bytes / sizeof(u32);
            [[fallthrough]];
        case Kind::View:
            values_seen ^= Hash(bytes, Padded(part.bytes));
            return true;
        }
        return false;
    }

    std::unique_ptr<Slot[]> slots;
    // GPUBack's lines.
    alignas(64) std::atomic<u64> posted{0};
    alignas(64) Slot* slot{};
    u64 next{};
    size_t used{};
    std::array<u64, Units> begun{};
    u64 start{};
    u64 inner{};
    u64 inner_ticks{};
    Unit unit{Draw};
    bool fits{};
    bool timed{};
    bool checked{};
    bool all_streams{true};
    Sent sent{};
    StreamRanges known{};
    // The thread's lines.
    alignas(64) std::atomic<u64> done{0};
    std::atomic<bool> sleeping{false};
    alignas(64) Taken taken{};
    StreamRanges streams{};
    std::array<u64, UniformSlots> uniforms{};
    u64 values_seen{}; ///< so that the values are really read
    alignas(64) std::atomic<bool> stop{false};
    std::thread thread;
};

/// One line of plain counters. `clock`: what one empty timed piece reads, in thousandths of a tick.
[[nodiscard]] inline std::string Describe(const Sent& s, const Taken& t, u64 number, u64 ns,
                                          u64 ticks, u64 clock) {
    std::string out = "Bind record v2:";
    const auto add = [&out](const char* before, const char* name, u64 value) {
        char text[64];
        std::snprintf(text, sizeof(text), " %s%s=%llu", before, name,
                      static_cast<unsigned long long>(value));
        out += text;
    };
    add("", "line", number);
    add("", "ns", ns);
    add("", "ticks", ticks);
    add("", "clock_mt", clock);
    static constexpr std::array<const char*, Units> Names{"draw.", "dispatch."};
    for (size_t i = 0; i < Units; ++i) {
        add(Names[i], "records", s.units[i].records);
        add(Names[i], "bytes", s.units[i].bytes);
        add(Names[i], "timed", s.units[i].timed);
        add(Names[i], "build_t", s.units[i].build_ticks);
        add(Names[i], "inner", s.units[i].inner);
        add(Names[i], "checked", s.units[i].checked);
        add(Names[i], "taken", t.units[i].records);
        add(Names[i], "read_timed", t.units[i].timed);
        add(Names[i], "read_t", t.units[i].read_ticks);
        add(Names[i], "read_checked", t.units[i].checked);
    }
    add("", "full", s.full);
    add("", "full_t", s.full_ticks);
    add("", "landings", s.landings);
    add("", "landing_t", s.landing_ticks);
    add("", "big", s.big);
    add("", "wakes", s.wakes);
    add("", "streams", t.streams);
    add("", "storages", t.storages);
    add("", "uniforms", t.uniforms);
    add("", "uniform_bytes", t.uniform_bytes);
    add("", "same_bytes", t.same_bytes);
    add("", "handles", t.handles);
    add("", "differ_range", s.differ_range);
    add("", "differ_bytes", t.differ_bytes);
    add("", "differ_streams", t.differ_streams);
    add("", "order", t.order);
    return out;
}

/// GPUBack's, and only while it runs; null everywhere else.
inline thread_local Ring* t_ring = nullptr;
inline std::unique_ptr<Ring> g_ring;
inline u64 g_clock{};
inline u64 g_lines{};
inline u64 g_since_ns{};
inline u64 g_since_ticks{};

/// Also after a Start that threw.
inline void Stop() {
    t_ring = nullptr;
    g_ring.reset(); // joins
}

/// On GPUBack, before its first command. `enter` runs first on the new thread.
inline void Start(void (*enter)()) {
    u64 empty = 0;
    for (u32 i = 0; i < 1000; ++i) {
        const u64 begin = FillCore::Ticks();
        empty += FillCore::Ticks() - begin;
    }
    g_clock = empty;
    g_ring = std::make_unique<Ring>();
    g_ring->Start(enter);
    g_lines = 0;
    g_since_ns = FillCore::NowNs();
    g_since_ticks = FillCore::Ticks();
    t_ring = g_ring.get();
    LOG_INFO(HW_GPU, "Bind record: HEADCHI_BIND_RECORD=1, the addresses, constants and handle values "
                     "of every draw and dispatch GPUBack fills go to a thread that only reads them. "
                     "Frame times mean nothing.");
}

/// Once a batch of commands.
inline void MaybeReport() {
    if (t_ring == nullptr) [[likely]] {
        return;
    }
    const u64 now = FillCore::NowNs();
    if (now - g_since_ns < ReportNs) [[likely]] {
        return;
    }
    Sent sent;
    Taken taken;
    if (!t_ring->TakeCounts(sent, taken)) {
        return; // the thread still reads: at the next batch
    }
    const u64 ticks = FillCore::Ticks();
    LOG_INFO(HW_GPU, "{}",
             Describe(sent, taken, ++g_lines, now - g_since_ns, ticks - g_since_ticks, g_clock));
    g_since_ns = now;
    g_since_ticks = ticks;
}

} // namespace Headchii::BindRecord
