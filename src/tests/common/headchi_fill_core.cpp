// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/headchi_fill_core.h"

namespace {
namespace Fill = Headchii::FillCore;

struct Sum {
    u64 value{};
    std::thread::id thread;
};

/// Five parts that make `fill` ticks, from `start`.
Fill::Marks MarksOf(u64 start, u64 fill) {
    Fill::Marks marks;
    for (size_t i = 0; i < Fill::Parts; ++i) {
        marks.at[i] = start + fill * i / 10; // 1/10 each, the last part the rest
    }
    marks.at[Fill::Parts] = start + fill;
    return marks;
}

/// One fill of `fill` ticks at `now`, `trip` more on the helper; returns its end.
u64 One(Fill::Meter& meter, u64 now, u64 fill, u64 trip, bool filled = true, bool held = false) {
    const Fill::Side side = meter.Begin(now);
    if (side == Fill::Counting) {
        meter.EndCounted(filled);
        return now + fill;
    }
    const u64 end = now + fill + (side == Fill::OnHelper ? trip : 0);
    meter.End(now, end, MarksOf(now, fill), filled, held);
    return end;
}

/// Through the first turn on GPUBack and the warm fills of the helper's.
u64 ToHelper(Fill::Meter& meter, u64 now) {
    while (meter.Now() != Fill::OnHelper) {
        now = One(meter, now, 1000, 200) + 400;
    }
    for (u32 i = 1; i < Fill::WarmFills; ++i) {
        now = One(meter, now, 1000, 200) + 400;
    }
    return now;
}
} // namespace

TEST_CASE("HeadchiFillCore: the helper runs every piece in order while the caller waits",
          "[common]") {
    Fill::Helper helper;
    Sum sum;
    helper.Start([](void* on) { static_cast<Sum*>(on)->thread = std::this_thread::get_id(); },
                 &sum);
    REQUIRE(sum.thread != std::this_thread::get_id());
    const auto add = [](void* on) {
        Sum& s = *static_cast<Sum*>(on);
        s.value = s.thread == std::this_thread::get_id() ? s.value * 3 + 1 : 0;
    };
    u64 expected = 0;
    for (int i = 0; i < 20'000; ++i) {
        helper.Run(add, &sum);
        expected = expected * 3 + 1;
        REQUIRE(sum.value == expected);
    }
    // Long enough for the helper to sleep.
    for (int i = 0; i < 3; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        helper.Run(add, &sum);
        expected = expected * 3 + 1;
        REQUIRE(sum.value == expected);
    }
    helper.Stop();
    helper.Stop();
    helper.Start([](void* on) { static_cast<Sum*>(on)->value = 7; }, &sum);
    REQUIRE(sum.value == 7);
}

TEST_CASE("HeadchiFillCore: what the work throws reaches the caller", "[common]") {
    Fill::Helper helper;
    u64 ran = 0;
    helper.Start([](void*) {}, nullptr);
    REQUIRE_THROWS_AS(helper.Run([](void*) { throw std::runtime_error{"fill"}; }, nullptr),
                      std::runtime_error);
    helper.Run([](void* on) { ++*static_cast<u64*>(on); }, &ran);
    REQUIRE(ran == 1);
}

TEST_CASE("HeadchiFillCore: a timed call has its marks, also when it throws", "[common]") {
    Fill::Marks marks;
    const auto fill = [] {
        for (size_t part = 1; part < Fill::Parts; ++part) {
            Fill::Mark(part);
        }
        return true;
    };
    REQUIRE(Fill::Timed(marks, fill));
    REQUIRE(Fill::t_marks == nullptr);
    for (size_t i = 1; i <= Fill::Parts; ++i) {
        REQUIRE(marks.at[i] >= marks.at[i - 1]);
    }
    REQUIRE(marks.at[0] != 0);
    const Fill::Marks before = marks;
    Fill::Mark(1); // outside a timed call: nothing
    REQUIRE(marks.at == before.at);
    const auto broken = []() -> bool { throw std::runtime_error{"fill"}; };
    REQUIRE_THROWS_AS(Fill::Timed(marks, broken), std::runtime_error);
    REQUIRE(Fill::t_marks == nullptr);
}

