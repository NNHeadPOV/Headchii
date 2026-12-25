// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/frame_counts.h"

using namespace Common::FrameCounts;

TEST_CASE("Frame counts: the switch takes 1 to 9 seconds, all else is off", "[common]") {
    STATIC_REQUIRE(ParseSeconds(nullptr) == 0);
    STATIC_REQUIRE(ParseSeconds("") == 0);
    STATIC_REQUIRE(ParseSeconds("0") == 0);
    STATIC_REQUIRE(ParseSeconds("1") == 1);
    STATIC_REQUIRE(ParseSeconds("9") == 9);
    STATIC_REQUIRE(ParseSeconds("10") == 0);
    STATIC_REQUIRE(ParseSeconds("-1") == 0);
    STATIC_REQUIRE(ParseSeconds("1s") == 0);
}

TEST_CASE("Frame counts: off keeps the ten seconds", "[common]") {
    STATIC_REQUIRE(ReportAfter(0) == 10.0);
    // Two looks of the overlay at 0.49 s each are one second, three are not needed.
    STATIC_REQUIRE(ReportAfter(1) < 0.98);
    STATIC_REQUIRE(ReportAfter(1) > 0.5);
    STATIC_REQUIRE(ReportAfter(5) < 5.0);
}

TEST_CASE("Frame counts: only the two programs of a kill", "[common]") {
    STATIC_REQUIRE(IsKillProgram(0xeb1da88462fbae81ULL));
    STATIC_REQUIRE(IsKillProgram(0x72edae24e28bfcf8ULL));
    // The most frequent program of the same fight.
    STATIC_REQUIRE_FALSE(IsKillProgram(0xf8371c42621b1e57ULL));
    STATIC_REQUIRE_FALSE(IsKillProgram(0));
}

TEST_CASE("Frame counts: numbers a frame, and without a frame", "[common]") {
    const Counts counts{5034, 500, 96, 170};
    CHECK(Text(counts, 2) ==
          "a frame: draws 2517.0, dispatches 250.0, kill programs 48.0, submissions 85.0");
    CHECK(Text(counts, 0) ==
          "no frame, in all: draws 5034.0, dispatches 500.0, kill programs 96.0, submissions 170.0");
}

TEST_CASE("Frame counts: taking starts again from nothing", "[common]") {
    static_cast<void>(TakeCounts());
    Detail::g_counters[static_cast<size_t>(Kind::Draw)].value.store(7);
    CHECK(TakeCounts()[static_cast<size_t>(Kind::Draw)] == 7);
    CHECK(TakeCounts() == Counts{});
    // Without the switch nothing is counted.
    if (Seconds() == 0) {
        Add(Kind::Draw);
        AddDispatch(0xeb1da88462fbae81ULL);
        CHECK(TakeCounts() == Counts{});
    }
}
