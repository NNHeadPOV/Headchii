// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <type_traits>
#include <utility>

#include "common/common_types.h"
#include "video_core/headchi_copy_share.h"
#include "video_core/textures/decoders.h"

/// HEADCHI_ZERO_SHARE (boot, default 0 = off): the look whether a new image is all zero
/// (FRITCHII_ZERO_UPLOAD), for the frame that loads the world.
///   1  The look is shared between the caller and idle texture workers, also when the game's
///      memory is not one stretch on the PC (HEADCHI_COPY_SHARE's look needs one stretch and
///      falls back to one thread). And one slice of a deep 3D texture is looked at as well, only
///      where that slice's own bytes lie; before, it was always uploaded.
///   2  The same, and every answer is compared with the slow way. The old answer is used.
/// The caller goes on only after the last piece, so moment and order stay as they are.
///
/// Needs the second look in ReservedPageHandler, as headchi_copy_share.h does.
namespace Headchii::ZeroShare {

/// Looked at by the caller alone: an image with data nearly always ends the look here.
inline constexpr u64 FirstBytes = 256 * 1024;
/// Read at once. More than one 4 KiB page, and it stays in the first level cache.
inline constexpr u64 UnitBytes = 16 * 1024;
inline constexpr u32 ImageThreads = 8;
/// A slice has some 1 MiB to look at: waking more workers costs more than they bring.
inline constexpr u32 SliceThreads = 4;

[[nodiscard]] inline int ParseMode(const char* value) noexcept {
    return value != nullptr && (value[0] == '1' || value[0] == '2') && value[1] == '\0'
               ? value[0] - '0'
               : 0;
}

[[nodiscard]] inline int Mode() noexcept {
    static const int mode = ParseMode(std::getenv("HEADCHI_ZERO_SHARE"));
    return mode;
}

/// Which bytes count: the first `run` of every `block`.
struct Runs {
    u64 block;
    u64 run;
};
inline constexpr Runs Everything{UnitBytes, UnitBytes};

/// The bytes of the first slice in block-linear memory whose blocks are 2^block_height GOBs high
/// and 2^block_depth slices deep (SwizzleImpl in decoders.cpp: a slice's GOBs lie together at the
/// start of its block). None for blocks one slice deep: every byte counts there.
[[nodiscard]] constexpr std::optional<Runs> SliceRuns(u32 block_height, u32 block_depth) noexcept {
    if (block_depth == 0 || block_height > 5 || block_depth > 5) {
        return std::nullopt;
    }
    const u64 run = u64{Tegra::Texture::GOB_SIZE} << block_height;
    return Runs{run << block_depth, run};
}

struct Counts {
    // Since the last line
    u64 images{};      ///< whole images looked at past FirstBytes
    u64 images_ns{};   ///< every whole image, short looks too
    u64 longest_ns{};
    u64 bytes{};       ///< looked at in whole images
    u64 one_stretch{}; ///< of `images`: one stretch of the PC's memory, looked at in place
    u64 slices_zero{};
    u64 slices_data{};
    u64 slices_ns{};
    CopyShare::Counts share{};
    // Since the start, for 2
    u64 compared{};
    u64 changed{}; ///< the game wrote between the two looks
    u64 wrong{};   ///< must stay 0
};
/// The texture cache's. Written and read under its mutex.
inline Counts g_counts;

/// Whether all of [data, data + size) is zero.
[[nodiscard]] inline bool IsZero(const u8* data, u64 size) noexcept {
    constexpr u64 Block = 4096;
    u64 at = 0;
    for (; at + Block <= size; at += Block) {
        u64 bits = 0; // OR-ing whole words vectorizes
        for (u64 i = 0; i < Block; i += sizeof(u64)) {
            u64 word;
            std::memcpy(&word, data + at + i, sizeof(word));
            bits |= word;
        }
        if (bits != 0) {
            return false;
        }
    }
    for (; at < size; ++at) {
        if (data[at] != 0) {
            return false;
        }
    }
    return true;
}

/// Looks at the bytes of [at, at + size) that count. `direct`: all of the image's memory in place,
/// or null; then `read(offset, destination, size)` copies it, UnitBytes at most. False at the
/// first that is not zero; gives up early once `data` is set. Adds to `looked`.
template <typename Read>
[[nodiscard]] bool LookAt(u64 at, u64 size, Runs runs, const u8* direct, const Read& read,
                          const std::atomic<bool>& data, u64& looked) noexcept {
    alignas(64) u8 copy[UnitBytes];
    const u64 end = at + size;
    for (u64 block = at - at % runs.block; block < end; block += runs.block) {
        const u64 to = (std::min)(end, block + runs.run);
        for (u64 from = (std::max)(at, block); from < to;) {
            if (data.load(std::memory_order_relaxed)) {
                return true; // somebody else has the answer
            }
            const u64 amount = (std::min)(UnitBytes, to - from);
            const u8* bytes = copy;
            if (direct != nullptr) {
                bytes = direct + from;
            } else {
                read(from, copy, amount);
            }
            looked += amount;
            if (!IsZero(bytes, amount)) {
                return false;
            }
            from += amount;
        }
    }
    return true;
}

/// Whether the bytes of [0, total) that count are all zero. `in_place()` gives a pointer to all of
/// it or null, asked for only after FirstBytes were zero. `read` runs on other threads too. With
/// `threads` under 2 the caller looks alone.
template <typename Read, typename InPlace, typename TryQueue>
[[nodiscard]] bool AllZero(u64 total, Runs runs, u32 threads, const Read& read, InPlace&& in_place,
                           u64& looked, bool& one_stretch, CopyShare::Counts& counts,
                           TryQueue&& try_queue) {
    static_assert(std::is_nothrow_invocable_v<const Read&, u64, u8*, u64>);
    std::atomic<bool> data{};
    const u64 first = (std::min)(total, FirstBytes);
    if (!LookAt(0, first, runs, nullptr, read, data, looked)) {
        return false;
    }
    if (first == total) {
        return true;
    }
    const u8* const direct = in_place();
    one_stretch = direct != nullptr;
    std::atomic<u64> seen{};
    const auto look = [runs, direct, &read, &data, &seen](u64 at, u64 size) noexcept {
        u64 mine = 0;
        if (!LookAt(FirstBytes + at, size, runs, direct, read, data, mine)) {
            data.store(true, std::memory_order_relaxed);
        }
        seen.fetch_add(mine, std::memory_order_relaxed);
    };
    if (!CopyShare::Share(total - first, threads, look, counts,
                          std::forward<TryQueue>(try_queue))) {
        look(0, total - first);
    }
    // Share waited for every piece (acquire), so these are complete.
    looked += seen.load(std::memory_order_relaxed);
    return !data.load(std::memory_order_relaxed);
}

} // namespace Headchii::ZeroShare