TEST_CASE("HeadchiFillCore: equal work gives equal means on both turns", "[common]") {
    Fill::Meter meter;
    u64 now = 1'000'000'000;
    // 1000 ticks a fill, 200 for the trip; every fifth draw under a held lock.
    const u64 stop = now + 15 * Fill::TurnTicks;
    u64 held = 0;
    for (u64 i = 0; now < stop; ++i) {
        const bool hold = i % 5 == 0;
        held += hold && meter.Now() != Fill::Counting ? 1 : 0;
        now = One(meter, now, hold ? 50 : 1000, 200, true, hold);
        // 520 between fills: 150 for a dispatch, 50 of them a wait; 70 more waiting after it.
        meter.BeginDispatch(now + 10);
        meter.NoteWait(50);
        meter.EndDispatch(now + 160);
        meter.NoteWait(70);
        now += 520;
    }
    const Fill::Totals t = meter.Take();
    const auto& back = t.parts[Fill::OnBack];
    const auto& helper = t.parts[Fill::OnHelper];
    REQUIRE(back.fills > 500'000);
    REQUIRE(helper.fills > 500'000);
    REQUIRE(t.held >= held - 15); // the draw that changes the turn may be a held one
    REQUIRE(t.held <= held + 15);
    REQUIRE(back.fill_ticks == back.fills * 1000);
    REQUIRE(helper.fill_ticks == helper.fills * 1000);
    REQUIRE(back.trip_ticks == 0);
    REQUIRE(helper.trip_ticks == helper.fills * 200);
    for (const auto& part : t.parts) {
        REQUIRE(part.part_ticks ==
                std::array<u64, 5>{part.fills * 100, part.fills * 100, part.fills * 100,
                                   part.fills * 100, part.fills * 600});
        REQUIRE(part.rest_ticks == part.rests * 400);
        REQUIRE(part.dispatch_ticks == part.rests * 100);
        REQUIRE(part.wait_ticks == part.rests * 120);
        REQUIRE(part.off + part.tail == 0);
    }
    REQUIRE(t.warm == 10 * Fill::WarmFills);
    REQUIRE(t.refused + t.bad == 0);
}

TEST_CASE("HeadchiFillCore: every third turn is the counter's, whole or not at all", "[common]") {
    Fill::Meter meter;
    u64 now = 1'000'000'000;
    const auto turn = [&](u64 seen) {
        REQUIRE(meter.Begin(now += Fill::TurnTicks) == Fill::OnHelper);
        REQUIRE(meter.Begin(now += Fill::TurnTicks) == Fill::Counting);
        meter.EndCounted(true);
        REQUIRE(meter.Begin(now += 1000) == Fill::Counting);
        meter.EndCounted(false); // lent
        REQUIRE(meter.Begin(now += 1000) == Fill::Counting);
        meter.EndCounted(true);
        REQUIRE(meter.Begin(now += Fill::TurnTicks) == Fill::OnBack);
        meter.EndTurn({.turns = 1, .draws = seen, .dispatches = 5, .flushes = 3, .lends = 1});
    };
    REQUIRE(meter.Begin(now) == Fill::OnBack);
    turn(2);
    turn(1); // its own report took one
    turn(2);
    const Fill::Totals t = meter.Take();
    REQUIRE(t.late.turns == 2);
    REQUIRE(t.late_lost == 1);
    REQUIRE(t.late.draws == 4);
    REQUIRE(t.late.dispatches == 10);
    REQUIRE(t.late.flushes == 6);
    REQUIRE(t.late.lends == 2);
    REQUIRE(t.parts[Fill::OnBack].rests + t.parts[Fill::OnHelper].rests == 0);
}

TEST_CASE("HeadchiFillCore: waits, long pieces and lent draws do not enter the means", "[common]") {
    Fill::Meter meter;
    u64 now = ToHelper(meter, 1'000'000'000);
    static_cast<void>(meter.Take());
    now = One(meter, now, 1000, 200);
    meter.NoteIdle();
    now = One(meter, now + 50'000, 1000, 200);              // GPUBack had run out of work
    now = One(meter, now + Fill::LongTicks + 1, 1000, 200); // a long rest
    meter.NoteWait(Fill::LongTicks);
    now = One(meter, now + Fill::LongTicks + 400, 1000, 200); // a usual one after a long wait
    now = One(meter, now + 400, Fill::LongTicks + 1, 200);    // a long fill after a usual rest
    REQUIRE(meter.Begin(now + 400) == Fill::OnHelper);
    meter.NoteWait(10); // inside the fill
    meter.End(now + 400, now + 3600, MarksOf(now + 500, 3000), true, false);
    now = One(meter, now + 4000, 1000, 200, false);      // lent, after a usual rest
    now = One(meter, now + 90'000, 1000, 0, true, true); // held; no rest after a lent draw
    now = One(meter, now + 90'000, 1000, 200);           // nor after a held one
    REQUIRE(meter.Begin(now + 400) == Fill::OnHelper);
    meter.End(now + 400, now + 900, MarksOf(now + 400, 1000), true, false); // longer than its trip
    REQUIRE(meter.Begin(now + 2000) == Fill::OnHelper);
    Fill::Marks missing = MarksOf(now + 2000, 1000);
    missing.at[3] = 0;
    meter.End(now + 2000, now + 3200, missing, true, false);
    REQUIRE(meter.Begin(now + 4000) == Fill::OnHelper);
    missing = MarksOf(now + 4000, 1000);
    missing.at[0] = 0;
    meter.End(now + 4000, now + 5200, missing, true, false);
    const Fill::Totals t = meter.Take();
    const auto& helper = t.parts[Fill::OnHelper];
    REQUIRE(t.parts[Fill::OnBack].fills == 0);
    REQUIRE(helper.fills == 5);
    REQUIRE(helper.fill_ticks == 5'000);
    REQUIRE(helper.trip_ticks == 1'000);
    REQUIRE(helper.tail == 2);
    REQUIRE(helper.tail_ticks == Fill::LongTicks + 1 + 3000);
    REQUIRE(helper.tail_parts[0] == Fill::LongTicks / 10 + 300);
    REQUIRE(helper.tail_parts[4] == Fill::LongTicks + 1 - Fill::LongTicks / 10 * 4 + 1800);
    REQUIRE(helper.rests == 5);
    REQUIRE(helper.rest_ticks == 5 * 400);
    REQUIRE(helper.off == 2);
    REQUIRE(helper.off_ticks == 50'000 + Fill::LongTicks + 1);
    REQUIRE(helper.wait_ticks == Fill::LongTicks);
    REQUIRE(t.refused == 1);
    REQUIRE(t.held == 1);
    REQUIRE(t.bad == 3);
}

TEST_CASE("HeadchiFillCore: runs of alike draws end with the window and at a lent draw",
          "[common]") {
    Fill::Meter meter;
    const int a = 0;
    const int b = 0;
    // Pipeline a three times (buffers set at the third), b twice (a packet between), a once.
    meter.NoteDraw(&a, true, 10);
    meter.NoteDraw(&a, false, 11);
    meter.NoteDraw(&a, true, 12);
    meter.NoteDraw(&b, true, 13);
    meter.NoteDraw(&b, false, 15);
    meter.NoteDraw(&a, false, 16);
    const Fill::Totals t = meter.Take();
    REQUIRE(t.runs[0].draws == std::array<u64, 5>{1, 2, 3, 0, 0});
    REQUIRE(t.runs[0].runs == 3);
    REQUIRE(t.runs[1].draws == std::array<u64, 5>{2, 4, 0, 0, 0});
    REQUIRE(t.runs[1].runs == 4);
    REQUIRE(t.runs[2].draws == std::array<u64, 5>{4, 2, 0, 0, 0});
    REQUIRE(t.runs[2].runs == 5);
    // The next window starts anew; a lent draw sits between two alike ones.
    meter.NoteDraw(&a, false, 17);
    meter.NoteLentDraw();
    meter.NoteDraw(&a, false, 18);
    const Fill::Totals next = meter.Take();
    REQUIRE(next.runs[0].draws == std::array<u64, 5>{2, 0, 0, 0, 0});
    REQUIRE(next.lent == 1);
}

TEST_CASE("HeadchiFillCore: the two cores", "[common]") {
    Fill::Meter meter;
    meter.NoteCores(0b11, 0b1100);
    meter.NoteCores(0b11, 0b11);
    meter.NoteCores(0b11, 0);
    meter.NoteLocalCore(0b11);
    meter.NoteLocalCore(0);
    const Fill::Totals t = meter.Take();
    REQUIRE(t.core_checks == 3);
    REQUIRE(t.core_shared == 1);
    REQUIRE(t.core_other == 1);
    REQUIRE(t.local_checks == 2);
    REQUIRE(t.local_other == 1);
}

// tools: test_fill_core.py reads the line below out of this file.
TEST_CASE("HeadchiFillCore: the line", "[common]") {
    Fill::Totals t;
    t.parts[Fill::OnBack] = {.fills = 10,
                             .fill_ticks = 40'000,
                             .part_ticks = {4'000, 2'000, 10'000, 20'000, 4'000},
                             .rests = 10,
                             .rest_ticks = 20'000,
                             .dispatch_ticks = 1'000};
    t.parts[Fill::OnHelper] = {.fills = 5,
                               .fill_ticks = 24'000,
                               .part_ticks = {2'000, 1'000, 7'000, 12'000, 2'000},
                               .tail = 1,
                               .tail_ticks = 400'000,
                               .tail_parts = {40'000, 40'000, 40'000, 40'000, 240'000},
                               .trip_ticks = 4'000,
                               .rests = 4,
                               .rest_ticks = 8'000,
                               .dispatch_ticks = 400,
                               .off = 1,
                               .off_ticks = 500'000,
                               .off_dispatch_ticks = 7,
                               .wait_ticks = 9};
    t.warm = 3;
    t.core_checks = 2;
    t.late = {.turns = 6, .draws = 600, .dispatches = 60, .flushes = 8, .lends = 2};
    t.late_lost = 1;
    t.runs[1].Add(3);
    REQUIRE(Fill::Describe(t, 1000, 3200) ==
            "Fill core v3: ns=1000 ticks=3200 b.fills=10 b.fill_t=40000 b.setup_t=4000 "
            "b.state_t=2000 b.geometry_t=10000 b.stages_t=20000 b.packet_t=4000 b.tail=0 "
            "b.tail_t=0 b.tail_setup_t=0 b.tail_state_t=0 b.tail_geometry_t=0 "
            "b.tail_stages_t=0 b.tail_packet_t=0 b.trip_t=0 b.rests=10 b.rest_t=20000 "
            "b.dispatch_t=1000 b.off=0 b.off_t=0 b.off_dispatch_t=0 b.wait_t=0 h.fills=5 "
            "h.fill_t=24000 h.setup_t=2000 h.state_t=1000 h.geometry_t=7000 h.stages_t=12000 "
            "h.packet_t=2000 h.tail=1 h.tail_t=400000 h.tail_setup_t=40000 "
            "h.tail_state_t=40000 h.tail_geometry_t=40000 h.tail_stages_t=40000 "
            "h.tail_packet_t=240000 h.trip_t=4000 h.rests=4 h.rest_t=8000 h.dispatch_t=400 "
            "h.off=1 h.off_t=500000 h.off_dispatch_t=7 h.wait_t=9 warm=3 refused=0 held=0 "
            "lent=0 bad=0 local=0 local_other=0 cores=2 shared=0 other=0 late.turns=6 "
            "late.lost=1 late.draws=600 late.dispatches=60 late.dropped=0 late.flushes=8 "
            "late.lends=2 same1=0 same2=0 same4=0 same8=0 same9=0 same_runs=0 clean1=0 "
            "clean2=0 clean4=3 clean8=0 clean9=0 clean_runs=1 next1=0 next2=0 next4=0 next8=0 "
            "next9=0 next_runs=0");
}
