// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>

#include "common/common_types.h"

/// HEADCHI_LAND_ONE_BIG=1 (boot, default 0 = off): the frame end writes at most one image of more
/// than 4 MiB back to the game's memory. When it comes to a second one, that one and everything
/// queued behind it wait for the next frame, exactly as entries wait whose GPU work is not done.
/// What is written back therefore keeps its order: an older image never lands over a newer one
/// that overtook it.
namespace VideoCommon::LandOneBig {

inline constexpr u64 BigBytes = 4 * 1024 * 1024;
/// Nothing waits while more than this is queued: far below the queue's own limits (256 MiB, 64
/// images), past which the collector stops the GPU for every image.
inline constexpr u64 MaxQueuedBytes = 64 * 1024 * 1024;
inline constexpr size_t MaxQueued = 32;

/// One pass over the queue, oldest entry first.
class Pass {
public:
    explicit Pass(bool on_) noexcept : on{on_} {}

    /// Asked for every entry that is still to be written back: does it wait for the next frame?
    [[nodiscard]] bool Holds(u64 image_bytes, u64 queued_bytes, size_t queued) noexcept {
        if (on && !holding && big_landed && image_bytes > BigBytes &&
            queued_bytes <= MaxQueuedBytes && queued <= MaxQueued) {
            holding = true;
        }
        return holding;
    }

    void Landed(u64 image_bytes) noexcept {
        big_landed |= image_bytes > BigBytes;
    }

    [[nodiscard]] bool Holding() const noexcept {
        return holding;
    }

private:
    bool on;
    bool big_landed{};
    bool holding{};
};

} // namespace VideoCommon::LandOneBig
