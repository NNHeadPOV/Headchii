// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "common/frame_budget.h"
#include "common/headchi_own_waits.h"
#include "video_core/headchi_gap_count.h"

using namespace Headchii::GapCount;

namespace {
bool Has(const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
}
constexpr u64 Ms = 1'000'000;
constexpr std::array<const char*, 2> Sites{"other", "macro dma read"};

/// The ledger's sums over one wait for the front, begun and ended at these times.
void Wait(Ledger& ledger, const FrontClock& front, u64 begin, u64 end, bool asleep) {
    StateTimes before{};
    StateTimes after{};
    const bool first = front.At(begin, before);
    const bool second = front.At(end, after);
    ledger.NoteFront(begin, end, first && second, before, after, asleep);
}
} // Anonymous namespace

TEST_CASE("HeadchiGapCount: only 1 turns it on", "[video_core]") {
    REQUIRE(Parse("1"));
    REQUIRE_FALSE(Parse(nullptr));
    REQUIRE_FALSE(Parse(""));
    REQUIRE_FALSE(Parse("0"));
    REQUIRE_FALSE(Parse("10"));
}

TEST_CASE("HeadchiGapCount: the three parts always add up to the wait", "[video_core]") {
    // begin, ran, done, end
    const auto plain = Split(100, 130, 170, 175);
    REQUIRE(plain.queued == 30);
    REQUIRE(plain.call == 40);
    REQUIRE(plain.back == 5);
    const auto early = Split(100, 90, 120, 125); // begun before the back stood still
    REQUIRE(early.queued == 0);
    REQUIRE(early.call == 20);
    REQUIRE(early.back == 5);
    const auto not_a_call = Split(100, 160, 160, 160); // a drain: all of it queued
    REQUIRE(not_a_call.queued == 60);
    REQUIRE(not_a_call.call == 0);
    REQUIRE(not_a_call.back == 0);
    for (const u64 ran : std::array<u64, 4>{0, 99, 150, 300}) {
        for (const u64 done : std::array<u64, 5>{0, 99, 140, 160, 300}) {
            const auto parts = Split(100, ran, done, 200);
            REQUIRE(parts.queued + parts.call + parts.back == 100);
        }
    }
}

TEST_CASE("HeadchiGapCount: the front's clock counts the state it is in", "[video_core]") {
    FrontClock front;
    StateTimes times{};
    REQUIRE_FALSE(front.At(50, times)); // not started: not split
    REQUIRE(front.Enter(Parsing, 100) == Parsing);
    REQUIRE(front.Enter(Semaphore, 160) == Parsing);
    REQUIRE(front.At(200, times));
    REQUIRE(times[Parsing] == 60);
    REQUIRE(times[Semaphore] == 40); // still open
    REQUIRE(front.Enter(FixedStates + 1, 210) == Semaphore);
    REQUIRE(front.Enter(States + 5, 220) == FixedStates + 1); // out of range counts as parsing
    REQUIRE(front.At(225, times));
    REQUIRE(times[Parsing] == 65);
    REQUIRE(times[Semaphore] == 50);
    REQUIRE(times[FixedStates + 1] == 10);
    REQUIRE(front.At(150, times)); // a time before the last change takes nothing away
    REQUIRE(times[Parsing] == 60);
}

TEST_CASE("HeadchiGapCount: a copy taken while the front writes is whole", "[video_core]") {
    FrontClock front;
    front.Enter(Parsing, 1);
    std::atomic<bool> stop{};
    std::thread writer{[&] {
        u64 now = 1;
        while (!stop.load(std::memory_order_relaxed)) {
            now += 3;
            front.Enter(static_cast<u32>(now % 4), now);
        }
    }};
    u64 last = 0;
    bool grows = true;
    u32 read = 0;
    for (int i = 0; i < 20'000; ++i) {
        StateTimes times{};
        if (!front.At(0, times)) {
            continue;
        }
        ++read;
        u64 sum = 0;
        for (const u64 time : times) {
            sum += time;
        }
        // Every step is 3 long: a torn copy would miss a part of one.
        grows = grows && sum >= last && sum % 3 == 0;
        last = sum;
    }
    stop.store(true);
    writer.join();
    REQUIRE(grows);
    REQUIRE(read != 0);
}

