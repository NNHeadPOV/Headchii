// SPDX-FileCopyrightText: Copyright 2026 Headchii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The present numbers, their times and their session, and what an input step refuses (from Lichii
// #3882).

#include <atomic>
#include <stdexcept>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/debugger/nx2_debug_tools.h"

namespace {

using Core::Nx2Debug::ReadFrameHistory;
using nlohmann::json;

void ClearPresents() {
    Core::ResetGuestPresents();
    for (auto& timestamp : Core::g_nx2_present_times_ns) {
        timestamp.store(0);
    }
}

} // Anonymous namespace

TEST_CASE("A new game session starts the present history over", "[core][nx2_debug_server]") {
    SCOPE_EXIT {
        ClearPresents();
    };
    ClearPresents();
    for (int present = 0; present < 3; ++present) {
        Core::RecordGuestPresent();
    }
    const json old = ReadFrameHistory(json::object());
    const u64 session = old["session"].get<u64>();
    REQUIRE(old["presents"] == 3);
    REQUIRE(old["frames"] == 2);
    REQUIRE(ReadFrameHistory(json{{"session", session}}) == old);

    Core::ResetGuestPresents();
    // The old times are still in the ring, but no present of the new session has them.
    const json empty = ReadFrameHistory(json::object());
    REQUIRE(empty["presents"] == 0);
    REQUIRE(empty["frames"] == 0);
    Core::RecordGuestPresent();
    REQUIRE(ReadFrameHistory(json::object())["frames"] == 0);
    Core::RecordGuestPresent();
    const json fresh = ReadFrameHistory(json::object());
    REQUIRE(fresh["session"].get<u64>() > session);
    REQUIRE(fresh["last_present"] == 2);
    REQUIRE(fresh["frames"] == 1);
    REQUIRE(fresh["truncated"] == false);
    REQUIRE_THROWS_AS(ReadFrameHistory(json{{"session", session}}), std::runtime_error);
}

TEST_CASE("Presents from two threads keep a complete history", "[core][nx2_debug_server]") {
    SCOPE_EXIT {
        ClearPresents();
    };
    ClearPresents();
    const auto present = [] {
        for (int i = 0; i < 2000; ++i) {
            Core::RecordGuestPresent();
        }
    };
    std::thread other{present};
    present();
    other.join();
    // One time out of order would drop every interval after it.
    const json history = ReadFrameHistory(json{{"first_present", 1U}, {"last_present", 4000U}});
    REQUIRE(history["frames"] == 3999);
    REQUIRE(history["intervals_ms"].size() == 3999);
    REQUIRE(history["truncated"] == false);
}

TEST_CASE("A timed replay's presents are those from its start up to its end",
          "[core][nx2_debug_server]") {
    auto& count = Core::g_nx2_present_count;
    auto& ring = Core::g_nx2_present_times_ns;
    SCOPE_EXIT {
        ClearPresents();
    };
    ClearPresents();
    const auto before = [](u64 time_ns) { return Core::ReadGuestPresents(time_ns).count; };
    REQUIRE(before(1'000) == 0);
    ring[1] = 1'000;
    ring[2] = 2'000;
    ring[3] = 3'000;
    count = 3;
    REQUIRE(Core::ReadGuestPresents().count == 3);
    // A timed replay reports before(start) + 1 to before(end). From 1000 to 3000: presents 1 and 2,
    // as the input is held at its start and no longer at its end.
    REQUIRE(before(1'000) + 1 == 1);
    REQUIRE(before(3'000) == 2);
    // From 2001 to 2999: none, so the last is one below the first.
    REQUIRE(before(2'001) + 1 == 3);
    REQUIRE(before(2'999) == 2);
    // A ring that is exactly full still has every present of the session. One more present and the
    // first one is gone.
    for (u64 present = 1; present <= ring.size(); ++present) {
        ring[present % ring.size()] = present * 1'000;
    }
    count = ring.size();
    REQUIRE(before(1'000) == 0);
    REQUIRE(before(1'001) == 1);
    ring[1] = (ring.size() + 1) * 1'000;
    count = ring.size() + 1;
    REQUIRE(before(2'001) == 2);
    REQUIRE_THROWS_AS(before(2'000), std::runtime_error);
    // The end is found after the ring was filled again, as long as it is still in there.
    for (u64 present = 1; present <= 5000; ++present) {
        ring[present % ring.size()] = present * 1'000;
    }
    count = 5000;
    REQUIRE(before(4'000'000) == 3999);
    REQUIRE(before((5000 - ring.size() + 1) * 1'000 + 1) == 5000 - ring.size() + 1);
    REQUIRE_THROWS_AS(before(1'000), std::runtime_error);
}

TEST_CASE("Input steps refuse buttons that are not an array", "[core][nx2_debug_server]") {
    using Core::Nx2Debug::ParseInputStep;
    REQUIRE_NOTHROW(ParseInputStep(json{{"frames", 1}}));
    REQUIRE_NOTHROW(ParseInputStep(json{{"frames", 1}, {"buttons", json::array({"A"})}}));
    for (const json& bad : {json{{"frames", 1}, {"buttons", "A"}},
                            json{{"frames", 1}, {"buttons", json::object({{"first", "A"}})}}}) {
        CAPTURE(bad.dump());
        REQUIRE_THROWS(ParseInputStep(bad));
    }
}
