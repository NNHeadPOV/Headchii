// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "video_core/renderer_vulkan/present/frame_gen_pacer.h"

using Vulkan::GenerationsWithoutWaiting;

TEST_CASE("Frame generation keeps a present frame for the next game frame", "[frame_gen_pacer]") {
    // The display holds every other frame (2x at 60 Hz): nothing is generated.
    REQUIRE(GenerationsWithoutWaiting(1, 0) == 0);
    REQUIRE(GenerationsWithoutWaiting(1, 1) == 0);
    // The display keeps up: the planned generations go ahead.
    REQUIRE(GenerationsWithoutWaiting(1, 2) == 1);
    REQUIRE(GenerationsWithoutWaiting(3, 4) == 3);
    // Room for part of them: the rest are dropped rather than waited for.
    REQUIRE(GenerationsWithoutWaiting(3, 3) == 2);
    REQUIRE(GenerationsWithoutWaiting(3, 2) == 1);
    REQUIRE(GenerationsWithoutWaiting(0, 4) == 0);
}

#ifdef HAS_LSFG
TEST_CASE("Frame generation distinguishes a burst from a faster cadence", "[frame_gen_pacer]") {
    using namespace std::chrono_literals;
    auto& settings = Settings::values;
    const auto enabled = settings.frame_gen.GetValue();
    const auto multiplier = settings.frame_gen_multiplier.GetValue();
    const auto target = settings.frame_gen_target_rate.GetValue();
    SCOPE_EXIT {
        settings.frame_gen.SetValue(enabled);
        settings.frame_gen_multiplier.SetValue(multiplier);
        settings.frame_gen_target_rate.SetValue(target);
    };
    settings.frame_gen.SetValue(true);
    settings.frame_gen_multiplier.SetValue(4);
    settings.frame_gen_target_rate.SetValue(0);

    Vulkan::FrameGenPacer pacer;
    std::chrono::steady_clock::time_point now{};
    const auto step = [&](auto interval) {
        now += interval;
        return pacer.Plan(3, {}, now).generations;
    };
    REQUIRE(step(0ms) == 0);
    REQUIRE(step(67ms) == 3);

    SECTION("a sustained move from 15 to 60 fps replaces the stale interval") {
        for (int i = 0; i < 5; ++i) {
            REQUIRE(step(17ms) == 0);
        }
        REQUIRE(step(17ms) == 3);
        REQUIRE(pacer.SmoothedInterval() < 0.018f);
        REQUIRE(step(17ms) == 3);
    }

    SECTION("ten 10 ms intervals reach the burst limit exactly") {
        for (int i = 0; i < 9; ++i) {
            REQUIRE(step(10ms) == 0);
        }
        REQUIRE(step(10ms) == 3);
    }

    SECTION("the burst limit is not rounded down") {
        for (int i = 0; i < 9; ++i) {
            REQUIRE(step(10ms) == 0);
        }
        REQUIRE(step(9999us) == 0);
        REQUIRE(step(10ms) == 3);
    }

    SECTION("short catch-up bursts do not accumulate across ordinary frames") {
        for (int burst = 0; burst < 3; ++burst) {
            for (int i = 0; i < 30; ++i) {
                REQUIRE(step(2ms) == 0);
            }
            REQUIRE(step(67ms) == 3);
            REQUIRE(pacer.SmoothedInterval() > 0.066f);
        }
    }

    SECTION("a stall still pauses generation while the new cadence settles") {
        REQUIRE(step(120ms) == 0);
        REQUIRE(step(67ms) == 0);
        for (int i = 0; i < 50; ++i) {
            REQUIRE(step(17ms) == 0);
        }
        REQUIRE(step(90ms) == 0);
        REQUIRE(step(90ms) == 3);
    }

    SECTION("target mode does not insert frames above the requested rate") {
        settings.frame_gen_target_rate.SetValue(60);
        for (int i = 0; i < 30; ++i) {
            REQUIRE(step(5ms) == 0);
        }
        REQUIRE(pacer.SmoothedInterval() < 0.006f);
    }
}
#endif
