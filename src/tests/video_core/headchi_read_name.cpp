// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/buffer_cache/read_run_stats.h"
#include "video_core/headchi_read_name.h"

using namespace Headchii::ReadName;

namespace {
constexpr u64 Ms = 1'000'000;

Read Example() {
    return Read{
        .thread = "CPUCore_0",
        .address = 0x5001010,
        .size = 4,
        .area_begin = 0x5001000,
        .area_end = 0x5002000,
        .total_ns = 4 * Ms,
        .recorded_ns = 1 * Ms + 500'000,
    };
}
} // namespace

TEST_CASE("ReadName: the switch is off unless it names milliseconds", "[video_core]") {
    REQUIRE(Parse(nullptr) == 0);
    REQUIRE(Parse("") == 0);
    REQUIRE(Parse("0") == 0);
    REQUIRE(Parse("-3") == 0);
    REQUIRE(Parse("on") == 0);
    REQUIRE(Parse("1") == Ms);
    REQUIRE(Parse("2") == 2 * Ms);
    REQUIRE(Parse("99999") == 1000 * Ms);
}

TEST_CASE("ReadName: a new copy is split where it was recorded", "[video_core]") {
    REQUIRE(Text(Example()) == "4.00 ms on CPUCore_0: 4 bytes at 0x5001010, copied 4 KiB from "
                               "0x5001000, a new copy: 1.50 ms until recorded, 2.50 ms from there");
    Read odd = Example();
    odd.recorded_ns = 5 * Ms; // two clock reads that cross: never a huge number
    REQUIRE(Text(odd).ends_with("5.00 ms until recorded, 0.00 ms from there"));
}

TEST_CASE("ReadName: a fence wait that ran out is a part of its own", "[video_core]") {
    Read read = Example();
    read.fence_ns = 20 * Ms;
    read.total_ns += 20 * Ms;
    // The copy's own parts are those of the same read without that wait.
    REQUIRE(Text(read) == "24.00 ms on CPUCore_0: 4 bytes at 0x5001010, copied 4 KiB from "
                          "0x5001000, 20.00 ms for a fence's copy that did not come, then a new "
                          "copy: 1.50 ms until recorded, 2.50 ms from there");
    read.way = Way::OnItsWay;
    read.recorded_ns = 0;
    REQUIRE(Text(read).ends_with("20.00 ms for a fence's copy that did not come, then an earlier "
                                 "read's copy"));
}

TEST_CASE("ReadName: what a failed fence wait saw of the card is forgotten", "[video_core]") {
    VideoCommon::ReadRunStats::WriterAnswer answer{};
    answer.asked = true;
    answer.found = true;
    answer.area_found = true;
    answer.mark.writer.program = 0xabc;
    answer.read_ns = 7;
    answer.cut = true;
    answer.writer_wait_ns = 19 * Ms;
    answer.rest_wait_ns = 1 * Ms;
    ForgetCut(answer);
    REQUIRE_FALSE(answer.cut);
    REQUIRE(answer.writer_wait_ns == 0);
    REQUIRE(answer.rest_wait_ns == 0);
    // Which write the read is for has not changed.
    REQUIRE(answer.asked);
    REQUIRE(answer.found);
    REQUIRE(answer.area_found);
    REQUIRE(answer.mark.writer.program == 0xabc);
    REQUIRE(answer.read_ns == 7);
}

TEST_CASE("ReadName: a copy already on its way has no recording", "[video_core]") {
    Read read = Example();
    read.recorded_ns = 0;
    read.way = Way::OnItsWay;
    REQUIRE(Text(read).ends_with("from 0x5001000, an earlier read's copy"));
    read.way = Way::FenceCopy;
    REQUIRE(Text(read).ends_with("from 0x5001000, a fence's copy"));
}

TEST_CASE("ReadName: the writer is named only when writers are recorded", "[video_core]") {
    Read read = Example();
    read.writer_found = true;
    read.writer = "dispatch storage buffer";
    read.program = 0xabc;
    read.binding = 2;
    read.age_ns = 3 * Ms;
    REQUIRE(Text(read) == Text(Example()));

    read.writers_on = true;
    REQUIRE(Text(read) == Text(Example()) + " | written by dispatch storage buffer, program "
                                            "0000000000000abc binding 2, recorded 3.00 ms before "
                                            "the read");
    read.page_only = true;
    read.cut = true;
    read.until_written_ns = 2 * Ms;
    read.after_written_ns = 250'000;
    REQUIRE(Text(read) ==
            Text(Example()) + " | only its page written by dispatch storage buffer, program "
                              "0000000000000abc binding 2, recorded 3.00 ms before the read | on "
                              "the card 2.00 ms until the newest write there had run, 0.25 ms more "
                              "for the copy");

    read.writer_found = false;
    REQUIRE(Text(read) == Text(Example()) + " | no buffer write known for it");
}

TEST_CASE("ReadName: the lines are limited and the rest is counted", "[video_core]") {
    Gate gate;
    constexpr u64 Start = 7; // the first window begins with the first line, whatever the clock says
    for (u64 i = 0; i < MaxLines; ++i) {
        const Gate::Answer answer = gate.Ask(Start + i);
        REQUIRE(answer.log);
        REQUIRE(answer.skipped == 0);
    }
    REQUIRE_FALSE(gate.Ask(Start + MaxLines).log);
    REQUIRE_FALSE(gate.Ask(Start + WindowNs - 1).log);

    const Gate::Answer next = gate.Ask(Start + WindowNs);
    REQUIRE(next.log);
    REQUIRE(next.skipped == 2);
    const Gate::Answer after = gate.Ask(Start + WindowNs + 1);
    REQUIRE(after.log);
    REQUIRE(after.skipped == 0);
}

TEST_CASE("ReadName: a clock read that comes late does not open a window", "[video_core]") {
    // Two threads read the clock and then take the lock in the other order.
    Gate gate;
    for (u64 i = 0; i < MaxLines; ++i) {
        REQUIRE(gate.Ask(WindowNs).log);
    }
    REQUIRE_FALSE(gate.Ask(WindowNs - 5).log);
    REQUIRE_FALSE(gate.Ask(WindowNs + 1).log);
    REQUIRE(gate.Ask(2 * WindowNs).skipped == 2);
}
