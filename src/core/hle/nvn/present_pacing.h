// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <string_view>

#include "common/common_types.h"
#include "core/hle/service/nx2_present_pacer.h"

namespace Core::NvnHle {

[[nodiscard]] constexpr s32 AdaptivePresentInterval(s32 requested, bool mkw_adaptive,
                                                    bool video) noexcept {
    return mkw_adaptive && !video && requested == 2 ? 1 : requested;
}

inline constexpr u32 ConsoleDisplayHz = 60;

[[nodiscard]] constexpr u32 EmulatedDisplayHz(u32 frame_rate_cap, s32 present_interval,
                                              bool fixed_step, bool video) noexcept {
    if (fixed_step || video || present_interval != 1) {
        return ConsoleDisplayHz;
    }
    return std::max(frame_rate_cap, ConsoleDisplayHz);
}

[[nodiscard]] constexpr u64 DisplayPeriodNs(u32 display_hz) noexcept {
    return (1'000'000'000ULL + display_hz / 2) / display_hz;
}

struct PresentPaceInputs {
    s32 present_interval{1};
    u32 display_hz{ConsoleDisplayHz};
    u32 frame_rate_cap{};
    bool use_speed_limit{true};
    u32 speed_limit_percent{100};
    bool video_framerate{};
    u32 vsync_hz{ConsoleDisplayHz};
    u32 fps_limit{};
    bool frame_rate_unlocked{};
    bool release_paced{};
};

enum class PaceMode {
    SpeedLimiter,
    None,
    Interval,
};

struct PacePlan {
    PaceMode mode{PaceMode::None};
    std::chrono::nanoseconds interval{};
};

[[nodiscard]] constexpr PacePlan PlanPresentPacing(const PresentPaceInputs& in) noexcept {
    const bool limited = in.use_speed_limit && in.speed_limit_percent != 0;
    if (!in.video_framerate) {
        if (in.frame_rate_cap == 0) {
            return {PaceMode::SpeedLimiter, {}};
        }
        if (!limited) {
            return {PaceMode::None, {}};
        }
    }
    const s64 percent = in.video_framerate ? 100 : in.speed_limit_percent;
    const s64 swap = std::clamp<s64>(in.present_interval, 1, 4);
    const bool timer_paced = !in.video_framerate && in.vsync_hz != ConsoleDisplayHz;
    s64 ns = timer_paced ? 0 : 100'000'000'000LL * swap / in.display_hz / percent;
    if (in.frame_rate_cap != 0) {
        ns = std::max<s64>(ns, 100'000'000'000LL / in.frame_rate_cap / percent);
    }
    return {PaceMode::Interval, std::chrono::nanoseconds{ns}};
}

[[nodiscard]] constexpr u64 ScaledDisplayPeriodNs(u64 period_ns,
                                                  const PresentPaceInputs& in) noexcept {
    if (in.video_framerate || !in.use_speed_limit || in.speed_limit_percent == 0) {
        return period_ns;
    }
    return period_ns * 100 / in.speed_limit_percent;
}

[[nodiscard]] inline u64 DisplaySlotPeriodNs(const PresentPaceInputs& in) noexcept {
    using std::chrono::nanoseconds;
    if (!in.video_framerate) {
        if (in.vsync_hz != ConsoleDisplayHz) {
            const nanoseconds hold{in.release_paced ? 1'000'000'000LL / in.vsync_hz : 0};
            return Service::PacedInterval(hold, in.fps_limit).count();
        }
        if ((!in.use_speed_limit || in.speed_limit_percent == 0) && in.fps_limit == 0) {
            const u32 cap = Service::UnpacedFpsCap(in.frame_rate_unlocked, false, 0);
            return Service::PacedInterval(nanoseconds{}, cap).count();
        }
    }
    const u64 period = DisplayPeriodNs(in.display_hz) *
                       static_cast<u64>(std::max(in.present_interval, 0));
    return Service::PacedInterval(nanoseconds{ScaledDisplayPeriodNs(period, in)}, in.fps_limit)
        .count();
}

class PresentDepthLimit {
public:
    static constexpr u32 MaxDepth = 7;

    explicit constexpr PresentDepthLimit(u32 max_unfinished) noexcept
        : limit{std::min(max_unfinished, MaxDepth)} {}

    [[nodiscard]] constexpr u32 Limit() const noexcept {
        return limit;
    }

    [[nodiscard]] constexpr u64 OnPresent(u64 seq) noexcept {
        ring[count % ring.size()] = seq;
        ++count;
        if (count <= limit) {
            return 0;
        }
        return ring[(count - 1 - limit) % ring.size()];
    }

private:
    u32 limit;
    u64 count{};
    std::array<u64, MaxDepth + 1> ring{};
};

[[nodiscard]] inline std::optional<u32> ParseMaxFramesInFlight(const char* value) noexcept {
    if (value == nullptr) {
        return 1;
    }
    if (std::string_view{value} == "self") {
        return 0;
    }
    if (std::string_view{value} == "off") {
        return std::nullopt;
    }
    if (*value < '0' || *value > '9') {
        return std::nullopt;
    }
    char* end = nullptr;
    const unsigned long n = std::strtoul(value, &end, 10);
    if (*end != '\0' || n == 0) {
        return std::nullopt;
    }
    return static_cast<u32>(std::min<unsigned long>(n, PresentDepthLimit::MaxDepth));
}

}
