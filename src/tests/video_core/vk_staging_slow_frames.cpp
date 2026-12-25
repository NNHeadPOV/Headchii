// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <initializer_list>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/vk_staging_slow_frames.h"

namespace {

using Vulkan::StagingLoadTicks;
using Vulkan::StagingSlowFrames;

constexpr u64 Ms = 1'000'000;
constexpr u64 Second = 1'000 * Ms;
constexpr u64 Frame = 9'500'000;

/// Ticks a frame timer once per frame time and returns which frames it called slow.
std::vector<bool> SlowFlags(StagingSlowFrames& frames, u64& now_ns,
                            std::initializer_list<u64> frame_times_ns) {
    std::vector<bool> flags;
    for (const u64 frame_ns : frame_times_ns) {
        now_ns += frame_ns;
        flags.push_back(frames.Tick(now_ns));
    }
    return flags;
}

/// A timer that has seen `count` frames of `frame_ns` each.
StagingSlowFrames SettledFrames(u64& now_ns, u64 frame_ns, int count = 64) {
    StagingSlowFrames frames;
    CHECK_FALSE(frames.Tick(now_ns));
    for (int i = 0; i < count; ++i) {
        now_ns += frame_ns;
        CHECK_FALSE(frames.Tick(now_ns));
    }
    return frames;
}

/// Ticks once per frame time and returns which ticks belong to a load.
std::vector<bool> LoadFlags(StagingLoadTicks& ticks, u64& now_ns,
                            std::initializer_list<u64> frame_times_ns) {
    std::vector<bool> flags;
    for (const u64 frame_ns : frame_times_ns) {
        now_ns += frame_ns;
        flags.push_back(ticks.Tick(now_ns));
    }
    return flags;
}

/// Load ticks that have seen 64 frames of 9.5 ms.
StagingLoadTicks SettledTicks(u64& now_ns) {
    StagingLoadTicks ticks;
    CHECK_FALSE(ticks.Tick(now_ns));
    for (int i = 0; i < 64; ++i) {
        now_ns += Frame;
        CHECK_FALSE(ticks.Tick(now_ns));
    }
    return ticks;
}

} // namespace

TEST_CASE("Staging slow frames: the first ticks and a clock that does not advance are not slow",
          "[video_core][staging_buffer]") {
    StagingSlowFrames frames;
    CHECK_FALSE(frames.Tick(0));
    // The first frame only sets the usual time, however long it was.
    CHECK_FALSE(frames.Tick(900 * Ms));
    CHECK(frames.UsualNs() == 900 * Ms);
    CHECK_FALSE(frames.Tick(900 * Ms));
    CHECK_FALSE(frames.Tick(800 * Ms));
    CHECK(frames.UsualNs() == 900 * Ms);
}

TEST_CASE("Staging slow frames: a load between 105 fps frames is slow, the frames around it "
          "are not",
          "[video_core][staging_buffer]") {
    u64 now_ns = 5'000 * Ms;
    StagingSlowFrames frames = SettledFrames(now_ns, Frame);
    CHECK(frames.UsualNs() == Frame);

    // The frame times of the load measured on the upstream emulator: 320.8 ms, 24 usual frames,
    // 223.4 ms, 81.9 ms, one usual frame, 61.5 ms.
    CHECK(SlowFlags(frames, now_ns, {320'800'000}) == std::vector<bool>{true});
    // One long frame moves the usual time by a sixteenth of itself at most.
    CHECK(frames.UsualNs() < 10'200'000);
    for (int i = 0; i < 24; ++i) {
        CHECK(SlowFlags(frames, now_ns, {Frame}) == std::vector<bool>{false});
    }
    CHECK(SlowFlags(frames, now_ns, {223'400'000, 81'900'000, Frame, 61'500'000}) ==
          std::vector<bool>{true, true, false, true});
    // Frames a little over the usual, and a 49 ms one, are not slow.
    CHECK(SlowFlags(frames, now_ns, {16'400'000, 31'000'000, 49'000'000}) ==
          std::vector<bool>{false, false, false});
}

TEST_CASE("Staging slow frames: a game at 20 fps is not slow on every frame",
          "[video_core][staging_buffer]") {
    u64 now_ns = 1'000 * Ms;
    StagingSlowFrames frames = SettledFrames(now_ns, 50 * Ms);
    CHECK(SlowFlags(frames, now_ns, {50 * Ms, 60 * Ms, 100 * Ms, 149 * Ms}) ==
          std::vector<bool>{false, false, false, false});
    StagingSlowFrames settled = SettledFrames(now_ns, 50 * Ms);
    CHECK(SlowFlags(settled, now_ns, {400 * Ms}) == std::vector<bool>{true});
}

