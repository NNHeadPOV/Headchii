// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/headchi_long_work.h"

using namespace Common::HeadchiLongWork;

namespace {
constexpr u64 Ms = 1'000'000;
}

TEST_CASE("LongWork: a thread's place comes from its name", "[common]") {
    REQUIRE(ThreadSlot("CPUCore_0") == 0);
    REQUIRE(ThreadSlot("CPUCore_7") == 7);
    REQUIRE(ThreadSlot("CPUCore_8") == OtherThread);
    REQUIRE(ThreadSlot("CPUCore_") == OtherThread);
    REQUIRE(ThreadSlot("CPUCore_12") == OtherThread);
    REQUIRE(ThreadSlot("GPUBack") == OtherThread);
    REQUIRE(ThreadSlot("") == OtherThread);
}

TEST_CASE("LongWork: a frame without either adds nothing to the line", "[common]") {
    Counters counters;
    REQUIRE(Text(counters.Take()).empty());
}

TEST_CASE("LongWork: two big pictures in one frame", "[common]") {
    Counters counters;
    counters.NotePicture(8 * Ms + 500'000, 14400 * 1024);
    counters.NotePicture(4 * Ms, 14400 * 1024);
    REQUIRE(Text(counters.Take()) == "old pictures written back 12.5 ms (2, 28 MiB, longest 8.5)");
    // Taken once: the next frame starts empty, the longest too.
    REQUIRE(Text(counters.Take()).empty());
    counters.NotePicture(Ms, 1024 * 1024);
    REQUIRE(Text(counters.Take()) == "old pictures written back 1.0 ms (1, 1 MiB, longest 1.0)");
}

TEST_CASE("LongWork: read-backs by the thread that waited", "[common]") {
    Counters counters;
    counters.NoteRead("CPUCore_2", 3 * Ms);
    counters.NoteRead("CPUCore_2", 2 * Ms);
    counters.NoteRead("CPUCore_0", Ms);
    counters.NoteRead("GPUBack", 4 * Ms);
    const Frame frame = counters.Take();
    REQUIRE(frame.reads[2].ns == 5 * Ms);
    REQUIRE(frame.reads[2].longest == 3 * Ms);
    REQUIRE(Text(frame) == "[read-backs by thread, ms/count: core0 1.0/1 core2 5.0/2 other 4.0/1]");
}

TEST_CASE("LongWork: both in one line", "[common]") {
    Counters counters;
    counters.NotePicture(2 * Ms, 2 * 1024 * 1024);
    counters.NoteRead("CPUCore_1", Ms);
    REQUIRE(Text(counters.Take()) ==
            "old pictures written back 2.0 ms (1, 2 MiB, longest 2.0), "
            "[read-backs by thread, ms/count: core1 1.0/1]");
}
