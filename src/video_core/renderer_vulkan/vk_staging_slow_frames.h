// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <utility>

#include "common/common_types.h"

namespace Vulkan {

/// HEADCHI_STAGING_RELEASE: tells the frames that were already long (a load, a stall) from the
/// usual ones, by the times of a pool's frame ticks. Times are monotonic nanoseconds.
class StagingSlowFrames {
public:
    /// A shorter frame is never slow, whatever the usual frame time is.
    static constexpr u64 MinSlowNs = 50'000'000;
    /// A slow frame lasts at least this many usual ones (a 20 fps game's take 50 ms each).
    static constexpr u64 UsualFactor = 3;
    /// A gap this long between two ticks is a pause or a hidden window (no frame tick runs
    /// then), not a frame: it is not slow and leaves the usual time alone.
    static constexpr u64 PauseNs = 10'000'000'000;

    /// A frame tick at now_ns. True when the frame it ends was slow.
    [[nodiscard]] bool Tick(u64 now_ns) noexcept {
        const bool had_last = std::exchange(has_last, true);
        const u64 last = std::exchange(last_ns, now_ns);
        if (!had_last || now_ns <= last) {
            return false;
        }
        const u64 frame_ns = now_ns - last;
        if (frame_ns >= PauseNs) {
            return false;
        }
        if (usual_ns == 0) {
            usual_ns = frame_ns;
            return false;
        }
        const bool slow = frame_ns >= MinSlowNs && frame_ns / UsualFactor >= usual_ns;
        // A long frame counts as two usual ones at most, so that a load does not raise the bar
        // for the slow frames that follow it.
        const u64 sample = (std::min)(frame_ns, usual_ns * 2);
        usual_ns = (std::max<u64>)(usual_ns - usual_ns / 16 + sample / 16, 1);
        return slow;
    }

    [[nodiscard]] u64 UsualNs() const noexcept {
        return usual_ns;
    }

private:
    u64 last_ns{};
    u64 usual_ns{};
    bool has_last{};
};

/// Why upload buffers over 32 MiB were freed, for HEADCHI_STAGING_RELEASE_STATS's log line.
enum class StagingLargeRelease : u8 {
    Sweep,       ///< the periodic sweep, as without HEADCHI_STAGING_RELEASE
    Load,        ///< HEADCHI_STAGING_RELEASE: at a frame tick of a load
    OutOfMemory, ///< ReleaseIdleBuffers
};

/// HEADCHI_STAGING_RELEASE: the frame ticks of a load, at which a staging pool frees the upload
/// buffers over 32 MiB the GPU is done with instead of leaving them to the periodic sweep, whose
/// turn can come up to 64 frames later, in play. They are the tick that ends a slow frame and
/// the ticks in the window after it: a frame tick runs right after its frame was handed to the
/// GPU, so the uploads of the last slow frame are still in use at that frame's own tick.
/// Nothing is kept back: outside these ticks the sweep frees as it always did.
class StagingLoadTicks {
public:
    /// The first level above the ones the sweep keeps two idle upload buffers of.
    static constexpr size_t MinLog2 = 26;
    static constexpr u64 DefaultWindowMs = 250;
    static constexpr u64 MaxWindowMs = 5000;

    void SetWindowMs(u64 window_ms) noexcept {
        window_ns = (std::min)(window_ms, MaxWindowMs) * 1'000'000;
    }

    [[nodiscard]] u64 WindowNs() const noexcept {
        return window_ns;
    }

    /// A frame tick at now_ns. True when it belongs to a load.
    [[nodiscard]] bool Tick(u64 now_ns) noexcept {
        if (frames.Tick(now_ns)) {
            slow_ns = now_ns;
            after_slow = true;
            return true;
        }
        if (!after_slow) {
            return false;
        }
        if (now_ns >= slow_ns && now_ns - slow_ns <= window_ns) {
            return true;
        }
        after_slow = false;
        return false;
    }

    [[nodiscard]] const StagingSlowFrames& Frames() const noexcept {
        return frames;
    }

private:
    StagingSlowFrames frames;
    u64 window_ns{DefaultWindowMs * 1'000'000};
    u64 slow_ns{};
    bool after_slow{};
};

} // namespace Vulkan
