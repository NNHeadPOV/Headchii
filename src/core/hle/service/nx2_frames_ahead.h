// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>

#include "common/common_types.h"

namespace Service {

/// Titles with their own frames-ahead default.
namespace Nx2FramesAheadTitles {
// Its channels wait on each other every frame, so it always ran a frame ahead, where it rewrote
// memory the GPU thread hadn't read yet (misread commands, then a freeze or crash;
// rubberbanding while moving).
inline constexpr u64 DonkeyKongBananza = 0x040074A01BF12000ULL;
// Reuses its command memory as if the GPU were at most a frame behind.
inline constexpr u64 SplatoonRaiders = 0x0400380020056000ULL;
// Waited ~12 ms a frame on its previous frame's fence (#161).
inline constexpr u64 OcarinaOfTime = 0x0400486024DEC000ULL;
// Waited for every frame's fence while the GPU stayed about a third busy (#1725): handheld
// 1.5x, uncapped, 33-37 FPS with 200-300 frames of 50 ms or more in 90 s, against 53 FPS and
// under 10 such frames a frame ahead.
inline constexpr u64 FireEmblemFortunesWeave = 0x04007EF01F8AE000ULL;
// Its GPU channels wait on semaphores the game releases only after the present returns.
inline constexpr u64 DuskbloodsNetworkTest = 0x0400D1D02399A000ULL;
// City Trial waited ~5 ms a frame per worker for its own frame; a frame ahead it renders
// correctly and runs ~17% faster (42 -> 49 fps).
inline constexpr u64 KirbyAirRiders = 0x040077201BE50000ULL;
// 24-kart race starts blocked ~3.7 ms/frame in PresentClientBuffer on the current GPU fence
// while leaving GPUBack idle (~2.5 ms/frame); running a frame ahead eliminates the fence stall
// cleanly with no stale-data artifacts.
inline constexpr u64 MarioKartWorld = 0x0400C3F00006E000ULL;
// The room spin waited ~7.5 ms/frame on the current GPU fence with GPUBack mostly idle; running a
// frame ahead raised 73.4 to 84-88 FPS with max 44 ms instead of 139 ms hitches in isolated CLI
// trials (D037/D038/D040).
inline constexpr u64 HogwartsLegacy = 0x04009570209F8000ULL;
} // namespace Nx2FramesAheadTitles

/// Which fence a present waits for: this frame's (0), the previous frame's, so the game prepares
/// the next frame meanwhile (1), or this frame's unless a suspended channel needs the present to
/// return first (-1, every title without its own default). `env_setting` is EDEN_NX2_FRAMES_AHEAD
/// (-1 when unset), which overrides the per-title choice for every game.
[[nodiscard]] constexpr int Nx2FramesAhead(int env_setting, u64 program_id) {
    if (env_setting != -1) {
        return env_setting;
    }
    using namespace Nx2FramesAheadTitles;
    if (program_id == DonkeyKongBananza || program_id == SplatoonRaiders) {
        return 0;
    }
    if (program_id == OcarinaOfTime || program_id == FireEmblemFortunesWeave ||
        program_id == DuskbloodsNetworkTest || program_id == KirbyAirRiders ||
        program_id == MarioKartWorld || program_id == HogwartsLegacy) {
        return 1;
    }
    return -1;
}

/// A frame ahead with the previous frame still on the GPU, the present also waits for this
/// frame. Whether that wait gives up once a GPU channel suspends, as the adaptive mode does,
/// instead of holding the present for up to 4 s: a suspended channel may need the present to
/// return before this frame can finish. Only for the per-title defaults that need it; Ocarina of
/// Time and an explicit EDEN_NX2_FRAMES_AHEAD=1 keep the fixed wait.
[[nodiscard]] constexpr bool Nx2AheadWaitYields(int env_setting, u64 program_id) {
    using namespace Nx2FramesAheadTitles;
    return env_setting == -1 &&
           (program_id == FireEmblemFortunesWeave || program_id == DuskbloodsNetworkTest);
}

/// Whether a present keeps waiting for its frame past 4 s while the GPU side still moves.
/// Kirby Air Riders runs a frame ahead. With an empty driver cache one of its frames waited over
/// 15 s for its compute programs, and the present gave up on two frames in a row. A particle block
/// of that run was given back with another effect's page count, most likely because the game wrote
/// a third frame over what the GPU thread had not read yet.
[[nodiscard]] constexpr bool Nx2PatientPresent(u64 program_id) {
    return program_id == Nx2FramesAheadTitles::KirbyAirRiders;
}

/// Whether nx2:syncpt holds the cancel of a fence wait until the fence is reached. Kirby Air Riders
/// also waits for its frame by itself: the SDK cancels and asks again every 100 ms, and after 3 s
/// the game goes on without looking at the result. `waited` is the time since the first request.
[[nodiscard]] constexpr bool Nx2HoldsCancel(u64 program_id, std::chrono::nanoseconds waited) {
    return Nx2PatientPresent(program_id) && waited >= std::chrono::seconds{2};
}

/// When a present stops waiting for a frame's fence: after 4 s, or, for a patient one, after 4 s
/// in which the GPU side did not move, and a minute after `present_start` in any case: a present
/// can wait for two fences in a row.
class Nx2FrameWaitLimit {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds Quiet{4};
    static constexpr std::chrono::seconds Longest{60};

    /// A look at VideoCommon::Nx2RenderProgress.
    struct Activity {
        bool building;  ///< The GPU's work waits for a pipeline
        bool suspended; ///< A GPU channel waits on a semaphore
        u64 built;
        u64 chunks;
    };

    constexpr Nx2FrameWaitLimit(bool patient_, Clock::time_point present_start_,
                                Clock::time_point start_, const Activity& activity)
        : patient{patient_}, present_start{present_start_}, start{start_}, last_move{start_},
          last{activity} {}

    /// Whether to give up now.
    [[nodiscard]] constexpr bool Expired(Clock::time_point now, const Activity& activity) {
        if (!patient) {
            return now - start >= Quiet;
        }
        // A suspended channel asks for its semaphore over and over, which submits work too: with
        // one, only pipelines count, so a frame that needs this present to return still gets it.
        if (activity.building || activity.built != last.built ||
            (!activity.suspended && activity.chunks != last.chunks)) {
            last_move = now;
        }
        last = activity;
        return now - last_move >= Quiet || now - present_start >= Longest;
    }

private:
    bool patient;
    Clock::time_point present_start;
    Clock::time_point start;
    Clock::time_point last_move;
    Activity last;
};

} // namespace Service
