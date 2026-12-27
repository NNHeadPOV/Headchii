// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <optional>

#include "common/common_types.h"

namespace Common::Loading {

class Detector {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr u64 SIMPLE_FRAME_DRAWS = 64;
    static constexpr u32 BUSY_FRAMES = 15;
    static constexpr u64 LIGHT_FRAME_DRAWS = 256;
    static constexpr u64 LIGHT_FRAME_DISPATCHES = 32;
    static constexpr u32 LIGHT_FRAMES = 30;
    static constexpr std::chrono::milliseconds SETTLE_TIME{500};

    bool Note(u64 total_draws, u64 total_dispatches, Clock::time_point now);

    [[nodiscard]] bool Loading() const {
        return loading;
    }
    [[nodiscard]] bool Light() const {
        return light_frames >= LIGHT_FRAMES;
    }
    [[nodiscard]] u64 FrameDraws() const {
        return frame_draws;
    }
    [[nodiscard]] u64 FrameDispatches() const {
        return frame_dispatches;
    }

private:
    std::optional<u64> last_draws;
    std::optional<u64> last_dispatches;
    std::optional<Clock::time_point> simple_since;
    u64 frame_draws{};
    u64 frame_dispatches{};
    u32 busy_frames{};
    u32 light_frames{};
    bool loading{};
};

class LoadMeter {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr std::chrono::milliseconds WINDOW{500};

    void Note(u64 total_busy_ns, Clock::time_point now);

    [[nodiscard]] float Share() const {
        return share;
    }

private:
    std::optional<Clock::time_point> window_start;
    u64 busy_before{};
    float share{};
};

[[nodiscard]] bool Active() noexcept;

[[nodiscard]] bool LightFrames() noexcept;

[[nodiscard]] float GpuLoad() noexcept;

void NoteGpuBusy(u64 busy_ns) noexcept;

void NoteFrame(u64 total_draws, u64 total_dispatches);

}
