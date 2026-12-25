// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "common/settings_input.h"
#include "yuzu/configuration/vibration_strengths.h"

namespace {

using ConfigurationShared::ApplyVibration;
using Choices = std::vector<ConfigurationShared::VibrationChoice>;
using Players = std::array<Settings::PlayerInput, 10>;
using PlayersSetting = Settings::InputSetting<Players>;

void Fill(Players& players, int strength) {
    for (auto& player : players) {
        player.vibration_enabled = true;
        player.vibration_strength = strength;
    }
}

} // Anonymous namespace

TEST_CASE("A vibration change made during a game is felt and kept",
          "[yuzu][vibration_strengths]") {
    PlayersSetting setting;
    Fill(setting.GetValue(true), 100);
    setting.SetGlobal(false); // the game was started with settings of its own
    Fill(setting.GetValue(), 100);

    ApplyVibration(setting, Choices{{true, 100}, {true, 100}}, Choices{{true, 40}, {false, 100}});
    CHECK(setting.GetValue()[0].vibration_strength == 40);
    CHECK_FALSE(setting.GetValue()[1].vibration_enabled);

    // Saving the settings points the setting back at the global players and writes those.
    setting.SetGlobal(true);
    CHECK(setting.GetValue()[0].vibration_enabled);
    CHECK(setting.GetValue()[0].vibration_strength == 40);
    CHECK_FALSE(setting.GetValue()[1].vibration_enabled);
    CHECK(setting.GetValue()[1].vibration_strength == 100);
}

TEST_CASE("Players whose vibration was not changed stay as they are",
          "[yuzu][vibration_strengths]") {
    PlayersSetting setting;
    Fill(setting.GetValue(true), 60);
    setting.SetGlobal(false);
    Fill(setting.GetValue(), 100);

    ApplyVibration(setting, Choices{{true, 100}, {true, 100}}, Choices{{true, 100}, {true, 30}});
    CHECK(setting.GetValue()[0].vibration_strength == 100);
    CHECK(setting.GetValue(true)[0].vibration_strength == 60);
    CHECK(setting.GetValue()[1].vibration_strength == 30);
    CHECK(setting.GetValue(true)[1].vibration_strength == 30);
    CHECK(setting.GetValue(true)[2].vibration_strength == 60); // no row for this one
}

TEST_CASE("A vibration change without a game is kept", "[yuzu][vibration_strengths]") {
    PlayersSetting setting;
    Fill(setting.GetValue(), 100);
    ApplyVibration(setting, Choices{{true, 100}}, Choices{{true, 70}});
    CHECK(setting.GetValue()[0].vibration_strength == 70);
}
