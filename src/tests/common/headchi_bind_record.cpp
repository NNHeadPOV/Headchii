// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/headchi_bind_record.h"

namespace Record = Headchii::BindRecord;
using Record::Kind;

namespace {

struct Counts {
    Record::Sent sent;
    Record::Taken taken;
};

Counts Take(Record::Ring& ring) {
    Counts counts;
    while (!ring.TakeCounts(counts.sent, counts.taken)) {
        std::this_thread::yield();
    }
    return counts;
}

void Constants(Record::Ring& ring, u32 slot, u8 value, u32 bytes) {
    ring.AddUniform(slot, {0x1000, 256}, bytes, false, [] {},
                    [&](u8* to) { std::memset(to, value, bytes); });
}

} // Anonymous namespace

TEST_CASE("Bind record: the thread reads what was written", "[video_core]") {
    const auto ring = std::make_unique<Record::Ring>();
    ring->Start([] {});
    for (u32 draw = 0; draw < 1600; ++draw) {
        ring->Begin(Record::Draw);
        ring->AddStream(3, {0x10000 + draw / 100, 64});
        ring->Add(Kind::Storage, 1, 0x2000, 128);
        Constants(*ring, 33, static_cast<u8>(draw / 2), 20);
        ring->Post();
    }
    const Counts c = Take(*ring);
    const auto& sent = c.sent.units[Record::Draw];
    const auto& taken = c.taken.units[Record::Draw];
    REQUIRE(sent.records == 1600);
    REQUIRE(taken.records == 1600);
    REQUIRE(sent.timed == 100);
    REQUIRE(taken.timed == 100);
    REQUIRE(sent.checked == 100);
    REQUIRE(taken.checked == 100);
    REQUIRE(sent.inner == 0);
    REQUIRE(c.sent.units[Record::Dispatch].records == 0);
    REQUIRE(c.sent.big == 0);
    REQUIRE(c.sent.landings == 0);
    REQUIRE(c.taken.uniforms == 1600);
    REQUIRE(c.taken.uniform_bytes == 32'000);
    REQUIRE(c.taken.same_bytes == 800 * 20); // every second one is the last one again
    REQUIRE(c.taken.storages == 1600);
    REQUIRE(c.taken.order == 0);
    REQUIRE(c.taken.differ_bytes == 0);
    REQUIRE(c.taken.differ_streams == 0);
}

TEST_CASE("Bind record: only changed streams, all again after a lost record", "[video_core]") {
    const auto ring = std::make_unique<Record::Ring>();
    ring->Start([] {});
    const auto draw = [&ring](u64 address, u32 bytes) {
        ring->Begin(Record::Draw);
        for (u32 i = 0; i < Record::Streams; ++i) {
            ring->AddStream(i, {i == 5 ? address : 0x100, 16});
        }
        Constants(*ring, 0, 1, bytes);
        ring->Post();
        return Take(*ring);
    };
    REQUIRE(draw(1, 16).taken.streams == Record::Streams);
    REQUIRE(draw(1, 16).taken.streams == 0);
    REQUIRE(draw(2, 16).taken.streams == 1);
    const Counts lost = draw(3, static_cast<u32>(Record::SlotBytes));
    REQUIRE(lost.sent.big == 1);
    REQUIRE(lost.sent.units[Record::Draw].records == 0);
    REQUIRE(lost.taken.units[Record::Draw].records == 0);
    // A dispatch in between sends no streams and does not make the lost ones forgotten.
    ring->Begin(Record::Dispatch);
    ring->Post();
    REQUIRE(Take(*ring).taken.streams == 0);
    REQUIRE(draw(3, 16).taken.streams == Record::Streams);
}

TEST_CASE("Bind record: a dispatch is counted and sampled by itself", "[video_core]") {
    const auto ring = std::make_unique<Record::Ring>();
    ring->Start([] {});
    const std::array<u32, 3> values{1, 2, 3};
    const std::array<u8, 40> view{};
    for (u32 i = 0; i < 320; ++i) {
        ring->Begin(Record::Draw);
        ring->AddStream(0, {i, 4});
        ring->Post();
        ring->Begin(Record::Dispatch);
        Constants(*ring, Record::ComputeStage * 32 + 7, 1, 64);
        ring->AddBytes(Kind::Handles, values.data(), sizeof(values));
        ring->AddBytes(Kind::View, view.data(), sizeof(view));
        ring->Post();
    }
    const Counts c = Take(*ring);
    for (size_t unit = 0; unit < Record::Units; ++unit) {
        REQUIRE(c.sent.units[unit].records == 320);
        REQUIRE(c.taken.units[unit].records == 320);
        REQUIRE(c.sent.units[unit].timed == 20);
        REQUIRE(c.taken.units[unit].timed == 20);
        REQUIRE(c.taken.units[unit].checked == 20);
    }
    REQUIRE(c.taken.uniforms == 320);
    REQUIRE(c.taken.handles == 960);
    REQUIRE(c.taken.order == 0);
    REQUIRE(c.taken.differ_bytes == 0);
    REQUIRE(c.taken.differ_streams == 0);
}

TEST_CASE("Bind record: a wait for a report comes before the copy and is counted apart",
          "[video_core]") {
    const auto ring = std::make_unique<Record::Ring>();
    ring->Start([] {});
    u8 memory = 1; // what the report changes
    ring->Begin(Record::Draw); // the first one is a timed one
    ring->AddUniform(
        0, {0x1000, 256}, 8, true,
        [&memory] {
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
            memory = 2;
        },
        [&memory](u8* to) {
            REQUIRE(memory == 2);
            std::memset(to, memory, 8);
        });
    ring->Post();
    const Counts c = Take(*ring);
    const auto& sent = c.sent.units[Record::Draw];
    REQUIRE(sent.timed == 1);
    REQUIRE(sent.inner == 1);
    REQUIRE(c.sent.landings == 1);
    REQUIRE(c.sent.landing_ticks > 0);
    // Building one small record takes far less than the wait: the wait is not in it.
    REQUIRE(sent.build_ticks < c.sent.landing_ticks);
}

TEST_CASE("Bind record: without room GPUBack waits, and nothing is lost", "[video_core]") {
    const auto ring = std::make_unique<Record::Ring>(); // no thread yet
    for (u64 i = 0; i < Record::Slots; ++i) {
        ring->Begin(Record::Draw);
        ring->Post();
    }
    std::thread late{[&ring] {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        ring->Start([] {});
    }};
    ring->Begin(Record::Draw);
    ring->Post();
    late.join();
    const Counts c = Take(*ring);
    REQUIRE(c.sent.full == 1);
    REQUIRE(c.sent.full_ticks > 0);
    REQUIRE(c.sent.units[Record::Draw].records == Record::Slots + 1);
    REQUIRE(c.taken.units[Record::Draw].records == Record::Slots + 1);
    REQUIRE(c.taken.order == 0);
}

TEST_CASE("Bind record: a changed word changes the hash", "[video_core]") {
    std::array<u64, 8> words{};
    const u64 before = Record::Hash(words.data(), sizeof(words));
    for (u64& word : words) {
        word = 1;
        REQUIRE(Record::Hash(words.data(), sizeof(words)) != before);
        word = 0;
    }
    REQUIRE(Record::Hash(words.data(), sizeof(words)) == before);
}

TEST_CASE("Bind record: the line", "[video_core]") {
    Record::Sent sent{};
    sent.units[Record::Draw].records = 7;
    sent.units[Record::Dispatch].records = 8;
    Record::Taken taken{};
    taken.order = 9;
    const std::string line = Record::Describe(sent, taken, 1, 10, 20, 30);
    REQUIRE(line.starts_with("Bind record v2: line=1 ns=10 ticks=20 clock_mt=30 draw.records=7 "));
    REQUIRE(line.find(" dispatch.records=8 ") != std::string::npos);
    REQUIRE(line.ends_with(" order=9"));
}
