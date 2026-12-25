// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/headchi_stop_log.h"

using namespace Common::HeadchiStopLog;
using Step = Watch::Step;

namespace {
constexpr u64 Ms = 1'000'000;
}

TEST_CASE("StopLog: switch values", "[common]") {
    REQUIRE(ParseThresholdNs(nullptr) == 0);
    REQUIRE(ParseThresholdNs("0") == 0);
    REQUIRE(ParseThresholdNs("-5") == 0);
    REQUIRE(ParseThresholdNs("text") == 0);
    REQUIRE(ParseThresholdNs("1") == 200 * Ms);
    REQUIRE(ParseThresholdNs("300") == 300 * Ms);
    REQUIRE(ParseThresholdNs("99999") == 5000 * Ms);
}

TEST_CASE("StopLog: nothing without a stop", "[common]") {
    Watch watch{200 * Ms};
    Pictures pictures;
    u64 now = 1000 * Ms;
    REQUIRE(watch.Poll(now, pictures, 1, true) == Step::None);
    for (u32 i = 0; i < 100; ++i) {
        now += 190 * Ms;
        pictures.Note(now - Ms, 200 * Ms);
        REQUIRE(watch.Poll(now, pictures, 1, true) == Step::None);
        REQUIRE(watch.Poll(now + 9 * Ms, pictures, 1, true) == Step::None);
    }
}

TEST_CASE("StopLog: samples a stop at 1, 2, 4, 8 and 16 times the limit, then writes",
          "[common]") {
    Watch watch{200 * Ms};
    Pictures pictures;
    REQUIRE(watch.Poll(0, pictures, 1, true) == Step::None);
    pictures.Note(1000 * Ms, 200 * Ms);
    REQUIRE(watch.Poll(1010 * Ms, pictures, 1, true) == Step::None);
    u32 samples = 0;
    for (u64 ms = 1020; ms <= 11000; ms += 10) {
        const Step step = watch.Poll(ms * Ms, pictures, 1, true);
        const u64 since = ms - 1000;
        const bool due =
            since == 200 || since == 400 || since == 800 || since == 1600 || since == 3200;
        REQUIRE(step == (due ? Step::Sample : Step::None));
        samples += due ? 1 : 0;
        REQUIRE(watch.Samples() == samples);
    }
    REQUIRE(samples == MaxSamples);
    REQUIRE(watch.Since(11000 * Ms) == 10000 * Ms);
    pictures.Note(11005 * Ms, 200 * Ms);
    REQUIRE(watch.Poll(11010 * Ms, pictures, 1, true) == Step::Write);
    REQUIRE(watch.Length() == 10005 * Ms);
    REQUIRE(watch.Samples() == 0);
    // The next one starts anew.
    REQUIRE(watch.Poll(11200 * Ms, pictures, 1, true) == Step::None);
    REQUIRE(watch.Poll(11210 * Ms, pictures, 1, true) == Step::Sample);
    REQUIRE(watch.Samples() == 1);
}

TEST_CASE("StopLog: a stop ends at its first picture, however late the look", "[common]") {
    Watch watch{200 * Ms};
    Pictures pictures;
    REQUIRE(watch.Poll(0, pictures, 1, true) == Step::None);
    pictures.Note(1000 * Ms, 200 * Ms);
    REQUIRE(watch.Poll(1001 * Ms, pictures, 1, true) == Step::None);
    REQUIRE(watch.Poll(1205 * Ms, pictures, 1, true) == Step::Sample);
    REQUIRE(watch.StillStopped(pictures));
    pictures.Note(1210 * Ms, 200 * Ms);
    REQUIRE(!watch.StillStopped(pictures)); // a sample that ends now is thrown away
    pictures.Note(1215 * Ms, 200 * Ms);
    REQUIRE(watch.Poll(1216 * Ms, pictures, 1, true) == Step::Write);
    REQUIRE(watch.Length() == 210 * Ms);
    // Two stops ended before the next look: the first one's length is not known.
    REQUIRE(watch.Poll(1415 * Ms, pictures, 1, true) == Step::Sample);
    pictures.Note(1420 * Ms, 200 * Ms);
    pictures.Note(1700 * Ms, 200 * Ms);
    REQUIRE(watch.Poll(1701 * Ms, pictures, 1, true) == Step::Write);
    REQUIRE(watch.Length() == 0);
}

TEST_CASE("StopLog: a boot, a pause and a shutdown are no stops", "[common]") {
    Watch watch{200 * Ms};
    Pictures pictures;
    pictures.count = 7;
    // Before the session's first picture, however long.
    for (u64 ms = 0; ms < 30000; ms += 10) {
        REQUIRE(watch.Poll(ms * Ms, pictures, 1, true) == Step::None);
    }
    pictures.Note(29995 * Ms, 200 * Ms);
    REQUIRE(watch.Poll(30000 * Ms, pictures, 1, true) == Step::None);
    // Paused in a stop: dropped, and the time counts from the end of the pause.
    REQUIRE(watch.Poll(30200 * Ms, pictures, 1, true) == Step::Sample);
    REQUIRE(watch.Poll(30210 * Ms, pictures, 1, false) == Step::None);
    REQUIRE(watch.Poll(90000 * Ms, pictures, 1, false) == Step::None);
    REQUIRE(watch.Poll(90010 * Ms, pictures, 1, true) == Step::None);
    REQUIRE(watch.Poll(90200 * Ms, pictures, 1, true) == Step::Sample);
    pictures.Note(90205 * Ms, 200 * Ms);
    REQUIRE(watch.Poll(90210 * Ms, pictures, 1, true) == Step::Write);
    REQUIRE(watch.Length() == 205 * Ms);
    REQUIRE(watch.Poll(90410 * Ms, pictures, 1, true) == Step::Sample);
    // The next session: quiet again until its first picture.
    REQUIRE(watch.Poll(90420 * Ms, pictures, 2, true) == Step::None);
    REQUIRE(watch.Poll(99000 * Ms, pictures, 2, true) == Step::None);
    pictures.Note(99005 * Ms, 200 * Ms);
    REQUIRE(watch.Poll(99010 * Ms, pictures, 2, true) == Step::None);
    REQUIRE(watch.Poll(99205 * Ms, pictures, 2, true) == Step::Sample);
}
