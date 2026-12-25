// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/headchi_read_side_make.h"

using namespace Headchii::ReadSideMake;

TEST_CASE("ReadSideMake: only 1 switches it on", "[video_core]") {
    CHECK(!Parse(nullptr));
    CHECK(!Parse(""));
    CHECK(!Parse("0"));
    CHECK(Parse("1"));
    CHECK(!Parse("2"));
    CHECK(!Parse("11"));
}

TEST_CASE("ReadSideMake: a buffer older than the write changes nothing", "[video_core]") {
    for (const u64 made : {u64{0}, u64{7}, u64{10}}) {
        const Moment moment{.write = 10, .made = made, .known = 5, .current = 12};
        CHECK(!moment.Late());
        for (const bool on : {false, true}) {
            CHECK(moment.WaitFor(on) == 10);
            CHECK(moment.Eligible(on));
        }
    }
}

TEST_CASE("ReadSideMake: a buffer made in the open submission", "[video_core]") {
    // The hole: the old mark lets the copy go ahead of the buffer's contents.
    const Moment moment{.write = 10, .made = 12, .known = 5, .current = 12};
    CHECK(moment.Late());
    CHECK(moment.WaitFor(false) == 10);
    CHECK(moment.Eligible(false));
    CHECK(moment.WaitFor(true) == 12);
    CHECK(!moment.Eligible(true));
}

TEST_CASE("ReadSideMake: a buffer made in a submission that is closed", "[video_core]") {
    const Moment moment{.write = 10, .made = 11, .known = 5, .current = 12};
    CHECK(moment.Late());
    CHECK(moment.WaitFor(false) == 10);
    CHECK(moment.WaitFor(true) == 11);
    CHECK(moment.Eligible(true));

    // The write is finished, the making is not.
    CHECK(Moment{.write = 10, .made = 11, .known = 10, .current = 12}.Late());
}

TEST_CASE("ReadSideMake: a making the card has finished is not late", "[video_core]") {
    const Moment moment{.write = 10, .made = 11, .known = 11, .current = 12};
    CHECK(!moment.Late());
    CHECK(moment.Eligible(true));
}

TEST_CASE("ReadSideMake: a write in the open submission stays on the main queue",
          "[video_core]") {
    for (const u64 made : {u64{0}, u64{11}, u64{12}}) {
        const Moment moment{.write = 12, .made = made, .known = 5, .current = 12};
        CHECK(!moment.Late());
        CHECK(!moment.Eligible(false));
        CHECK(!moment.Eligible(true));
    }
}

TEST_CASE("ReadSideMake: the counts name what was met and what differed", "[video_core]") {
    const Moment open{.write = 10, .made = 12, .known = 5, .current = 12};
    const Moment closed{.write = 10, .made = 11, .known = 5, .current = 12};
    const Moment older{.write = 10, .made = 7, .known = 5, .current = 12};
    Counts counts;
    counts.Asked(open, true);
    counts.Asked(closed, true);
    counts.Asked(older, true);
    counts.Compared(closed, false);
    counts.Compared(older, false);
    counts.Compared(older, false);
    counts.Compared(older, true);
    CHECK(counts.Take() ==
          "2 met a buffer made after the write and not finished, 1 of them kept on the main queue "
          "for it | compared, with such a buffer: 1 equal, 0 differ; without: 2 equal, 1 differ");

    // With 0 none is kept, and the difference has its name.
    counts.Asked(open, false);
    counts.Compared(open, true);
    CHECK(counts.Take() ==
          "1 met a buffer made after the write and not finished, 0 of them kept on the main queue "
          "for it | compared, with such a buffer: 0 equal, 1 differ; without: 0 equal, 0 differ");
}
