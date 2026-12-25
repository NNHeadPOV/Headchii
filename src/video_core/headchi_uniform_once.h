// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_UNIFORM_ONCE (boot, default 0 = off): a stage's small uniform buffers bound with the
// questions that are the same for all of them asked once.
//
// GPUBack binds thousands of uniform buffers a frame. Nearly all take one path: a few hundred
// bytes of guest memory, compared in place with the copy the slot bound last, then that copy
// described again or a new one made. Today's code asks some twenty switches for each and adds each
// descriptor to the packet alone. BufferCache::BindHostGraphicsUniformBuffersOnce asks the switches
// again only when one of them was changed, does the common bind with BindStream below and adds the
// stage's descriptors together. It still looks at every byte. Any other bind goes to today's code,
// in its turn; with a switch on that the loop does not know, the whole stage does.
//
//   1 use.
//   2 check: the same loop, its result used, and compared with guest memory, which is what today's
//     code binds. Guest memory is read apart, just before and just after each bind: every byte the
//     slot's copy holds must be one of the two. Every CardEvery-th bind the memory the card reads
//     is compared with that copy. After a stage's descriptors were added they are read back and
//     compared with ones made from the slots' copies. "differ" must be 0.

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>

#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/buffer_cache/nx2_bytes_equal.h"

namespace Headchii::UniformOnce {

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
    static const int mode = ParseMode(std::getenv("HEADCHI_UNIFORM_ONCE"));
    return mode;
}

/// The most uniform buffers one stage has.
inline constexpr size_t MaxBatch = 18;

/// What the loop asks of a buffer cache runtime, next to VideoCommon::StreamUniformReusable.
///  - AllocateStreamUniform(size): BindMappedUniformBuffer without its descriptor.
///  - UniformEntryForm(), MakeUniformEntry(form, ref, size): the descriptor RebindStreamUniform
///    adds, made only.
///  - PushUniformEntries(entries): adds them, in order.
///  For the check:
///  - NewestUniformEntries(count): the descriptors added last; empty: they cannot be read back.
///  - SameUniformEntry(form, a, b).
///  - UniformCardBytes(ref, size): the memory the card reads; null: not found.
template <class R>
concept OnceRuntime = requires(R& runtime, const typename R::StreamUniformRef& ref,
                               const typename R::UniformEntry& entry, u32 size, bool form) {
    { runtime.AllocateStreamUniform(size) } -> std::same_as<std::span<u8>>;
    { runtime.UniformEntryForm() } -> std::same_as<bool>;
    { runtime.MakeUniformEntry(form, ref, size) } -> std::same_as<typename R::UniformEntry>;
    runtime.PushUniformEntries(std::span<const typename R::UniformEntry>{});
    {
        runtime.NewestUniformEntries(size)
    } -> std::same_as<std::span<const typename R::UniformEntry>>;
    { runtime.SameUniformEntry(form, entry, entry) } -> std::same_as<bool>;
    { runtime.UniformCardBytes(ref, size) } -> std::same_as<const u8*>;
};

/// The descriptors of a stage that wait to be added.
template <class Runtime>
struct Batch {
    std::array<typename Runtime::UniformEntry, MaxBatch> entries;
    std::array<u8, MaxBatch> slots;
    u32 count{};
    u32 last_size{};

    void Add(const typename Runtime::UniformEntry& entry, u32 index, u32 size) noexcept {
        entries[count] = entry;
        slots[count] = static_cast<u8>(index);
        last_size = size;
        ++count;
    }
    [[nodiscard]] std::span<const typename Runtime::UniformEntry> Entries() const noexcept {
        return {entries.data(), count};
    }
};

