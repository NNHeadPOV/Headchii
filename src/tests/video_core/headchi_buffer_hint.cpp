// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/buffer_cache/headchi_buffer_hint.h"

using namespace VideoCommon::HeadchiBufferHint;

namespace {
constexpr std::uint64_t K = 1024;
struct Sink {
    std::vector<Range> calls;
    void operator()(std::uint64_t address, std::uint64_t size) {
        calls.emplace_back(address, size);
    }
};
std::uint64_t Drain(Planner& planner, Sink& sink, const std::vector<Range>& since = {}) {
    std::uint64_t total = 0;
    for (int frame = 0; frame < 4096 && planner.Left() != 0; ++frame) {
        total += planner.Step(since, false, BytesPerFrame, sink);
    }
    return total;
}
} // namespace

TEST_CASE("HeadchiBufferHint: only memory uploaded once is planned", "[video_core]") {
    Planner planner;
    std::vector<Range> entries{{0x100000, 256 * K}, {0x900000, 512 * K}, {0x100000, 256 * K},
                               {0x500000, 300 * K}, {0x520000, 300 * K}};
    planner.CloseWindow(entries, false);
    REQUIRE(entries.empty());
    REQUIRE(planner.stats.entries == 5);
    REQUIRE(planner.stats.merged == 3);
    REQUIRE(planner.stats.once == 1);
    Sink sink;
    REQUIRE(Drain(planner, sink) == 512 * K);
    REQUIRE(sink.calls == std::vector<Range>{{0x900000, 512 * K}});
}

TEST_CASE("HeadchiBufferHint: a frame's bytes are limited and the rest carried over",
          "[video_core]") {
    Planner planner;
    std::vector<Range> entries{{0x1000000, 10 * K * K}, {0x4000000, 1 * K * K}};
    planner.CloseWindow(entries, false);
    Sink sink;
    REQUIRE(planner.Step({}, false, BytesPerFrame, sink) == BytesPerFrame);
    REQUIRE(sink.calls.size() == 1);
    REQUIRE(planner.Left() == 2);
    REQUIRE(Drain(planner, sink) == 11 * K * K - BytesPerFrame);
    std::uint64_t bytes = 0;
    for (const Range& call : sink.calls) {
        REQUIRE(call.second <= BytesPerFrame);
        bytes += call.second;
    }
    REQUIRE(bytes == 11 * K * K);
    REQUIRE(planner.stats.hinted == 2);
}

TEST_CASE("HeadchiBufferHint: a range uploaded again since is skipped", "[video_core]") {
    Planner planner;
    std::vector<Range> entries{{0x100000, 256 * K}, {0x900000, 256 * K}};
    planner.CloseWindow(entries, false);
    Sink sink;
    const std::vector<Range> since{{0x900000 + 4 * K, 300 * K}};
    Drain(planner, sink, since);
    REQUIRE(sink.calls == std::vector<Range>{{0x100000, 256 * K}});
    REQUIRE(planner.stats.skipped_again == 1);
}

TEST_CASE("HeadchiBufferHint: memory hinted in the window before is left alone", "[video_core]") {
    Planner planner;
    std::vector<Range> entries{{0x100000, 9 * K * K}, {0x4000000, 256 * K}};
    planner.CloseWindow(entries, false);
    Sink sink;
    Drain(planner, sink);
    // Uploaded once again in the next window (a piece from the middle), with a new range.
    entries = {{0x100000 + 5 * K * K, 256 * K}, {0x7000000, 256 * K}};
    planner.CloseWindow(entries, false);
    REQUIRE(planner.stats.returned == 1);
    sink.calls.clear();
    Drain(planner, sink);
    REQUIRE(sink.calls == std::vector<Range>{{0x7000000, 256 * K}});
    // A window later it is no longer "before": hinted again.
    entries = {{0x100000 + 5 * K * K, 256 * K}};
    planner.CloseWindow(entries, false);
    sink.calls.clear();
    Drain(planner, sink);
    REQUIRE(sink.calls.size() == 1);
}

TEST_CASE("HeadchiBufferHint: a full list plans and hints nothing", "[video_core]") {
    Planner planner;
    std::vector<Range> entries{{0x100000, 256 * K}};
    planner.CloseWindow(entries, true);
    REQUIRE(entries.empty());
    REQUIRE(planner.Left() == 0);
    REQUIRE(planner.stats.windows_over == 1);
    entries = {{0x100000, 256 * K}};
    planner.CloseWindow(entries, false);
    Sink sink;
    REQUIRE(planner.Step({}, true, BytesPerFrame, sink) == 0);
    REQUIRE(sink.calls.empty());
    REQUIRE(planner.Left() == 1);
}

TEST_CASE("HeadchiBufferHint: the plan and a frame's looks are bounded", "[video_core]") {
    Planner planner;
    std::vector<Range> entries;
    for (std::uint64_t i = 0; i < MaxPlanned + 100; ++i) {
        entries.emplace_back(0x10000000 + i * K * K, 256 * K);
    }
    planner.CloseWindow(entries, false);
    REQUIRE(planner.Left() == MaxPlanned);
    REQUIRE(planner.stats.plan_dropped == 100);
    // Every planned range was uploaded again: a frame looks at RangesPerFrame of them, no more.
    std::vector<Range> since{{0, ~std::uint64_t{0} >> 1}};
    Sink sink;
    planner.Step(since, false, BytesPerFrame, sink);
    REQUIRE(planner.Left() == MaxPlanned - RangesPerFrame);
    // What is left when the next window closes is dropped, not kept.
    planner.CloseWindow(entries, false);
    REQUIRE(planner.Left() == 0);
}