TEST_CASE("HeadchiGapCount: the states of a wait for the front add up to it", "[video_core]") {
    FrontClock front;
    const auto ledger = std::make_unique<Ledger>();
    Wait(*ledger, front, 10, 30, false); // no front yet: not split
    REQUIRE(ledger->UnsplitNs() == 20);
    front.Enter(Parsing, 100);
    StateTimes before{};
    StateTimes after{};
    const bool first = front.At(120, before);
    front.Enter(Semaphore, 150);
    front.Enter(Parsing, 190);
    const bool second = front.At(200, after);
    ledger->NoteFront(120, 200, first && second, before, after, true);
    REQUIRE(ledger->StateNs(Parsing) == 40);
    REQUIRE(ledger->StateNs(Semaphore) == 40);
    REQUIRE(ledger->FrontNs() == 100);
    REQUIRE(ledger->UnsplitNs() + ledger->StateNs(Parsing) + ledger->StateNs(Semaphore) ==
            ledger->FrontNs());
}

TEST_CASE("HeadchiGapCount: what a caller could win ends at the next wait", "[video_core]") {
    const auto ledger = std::make_unique<Ledger>();
    const char* const a = "A";
    const char* const b = "B";
    const char* const op = "op";
    // A waits 100, 30 of work, B waits 50, 80 of work, A waits 10, then the front is dry.
    ledger->NoteRender(a, op, 1000, 1100, Split(1000, 1060, 1090, 1100));
    ledger->NoteRender(b, op, 1130, 1180, Split(1130, 1130, 1180, 1180));
    ledger->NoteRender(a, op, 1260, 1270, Split(1260, 1260, 1270, 1270));
    ledger->NoteFront(1300, 1310, false, {}, {}, false);
    ledger->NoteFront(1320, 1330, false, {}, {}, false); // counts for no caller again
    const Row& first = ledger->AllRows()[0];
    const Row& second = ledger->AllRows()[1];
    REQUIRE(first.site == a);
    REQUIRE(first.count == 2);
    REQUIRE(first.parts.queued == 60);
    REQUIRE(first.parts.call == 40);
    REQUIRE(first.parts.back == 10);
    REQUIRE(first.room == 30);     // no more than the work that could move
    REQUIRE(first.room_dry == 10); // the front's work ran out next
    REQUIRE(second.room == 50);    // no more than the wait
    REQUIRE(second.room_dry == 0);
    REQUIRE(ledger->RenderNs() == 160);
    // A long wait, little work, then the front is dry: only that work could move.
    ledger->NoteRender(b, op, 2000, 2500, Split(2000, 2400, 2490, 2500));
    ledger->NoteFront(2510, 2600, false, {}, {}, false);
    REQUIRE(second.room_dry == 10);
    REQUIRE(second.room == 50);
}

TEST_CASE("HeadchiGapCount: an idle front names who still had work", "[video_core]") {
    // state, published, back, played
    REQUIRE(IdleState(Semaphore, 90, 90, 90) == Semaphore);
    REQUIRE(IdleState(Semaphore, 90, 70, 60) == SemaphoreBack);
    REQUIRE(IdleState(Semaphore, 90, 90, 60) == SemaphoreRender);
    REQUIRE(IdleState(Empty, 90, 90, 90) == Empty);
    REQUIRE(IdleState(Empty, 90, 70, 60) == EmptyBack);
    REQUIRE(IdleState(Empty, 90, 90, 60) == EmptyRender);
    REQUIRE(std::string{state_names[EmptyBack]} == "without commands with Back at work");
    REQUIRE(std::string{state_names[SemaphoreRender]} == "at a semaphore with Render behind");
}