/// BindSmallUniformReusing (buffer_cache/uniform_stream_reuse.h) as it runs with in-place compares
/// and without range reuse and miss streaks: the same result, state and order of reads. `guest`:
/// the buffer in guest memory. `push(ref)`: takes the allocation to describe.
template <class Reuse, class Runtime, class Push>
inline void BindStream(Reuse& reuse, Runtime& runtime, size_t stage, u32 index, u64 device_addr,
                       u32 size, const u8* guest, Push&& push) {
    typename Reuse::Slot& slot = reuse.slots[stage][index];
    const u64 epoch = runtime.StreamEpoch();
    size_t target = stage * Reuse::NumSlots + index;
    bool same = false;
    if (slot.serial != 0) {
        const typename Reuse::Copy& last = reuse.copies[slot.copy];
        same = last.serial == slot.serial && last.size == size &&
               VideoCommon::Nx2BytesEqual(reuse.Bytes(slot.copy), guest, size);
        if (same) {
            if (last.tick == epoch) [[likely]] {
                push(last.ref);
                ++reuse.rebinds;
                slot = typename Reuse::Slot{slot.copy, slot.serial};
                return;
            }
            target = slot.copy;
        }
    }
    typename Reuse::Copy& copy = reuse.copies[target];
    u8* const bytes = reuse.Bytes(target);
    if (!same) {
        std::memcpy(bytes, guest, size);
        copy.size = size;
        copy.address = device_addr;
        Reuse::NextSerial(copy);
    }
    // The allocation is filled from the copy, never from guest memory: both hold the same bytes.
    const std::span<u8> room = runtime.AllocateStreamUniform(size);
    std::memcpy(room.data(), bytes, size);
    copy.ref = runtime.LastStreamUniformRef();
    // After the allocation: the epoch its stream region is tagged in is the one current now.
    copy.tick = runtime.StreamEpoch();
    slot = typename Reuse::Slot{static_cast<u32>(target), copy.serial};
    push(copy.ref);
}

/// What the check found, as bits.
inline constexpr u32 WrongSlot = 1;        ///< the slot's copy is not this bind's
inline constexpr u32 WrongBytes = 2;       ///< a byte guest memory held neither before nor after
inline constexpr u32 WrongEpoch = 4;       ///< an allocation of another stream epoch
inline constexpr u32 WrongCard = 8;        ///< the card's memory holds other bytes than the copy
inline constexpr u32 WrongDescriptors = 16; ///< a stage's descriptors

/// Every how many binds the card's memory is read (it is slow to read back). A prime: not always
/// the same buffers of a draw.
inline constexpr u32 CardEvery = 251;

/// Check: one bind against guest memory. A byte that a game thread writes twice while the bind
/// runs can hold a third value: that is counted as a difference too, never explained away.
template <class Reuse>
class BindCheck {
public:
    struct Result {
        u32 wrong{};
        bool moved{};       ///< guest memory changed around the bind
        bool card{};        ///< the card's memory was compared
        bool card_unseen{}; ///< it was due and not found
    };

    /// `read(u8* to)`: reads the buffer from guest memory.
    template <class Runtime, class Read>
    void Before(Runtime& runtime, Read&& read) {
        epoch = runtime.StreamEpoch();
        read(before.data());
    }

    template <class Runtime, class Read>
    [[nodiscard]] Result After(Reuse& reuse, Runtime& runtime, size_t stage, u32 index, u32 size,
                               Read&& read) {
        read(after.data());
        Result result;
        result.moved = std::memcmp(before.data(), after.data(), size) != 0;
        const typename Reuse::Slot& slot = reuse.slots[stage][index];
        const typename Reuse::Copy& copy = reuse.copies[slot.copy];
        if (slot.serial == 0 || copy.serial != slot.serial || copy.size != size) {
            result.wrong |= WrongSlot;
        }
        if (copy.tick < epoch || copy.tick > runtime.StreamEpoch()) {
            result.wrong |= WrongEpoch;
        }
        const u8* const bytes = reuse.Bytes(slot.copy);
        for (u32 i = 0; i < size; ++i) {
            if (bytes[i] != before[i] && bytes[i] != after[i]) {
                result.wrong |= WrongBytes;
                break;
            }
        }
        if (++card_turn >= CardEvery) {
            card_turn = 0;
            const u8* const card = runtime.UniformCardBytes(copy.ref, size);
            result.card = card != nullptr;
            result.card_unseen = card == nullptr;
            if (card != nullptr && std::memcmp(card, bytes, size) != 0) {
                result.wrong |= WrongCard;
            }
        }
        return result;
    }

private:
    u64 epoch{};
    u32 card_turn{};
    std::array<u8, Reuse::MaxBytes> before{};
    std::array<u8, Reuse::MaxBytes> after{};
};

