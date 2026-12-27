// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings_input.h"
#include "hid_core/frontend/emulated_controller.h"
#include "input_common/drivers/keyboard.h"
#include "input_common/main.h"

TEST_CASE("The keyboard knows which keys a controller uses", "[input_common]") {
    constexpr int Escape = 0x01000000;
    constexpr int Other = 'C';
    constexpr auto Plus = Settings::NativeButton::Plus;
    constexpr auto LStick = Settings::NativeAnalog::LStick;

    InputCommon::InputSubsystem input;
    input.Initialize();
    SCOPE_EXIT {
        input.Shutdown();
    };
    const auto& keyboard = *input.GetKeyboard();
    Core::HID::EmulatedController controller(Core::HID::NpadIdType::Player1);
    const Common::ParamPackage escape{InputCommon::GenerateKeyboardParam(Escape)};
    const Common::ParamPackage other{InputCommon::GenerateKeyboardParam(Other)};

    controller.SetButtonParam(Plus, other);
    REQUIRE(keyboard.IsKeyBound(Other));
    REQUIRE_FALSE(keyboard.IsKeyBound(Escape));

    controller.SetButtonParam(Plus, escape);
    REQUIRE(keyboard.IsKeyBound(Escape));
    REQUIRE_FALSE(keyboard.IsKeyBound(Other));

    auto second = other;
    second.Set("alt", escape.Serialize());
    controller.SetButtonParam(Plus, second);
    REQUIRE(keyboard.IsKeyBound(Escape));

    controller.SetButtonParam(Plus, {});
    REQUIRE_FALSE(keyboard.IsKeyBound(Escape));

    Common::ParamPackage stick{{"engine", "analog_from_button"}};
    stick.Set("modifier", escape.Serialize());
    controller.SetStickParam(LStick, stick);
    REQUIRE(keyboard.IsKeyBound(Escape));
    controller.SetStickParam(LStick, {});
    REQUIRE_FALSE(keyboard.IsKeyBound(Escape));
}

TEST_CASE("Inverting a button without a key doesn't hold it down", "[input_common]") {
    InputCommon::InputSubsystem input;
    input.Initialize();
    SCOPE_EXIT {
        input.Shutdown();
    };
    Core::HID::EmulatedController controller(Core::HID::NpadIdType::Player1);
    const auto is_held = [&](int key) {
        Common::ParamPackage inverted{InputCommon::GenerateKeyboardParam(key)};
        inverted.Set("inverted", true);
        controller.SetButtonParam(Settings::NativeButton::Home, inverted);
        return controller.GetHomeButtons().home != 0;
    };
    REQUIRE_FALSE(is_held(0));
    REQUIRE(is_held('H'));
}
