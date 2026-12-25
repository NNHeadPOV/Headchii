// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "common/headchi_late_bind.h"

namespace {
using namespace Headchii::LateBind;

constexpr size_t Four = 2; ///< Windows[2] == 4

struct Memory {
    std::array<u8, 0x4000> bytes{};
    static void Reader(void* context, u64 address, u8* out, u32 size) {
        std::memcpy(out, static_cast<Memory*>(context)->bytes.data() + address, size);
    }
};

/// A draw that reads one range at `address`.
void Draw(Window& window, u64 address, Class cls = Class::Read, u64 size = 0x100) {
    window.Read(cls, address, size);
    window.EndUnit(false);
}
} // namespace

TEST_CASE("HeadchiLateBind: a write over a range in flight is one flush", "[common]") {
    Window window;
    window.Reset(false);
    Draw(window, 0x1000);
    window.Write(0x1080, 8, true);
    Totals t = window.Take();
    for (size_t w = 0; w < Windows.size(); ++w) {
        REQUIRE(t.flush_draw[AnyBound][w] == 1);
        REQUIRE(t.flush_draw[OnlyRead][w] == 1);
    }
    // Flushed: the same range again forces nothing.
    window.Write(0x1080, 8, true);
    t = window.Take();
    REQUIRE(t.flush_draw[AnyBound][0] == 0);
    REQUIRE(t.flush_draw[OnlyRead][LargestWindow] == 0);
    REQUIRE(t.own_writes == 1);
}

TEST_CASE("HeadchiLateBind: a range bound but not read counts for one rule only", "[common]") {
    Window window;
    window.Reset(false);
    // 64 KiB bound, one page of it uploaded.
    window.Read(Class::Bound, 0x10000, 0x10000);
    window.Read(Class::Read, 0x12000, 0x1000);
    window.EndUnit(false);
    window.Write(0x1f000, 16, true); // bound, clean
    Totals t = window.Take();
    REQUIRE(t.flush_draw[AnyBound][Four] == 1);
    REQUIRE(t.flush_draw[OnlyRead][Four] == 0);
    window.Write(0x12010, 16, true); // the uploaded page: the first rule has flushed already
    t = window.Take();
    REQUIRE(t.flush_draw[AnyBound][Four] == 0);
    REQUIRE(t.flush_draw[OnlyRead][Four] == 1);
}

TEST_CASE("HeadchiLateBind: a write beside the range, or over copied bytes, forces nothing",
          "[common]") {
    Window window;
    window.Reset(false);
    Draw(window, 0x1000);
    Draw(window, 0x3000, Class::Value);
    Draw(window, 0x3800, Class::Word, 8);
    window.Write(0x1100, 8, true); // begins where the range ends
    window.Write(0x0ff8, 8, true);
    window.Write(0x3000, 8, true);
    window.Write(0x3008, 8, true); // the same read: counted once
    window.Write(0x3804, 4, true);
    const Totals t = window.Take();
    REQUIRE(t.flush_draw[AnyBound][LargestWindow] == 0);
    REQUIRE(t.value_overwritten == 1);
    REQUIRE(t.word_overwritten == 1);
}

TEST_CASE("HeadchiLateBind: a range is in flight only as far back as the window", "[common]") {
    Window window;
    window.Reset(false);
    Draw(window, 0x1000);
    Draw(window, 0x2000);
    Draw(window, 0x2000);
    // 0x1000 was read three units ago: in flight for the windows of 4, 8 and 16 only.
    window.Write(0x1000, 4, true);
    const Totals t = window.Take();
    REQUIRE(t.flush_draw[AnyBound] == Totals::ByWindow{0, 0, 1, 1, 1});
    REQUIRE(t.flush_draw[OnlyRead] == Totals::ByWindow{0, 0, 1, 1, 1});
}

