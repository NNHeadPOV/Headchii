// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/headchi_bind_sim.h"

namespace {
namespace Sim = Headchii::BindSim;
using Sim::Site;

// 1000 ticks a microsecond: a tick is a nanosecond. The lanes used below.
constexpr size_t Stop500 = 0;   // every site waits, 1.243 times slower, 500 ns a hand-over
constexpr size_t Stop200 = 1;
constexpr size_t Same500 = 3;   // not slower
constexpr size_t Travel500 = 5; // fences and dispatches are handed over

Sim::Meter NewMeter() {
    Sim::Meter meter;
    meter.Start(1000);
    return meter;
}

/// A draw whose moved part runs from `begin` for `ticks`.
void Draw(Sim::Meter& meter, u64 begin, u64 ticks) {
    meter.EnterDraw();
    meter.BeginMove(begin);
    meter.EndMove(false, true, begin + ticks);
    meter.LeaveDraw();
}

u64 At(const Sim::LaneTotals& lane, Site site) {
    return lane.stops_t[static_cast<size_t>(site)];
}
} // namespace

TEST_CASE("Bind sim: a draw with nothing after it saves its moved part less the hand-over",
          "[video_core]") {
    auto meter = NewMeter();
    Draw(meter, 10'000, 2'000);
    const Sim::Totals t = meter.Take();
    REQUIRE(t.draws == 1);
    REQUIRE(t.draw_t == 2'000);
    REQUIRE(t.bad == 0);
    REQUIRE(t.nested == 0);
    REQUIRE(t.lanes[Stop500].busy == 2'486);
    REQUIRE(t.lanes[Stop500].lag == 2'486);
    REQUIRE(t.lanes[Stop500].Waited() == 0);
    REQUIRE(t.lanes[Stop500].Saved() == 1'500);
    REQUIRE(t.lanes[Stop200].Saved() == 1'800);
}

TEST_CASE("Bind sim: a stop right after a draw costs all of Bind's work", "[video_core]") {
    auto meter = NewMeter();
    Draw(meter, 10'000, 2'000);
    meter.Touch(Site::Fence, 12'000);
    const Sim::Totals t = meter.Take();
    REQUIRE(t.touches[static_cast<size_t>(Site::Fence)] == 1);
    // Not slower: the wait is the whole work, only the hand-over is left: a loss.
    REQUIRE(At(t.lanes[Same500], Site::Fence) == 2'000);
    REQUIRE(t.lanes[Same500].Saved() == -500);
    REQUIRE(At(t.lanes[Stop500], Site::Fence) == 2'486);
    REQUIRE(t.lanes[Stop500].Saved() == -986);
    // Handed over instead: no wait, one more hand-over.
    REQUIRE(At(t.lanes[Travel500], Site::Fence) == 0);
    REQUIRE(t.lanes[Travel500].hands == 2);
    REQUIRE(t.lanes[Travel500].Saved() == 1'000);
}

TEST_CASE("Bind sim: GPUBack's own work after a draw shortens the wait", "[video_core]") {
    auto meter = NewMeter();
    Draw(meter, 10'000, 2'000);
    meter.Touch(Site::Idle, 13'500); // 1500 of its own: 500 left of Bind's 2000
    meter.Touch(Site::Idle, 13'600); // nothing left
    Draw(meter, 20'000, 2'000);
    meter.Touch(Site::Idle, 30'000); // long done
    const Sim::Totals t = meter.Take();
    const Sim::LaneTotals& lane = t.lanes[Same500];
    REQUIRE(At(lane, Site::Idle) == 500);
    REQUIRE(lane.stops[static_cast<size_t>(Site::Idle)] == 1);
    REQUIRE(t.touches[static_cast<size_t>(Site::Idle)] == 3);
    REQUIRE(lane.Saved() == 2 * 1'500 - 500);
}

TEST_CASE("Bind sim: the fifth unit in a row waits for the first", "[video_core]") {
    auto meter = NewMeter();
    // No own work in between: GPUBack needs 500 a draw, Bind 2000.
    for (u64 i = 0; i < 5; ++i) {
        Draw(meter, 10'000 + i * 2'000, 2'000);
    }
    const Sim::Totals t = meter.Take();
    const Sim::LaneTotals& lane = t.lanes[Same500];
    // Handed over at 500, 1000, 1500, 2000; the first is done at 2500, when the fifth comes.
    REQUIRE(lane.full == 0);
    auto longer = NewMeter();
    for (u64 i = 0; i < 6; ++i) {
        Draw(longer, 10'000 + i * 2'000, 2'000);
    }
    const Sim::Totals u = longer.Take();
    // The sixth comes at 3000, the second is done at 4500.
    REQUIRE(u.lanes[Same500].full == 1);
    REQUIRE(u.lanes[Same500].full_t == 1'500);
    REQUIRE(u.lanes[Same500].busy == 12'000);
}

TEST_CASE("Bind sim: writes over a waiting draw's memory cost the longest wait", "[video_core]") {
    auto meter = NewMeter();
    // 1000 draws far apart: 70 of them pay all of Bind's work.
    for (u64 i = 0; i < 1000; ++i) {
        Draw(meter, 10'000 + i * 50'000, 2'000);
    }
    const Sim::Totals t = meter.Take();
    const Sim::LaneTotals& lane = t.lanes[Same500];
    REQUIRE(lane.units == 1000);
    REQUIRE(lane.over == Sim::OverPerThousand);
    REQUIRE(lane.over_t == u64{Sim::OverPerThousand} * 2'000);
    REQUIRE(lane.full == 0);
}

TEST_CASE("Bind sim: a dispatch is a stop, or a unit where it travels", "[video_core]") {
    auto meter = NewMeter();
    Draw(meter, 10'000, 2'000);
    meter.EnterSite(Site::Dispatch, 12'000);
    meter.Touch(Site::Cache, 12'100); // its own brackets
    meter.BeginMove(12'200);
    meter.EndMove(true, true, 15'200);
    meter.LeaveSite();
    const Sim::Totals t = meter.Take();
    REQUIRE(t.dispatches == 1);
    REQUIRE(t.dispatch_t == 3'000);
    REQUIRE(t.touches[static_cast<size_t>(Site::Cache)] == 0);
    REQUIRE(t.inside == 1);
    REQUIRE(t.lanes[Same500].units == 1);
    REQUIRE(At(t.lanes[Same500], Site::Dispatch) == 2'000);
    REQUIRE(t.lanes[Same500].Saved() == -500);
    REQUIRE(t.lanes[Travel500].units == 2);
    REQUIRE(t.lanes[Travel500].hands == 2);
    REQUIRE(t.lanes[Travel500].Saved() == 1'500 + 2'500);
}

TEST_CASE("Bind sim: what a draw asks belongs to it, a lent call stops all the same",
          "[video_core]") {
    auto meter = NewMeter();
    Draw(meter, 10'000, 2'000);
    meter.EnterDraw();
    meter.Touch(Site::Invalidation, 12'000);
    meter.Touch(Site::Lend, 12'000);
    meter.BeginMove(12'500);
    meter.EndMove(false, false, 12'600); // refused
    meter.LeaveDraw();
    const Sim::Totals t = meter.Take();
    REQUIRE(t.touches[static_cast<size_t>(Site::Invalidation)] == 0);
    REQUIRE(t.touches[static_cast<size_t>(Site::Lend)] == 1);
    REQUIRE(At(t.lanes[Travel500], Site::Lend) == 2'486);
    REQUIRE(t.unfilled == 1);
    REQUIRE(t.draws == 1);
    REQUIRE(t.bad == 0);
    REQUIRE(t.nested == 0);
}

TEST_CASE("Bind sim: a question about the card's writes is a stop in every lane", "[video_core]") {
    auto meter = NewMeter();
    Draw(meter, 10'000, 2'000);
    meter.Touch(Site::Ask, 12'000);
    const Sim::Totals t = meter.Take();
    REQUIRE(At(t.lanes[Same500], Site::Ask) == 2'000);
    REQUIRE(At(t.lanes[Travel500], Site::Ask) == 2'486);
    REQUIRE(t.inside == 0);
}

TEST_CASE("Bind sim: its own time and waits for the render thread are no moved work",
          "[video_core]") {
    auto meter = NewMeter();
    meter.EnterDraw();
    meter.BeginMove(10'000);
    meter.NoteOwn(300);
    meter.NoteWait(700);
    meter.EndMove(false, true, 13'000);
    meter.LeaveDraw();
    meter.NoteWait(5'000); // outside: GPUBack's as before
    const Sim::Totals t = meter.Take();
    REQUIRE(t.draw_t == 2'000);
    REQUIRE(t.waited_t == 700);
    REQUIRE(t.own_t == 300);
    REQUIRE(t.lanes[Same500].moved == 2'000);
}

TEST_CASE("Bind sim: the checks that must be 0 can be more than 0", "[video_core]") {
    auto meter = NewMeter();
    meter.EndMove(false, true, 10'000); // no start
    REQUIRE(meter.Take().bad == 1);
    meter.BeginMove(10'000);
    meter.EndMove(false, true, 9'000); // backwards
    REQUIRE(meter.Take().bad == 1);
    meter.BeginMove(10'000);
    meter.BeginMove(11'000);
    REQUIRE(meter.Take().bad == 1);
    meter.Touch(Site::Lend, 11'500); // a lent call inside the moved part
    meter.EndMove(false, true, 12'000);
    const Sim::Totals t = meter.Take();
    REQUIRE(t.nested == 1);
    REQUIRE(t.touches[static_cast<size_t>(Site::Lend)] == 0);
}

TEST_CASE("Bind sim: a draw left in the middle ends its moved part", "[video_core]") {
    auto meter = NewMeter();
    meter.EnterDraw();
    meter.BeginMove(10'000);
    meter.LeaveDraw(); // thrown out of
    REQUIRE_FALSE(meter.Moving());
    meter.Touch(Site::Cache, 11'000);
    REQUIRE(meter.Take().touches[static_cast<size_t>(Site::Cache)] == 1);
}

TEST_CASE("Bind sim: off, the hooks touch nothing", "[video_core]") {
    REQUIRE_FALSE(Sim::t_on);
    REQUIRE(Sim::g_meter == nullptr);
    {
        const Sim::DrawScope draw;
        const Sim::SiteScope site{Site::Fence};
        const Sim::WaitScope wait;
        Sim::BeginMove();
        Sim::EndMove(false, true);
        Sim::Touch(Site::Lend);
        Sim::NoteFreeReport();
        Sim::NoteFrame();
        Sim::MaybeReport();
    }
    Sim::Stop();
    REQUIRE(Sim::g_meter == nullptr);
}

TEST_CASE("Bind sim: on, only the thread that started it counts", "[video_core]") {
    std::thread{[] {
        Sim::Start(1);
        std::thread{[] { Sim::Touch(Site::Lend); }}.join();
        {
            const Sim::DrawScope draw;
            Sim::BeginMove();
            { const Sim::WaitScope wait; }
            Sim::EndMove(false, true);
        }
        { const Sim::SiteScope site{Site::Fence}; }
        Sim::NoteFrame();
        const Sim::Totals t = Sim::g_meter->Take();
        Sim::Stop();
        // Read by the test's own thread only through what is checked here.
        CHECK(t.touches[static_cast<size_t>(Site::Lend)] == 0);
        CHECK(t.touches[static_cast<size_t>(Site::Fence)] == 1);
        CHECK(t.draws == 1);
        CHECK(t.frames == 1);
        CHECK(t.bad == 0);
        CHECK(t.own_t > 0);
    }}.join();
    REQUIRE(Sim::g_meter == nullptr);
}

namespace {
namespace Never = Headchii::BindSim::Never;
// The lanes of HEADCHI_BIND_SIM=2 used below.
constexpr size_t Least = 0;     // 309 ns a draw, 219 a dispatch, 50 a note or a saved page
constexpr size_t Most = 2;      // 475, 343 and 150
constexpr size_t NoSave = 3;    // as Most, but GPUBack waits instead of saving
constexpr size_t Short = 4;     // as Most, four units behind at most
constexpr size_t AskStops = 6;  // as Most, questions stop

Sim::Meter NewNever() {
    Sim::Meter meter;
    meter.Start(1000, true);
    return meter;
}

/// A unit that reads one range where it lies.
void Unit(Sim::Meter& meter, bool dispatch, u64 begin, u64 ticks, u64 address = 0, u64 size = 0) {
    meter.NeverLanes()->BeginUnit();
    meter.NeverLanes()->Bound(address, size);
    meter.BeginMove(begin);
    meter.EndMove(dispatch, true, begin + ticks);
}

u64 At(const Never::LaneTotals& lane, Site site) {
    return lane.stops_t[static_cast<size_t>(site)];
}
} // namespace

TEST_CASE("Bind never: notes cost their price and questions nothing", "[video_core]") {
    auto meter = NewNever();
    Unit(meter, false, 10'000, 2'000);
    for (const Site site : {Site::Fence, Site::Idle, Site::Release, Site::Invalidation}) {
        meter.Touch(site, 12'000);
    }
    meter.Touch(Site::Ask, 12'000);
    const Never::Totals t = meter.NeverLanes()->Take();
    REQUIRE(t.draws == 1);
    REQUIRE(t.moved == 2'000);
    REQUIRE(t.lanes[Least].hand == 309);
    REQUIRE(t.lanes[Least].note_t == 200);
    REQUIRE(t.lanes[Most].hand == 475);
    REQUIRE(t.lanes[Most].notes == 4);
    REQUIRE(t.lanes[Most].note_t == 600);
    REQUIRE(t.lanes[Most].busy == 2'486);
    REQUIRE(At(t.lanes[Most], Site::Ask) == 0);
    REQUIRE(At(t.lanes[AskStops], Site::Ask) == 1'886); // 2486 less the notes in between
}

TEST_CASE("Bind never: lent calls, reports and other uses of the cache still stop",
          "[video_core]") {
    for (const Site site : {Site::Lend, Site::Report, Site::Cache}) {
        auto meter = NewNever();
        Unit(meter, false, 10'000, 2'000);
        meter.Touch(site, 12'000);
        meter.Touch(site, 12'000); // nothing left to wait for
        const Never::Totals t = meter.NeverLanes()->Take();
        REQUIRE(t.lanes[Most].stops[static_cast<size_t>(site)] == 1);
        REQUIRE(At(t.lanes[Most], site) == 2'486);
    }
}

TEST_CASE("Bind never: a dispatch is a unit with a price of its own", "[video_core]") {
    auto meter = NewNever();
    meter.Touch(Site::Dispatch, 9'000);
    Unit(meter, true, 10'000, 3'000);
    const Never::Totals t = meter.NeverLanes()->Take();
    REQUIRE(t.dispatches == 1);
    REQUIRE(t.moved == 3'000);
    REQUIRE(t.lanes[Least].hand == 219);
    REQUIRE(t.lanes[Most].hand == 343);
    REQUIRE(t.lanes[Most].notes == 0);
}

TEST_CASE("Bind never: a page is saved once for the units before it", "[video_core]") {
    auto meter = NewNever();
    Unit(meter, true, 10'000, 2'000, 0x10000, 0x2000);
    meter.NoteWrite(0x10100, 64, 12'000);
    meter.NoteWrite(0x10200, 8, 12'000);  // the same page
    meter.NoteWrite(0x11000, 8, 12'000);  // the next one
    meter.NoteWrite(0x12000, 8, 12'000);  // past the end
    Never::Totals t = meter.NeverLanes()->Take();
    REQUIRE(t.writes == 4);
    REQUIRE(t.looked == 4);
    REQUIRE(t.over[1][1] == 3);
    REQUIRE(t.lanes[Most].over == 3);
    REQUIRE(t.lanes[Most].saves == 2);
    REQUIRE(t.lanes[Most].save_t == 300);
    REQUIRE(t.lanes[Most].waits == 0);
    REQUIRE(t.lanes[Least].save_t == 100);
    // The first write waited for the unit: the others found nothing waiting.
    REQUIRE(t.lanes[NoSave].over == 1);
    REQUIRE(t.lanes[NoSave].waits == 1);
    REQUIRE(t.lanes[NoSave].wait_t == 2'486);
    // A unit handed over after the copy reads newer bytes: the page is saved again for it.
    Unit(meter, true, 12'000, 2'000, 0x10000, 0x2000);
    meter.NoteWrite(0x10100, 64, 14'000);
    t = meter.NeverLanes()->Take();
    REQUIRE(t.lanes[Most].saves == 1);
}

TEST_CASE("Bind never: an overwrite waits for the unit it hits, not for later ones",
          "[video_core]") {
    auto meter = NewNever();
    Unit(meter, false, 10'000, 2'000, 0x10000, 0x100);
    Unit(meter, false, 12'000, 2'000, 0x20000, 0x100);
    meter.NoteWrite(0x10000, 4, 14'000);
    Never::Totals t = meter.NeverLanes()->Take();
    REQUIRE(t.over[0][1] == 1);
    REQUIRE(t.lanes[NoSave].wait_t == 2'011);
    meter.NoteWrite(0x20000, 4, 14'000);
    t = meter.NeverLanes()->Take();
    REQUIRE(t.lanes[NoSave].wait_t == 2'486);
}

TEST_CASE("Bind never: a write after Bind is done forces nothing", "[video_core]") {
    auto meter = NewNever();
    Unit(meter, true, 10'000, 2'000, 0x10000, 0x100);
    meter.NoteWrite(0x10000, 4, 20'000);
    const Never::Totals t = meter.NeverLanes()->Take();
    REQUIRE(t.writes == 1);
    REQUIRE(t.looked == 0);
    REQUIRE(t.over[1][1] == 0);
}

TEST_CASE("Bind never: a write longer than a page is waited for in every lane", "[video_core]") {
    auto meter = NewNever();
    Unit(meter, true, 10'000, 2'000, 0x10000, 0x10000);
    meter.NoteWrite(0x10000, 0x1001, 12'000);
    const Never::Totals t = meter.NeverLanes()->Take();
    REQUIRE(t.long_over == 1);
    REQUIRE(t.lanes[Most].saves == 0);
    REQUIRE(t.lanes[Most].waits == 1);
    REQUIRE(t.lanes[Most].wait_t == 2'486);
}

TEST_CASE("Bind never: small constants are copied, banks are read where they lie",
          "[video_core]") {
    auto meter = NewNever();
    Never::Lanes& lanes = *meter.NeverLanes();
    lanes.BeginUnit();
    lanes.Constant(0x1000, 256, 256);
    lanes.Constant(0x20000, 0x8000, 0x10000);
    lanes.Constant(0, 256, 256); // nothing bound
    meter.BeginMove(10'000);
    meter.EndMove(false, true, 12'000);
    meter.NoteWrite(0x1010, 4, 12'000);
    meter.NoteWrite(0x2f000, 16, 12'000); // bound, past what the shader reads
    Never::Totals t = lanes.Take();
    REQUIRE(t.ranges == std::array<u64, 3>{1, 1, 0});
    REQUIRE(t.bytes == std::array<u64, 3>{256, 0x10000, 0});
    REQUIRE(t.large == 1);
    REQUIRE(t.over_value == 1);
    REQUIRE(t.over[0][0] == 1);
    REQUIRE(t.lanes[Most].saves == 1);
    // Small ones that together are too large for one record: the ninth stays where it is.
    lanes.BeginUnit();
    for (u64 i = 0; i < 9; ++i) {
        lanes.Constant(0x100000 + i * 0x1000, 4096, 4096);
    }
    meter.BeginMove(20'000);
    meter.EndMove(false, true, 22'000);
    t = lanes.Take();
    REQUIRE(t.ranges == std::array<u64, 3>{8, 1, 0});
    REQUIRE(t.large == 1);
}

TEST_CASE("Bind never: a full queue waits for its oldest unit", "[video_core]") {
    auto meter = NewNever();
    for (u64 i = 0; i < 5; ++i) {
        Unit(meter, false, 10'000 + i * 2'000, 2'000);
    }
    const Never::Totals t = meter.NeverLanes()->Take();
    REQUIRE(t.lanes[Short].full == 1);
    REQUIRE(t.lanes[Short].full_t == 586);
    REQUIRE(t.lanes[Most].full == 0);
}

TEST_CASE("Bind never: what must be 0 can be more than 0", "[video_core]") {
    auto meter = NewNever();
    Never::Lanes& lanes = *meter.NeverLanes();
    Draw(meter, 10'000, 2'000); // nobody named its ranges
    REQUIRE(lanes.Take().unfed == 1);
    lanes.BeginUnit();
    for (u64 i = 0; i < Never::MaxRanges + 4; ++i) {
        lanes.Bound(0x1000 + i * 0x100, 0x100);
    }
    meter.BeginMove(20'000);
    meter.EndMove(false, true, 22'000);
    const Never::Totals t = lanes.Take();
    REQUIRE(t.dropped == 4);
    REQUIRE(t.unfed == 0);
}

TEST_CASE("Bind never: a unit that was not filled leaves nothing", "[video_core]") {
    auto meter = NewNever();
    meter.NeverLanes()->BeginUnit();
    meter.NeverLanes()->Bound(0x10000, 0x100);
    meter.BeginMove(10'000);
    meter.EndMove(false, false, 12'000);
    Unit(meter, false, 12'000, 2'000, 0x20000, 0x100);
    meter.NoteWrite(0x10000, 4, 14'000);
    const Never::Totals t = meter.NeverLanes()->Take();
    REQUIRE(t.draws == 1);
    REQUIRE(t.ranges[2] == 1);
    REQUIRE(t.over[0][1] == 0);
    REQUIRE(t.lanes[Most].hand == 475);
}

TEST_CASE("Bind never: a write inside a moved part moves with it", "[video_core]") {
    auto meter = NewNever();
    Unit(meter, false, 10'000, 2'000, 0x10000, 0x100);
    meter.BeginMove(12'000);
    meter.NoteWrite(0x10000, 4, 12'500);
    const Never::Totals t = meter.NeverLanes()->Take();
    REQUIRE(t.inside == 1);
    REQUIRE(t.writes == 0);
}

TEST_CASE("Bind never: the lanes of HEADCHI_BIND_SIM=1 are the same beside it", "[video_core]") {
    const auto run = [](Sim::Meter meter) {
        for (u64 i = 0; i < 40; ++i) {
            const u64 at = 10'000 + i * 5'000;
            Draw(meter, at, 2'000);
            meter.Touch(i % 3 == 0 ? Site::Fence : Site::Ask, at + 2'500);
            meter.Touch(Site::Dispatch, at + 2'600);
            meter.BeginMove(at + 2'600);
            meter.EndMove(true, i % 5 != 0, at + 4'000);
        }
        return Sim::Describe(meter.Take(), 1, 10, 20, 1);
    };
    REQUIRE(NewMeter().NeverLanes() == nullptr);
    REQUIRE(run(NewMeter()) == run(NewNever()));
}

TEST_CASE("Bind never: it borrows the write hooks on its own thread and gives them back",
          "[video_core]") {
    namespace LateBind = Headchii::LateBind;
    std::thread{[] {
        Sim::Start(1, true);
        CHECK(LateBind::On());
        CHECK_FALSE(LateBind::Counting());
        LateBind::Write(0x1000, 4);
        std::thread{[] { LateBind::Write(0x1000, 4); }}.join();
        Sim::NoteUnit([](Never::Lanes& lanes) { lanes.Bound(0x1000, 0x100); });
        Sim::BeginMove();
        Sim::EndMove(true, true);
        const Never::Totals t = Sim::g_meter->NeverLanes()->Take();
        Sim::Stop();
        CHECK(t.writes == 1);
        CHECK(t.dispatches == 1);
        CHECK(t.unfed == 0);
        CHECK(t.ranges[2] == 1);
        CHECK_FALSE(LateBind::On());
        LateBind::Write(0x1000, 4); // nobody listens any more
    }}.join();
    REQUIRE(Sim::g_meter == nullptr);
}

TEST_CASE("Bind never: the line names every lane and its prices", "[video_core]") {
    auto meter = NewNever();
    Unit(meter, false, 10'000, 2'000);
    const std::string line = Never::Describe(meter.NeverLanes()->Take(), 3, 10, 20);
    REQUIRE(line.starts_with("Bind never v1: line=3 ns=10 ticks=20 copy_bytes=4096 "
                             "record_bytes=32768 save_bytes=4096 draws=1 dispatches=0 "
                             "moved_t=2000 unfed=0 dropped=0 large=0 "));
    REQUIRE(line.find(" N2.slower=1243 N2.depth=16 N2.draw_ns=475 N2.dispatch_ns=343 "
                      "N2.note_ns=150 N2.save_ns=150 N2.ask_stops=0 N2.hand_t=475 ") !=
            std::string::npos);
    REQUIRE(line.ends_with(" N6.cache=0 N6.cache_t=0"));
}

TEST_CASE("Bind sim: the line names every lane and its assumptions", "[video_core]") {
    auto meter = NewMeter();
    Draw(meter, 10'000, 2'000);
    meter.Touch(Site::Fence, 12'000);
    const std::string line = Sim::Describe(meter.Take(), 3, 10, 20, 1);
    REQUIRE(line.starts_with("Bind sim v2: line=3 ns=10 ticks=20 plan=1 depth=4 "
                             "over_per_1000=70 frames=0 draws=1 dispatches=0 "));
    REQUIRE(line.find(" at.fence=1 ") != std::string::npos);
    REQUIRE(line.find(" L0.travel=0 L0.slower=1243 L0.hand_ns=500 L0.units=1 L0.moved_t=2000 ") !=
            std::string::npos);
    REQUIRE(line.find(" L0.fence=1 L0.fence_t=2486 ") != std::string::npos);
    REQUIRE(line.find(" L7.travel=1 L7.slower=1500 L7.hand_ns=500 ") != std::string::npos);
    REQUIRE(line.ends_with(" L7.cache=0 L7.cache_t=0"));
}
