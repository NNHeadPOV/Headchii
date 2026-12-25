// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>
#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "yuzu/configuration/own_value.h"

namespace {

/// Puts the setting and the page's mode back.
class RestoreSettings {
public:
    ~RestoreSettings() {
        auto& device = Settings::values.audio_output_device_id;
        device.SetGlobal(true);
        device.SetValue(previous);
        Settings::SetConfiguringGlobal(was_global);
    }

private:
    const std::string previous = Settings::values.audio_output_device_id.GetValue(true);
    const bool was_global = Settings::IsConfiguringGlobal();
};

} // Anonymous namespace

// Only the function that ConfigureAudio saves its values with. This program has no Qt windows: that
// the page calls it, and what its buttons do, has to be tried in the build.
TEST_CASE("SaveOwnValue leaves the global value of a game without its own alone", "[yuzu]") {
    const RestoreSettings restore;
    auto& device = Settings::values.audio_output_device_id;
    const std::string unplugged = "Unplugged headset";
    device.SetGlobal(true);

    Settings::SetConfiguringGlobal(true);
    ConfigurationShared::SaveOwnValue(device, unplugged);
    REQUIRE(device.GetValue(true) == unplugged);

    // What the page of a game that uses the global device can show while that is unplugged
    Settings::SetConfiguringGlobal(false);
    ConfigurationShared::SaveOwnValue(device, std::string{"auto"});
    CHECK(device.UsingGlobal());
    CHECK(device.GetValue(true) == unplugged);

    // The game gets a device of its own: that is saved, and the global one stays.
    device.SetGlobal(false);
    ConfigurationShared::SaveOwnValue(device, std::string{"Speakers"});
    CHECK(device.GetValue() == "Speakers");
    CHECK(device.GetValue(true) == unplugged);

    // Back to the global one.
    device.SetGlobal(true);
    CHECK(device.GetValue() == unplugged);
}
