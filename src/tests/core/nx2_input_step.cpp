// SPDX-FileCopyrightText: Copyright 2026 Headchii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "core/debugger/nx2_debug_tools.h"

TEST_CASE("An input step with null buttons presses none", "[core][nx2_debug_server]") {
    const auto step = Core::Nx2Debug::ParseInputStep(
        nlohmann::json{{"frames", 2}, {"buttons", nullptr}});
    REQUIRE(step.frames == 2);
    REQUIRE(step.input.buttons == Core::HID::NpadButton::None);
}