/// Check: the descriptors added last against ones made now from what the slots hold. Empty: they
/// were recorded at once and cannot be read back.
template <class Reuse, class Runtime>
[[nodiscard]] std::optional<bool> BatchRight(Reuse& reuse, Runtime& runtime, size_t stage,
                                             const Batch<Runtime>& batch) {
    const std::span<const typename Runtime::UniformEntry> newest =
        runtime.NewestUniformEntries(batch.count);
    if (newest.size() != batch.count) {
        return std::nullopt;
    }
    const bool form = runtime.UniformEntryForm();
    for (u32 i = 0; i < batch.count; ++i) {
        const typename Reuse::Copy& copy =
            reuse.copies[reuse.slots[stage][batch.slots[i]].copy];
        if (!runtime.SameUniformEntry(form, newest[i],
                                      runtime.MakeUniformEntry(form, copy.ref, copy.size))) {
            return false;
        }
    }
    return true;
}

/// Why a stage was left whole to today's code, as bits.
enum Hold : u32 {
    HoldReuse = 0x1,      ///< EDEN_NX2_UBOREUSE=0
    HoldInPlace = 0x2,    ///< EDEN_NX2_UBO_INPLACE=0
    HoldRange = 0x4,      ///< EDEN_NX2_EXP17
    HoldCountKeeps = 0x8, ///< EDEN_NX2_EXP91
    HoldKeeps = 0x10,     ///< EDEN_NX2_EXP92, or its keeps are not dropped yet
    HoldMisses = 0x20,    ///< EDEN_NX2_EXP115
    HoldUboKeep = 0x40,   ///< FRITCHII_ONEF_UBO_KEEP
    HoldBindSkip = 0x80,  ///< FRITCHII_BIND_SKIP
    HoldCounting = 0x100, ///< FRITCHII_S4_COUNT, EDEN_NX2_MEMSTAGE_STATS, EDEN_NX2_GPU_PROFILE
};

/// Since start; used with the cache's lock held.
struct Stats {
    u64 stages{};     ///< stages that came to the loop
    u64 empty{};      ///< of them: without a uniform buffer
    u64 held{};       ///< of them: left whole to today's code
    u32 held_by{};    ///< every Hold bit seen
    u64 once{};       ///< binds by the loop
    u64 old{};        ///< binds by today's code, those of held stages too
    u64 batches{};    ///< times descriptors were added
    u64 resolves{};   ///< times the switches were asked
    u64 compared{};   ///< check: binds
    u64 moved{};      ///< of them: guest memory changed around the bind
    u64 card{};       ///< of them: the card's memory compared too
    u64 card_unseen{};
    u64 batches_compared{};
    u64 batches_unseen{};
    u64 differ{};     ///< must be 0
    std::chrono::steady_clock::time_point last{};

    template <class Result>
    void NoteBind(const Result& result, size_t stage, u32 index, u64 device_addr, u32 size) {
        ++compared;
        moved += result.moved ? 1 : 0;
        card += result.card ? 1 : 0;
        card_unseen += result.card_unseen ? 1 : 0;
        if (result.wrong != 0 && ++differ <= 32) [[unlikely]] {
            LOG_ERROR(HW_GPU,
                      "Uniform once check: stage {} slot {} {:#x}+{:#x} differs, bits {:#x} (1 "
                      "slot, 2 bytes, 4 epoch, 8 card memory)",
                      stage, index, device_addr, size, result.wrong);
        }
    }

    void NoteBatch(std::optional<bool> right, size_t stage, u32 count) {
        if (!right.has_value()) {
            ++batches_unseen;
            return;
        }
        ++batches_compared;
        if (!*right && ++differ <= 32) [[unlikely]] {
            LOG_ERROR(HW_GPU, "Uniform once check: stage {}, {} descriptors differ, bits {:#x}",
                      stage, count, WrongDescriptors);
        }
    }

    /// Once a frame; a line every 10 s.
    void Report(int mode) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last < std::chrono::seconds{10}) [[likely]] {
            return;
        }
        last = now;
        LOG_INFO(HW_GPU,
                 "Uniform once (HEADCHI_UNIFORM_ONCE={}), since start: {} stages, {} without "
                 "uniform buffers, {} left whole to today's code (reasons {:#x}); {} binds by the "
                 "loop, {} by today's code; descriptors added {} times, switches asked {} times; "
                 "check: {} binds compared ({} written meanwhile), {} with the card's memory ({} "
                 "not found), {} descriptor groups compared ({} not readable), differ {} (must be "
                 "0)",
                 mode, stages, empty, held, held_by, once, old, batches, resolves, compared, moved,
                 card, card_unseen, batches_compared, batches_unseen, differ);
    }
};

} // namespace Headchii::UniformOnce
