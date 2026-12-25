// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/headchi_second_back.h"

namespace Second = Headchii::SecondBack;

namespace {

struct Bench {
    /// One unit that reads [address, address + size) in place; size 0: one that reads nothing.
    void Unit(u64 address = 0, u64 size = 0) {
        table->BeginUnit();
        table->Bound(address, size);
        table->EndUnit();
    }
    Second::Counts Store(u64 address, u64 size) {
        (void)table->Take();
        table->Write(address, size);
        return table->Take();
    }
    std::unique_ptr<Second::Table> table = std::make_unique<Second::Table>();
};

constexpr u64 Page = Second::PageBytes;

} // Anonymous namespace

TEST_CASE("Store test: only 1 turns it on", "[video_core]") {
    REQUIRE_FALSE(Second::Parse(nullptr));
    REQUIRE_FALSE(Second::Parse(""));
    REQUIRE_FALSE(Second::Parse("0"));
    REQUIRE(Second::Parse("1"));
    REQUIRE_FALSE(Second::Parse("2"));
    REQUIRE_FALSE(Second::Parse("10"));
}

TEST_CASE("Store test: a range counts from its first to its last byte", "[video_core]") {
    Bench b;
    b.Unit(0x10100, 0x200);
    REQUIRE(b.Store(0x100F0, 0x10).over == 0);
    REQUIRE(b.Store(0x10300, 0x10).over == 0);
    const auto first = b.Store(0x100F1, 0x10);
    REQUIRE(first.over == 1);
    REQUIRE(first.need == 1);
    REQUIRE(first.copies == 1);
    // The same page for the same unit: the copy serves.
    const auto last = b.Store(0x102FF, 1);
    REQUIRE(last.over == 1);
    REQUIRE(last.need == 0);
    REQUIRE(last.kept == 1);
    REQUIRE(b.Store(0x10100, 0).writes == 0);
}

TEST_CASE("Store test: the last 16 units wait, older ones do not", "[video_core]") {
    Bench b;
    b.Unit(0x10000, 0x100);
    for (u64 i = 1; i < Second::Depth; ++i) {
        b.Unit();
    }
    REQUIRE(b.Store(0x10000, 4).over == 1);
    b.Unit();
    const auto after = b.Store(0x10000, 4);
    REQUIRE(after.over == 0);
    REQUIRE(after.looked == 0); // its slices are gone with it
}

TEST_CASE("Store test: a unit handed over after a copy needs one of its own", "[video_core]") {
    Bench b;
    b.Unit(0x10000, 0x100);
    REQUIRE(b.Store(0x10000, 4).copies == 1);
    b.Unit(0x10000, 0x100);
    REQUIRE(b.Store(0x10000, 4).copies == 1);
    REQUIRE(b.Store(0x10000, 4).kept == 1);
}

TEST_CASE("Store test: a long store needs each page that is read", "[video_core]") {
    Bench b;
    b.Unit(16 * Page + 8, 2 * Page); // touches three pages
    const auto counts = b.Store(10 * Page, 20 * Page);
    REQUIRE(counts.over == 1);
    REQUIRE(counts.need == 1);
    REQUIRE(counts.copies == 3);
    REQUIRE(counts.bytes == 20 * Page);
}

TEST_CASE("Store test: without a free place it says so", "[video_core]") {
    Bench b;
    b.Unit(0, 0);
    b.Unit(Page, (Second::Copies + 2) * Page);
    const auto counts = b.Store(Page, (Second::Copies + 2) * Page);
    REQUIRE(counts.copies == Second::Copies);
    REQUIRE(counts.no_room == 2);
    REQUIRE(counts.need == 1);
    for (u64 i = 0; i < Second::Depth; ++i) {
        b.Unit();
    }
    b.Unit(Page, Page);
    REQUIRE(b.Store(Page, 1).copies == 1); // the places are free again
}

TEST_CASE("Store test: small constants travel with the unit", "[video_core]") {
    Bench b;
    b.table->BeginUnit();
    b.table->Constant(0x10000, Second::ValueBytes, 0x10000);
    b.table->Constant(0x40000, Second::ValueBytes + 1, 0x10000);
    b.table->EndUnit();
    REQUIRE(b.table->Take().ranges == 1);
    REQUIRE(b.Store(0x10000, 4).over == 0);
    REQUIRE(b.Store(0x4FFFF, 1).over == 1); // all the buffer has
    // The ninth of 4 KiB does not fit any more.
    b.table->BeginUnit();
    for (u64 i = 0; i < 9; ++i) {
        b.table->Constant(0x100000 + i * Page, Second::ValueBytes, Second::ValueBytes);
    }
    b.table->EndUnit();
    REQUIRE(b.table->Take().ranges == 1);
    REQUIRE(b.Store(0x100000 + 7 * Page, 4).over == 0);
    REQUIRE(b.Store(0x100000 + 8 * Page, 4).over == 1);
}

