// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/headchi_list_copy.h"

namespace {
using namespace Headchii::ListCopy;

/// GPU pages at host pages in any order; a page not in the map has no host memory.
struct Memory {
    std::vector<u8> host;
    std::map<u64, size_t> pages; ///< GPU page start -> offset in `host`
    size_t translations{};
    size_t old_reads{};

    explicit Memory(size_t count) : host(count * PageSize) {
        std::mt19937 random{7};
        for (u8& byte : host) {
            byte = static_cast<u8>(random() | 1); // never 0: an unmapped page reads 0
        }
    }
    const u8* Translate(u64 page) {
        ++translations;
        REQUIRE(page % PageSize == 0);
        const auto it = pages.find(page);
        return it == pages.end() ? nullptr : host.data() + it->second;
    }
    /// What ReadBlockUnsafe gives: byte by byte, zeros where nothing is mapped.
    void Read(u64 address, u8* dest, size_t bytes) const {
        for (size_t i = 0; i < bytes; ++i) {
            const auto it = pages.find((address + i) & ~(PageSize - 1));
            dest[i] = it == pages.end() ? u8{0} : host[it->second + (address + i) % PageSize];
        }
    }
};

struct Item {
    u64 address;
    size_t bytes;
};

/// Runs both copies over `items` (their words one after the other) and compares all bytes,
/// the guard bytes around them too.
Stats Compare(Memory& memory, const std::vector<Item>& items) {
    constexpr size_t Guard = 64;
    size_t total = 0;
    std::vector<size_t> offsets;
    for (const Item& item : items) {
        offsets.push_back(total);
        total += item.bytes;
    }
    std::vector<u8> expected(total + 2 * Guard, u8{0xee});
    std::vector<u8> actual(total + 2 * Guard, u8{0xee});
    for (size_t i = 0; i < items.size(); ++i) {
        memory.Read(items[i].address, expected.data() + Guard + offsets[i], items[i].bytes);
    }
    Stats stats;
    Pages pages;
    CopyEntries(
        items.size(), pages, stats,
        [&](size_t i) {
            return Entry{items[i].address, actual.data() + Guard + offsets[i], items[i].bytes};
        },
        [&](u64 page) { return memory.Translate(page); },
        [&](const Entry& e) {
            ++memory.old_reads;
            memory.Read(e.address, e.dest, e.bytes);
        });
    REQUIRE(actual == expected);
    REQUIRE(stats.pages == memory.translations);
    REQUIRE(stats.old_way == memory.old_reads);
    return stats;
}
} // namespace

TEST_CASE("HEADCHI_LIST_COPY: only 1, 2 and 3 are settings", "[video_core][headchi]") {
    REQUIRE(ParseMode("1") == On);
    REQUIRE(ParseMode("2") == Check);
    REQUIRE(ParseMode("3") == CountOld);
    for (const char* const value : {"", "0", "4", "01", "1 ", "on", "-1"}) {
        REQUIRE(ParseMode(value) == Off);
    }
}

TEST_CASE("HEADCHI_LIST_COPY: a copy of any length stays in its range", "[video_core][headchi]") {
    std::vector<u8> source(400);
    for (size_t i = 0; i < source.size(); ++i) {
        source[i] = static_cast<u8>(i * 7 + 1);
    }
    for (size_t bytes = 1; bytes <= 300; ++bytes) {
        std::vector<u8> dest(400, u8{0xee});
        CopyWords(dest.data() + 40, source.data() + 13, bytes);
        for (size_t i = 0; i < dest.size(); ++i) {
            const bool inside = i >= 40 && i < 40 + bytes;
            REQUIRE(dest[i] == (inside ? source[i - 40 + 13] : u8{0xee}));
        }
    }
}

TEST_CASE("HEADCHI_LIST_COPY: neighbours are one copy and one translation",
          "[video_core][headchi]") {
    Memory memory{2};
    memory.pages[0x10000] = 0x1000;
    const Stats stats =
        Compare(memory, {{0x10100, 12}, {0x1010c, 20}, {0x10120, 4}, {0x10800, 8}});
    REQUIRE(stats.copies == 2);
    REQUIRE(stats.pages == 1);
    REQUIRE(stats.old_way == 0);
}

