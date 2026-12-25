// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <bit>

#include "common/common_types.h"
#include "video_core/small_amd_card.h"

/// The texture cache's garbage collector on a small AMD card (small_amd_card.h) when no memory is
/// left for the buffer it copies an image back with. It keeps the image, with everything the GPU
/// wrote, for a later pass; before, the driver's error ended the process. The idea is Lichii's
/// (#3889 by Zortos). HEADCHI_COLLECT_NO_MEMORY (boot): 1 or unset = on such a card, 0 = never,
/// 2 = on any card.
namespace VideoCommon::CollectorMemory {

/// After a refusal, buffers of that size (rounded up as the pool does) and larger are not asked
/// for again for a while: each refused request frees idle buffers and asks the driver twice.
/// Smaller ones still are, so memory can be won back with the images that fit.
class Hold {
public:
    static constexpr u64 Frames = 60;

    [[nodiscard]] bool Blocks(u64 frame, u64 bytes) const noexcept {
        return frame < until && std::bit_ceil(bytes) >= refused;
    }
    void Start(u64 frame, u64 bytes) noexcept {
        const u64 size = std::bit_ceil(bytes);
        refused = frame < until ? (std::min)(refused, size) : size;
        until = frame + Frames;
    }

private:
    u64 until{};
    u64 refused{};
};

/// HEADCHI_FAIL_COLLECT=<n> (boot, default 0 = never): refuses every n-th of these requests, to
/// run the above on a PC with enough memory.
class FailEvery {
public:
    constexpr explicit FailEvery(u32 every_) noexcept : every{every_} {}

    [[nodiscard]] bool Next() noexcept {
        return every != 0 && (count.fetch_add(1, std::memory_order_relaxed) + 1) % every == 0;
    }

private:
    u32 every;
    std::atomic<u32> count{};
};

} // namespace VideoCommon::CollectorMemory
