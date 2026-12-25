// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/headchi_ring_ready.h"

namespace {

using namespace Headchii::RingReady;

constexpr u64 Ring = 64 * 1024;

/// The pusher of ring B in small: packets never wrap, a pad fills the tail.
struct Pusher {
    u64 write{};
    Window window;
    std::vector<u64> asked;

    void Push(u64 bytes, int mode) {
        if (write % Ring + bytes > Ring) {
            write += Ring - write % Ring;
        }
        const u64 begin = write;
        write += bytes;
        window.Pushed(begin, write, AheadBytes, Ring, mode,
                      [this](u64 offset) { asked.push_back(offset); });
    }
};

} // Anonymous namespace

TEST_CASE("Ring ready: every request is a whole line inside the ring", "[video_core]") {
    Pusher pusher;
    std::mt19937 random{7};
    for (int i = 0; i < 20000; ++i) {
        pusher.Push(8 * (1 + random() % 300), Check);
    }
    REQUIRE_FALSE(pusher.asked.empty());
    for (const u64 offset : pusher.asked) {
        REQUIRE(offset % LineBytes == 0);
        REQUIRE(offset + LineBytes <= Ring);
    }
    REQUIRE(pusher.window.counts.outside == 0);
    REQUIRE(pusher.window.counts.asked == pusher.asked.size());
}

TEST_CASE("Ring ready: usual packets find their lines asked for, each line once", "[video_core]") {
    Pusher pusher;
    pusher.Push(704, Check);
    const u64 first_written = pusher.window.counts.written;
    for (int i = 0; i < 1000; ++i) {
        pusher.Push(704, Check);
    }
    const Counts& counts = pusher.window.counts;
    REQUIRE(counts.pushes == 1001);
    REQUIRE(counts.covered == counts.written - first_written);
    // No line is asked for twice: no more requests than lines passed, plus the window.
    REQUIRE(counts.asked <= pusher.write / LineBytes + AheadBytes / LineBytes + 2);
}

TEST_CASE("Ring ready: a packet larger than the window is counted as not asked for",
          "[video_core]") {
    Pusher pusher;
    pusher.Push(704, Check);
    const u64 written = pusher.window.counts.written;
    const u64 covered = pusher.window.counts.covered;
    pusher.Push(AheadBytes * 4, Check);
    REQUIRE(pusher.window.counts.covered - covered < pusher.window.counts.written - written);
    // The next usual one is covered again.
    const u64 written_after = pusher.window.counts.written;
    const u64 covered_after = pusher.window.counts.covered;
    pusher.Push(704, Check);
    REQUIRE(pusher.window.counts.covered - covered_after ==
            pusher.window.counts.written - written_after);
}

TEST_CASE("Ring ready: a ring that starts over is asked for again", "[video_core]") {
    Pusher pusher;
    for (int i = 0; i < 5000; ++i) {
        pusher.Push(704, On);
    }
    pusher.write = 0;
    pusher.asked.clear();
    pusher.Push(704, On);
    REQUIRE(pusher.asked.size() >= AheadBytes / LineBytes);
    REQUIRE(pusher.asked.front() == 704 / LineBytes * LineBytes);
}

TEST_CASE("Ring ready: a request leaves the bytes as they are", "[video_core]") {
    const auto bytes = std::make_unique<u8[]>(4096);
    for (std::size_t i = 0; i < 4096; ++i) {
        bytes[i] = static_cast<u8>(i * 31);
    }
    for (std::size_t i = 0; i < 4096; i += LineBytes) {
        AskForWrite(bytes.get() + i);
    }
    for (std::size_t i = 0; i < 4096; ++i) {
        REQUIRE(bytes[i] == static_cast<u8>(i * 31));
    }
}

TEST_CASE("Ring ready: the timer takes one push in 64", "[video_core]") {
    Timer timer;
    for (int i = 0; i < 640; ++i) {
        timer.Begin();
        timer.End();
    }
    REQUIRE(timer.samples == 10);
}
