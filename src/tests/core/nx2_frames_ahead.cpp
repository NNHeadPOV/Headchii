// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/nx2_frames_ahead.h"

namespace {
using Service::Nx2FramesAhead;
namespace Titles = Service::Nx2FramesAheadTitles;
constexpr int Unset = -1;
constexpr u64 OtherTitle = 0x0100000000010000ULL;
} // namespace

TEST_CASE("NX2 Fortune's Weave presents a frame ahead by default", "[core][nx2_frames_ahead]") {
    REQUIRE(Nx2FramesAhead(Unset, Titles::FireEmblemFortunesWeave) == 1);
}

TEST_CASE("NX2 frames-ahead defaults of the other titles are unchanged",
          "[core][nx2_frames_ahead]") {
    REQUIRE(Nx2FramesAhead(Unset, Titles::OcarinaOfTime) == 1);
    REQUIRE(Nx2FramesAhead(Unset, Titles::DonkeyKongBananza) == 0);
    REQUIRE(Nx2FramesAhead(Unset, Titles::SplatoonRaiders) == 0);
    REQUIRE(Nx2FramesAhead(Unset, Titles::DuskbloodsNetworkTest) == 1);
    REQUIRE(Nx2FramesAhead(Unset, Titles::KirbyAirRiders) == 1);
    REQUIRE(Nx2FramesAhead(Unset, Titles::MarioKartWorld) == 1);
    // Every other title keeps the adaptive wait.
    REQUIRE(Nx2FramesAhead(Unset, OtherTitle) == -1);
    REQUIRE(Nx2FramesAhead(Unset, 0) == -1);
}

TEST_CASE("NX2 EDEN_NX2_FRAMES_AHEAD overrides every title", "[core][nx2_frames_ahead]") {
    for (const u64 title :
         {Titles::FireEmblemFortunesWeave, Titles::OcarinaOfTime, Titles::DonkeyKongBananza,
          Titles::SplatoonRaiders, Titles::DuskbloodsNetworkTest, Titles::MarioKartWorld,
          OtherTitle}) {
        REQUIRE(Nx2FramesAhead(0, title) == 0);
        REQUIRE(Nx2FramesAhead(1, title) == 1);
    }
}

TEST_CASE("NX2 Fortune's Weave's extra current-frame wait yields to a suspended channel",
          "[core][nx2_frames_ahead]") {
    using Service::Nx2AheadWaitYields;
    REQUIRE(Nx2AheadWaitYields(Unset, Titles::FireEmblemFortunesWeave));
    REQUIRE(Nx2AheadWaitYields(Unset, Titles::DuskbloodsNetworkTest));
    // Ocarina of Time keeps its fixed wait, and so does anything with the variable set.
    REQUIRE_FALSE(Nx2AheadWaitYields(Unset, Titles::OcarinaOfTime));
    REQUIRE_FALSE(Nx2AheadWaitYields(Unset, Titles::KirbyAirRiders));
    REQUIRE_FALSE(Nx2AheadWaitYields(Unset, Titles::MarioKartWorld));
    REQUIRE_FALSE(Nx2AheadWaitYields(Unset, OtherTitle));
    REQUIRE_FALSE(Nx2AheadWaitYields(1, Titles::FireEmblemFortunesWeave));
    REQUIRE_FALSE(Nx2AheadWaitYields(1, Titles::DuskbloodsNetworkTest));
}

TEST_CASE("NX2 only Kirby Air Riders waits for its frame past 4 s", "[core][nx2_frames_ahead]") {
    using Service::Nx2PatientPresent;
    REQUIRE(Nx2PatientPresent(Titles::KirbyAirRiders));
    for (const u64 title : {Titles::FireEmblemFortunesWeave, Titles::OcarinaOfTime,
                            Titles::DonkeyKongBananza, Titles::SplatoonRaiders,
                            Titles::DuskbloodsNetworkTest, Titles::MarioKartWorld, OtherTitle}) {
        REQUIRE_FALSE(Nx2PatientPresent(title));
    }
}

