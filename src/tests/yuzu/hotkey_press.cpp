// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "yuzu/hotkey_press.h"

TEST_CASE("A held controller hotkey fires once", "[yuzu]") {
    HotkeyPress press;
    CHECK_FALSE(press.Update(false));
    CHECK(press.Update(true));
    // Every other button that changes sends another update while the hotkey stays held.
    for (int i = 0; i < 10; ++i) {
        CHECK_FALSE(press.Update(true));
    }
    CHECK_FALSE(press.Update(false));
    CHECK(press.Update(true));
}

TEST_CASE("Every press of a hotkey's last button counts", "[yuzu]") {
    // Volume up: the first button stays held, the second one is pressed again and again.
    HotkeyPress press;
    for (int i = 0; i < 3; ++i) {
        CHECK(press.Update(true));
        CHECK_FALSE(press.Update(true));
        CHECK_FALSE(press.Update(false));
        CHECK_FALSE(press.Update(false));
    }
}
