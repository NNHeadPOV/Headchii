// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/headchi_back_delay.h"

namespace {
namespace Delay = Headchii::BackDelay;

/// A clock that moves 100 ns each time it is read.
struct DelayClock {
    u64 at{1'000'000};
    u64 reads{};
    u64 operator()() {
        ++reads;
        return at += 100;
    }
};

/// Sets the switch for one test, as if it had been read at the start.
struct DelaySwitch {
    explicit DelaySwitch(u32 ns) : before{Delay::Detail::g_word.load()} {
        Delay::Detail::g_word.store(ns + 1);
        Delay::g_meter = {};
        Delay::g_since = 0;
        Delay::g_elsewhere.store(0);
    }
    ~DelaySwitch() {
        Delay::Detail::g_word.store(before);
        Delay::g_meter = {};
        Delay::g_since = 0;
        Delay::g_elsewhere.store(0);
    }
    u32 before;
};
} // namespace

TEST_CASE("HeadchiBackDelay: only whole numbers up to the limit switch it on", "[common]") {
    REQUIRE(Delay::Parse(nullptr) == 0);
    REQUIRE(Delay::Parse("") == 0);
    REQUIRE(Delay::Parse("0") == 0);
    REQUIRE(Delay::Parse("200") == 200);
    REQUIRE(Delay::Parse("5000") == 5000);
    REQUIRE(Delay::Parse("5001") == 0);
    REQUIRE(Delay::Parse("99999999999999999999") == 0);
    REQUIRE(Delay::Parse("-200") == 0);
    REQUIRE(Delay::Parse("200us") == 0);
    REQUIRE(Delay::Parse(" 200") == 0);
}

TEST_CASE("HeadchiBackDelay: every unit owes once and the debt is paid in long waits", "[common]") {
    Delay::Meter meter;
    DelayClock clock;
    u64 waits = 0;
    for (int i = 0; i < 1000; ++i) {
        waits += meter.Unit(i % 10 == 0, 200, clock) ? 1 : 0;
    }
    const Delay::Totals t = meter.Take();
    REQUIRE(t.draws == 900);
    REQUIRE(t.dispatches == 100);
    REQUIRE(waits == 100); // ten units of 200 ns are one wait of 2 us
    REQUIRE(t.waits == waits);
    REQUIRE(t.asked_ns == 1000 * 200);
    REQUIRE(t.waited_ns == t.asked_ns); // this clock hits every wait exactly
    REQUIRE(t.longest_ns == Delay::MinWaitNs);
    REQUIRE(meter.Owed() == 0);
}

TEST_CASE("HeadchiBackDelay: a debt under the shortest wait reads no clock and is kept",
          "[common]") {
    Delay::Meter meter;
    DelayClock clock;
    for (int i = 0; i < 9; ++i) {
        REQUIRE_FALSE(meter.Unit(false, 200, clock));
    }
    REQUIRE(clock.reads == 0);
    REQUIRE(meter.Owed() == 1800);
    REQUIRE(meter.Take().waited_ns == 0);
    REQUIRE(meter.Unit(false, 200, clock));
    REQUIRE(meter.Last() == clock.at);
    REQUIRE(meter.Take().asked_ns == 2000);
}

TEST_CASE("HeadchiBackDelay: a wait that overshoots shows in waited, not in asked", "[common]") {
    Delay::Meter meter;
    u64 at = 0;
    REQUIRE(meter.Unit(false, 2500, [&at] { return at += 2000; }));
    const Delay::Totals t = meter.Take();
    REQUIRE(t.asked_ns == 2500);
    REQUIRE(t.waited_ns == 4000);
    REQUIRE(t.longest_ns == 4000);
}

TEST_CASE("HeadchiBackDelay: off, nothing is counted on any thread", "[common]") {
    const DelaySwitch off{0};
    Delay::Unit(false, true);
    Delay::Unit(true, false);
    REQUIRE(Delay::g_meter.Take().draws == 0);
    REQUIRE(Delay::g_meter.Owed() == 0);
    REQUIRE(Delay::g_elsewhere.load() == 0);
}

TEST_CASE("HeadchiBackDelay: the same packet seen on a second thread does not wait again",
          "[common]") {
    const DelaySwitch on{1000};
    // The first wait starts the first window: its counts are dropped.
    Delay::Unit(false, true);
    Delay::Unit(false, true);
    REQUIRE(Delay::g_since != 0);
    for (int i = 0; i < 10; ++i) {
        Delay::Unit(true, true);
    }
    std::thread other{[] {
        for (int i = 0; i < 10; ++i) {
            Delay::Unit(true, false); // the render thread plays the same ten
        }
    }};
    other.join();
    const Delay::Totals t = Delay::g_meter.Take();
    REQUIRE(t.dispatches == 10);
    REQUIRE(t.asked_ns == 10 * 1000);
    REQUIRE(t.waited_ns >= t.asked_ns);
    REQUIRE(Delay::g_elsewhere.load() == 10);
}

TEST_CASE("HeadchiBackDelay: the line the slowing test reads", "[common]") {
    const Delay::Totals t{.draws = 1'029'000,
                          .dispatches = 96'500,
                          .asked_ns = 225'100'000,
                          .waited_ns = 228'000'000,
                          .waits = 112'550,
                          .longest_ns = 12'340};
    REQUIRE(Delay::Describe(t, 200, 5.0, 3) ==
            "Back delay (HEADCHI_DELAY_BACK_NS=200) 5.0 s: draws 205800/s, dispatches 19300/s, "
            "asked 45.020 ms/s, waited 45.600 ms/s on GPUBack in 22510 waits/s, longest 12.3 us; "
            "calls on another thread 3 (none waited, must be 0)");
}