TEST_CASE("HeadchiLateBind: the window holds 16 complete units", "[common]") {
    Window window;
    window.Reset(false);
    Draw(window, 0x1000);
    for (u32 i = 0; i < 15; ++i) {
        Draw(window, 0x2000);
    }
    window.Write(0x1000, 4, true); // 16 units back
    REQUIRE(window.Take().flush_draw[AnyBound][LargestWindow] == 1);
    window.Reset(false);
    Draw(window, 0x1000);
    for (u32 i = 0; i < 16; ++i) {
        Draw(window, 0x2000);
    }
    window.Write(0x1000, 4, true); // 17 units back: gone
    REQUIRE(window.Take().flush_draw[AnyBound][LargestWindow] == 0);
}

TEST_CASE("HeadchiLateBind: a lent call empties the window and costs one restart", "[common]") {
    Window window;
    window.Reset(false);
    window.Lent(false); // nothing filled yet: nothing to restart
    Draw(window, 0x1000);
    window.Lent(false);
    window.Lent(false);
    window.Write(0x1000, 4, true);
    const Totals t = window.Take();
    REQUIRE(t.lent == 3);
    REQUIRE(t.lent_restart == 1);
    REQUIRE(t.flush_draw[AnyBound][LargestWindow] == 0);
}

TEST_CASE("HeadchiLateBind: a posted operation hides no flush", "[common]") {
    Window window;
    window.Reset(false);
    Draw(window, 0x1000);
    window.Posted(); // a report between the draw and the write
    window.Write(0x1000, 4, true);
    const Totals t = window.Take();
    REQUIRE(t.posted == 1);
    REQUIRE(t.flush_draw[AnyBound][0] == 1);
    REQUIRE(t.flush_draw[OnlyRead][0] == 1);
}

TEST_CASE("HeadchiLateBind: a lent draw's reads are not the next draw's", "[common]") {
    Window window;
    window.Reset(false);
    window.Read(Class::Read, 0x1000, 0x100);
    window.Lent(true);
    window.EndUnit(false);
    window.Write(0x1000, 4, true);
    REQUIRE(window.Take().flush_draw[AnyBound][LargestWindow] == 0);
    // Another lent call in the middle of a unit leaves its reads.
    window.Read(Class::Read, 0x1000, 0x100);
    window.Lent(false);
    window.EndUnit(false);
    window.Write(0x1000, 4, true);
    REQUIRE(window.Take().flush_draw[AnyBound][LargestWindow] == 1);
}

TEST_CASE("HeadchiLateBind: another thread's write over a read in flight is counted apart",
          "[common]") {
    Window window;
    window.Reset(false);
    Draw(window, 0x1000);
    window.Read(Class::Read, 0x2000, 0x100); // the open unit: not in flight yet
    window.Write(0x1000, 4, false);
    window.Write(0x2000, 4, false);
    const Totals t = window.Take();
    REQUIRE(t.foreign_writes == 2);
    REQUIRE(t.foreign_hits[static_cast<size_t>(Class::Read)] == 1);
    REQUIRE(t.flush_draw[AnyBound][LargestWindow] == 0);
}

TEST_CASE("HeadchiLateBind: a dispatch's range is counted as a dispatch's", "[common]") {
    Window window;
    window.Reset(false);
    window.Read(Class::Bound, 0x1000, 0x1000);
    window.EndUnit(true);
    window.Write(0x1800, 4, true);
    const Totals t = window.Take();
    REQUIRE(t.dispatches == 1);
    REQUIRE(t.flush_dispatch[AnyBound][0] == 1);
    REQUIRE(t.flush_dispatch[OnlyRead][0] == 0);
    REQUIRE(t.flush_draw[AnyBound][0] == 0);
}