TEST_CASE("Staging slow frames: the usual time follows a change of frame rate",
          "[video_core][staging_buffer]") {
    u64 now_ns = 1'000 * Ms;
    // A menu at 600 fps, then the game at 105 fps: none of it is slow.
    StagingSlowFrames frames = SettledFrames(now_ns, 1'600'000);
    for (int i = 0; i < 200; ++i) {
        CHECK(SlowFlags(frames, now_ns, {Frame}) == std::vector<bool>{false});
    }
    CHECK(frames.UsualNs() > 9'000'000);
    CHECK(frames.UsualNs() <= Frame);
    CHECK(SlowFlags(frames, now_ns, {50 * Ms}) == std::vector<bool>{true});
}

TEST_CASE("Staging slow frames: a pause is not a slow frame and leaves the usual time alone",
          "[video_core][staging_buffer]") {
    u64 now_ns = 1'000 * Ms;
    StagingSlowFrames frames = SettledFrames(now_ns, Frame);
    // 9.9 s is still a frame, the longest a load may take in one.
    StagingSlowFrames long_load = frames;
    u64 load_ns = now_ns;
    CHECK(SlowFlags(long_load, load_ns, {9'900 * Ms}) == std::vector<bool>{true});
    // No frame tick runs while the window is hidden or the game is paused.
    CHECK(SlowFlags(frames, now_ns, {StagingSlowFrames::PauseNs}) == std::vector<bool>{false});
    CHECK(frames.UsualNs() == Frame);
    CHECK(SlowFlags(frames, now_ns, {3'600 * Second, Frame, Frame}) ==
          std::vector<bool>{false, false, false});
    CHECK(frames.UsualNs() == Frame);
    // The frames after it are judged as before.
    CHECK(SlowFlags(frames, now_ns, {80 * Ms}) == std::vector<bool>{true});
}

TEST_CASE("Staging load ticks: the tick of a slow frame and the window after it",
          "[video_core][staging_buffer]") {
    u64 now_ns = 5 * Second;
    StagingLoadTicks ticks = SettledTicks(now_ns);
    CHECK(ticks.WindowNs() == StagingLoadTicks::DefaultWindowMs * Ms);

    // The slow frame's own tick, then 250 ms of usual frames: 26 ticks at 9.5 ms.
    CHECK(LoadFlags(ticks, now_ns, {307'600'000}) == std::vector<bool>{true});
    const u64 slow_ns = now_ns;
    int in_window = 0;
    while (ticks.Tick(now_ns += Frame)) {
        ++in_window;
        REQUIRE(now_ns - slow_ns <= 250 * Ms);
    }
    CHECK(in_window == 26);
    CHECK(now_ns - slow_ns > 250 * Ms);
    // Past the window nothing counts until the next slow frame.
    CHECK(LoadFlags(ticks, now_ns, {Frame, Frame, 30 * Ms}) ==
          std::vector<bool>{false, false, false});
    CHECK(LoadFlags(ticks, now_ns, {81'900'000, Frame}) == std::vector<bool>{true, true});
}

TEST_CASE("Staging load ticks: every slow frame of a load starts the window again",
          "[video_core][staging_buffer]") {
    u64 now_ns = 5 * Second;
    StagingLoadTicks ticks = SettledTicks(now_ns);
    ticks.SetWindowMs(20);
    CHECK(ticks.WindowNs() == 20 * Ms);
    // Slow, two frames inside 20 ms, one outside, slow again, two inside, one outside.
    CHECK(LoadFlags(ticks, now_ns,
                    {320'800'000, Frame, Frame, Frame, 223'400'000, Frame, Frame, Frame}) ==
          std::vector<bool>{true, true, true, false, true, true, true, false});
}

TEST_CASE("Staging load ticks: the window's size is kept to 5 s, and none at all is allowed",
          "[video_core][staging_buffer]") {
    u64 now_ns = 5 * Second;
    StagingLoadTicks ticks = SettledTicks(now_ns);
    ticks.SetWindowMs(1'000'000);
    CHECK(ticks.WindowNs() == StagingLoadTicks::MaxWindowMs * Ms);
    ticks.SetWindowMs(0);
    CHECK(ticks.WindowNs() == 0);
    // Only the slow frame's own tick.
    CHECK(LoadFlags(ticks, now_ns, {307'600'000, Frame}) == std::vector<bool>{true, false});
}

TEST_CASE("Staging load ticks: the first frame after a pause is not a load",
          "[video_core][staging_buffer]") {
    u64 now_ns = 5 * Second;
    StagingLoadTicks ticks = SettledTicks(now_ns);
    // A slow frame, then the window is hidden for a minute before its window has passed.
    CHECK(LoadFlags(ticks, now_ns, {307'600'000, Frame}) == std::vector<bool>{true, true});
    CHECK(LoadFlags(ticks, now_ns, {60 * Second, Frame, Frame}) ==
          std::vector<bool>{false, false, false});
    CHECK(ticks.Frames().UsualNs() < 10'200'000);
}
