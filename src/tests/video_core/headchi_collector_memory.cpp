// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/collector_memory.h"

using namespace VideoCommon::CollectorMemory;

namespace {
constexpr u64 MiB = u64{1} << 20;
}

TEST_CASE("Collector memory: nothing is held before a refusal",
          "[video_core][headchi_collector_memory]") {
    const Hold hold;
    REQUIRE_FALSE(hold.Blocks(0, 1));
    REQUIRE_FALSE(hold.Blocks(0, 512 * MiB));
    REQUIRE_FALSE(hold.Blocks(100000, 512 * MiB));
}

TEST_CASE("Collector memory: a refusal holds buffers of its size and larger, for a while",
          "[video_core][headchi_collector_memory]") {
    Hold hold;
    hold.Start(1000, 20 * MiB); // a 32 MiB buffer
    REQUIRE(hold.Blocks(1000, 20 * MiB));
    REQUIRE(hold.Blocks(1000, 17 * MiB));
    REQUIRE(hold.Blocks(1000, 100 * MiB));
    REQUIRE_FALSE(hold.Blocks(1000, 16 * MiB));
    REQUIRE(hold.Blocks(1000 + Hold::Frames - 1, 20 * MiB));
    REQUIRE_FALSE(hold.Blocks(1000 + Hold::Frames, 20 * MiB));
}

TEST_CASE("Collector memory: a smaller refusal lowers the size, an old one does not count",
          "[video_core][headchi_collector_memory]") {
    Hold hold;
    hold.Start(1000, 32 * MiB);
    hold.Start(1010, 4 * MiB);
    REQUIRE(hold.Blocks(1010, 4 * MiB));
    REQUIRE_FALSE(hold.Blocks(1010, 2 * MiB));
    hold.Start(1010, 64 * MiB); // never raises it while it lasts
    REQUIRE(hold.Blocks(1010, 4 * MiB));
    hold.Start(5000, 32 * MiB);
    REQUIRE_FALSE(hold.Blocks(5000, 4 * MiB));
    REQUIRE(hold.Blocks(5000, 32 * MiB));
}

TEST_CASE("Collector memory: every size is refused at most once per hold",
          "[video_core][headchi_collector_memory]") {
    // With no memory at all, a pass over many images asks the driver once per power of two
    Hold hold;
    int asked = 0;
    for (u64 i = 0; i < 4096; ++i) {
        const u64 bytes = (i * 7919 % 4096 + 1) * 64 * 1024;
        if (!hold.Blocks(10, bytes)) {
            ++asked;
            hold.Start(10, bytes);
        }
    }
    REQUIRE(asked <= 13);
}

TEST_CASE("Collector memory: the test switch refuses every n-th request, and none by default",
          "[video_core][headchi_collector_memory]") {
    FailEvery never{0};
    FailEvery third{3};
    for (int i = 1; i <= 30; ++i) {
        REQUIRE_FALSE(never.Next());
        REQUIRE(third.Next() == (i % 3 == 0));
    }
}