TEST_CASE("HeadchiLateBind: check mode tells a noted change from an unseen one", "[common]") {
    Memory memory;
    Window window;
    window.Reset(true);
    window.Read(Class::Value, 0x100, 64, &memory, &Memory::Reader);
    window.Read(Class::Value, 0x200, 64, &memory, &Memory::Reader);
    window.Read(Class::Value, 0x300, 64, &memory, &Memory::Reader);
    window.EndUnit(false);
    memory.bytes[0x110] = 1; // noted below
    window.Write(0x110, 1, true);
    memory.bytes[0x210] = 1; // nobody tells
    for (u32 i = 0; i + 1 < MaxWindow; ++i) {
        window.EndUnit(false);
    }
    Totals t = window.Take();
    REQUIRE(t.hashed == 3);
    REQUIRE(t.changed_noted + t.changed_unseen == 0); // still in the window
    window.EndUnit(false);
    t = window.Take();
    REQUIRE(t.changed_noted == 1);
    REQUIRE(t.changed_unseen == 1);
    REQUIRE(t.changed_unseen_session == 1);
    REQUIRE(window.Take().changed_unseen_session == 1);
}

TEST_CASE("HeadchiLateBind: more reads than a unit holds are dropped and counted", "[common]") {
    Window window;
    window.Reset(false);
    for (u32 i = 0; i < MaxReads + 3; ++i) {
        window.Read(Class::Word, 0x1000 + i * 8, 8);
    }
    window.EndUnit(false);
    const Totals t = window.Take();
    REQUIRE(t.reads_dropped == 3);
    REQUIRE(Describe(t, 1.0, Count).find("dropped 3") != std::string::npos);
}

TEST_CASE("HeadchiLateBind: a unit that was not pushed leaves no reads", "[common]") {
    Window window;
    window.Reset(false);
    window.Read(Class::Read, 0x1000, 0x100);
    window.Drop();
    window.EndUnit(false);
    window.Write(0x1000, 4, true);
    REQUIRE(window.Take().flush_draw[AnyBound][LargestWindow] == 0);
}

namespace {
u64 g_fed_bytes = 0;
void TakeFed(u64, u64 size) noexcept {
    g_fed_bytes += size;
}
} // namespace

TEST_CASE("HeadchiLateBind: a borrowed write hook leaves this counter alone", "[common]") {
    REQUIRE_FALSE(On());
    (void)g_window.Take();
    g_fed_bytes = 0;
    StartFeed(&TakeFed);
    REQUIRE(On());
    REQUIRE_FALSE(Counting());
    Headchii::LateBind::Read(Class::Read, 0x1000, 0x100);
    EndUnit(false, true);
    Headchii::LateBind::Write(0x1000, 4);
    Lent(true);
    Posted();
    StopFeed();
    Headchii::LateBind::Write(0x1000, 4);
    REQUIRE_FALSE(On());
    REQUIRE(g_fed_bytes == 4);
    const Totals t = g_window.Take();
    REQUIRE(t.draws + t.lent + t.posted + t.own_writes + t.foreign_writes == 0);
    REQUIRE(t.reads[static_cast<size_t>(Class::Read)] == 0);
}

TEST_CASE("HeadchiLateBind: the line gives both rules per 1000 units", "[common]") {
    Totals t;
    t.draws = 1500;
    t.dispatches = 500;
    t.flush_draw[AnyBound][Four] = 600;
    t.flush_draw[OnlyRead][Four] = 100;
    t.flush_dispatch[OnlyRead][Four] = 40;
    t.lent_restart = 50;
    const std::string line = Describe(t, 10.0, Check);
    REQUIRE(line.find("any bound range: by a draw's 0/0/300/0/0, by a dispatch's 0/0/0/0/0") !=
            std::string::npos);
    REQUIRE(line.find("only ranges read: by a draw's 0/0/50/0/0, by a dispatch's 0/0/20/0/0") !=
            std::string::npos);
    REQUIRE(line.find("(25 after a unit") != std::string::npos);
    REQUIRE(line.find("check: 0 hashed") != std::string::npos);
}
