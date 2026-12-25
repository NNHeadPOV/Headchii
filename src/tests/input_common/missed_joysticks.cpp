// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <set>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "input_common/helpers/missed_joysticks.h"

using InputCommon::MissedJoysticks;

namespace {

using Ids = std::vector<u32>;

/// What the driver has open.
struct Driver {
    std::set<u32> open;
    bool operator()(u32 id) const {
        return open.contains(id);
    }
};

} // namespace

TEST_CASE("A listed controller that is not open is opened once", "[input_common][sdl]") {
    MissedJoysticks missed;
    Driver driver{{1}};
    CHECK(missed.Next(Ids{1}, driver).empty());
    CHECK(missed.Next(Ids{1, 2}, driver) == Ids{2});
    driver.open.insert(2);
    CHECK(missed.Next(Ids{1, 2}, driver).empty());
}

TEST_CASE("A controller whose opening fails is tried again, but not for ever",
          "[input_common][sdl]") {
    MissedJoysticks missed;
    const Driver driver{};
    for (u32 i = 0; i < MissedJoysticks::MaxTries; ++i) {
        CHECK(missed.Next(Ids{7}, driver) == Ids{7});
    }
    CHECK(missed.Next(Ids{7}, driver).empty());
    CHECK(missed.Next(Ids{7, 8}, driver) == Ids{8}); // another one is not held back by it
    // Unplugged and connected again.
    CHECK(missed.Next(Ids{}, driver).empty());
    CHECK(missed.Next(Ids{7}, driver) == Ids{7});
}

TEST_CASE("A controller another driver has is left alone while it is connected",
          "[input_common][sdl]") {
    MissedJoysticks missed;
    const Driver driver{};
    CHECK(missed.Next(Ids{3}, driver) == Ids{3});
    missed.LeaveAlone(3);
    CHECK(missed.Next(Ids{3}, driver).empty());
    CHECK(missed.Next(Ids{}, driver).empty());
    CHECK(missed.Next(Ids{3}, driver) == Ids{3});
}
