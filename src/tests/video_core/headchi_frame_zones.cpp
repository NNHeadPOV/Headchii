// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>

#include <catch2/catch_test_macros.hpp>

#include "video_core/headchi_frame_zones.h"

namespace {

using namespace Headchii::FrameZones;
using Profile::Zone;

constexpr double Over = 14.0;
/// 1,000 ticks a millisecond.
constexpr u64 PerMs = 1000;

/// The profile's totals as a thread's zones make them grow.
struct Clock {
    Totals totals;

    void Spend(Zone zone, u64 ticks, u64 entries) {
        totals.ticks[static_cast<size_t>(zone)] += ticks;
        totals.count[static_cast<size_t>(zone)] += entries;
    }
};

bool Has(const std::string& line, const char* text) {
    return line.find(text) != std::string::npos;
}

std::string End(Keeper& keeper, Clock& clock, u64 ms, const Parts& parts = {}, u64 faults = 0) {
    keeper.Take(clock.totals);
    return keeper.End(static_cast<double>(ms), ms * PerMs, parts, faults, Over);
}

} // namespace

TEST_CASE("Frame zones: the switch", "[video_core]") {
    CHECK(ParseMs(nullptr) == 0);
    CHECK(ParseMs("") == 0);
    CHECK(ParseMs("0") == 0);
    CHECK(ParseMs("-5") == 0);
    CHECK(ParseMs("off") == 0);
    CHECK(ParseMs("14") == 14);
    CHECK(ParseMs("999999") == 1000);
}

TEST_CASE("Frame zones: a long frame beside the mean of the short ones", "[video_core]") {
    Keeper keeper;
    Clock clock;
    Parts calm;
    calm.uploads.Note(500, 1024 * 1024);
    for (int i = 0; i < 20; ++i) {
        clock.Spend(Zone::DrawFillSetup, 2000, 800);
        clock.Spend(Zone::OnefParked, 1000, 50);
        CHECK(End(keeper, clock, 8, calm, 100).empty());
    }
    clock.Spend(Zone::DrawFillSetup, 9000, 1200);
    clock.Spend(Zone::OnefParked, 20'000, 56);
    clock.Spend(Zone::DrawPush, 10, 3); // under 0.05 ms: in the sum of the smaller zones
    Parts parts;
    parts.uploads.Note(1000, 1024 * 1024);
    parts.uploads.Note(3000, 3 * 1024 * 1024);
    parts.buffers.Note(400, 2 * 1024 * 1024);
    const std::string line = End(keeper, clock, 38, parts, 5500);
    CAPTURE(line);
    CHECK(line.starts_with("38.0 ms (mean of 16 shorter frames 8.0)"));
    CHECK(Has(line, " draw fill setup 9.00 (2.00) 1200 (800),"));
    CHECK(Has(line, " parked in lends 20.00 (1.00) 56 (50),"));
    // The largest growth first.
    CHECK(line.find("parked in lends") < line.find("draw fill setup"));
    CHECK_FALSE(Has(line, "draw push"));
    // 9 + 20 + 0.01 + 8.99 = 38
    CHECK(Has(line, "smaller zones 0.01, in no zone 8.99"));
    CHECK(Has(line, "buffer uploads 4.00 ms (0.50), 2 (1), 4.0 MiB (1.0), longest 3.00 ms"));
    CHECK(Has(line, "buffers made 0.40 ms (0.00), 1 (0), 2.0 MiB, longest 0.40 ms"));
    CHECK(Has(line, "page faults of the whole process 5500 (100)"));

    // The long frame is not in the mean, and nothing of it is left for the next one.
    clock.Spend(Zone::DrawFillSetup, 15'000, 1);
    const std::string next = End(keeper, clock, 14);
    CAPTURE(next);
    CHECK(Has(next, " draw fill setup 15.00 (2.00) 1 (800),"));
    // A zone the frame did not enter, but the mean has.
    CHECK(Has(next, " parked in lends 0.00 (1.00) 0 (50),"));
    // More in the zones than the frame has (sampled zones are estimates) shows as it is.
    CHECK(Has(next, "in no zone -1.00"));
}

TEST_CASE("Frame zones: the profile starts its totals again", "[video_core]") {
    Keeper keeper;
    Clock clock;
    clock.Spend(Zone::DrawPush, 5000, 5);
    keeper.Take(clock.totals);
    keeper.Restarted(true);
    clock.totals = {};
    clock.Spend(Zone::DrawPush, 3000, 3);
    const std::string line = End(keeper, clock, 20);
    CAPTURE(line);
    CHECK(Has(line, " draw push 8.00 (0.00) 8 (0),"));
    CHECK(keeper.Lost() == 0);

    // Not taken before: the frame has no line, however long it was, and the next one is right.
    keeper.Restarted(false);
    clock.totals = {};
    clock.Spend(Zone::DrawPush, 1000, 1);
    CHECK(End(keeper, clock, 30).empty());
    CHECK(keeper.Lost() == 1);
    clock.Spend(Zone::DrawPush, 2000, 2);
    const std::string after = End(keeper, clock, 30);
    CAPTURE(after);
    CHECK(Has(after, "mean of 0 shorter frames"));
    CHECK(Has(after, " draw push 2.00 (0.00) 2 (0),"));
}

TEST_CASE("Frame zones: a frame the thread did not see from its start", "[video_core]") {
    Keeper keeper;
    Clock clock;
    clock.Spend(Zone::DrawPush, 9000, 9);
    keeper.Take(clock.totals);
    keeper.Drop();
    clock.Spend(Zone::DrawPush, 1000, 1);
    const std::string line = End(keeper, clock, 20);
    CAPTURE(line);
    CHECK(Has(line, " draw push 1.00 (0.00) 1 (0),"));
}

TEST_CASE("Frame zones: nothing is counted with the switch off", "[video_core]") {
    if (On()) {
        SKIP("HEADCHI_FRAME_ZONES is set");
    }
    t_parts = {};
    {
        PartScope scope{&Parts::buffers};
        scope.SetBytes(4096);
    }
    { const PartScope scope{&Parts::uploads, 4096}; }
    CHECK(t_parts.buffers.count == 0);
    CHECK(t_parts.uploads.count == 0);
    const u64 before = g_frame.load();
    NextFrame();
    CHECK(g_frame.load() == before);
}