TEST_CASE("Store test: ranges past the limit are counted", "[video_core]") {
    Bench b;
    b.table->BeginUnit();
    for (u64 i = 0; i <= Second::MaxRanges; ++i) {
        b.table->Bound(0x10000 + i * 16, 16);
    }
    b.table->EndUnit();
    const auto counts = b.table->Take();
    REQUIRE(counts.ranges == Second::MaxRanges);
    REQUIRE(counts.dropped == 1);
}

TEST_CASE("Store test: one store in 61 is timed, and none changes the counts", "[video_core]") {
    Bench b;
    b.Unit(0x10000, 0x100);
    for (u32 i = 0; i < 10 * Second::Every; ++i) {
        b.table->Write(0x10000, 4);
        REQUIRE(b.table->TimeFind([i] { return i; }) == i);
    }
    const auto counts = b.table->Take();
    REQUIRE(counts.writes == 10 * Second::Every);
    REQUIRE(counts.over == counts.writes);
    REQUIRE(counts.copies == 1);
    REQUIRE(counts.kept == counts.writes - 1);
    REQUIRE(counts.test.count + counts.test.longs == 10);
    REQUIRE(counts.finds == counts.writes);
    REQUIRE(counts.find.count + counts.find.longs == 10);
}

TEST_CASE("Store test: an interrupted piece is kept apart", "[video_core]") {
    Second::Timed timed;
    timed.Add(100, 130, 190);
    REQUIRE(timed.count == 1);
    REQUIRE(timed.ticks == 60);
    REQUIRE(timed.clock == 30);
    timed.Add(100, 130, 100 + Second::LongTicks);
    REQUIRE(timed.count == 1);
    REQUIRE(timed.longs == 1);
    REQUIRE(timed.long_ticks == Second::LongTicks - 30);
}

TEST_CASE("Store test: agrees with a plain search", "[video_core]") {
    std::mt19937_64 random{61};
    struct Plain {
        u64 begin;
        u64 end;
    };
    Bench b;
    std::vector<std::vector<Plain>> units;
    for (u32 step = 0; step < 4000; ++step) {
        if (step % 5 == 0) {
            auto& unit = units.emplace_back();
            b.table->BeginUnit();
            for (u64 i = random() % 6; i > 0; --i) {
                // Over 16 MiB: slices of different addresses share a bit.
                const u64 begin = 0x10000 + random() % 0x1000000;
                const u64 size = 1 + random() % (random() % 8 == 0 ? 0x500000 : 0x3000);
                b.table->Bound(begin, size);
                unit.push_back({begin, begin + size});
            }
            b.table->EndUnit();
        }
        const u64 begin = 0x10000 + random() % 0x1000000;
        const u64 end = begin + 1 + random() % 0x2000;
        bool over = false;
        for (size_t i = units.size() - (std::min<size_t>)(units.size(), Second::Depth);
             i < units.size(); ++i) {
            for (const Plain& range : units[i]) {
                over |= range.begin < end && begin < range.end;
            }
        }
        const auto counts = b.Store(begin, end - begin);
        REQUIRE(counts.over == (over ? 1 : 0));
        REQUIRE((counts.copies + counts.kept + counts.no_room > 0) == over);
    }
}

TEST_CASE("Store test: the line says what was counted", "[video_core]") {
    Bench b;
    b.Unit(0x10000, 0x100);
    b.table->Write(0x10000, 8);
    const std::string line = Second::Describe(b.table->Take(), 3, 5, 7);
    REQUIRE(line.starts_with("Store test v1: line=3 ns=5 ticks=7 depth=16 every=61 "));
    for (const char* const part : {" units=1 ", " ranges=1 ", " dropped=0 ", " writes=1 ",
                                   " bytes=8 ", " need=1 ", " copies=1 ", " copy_bytes=4096 "}) {
        REQUIRE(line.find(part) != std::string::npos);
    }
    REQUIRE(line.ends_with(" end=1"));
}
