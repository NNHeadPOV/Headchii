// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <memory>
#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/early_texture_stats.h"

namespace VideoCommon::Early {

TEST_CASE("The inserted texture cannot be its own predecessor", "[early-textures]") {
    constexpr Range device{100, 40};
    constexpr Range va{500, 40};
    const Life self{device, va, 1, 40, 0};
    const Life old{device, va, 1, 5, 20};
    const Life transient{{139, 4}, {1000, 4}, 2, 15, 35};
    CHECK_FALSE(self.Conflicts(device, va, 1, 10, 40));
    CHECK_FALSE(self.Conflicts(device, va, 1, 10, 39));
    CHECK(old.Conflicts(device, va, 1, 10, 40));
    CHECK_FALSE(old.Conflicts(device, va, 1, 20, 40));
    CHECK(transient.Conflicts(device, va, 1, 10, 40));
    CHECK_FALSE(transient.Conflicts({100, 39}, va, 1, 10, 40));
    CHECK(old.Conflicts({0, 2}, va, 1, 10, 40));
    CHECK_FALSE(old.Conflicts({0, 2}, va, 2, 10, 40));
    CHECK_FALSE(device.Overlaps({140, 4}));
    CHECK_FALSE(device.Overlaps({105, 0}));
    const Range high{~u64{0} - 1, 2};
    CHECK(high.Overlaps({~u64{0}, 1}));
}

TEST_CASE("A late hash or new backing is not first-use evidence", "[early-textures]") {
    u64 next{};
    Observation o{};
    REQUIRE(o.StartScan(5, 90, 200, next));
    o.device = 100;
    CHECK_FALSE(o.Comparable(100, 200, 10));
    o.ready = 10;
    CHECK_FALSE(o.Comparable(100, 200, 9));
    CHECK_FALSE(o.Comparable(101, 200, 11));
    CHECK_FALSE(o.Comparable(100, 199, 11));
    CHECK(o.FirstUse(11, next));
    CHECK(o.Comparable(100, 200, 11));
    CHECK_FALSE(o.FirstUse(15, next));
    CHECK_FALSE(o.Comparable(100, 200, 15));
}

TEST_CASE("First use then scan hashes the same slot once and preserves first use",
          "[early-textures]") {
    u64 next{};
    Observation o{};
    REQUIRE(o.FirstUse(10, next));
    CHECK(o.serial == 1);
    CHECK(o.seen == 0);
    o.MissedRead(); // torn/busy page cannot turn the visit into an unused version
    REQUIRE(o.Scan(true, 500) == ScanAction::Sample);
    REQUIRE(o.StartScan(12, 500, 200, next));
    CHECK(next == 1);
    CHECK(o.used == 10);
    CHECK(o.seen == 12);
    CHECK(o.table_backing == 500);
    o.device = 100;
    o.raw = {2, 3};
    o.ready = 13;
    const UploadDigest upload{{2, 3}, 800, 100, 200, 200, true};
    CHECK(o.Match(800, upload) == 1);
    CHECK(o.Match(801, upload) == 0);
    CHECK_FALSE(o.Comparable(100, 200, 10));
    CHECK(o.Scan(true, 500) == ScanAction::Skip);
    CHECK_FALSE(o.FirstUse(20, next));
    CHECK_FALSE(o.Comparable(100, 200, 20));
    CHECK(o.used == 10);
    CHECK(o.Scan(false, 500) == ScanAction::Replace);
    CHECK(o.Scan(true, 501) == ScanAction::Replace);
}

TEST_CASE("Failed first snapshot retries without replacing a hash or inventing a version",
          "[early-textures]") {
    u64 next{};
    Observation o{};
    REQUIRE(o.StartScan(4, 0, 200, next)); // a real backing at zero is valid
    o.MissedRead();
    REQUIRE(o.FirstUse(7, next));
    CHECK(o.Scan(true, 1) == ScanAction::Replace);
    REQUIRE(o.Scan(true, 0) == ScanAction::Sample);
    CHECK_FALSE(o.StartScan(11, 0, 200, next));
    CHECK(o.serial == 1);
    CHECK(next == 1);
    CHECK(o.seen == 4);
    CHECK(o.used == 7);
    o.ready = 12;
    o.MissedRead();
    CHECK(o.gap);
    CHECK(o.ready == 12);
    CHECK(o.Scan(true, 0) == ScanAction::Skip);
    CHECK_FALSE(o.Comparable(0, 200, 7));
}

TEST_CASE("Recycling only invalidates observed staging bytes it can reach", "[early-textures]") {
    std::array<u8, 16> data{};
    Cursor cursor;
    cursor.Publish(128, 16);
    const Lease first = Lease::Slice(data, cursor, 128);
    cursor.Publish(256, 16);
    CHECK(first.Valid());
    cursor.Publish(0, 128);
    CHECK(first.Valid());
    cursor.Publish(128, 1);
    CHECK_FALSE(first.Valid());
    const Lease second = Lease::Slice(data, cursor, 128);
    cursor.Publish(0, 160);
    CHECK_FALSE(second.Valid());
    CHECK_FALSE(Lease{}.Valid());
    auto observer = std::make_shared<std::atomic<u64>>(0);
    {
        Lease held{data, nullptr, 0, observer};
        CHECK(held.Valid());
        CHECK(observer.use_count() == 2);
        ++*observer;
        CHECK_FALSE(held.Valid());
    }
    CHECK(observer.use_count() == 1);
}

} // namespace VideoCommon::Early