TEST_CASE("HeadchiGapCount: callers past the table are still in the sum", "[video_core]") {
    const auto ledger = std::make_unique<Ledger>();
    static constexpr std::array<char, Ledger::Rows + 9> names{};
    u64 at = 1000;
    for (const char& name : names) {
        ledger->NoteRender(&name, "op", at, at + 10, Split(at, at, at + 10, at + 10));
        at += 20;
    }
    REQUIRE(ledger->RenderNs() == names.size() * 10);
    REQUIRE(ledger->AllRows()[Ledger::Rows].count == 9);
    ledger->Clear();
    REQUIRE(ledger->RenderNs() == 0);
    REQUIRE(ledger->FrontNs() == 0);
}

TEST_CASE("HeadchiGapCount: the line says whether it agrees with the overlay", "[video_core]") {
    REQUIRE(Agrees(0.81, 0.83, 0.83)); // 0.03
    REQUIRE_FALSE(Agrees(0.79, 0.83, 0.83));
    REQUIRE(Agrees(2.05, 2.0, 2.0)); // 3 %
    REQUIRE_FALSE(Agrees(2.07, 2.0, 2.0));
    REQUIRE(Agrees(1.04, 0.98, 1.04)); // the card's share is ours too
    const auto ledger = std::make_unique<Ledger>();
    FrontClock front;
    front.Enter(FixedStates + 1, 1);
    Wait(*ledger, front, 10 * Ms, 18 * Ms, false);
    ledger->NoteRender("TickFrame", "frame end", 20 * Ms, 30 * Ms,
                       Split(20 * Ms, 26 * Ms, 29 * Ms, 30 * Ms));
    Overlay overlay{.known = true, .frames = 10, .front = 8 * Ms, .render = 9 * Ms, .card = 1 * Ms};
    auto text = ledger->Text(overlay, 100 * Ms, Sites);
    CAPTURE(text[0], text[1], text[2]);
    REQUIRE(Has(text[0], "ms a frame (10 frames of 10.000 ms): 0.800 in 0.1 waits"));
    REQUIRE(Has(text[0], "waiting itself (macro dma read) 0.800, not split 0.000"));
    REQUIRE(Has(text[1], ": 1.000 in 0.1 waits = 0.600 + 0.300 + 0.100; TickFrame (frame end) "
                         "0.10 waits 1.000 = 0.600 + 0.300 + 0.100, room 0.000 + 0.000"));
    REQUIRE(Has(text[2], "Front 0.800, overlay 0.800, agrees; Render 1.000, overlay 0.900 to "
                         "1.000 with the card's share, agrees"));
    REQUIRE_FALSE(Has(text[2], "DIFFERS"));
    overlay.front = 9 * Ms;
    overlay.card = 0;
    text = ledger->Text(overlay, 100 * Ms, Sites);
    REQUIRE(Has(text[2], "Front 0.800, overlay 0.900, DIFFERS"));
    REQUIRE(Has(text[2], "Render 1.000, overlay 0.900 to 0.900 with the card's share, DIFFERS"));
    text = ledger->Text({}, 100 * Ms, Sites);
    REQUIRE(Has(text[0], "ms a second"));
    REQUIRE(Has(text[2], "not compared"));
}

TEST_CASE("HeadchiGapCount: the overlay's own sums can be read by their thread", "[video_core]") {
    using namespace Common::FrameBudget;
    OwnWaits waits{};
    bool unknown = true;
    bool inside = true;
    bool after = false;
    u64 booked = 0;
    u64 passed = 0;
    std::thread{[&] {
        unknown = ReadOwnWaits(waits); // not a thread the overlay follows
        RegisterThread("GPUBack");
        OwnWaits first{};
        after = ReadOwnWaits(first);
        SetWanted(true);
        {
            const WaitScope wait{Stage::Front};
            inside = ReadOwnWaits(waits);
            std::this_thread::yield();
        }
        SetWanted(false);
        after = ReadOwnWaits(waits) && after;
        booked = waits.waited[static_cast<size_t>(Stage::Front)] -
                 first.waited[static_cast<size_t>(Stage::Front)];
        passed = waits.ticks - first.ticks;
    }}.join();
    REQUIRE_FALSE(unknown);
    REQUIRE_FALSE(inside);
    REQUIRE(after);
    REQUIRE(booked != 0);
    REQUIRE(booked <= passed);
}
