// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <deque>
#include <random>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/land_one_big.h"

using namespace VideoCommon::LandOneBig;

namespace {

constexpr u64 MiB = 1024 * 1024;

struct Entry {
    int id;
    u64 address; ///< in MiB
    u64 size;    ///< in MiB
    int ready;   ///< first frame its GPU work is done in; never falls along the queue
};

/// The loop of LandCollectDownloads without the tests that drop an entry.
struct Queue {
    bool on;
    std::deque<Entry> entries{};
    std::array<int, 256> memory{};
    std::vector<int> order{};

    /// Returns how many images over the limit were written back.
    int Frame(int frame) {
        Pass pass{on};
        int big = 0;
        for (size_t i = 0; i < entries.size();) {
            const Entry entry = entries[i];
            u64 queued = 0;
            for (const Entry& e : entries) {
                queued += e.size * MiB;
            }
            if (pass.Holds(entry.size * MiB, queued, entries.size()) || entry.ready > frame) {
                ++i;
                continue;
            }
            for (u64 at = entry.address; at < entry.address + entry.size; ++at) {
                memory[at] = entry.id;
            }
            order.push_back(entry.id);
            pass.Landed(entry.size * MiB);
            big += entry.size * MiB > BigBytes;
            entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(i));
        }
        return big;
    }
};

} // namespace

TEST_CASE("HeadchiLandOneBig: off, everything ready lands in one frame", "[video_core]") {
    Queue queue{false, {{1, 0, 14, 0}, {2, 20, 14, 0}, {3, 40, 1, 0}}};
    REQUIRE(queue.Frame(0) == 2);
    REQUIRE(queue.order == std::vector<int>{1, 2, 3});
}

TEST_CASE("HeadchiLandOneBig: two large images take two frames", "[video_core]") {
    Queue queue{true, {{1, 0, 14, 0}, {2, 20, 14, 0}}};
    REQUIRE(queue.Frame(0) == 1);
    REQUIRE(queue.order == std::vector<int>{1});
    REQUIRE(queue.Frame(1) == 1);
    REQUIRE(queue.order == std::vector<int>{1, 2});
}

TEST_CASE("HeadchiLandOneBig: a newer small image does not overtake a waiting large one",
          "[video_core]") {
    // 3 overlaps 2 and is newer. Written back first, 2 would put its older bytes over it.
    Queue queue{true, {{1, 0, 14, 0}, {2, 10, 14, 0}, {3, 20, 1, 0}}};
    queue.Frame(0);
    REQUIRE(queue.order == std::vector<int>{1});
    queue.Frame(1);
    REQUIRE(queue.order == std::vector<int>{1, 2, 3});
    REQUIRE(queue.memory[20] == 3);
}

TEST_CASE("HeadchiLandOneBig: exactly 4 MiB is not large", "[video_core]") {
    Queue queue{true, {{1, 0, 14, 0}, {2, 20, 4, 0}, {3, 30, 4, 0}}};
    REQUIRE(queue.Frame(0) == 1);
    REQUIRE(queue.entries.empty());
}

TEST_CASE("HeadchiLandOneBig: a full queue is written back as before", "[video_core]") {
    Pass bytes{true};
    bytes.Landed(BigBytes + 1);
    REQUIRE_FALSE(bytes.Holds(BigBytes + 1, MaxQueuedBytes + 1, 2));
    REQUIRE(bytes.Holds(BigBytes + 1, MaxQueuedBytes, 2));
    // Once one waits, all behind it wait, whatever is queued.
    REQUIRE(bytes.Holds(1, MaxQueuedBytes + 1, MaxQueued + 1));
    Pass count{true};
    count.Landed(BigBytes + 1);
    REQUIRE_FALSE(count.Holds(BigBytes + 1, 0, MaxQueued + 1));
    REQUIRE(count.Holds(BigBytes + 1, 0, MaxQueued));
}

TEST_CASE("HeadchiLandOneBig: order and memory are those of the switch off", "[video_core]") {
    std::mt19937 random{1};
    const auto pick = [&random](u32 count) { return random() % count; };
    for (int round = 0; round < 2000; ++round) {
        Queue off{false}, on{true};
        int id = 0;
        for (int frame = 0; frame < 60; ++frame) {
            if (frame < 12) {
                for (u32 n = pick(5); n > 0; --n) {
                    const Entry entry{++id, pick(200), pick(2) != 0 ? 14u : 1u + pick(4),
                                      frame + 1};
                    off.entries.push_back(entry);
                    on.entries.push_back(entry);
                }
            }
            off.Frame(frame);
            on.Frame(frame);
        }
        REQUIRE(on.entries.empty());
        REQUIRE(on.order == off.order);
        REQUIRE(on.memory == off.memory);
    }
}