TEST_CASE("HEADCHI_LIST_COPY: neighbours in GPU memory on pages apart in host memory",
          "[video_core][headchi]") {
    Memory memory{4};
    memory.pages[0x10000] = 0x3000;
    memory.pages[0x11000] = 0x1000;
    // The first ends the page, the second starts the next, the third crosses back over both.
    const Stats stats = Compare(memory, {{0x10ff0, 16}, {0x11000, 16}, {0x10ff8, 24}});
    REQUIRE(stats.copies == 4);
    REQUIRE(stats.pages == 2);
}

TEST_CASE("HEADCHI_LIST_COPY: pages without memory go the old way", "[video_core][headchi]") {
    Memory memory{3};
    memory.pages[0x10000] = 0;
    memory.pages[0x12000] = 0x1000;
    // Mapped, unmapped, mapped into unmapped, unmapped into mapped, mapped.
    const Stats stats = Compare(
        memory, {{0x10010, 8}, {0x11000, 40}, {0x10ff8, 32}, {0x11ff0, 64}, {0x12100, 12}});
    REQUIRE(stats.old_way == 3);
}

TEST_CASE("HEADCHI_LIST_COPY: pages that share a slot, empty entries, long entries",
          "[video_core][headchi]") {
    Memory memory{12};
    for (u64 page = 0; page < 12; ++page) {
        memory.pages[0x40000 + page * PageSize] = static_cast<size_t>((page * 5) % 12) * PageSize;
    }
    const Stats stats = Compare(memory, {{0x40000, 8}, {0x48000, 8}, {0x40008, 8}, {0x12345000, 0},
                                         {0x41004, 0x5ffc}, {0x48010, 4}});
    REQUIRE(stats.old_way == 0);
    // Slot 0 holds one of 0x40000 and 0x48000 at a time: 4 turns, and 6 pages of the long entry.
    REQUIRE(stats.pages == 3 + 6 + 1);
    REQUIRE(Compare(*std::make_unique<Memory>(1), {}).copies == 0);
}

TEST_CASE("HEADCHI_LIST_COPY: random lists give ReadBlockUnsafe's words",
          "[video_core][headchi]") {
    std::mt19937 random{20261224};
    for (int round = 0; round < 200; ++round) {
        Memory memory{24};
        for (u64 page = 0; page < 24; ++page) {
            if (random() % 8 != 0) {
                memory.pages[0x7f0000 + page * PageSize] =
                    static_cast<size_t>((page * 7) % 24) * PageSize;
            }
        }
        std::vector<Item> items;
        u64 next = 0x7f0000;
        for (u32 i = 0, count = random() % 300; i < count; ++i) {
            if (random() % 3 == 0) {
                next = 0x7f0000 + (random() % (22 * PageSize)) / 4 * 4;
            }
            const size_t words = random() % 20 == 0 ? random() % 1500 : random() % 24;
            if (next + words * 4 > 0x7f0000 + 26 * PageSize) {
                next = 0x7f0000;
            }
            items.push_back({next, words * 4});
            next += words * 4;
        }
        Compare(memory, items);
    }
}

TEST_CASE("HEADCHI_LIST_COPY: the line in the log", "[video_core][headchi]") {
    Stats stats;
    REQUIRE(Line(Check, 10.0, stats, 0).find("NOT CHECKED") != std::string::npos);
    stats.refreshes = 20;
    stats.entries = 1000;
    stats.nanoseconds = 5'000'000;
    stats.compared = 1000;
    stats.changed = 2;
    stats.differ = 3;
    const std::string check = Line(Check, 10.0, stats, 4);
    REQUIRE(check.find("1000 entries compared, 2 changed meanwhile, 3 differ (must be 0), 4 "
                       "differ since boot") != std::string::npos);
    REQUIRE(check.find("ns an entry") == std::string::npos);
    const std::string on = Line(On, 10.0, stats, 0);
    REQUIRE(on.find("0.50 ms/s, 5000 ns an entry") != std::string::npos);
    REQUIRE(on.find("differ") == std::string::npos);
    REQUIRE(Line(CountOld, 10.0, stats, 0).find("new copy") == std::string::npos);
}
