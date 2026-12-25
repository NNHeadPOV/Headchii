// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/headchi_quiet_half.h"

using namespace Headchii::QuietHalf;

namespace {
constexpr u64 Core = 0xc; // processors 2 and 3

Noise On(double two, double three) {
    Noise noise{};
    noise[2] = two;
    noise[3] = three;
    return noise;
}
} // Anonymous namespace

TEST_CASE("QuietHalf: only 1 and 2 turn it on", "[common]") {
    REQUIRE(ParseMode(nullptr) == 0);
    REQUIRE(ParseMode("") == 0);
    REQUIRE(ParseMode("0") == 0);
    REQUIRE(ParseMode("1") == 1);
    REQUIRE(ParseMode("2") == 2);
    REQUIRE(ParseMode("3") == 0);
    REQUIRE(ParseMode("10") == 0);
}

TEST_CASE("QuietHalf: leaves the noisy half and never the core", "[common]") {
    REQUIRE(Choose(Core, Core, On(130, 2)) == 0x8);
    REQUIRE(Choose(Core, Core, On(2, 130)) == 0x4);
    REQUIRE(Choose(Core, 0x4, On(130, 2)) == 0x8);
    // Already on the quiet half.
    REQUIRE(Choose(Core, 0x8, On(130, 2)) == 0x8);
    // Quiet, or both noisy: as it is.
    REQUIRE(Choose(Core, Core, On(29, 0)) == Core);
    REQUIRE(Choose(Core, Core, On(130, 40)) == Core);
    REQUIRE(Choose(Core, Core, On(0, 0)) == Core);
    // One processor, more than two, or a mask outside the core: hands off.
    REQUIRE(Choose(0x4, 0x4, On(130, 2)) == 0x4);
    REQUIRE(Choose(0x3c, 0x3c, On(130, 2)) == 0x3c);
    REQUIRE(Choose(Core, 0x10, On(130, 2)) == 0x10);
    REQUIRE(Choose(Core, 0, On(130, 2)) == 0);
    // The highest processor.
    Noise noise{};
    noise[62] = 100;
    REQUIRE(Choose(u64{3} << 62, u64{3} << 62, noise) == u64{1} << 63);
}

TEST_CASE("QuietHalf: two windows in a row must agree", "[common]") {
    Placement place;
    place.Start(Core);
    REQUIRE_FALSE(place.Step(On(130, 2)));
    REQUIRE_FALSE(place.Step(On(5, 2)));
    REQUIRE_FALSE(place.Step(On(130, 2)));
    REQUIRE_FALSE(place.Step(On(2, 130))); // the other way round: counts from one again
    REQUIRE(place.now == Core);
    REQUIRE(place.Step(On(2, 130)));
    REQUIRE(place.now == 0x4);
    REQUIRE_FALSE(place.Step(On(2, 130)));
    REQUIRE(place.moves == 1);
}

TEST_CASE("QuietHalf: gives both halves back when the noise follows", "[common]") {
    Placement place;
    place.Start(Core);
    const auto twice = [&](const Noise& noise) {
        REQUIRE_FALSE(place.Step(noise));
        return place.Step(noise);
    };
    REQUIRE(twice(On(130, 2)));
    REQUIRE(place.now == 0x8);
    REQUIRE(twice(On(2, 130)));
    REQUIRE(place.now == 0x4);
    REQUIRE(twice(On(130, 2)));
    REQUIRE(place.gave_up);
    REQUIRE(place.now == Core);
    REQUIRE_FALSE(twice(On(130, 2)));
    REQUIRE(place.now == Core);
    // A new thread in the role starts afresh.
    place.Start(Core);
    REQUIRE_FALSE(place.gave_up);
    REQUIRE(twice(On(130, 2)));
}