TEST_CASE("NX2 only a long fence wait of Kirby Air Riders holds its cancel",
          "[core][nx2_frames_ahead]") {
    using namespace std::chrono_literals;
    using Service::Nx2HoldsCancel;
    // The game's own limit is 3 s, asked in steps of 100 ms.
    REQUIRE_FALSE(Nx2HoldsCancel(Titles::KirbyAirRiders, 100ms));
    REQUIRE_FALSE(Nx2HoldsCancel(Titles::KirbyAirRiders, 1999ms));
    REQUIRE(Nx2HoldsCancel(Titles::KirbyAirRiders, 2s));
    REQUIRE(Nx2HoldsCancel(Titles::KirbyAirRiders, 2900ms));
    REQUIRE_FALSE(Nx2HoldsCancel(Titles::MarioKartWorld, 10s));
    REQUIRE_FALSE(Nx2HoldsCancel(OtherTitle, 10s));
}

namespace {
using Limit = Service::Nx2FrameWaitLimit;
using Activity = Limit::Activity;
using namespace std::chrono_literals;

/// How long a wait lasts that looks every 50 ms and sees `at(elapsed)`. The present it belongs to
/// began `earlier`.
template <typename At>
std::chrono::milliseconds Waits(bool patient, At&& at, std::chrono::milliseconds earlier = 0ms) {
    const Limit::Clock::time_point start{std::chrono::hours{1}};
    Limit limit{patient, start - earlier, start, at(0ms)};
    std::chrono::milliseconds elapsed{};
    while (!limit.Expired(start + elapsed, at(elapsed)) && elapsed < 200s) {
        elapsed += 50ms;
    }
    return elapsed;
}
} // namespace

TEST_CASE("NX2 a frame wait gives up after 4 s, whatever the GPU does",
          "[core][nx2_frames_ahead]") {
    const auto busy = [](std::chrono::milliseconds t) {
        return Activity{true, false, u64(t.count()), u64(t.count())};
    };
    REQUIRE(Waits(false, busy) == 4s);
}

TEST_CASE("NX2 a patient frame wait lasts while the GPU side moves", "[core][nx2_frames_ahead]") {
    // Nothing moves: as before.
    REQUIRE(Waits(true, [](auto) { return Activity{false, false, 7, 9}; }) == 4s);
    // One program builds for 5.75 s, then nothing more comes.
    REQUIRE(Waits(true, [](auto t) {
                return Activity{t < 5750ms, false, t < 5750ms ? 0u : 1u, 0};
            }) == 9750ms);
    // A program every 3 s, seen only by the count, up to 21 s.
    REQUIRE(Waits(true, [](auto t) {
                return Activity{false, false,
                                u64((std::min<std::chrono::milliseconds>)(t, 21s) / 3s), 0};
            }) == 25s);
    // Recorded work counts too...
    REQUIRE(Waits(true, [](auto t) {
                return Activity{false, false, 0,
                                u64((std::min<std::chrono::milliseconds>)(t, 10s) / 1s)};
            }) == 14s);
    // ...but not while a channel waits on a semaphore, which may need this present to return.
    REQUIRE(Waits(true, [](auto t) { return Activity{false, true, 0, u64(t.count())}; }) == 4s);
}

TEST_CASE("NX2 a patient frame wait ends after a minute", "[core][nx2_frames_ahead]") {
    REQUIRE(Waits(true, [](auto) { return Activity{true, false, 0, 0}; }) == 60s);
    REQUIRE(Waits(true, [](auto t) { return Activity{false, false, u64(t.count()), 0}; }) == 60s);
}

TEST_CASE("NX2 the two frame waits of one present share the minute", "[core][nx2_frames_ahead]") {
    const auto busy = [](std::chrono::milliseconds t) {
        return Activity{true, false, u64(t.count()), u64(t.count())};
    };
    const auto still = [](auto) { return Activity{false, false, 7, 9}; };
    REQUIRE(Waits(true, busy) == 60s);
    REQUIRE(Waits(true, busy, 45s) == 15s);
    // The 4 s in which nothing moves count from the start of each wait.
    REQUIRE(Waits(true, still, 45s) == 4s);
    // Every other game keeps 4 s for each wait.
    REQUIRE(Waits(false, busy, 45s) == 4s);
}
