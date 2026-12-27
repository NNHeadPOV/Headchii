// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <mutex>

#include <catch2/catch_test_macros.hpp>

#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings_input.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/shared_memory_format.h"
#include "hid_core/resources/system_buttons/capture_button.h"
#include "input_common/drivers/keyboard.h"
#include "input_common/main.h"
#include "tests/core/system_test_context.h"

TEST_CASE("The Capture button's state follows Capture and not Home", "[hid]") {
    using namespace Service::HID;

    InputCommon::InputSubsystem input;
    input.Initialize();
    SCOPE_EXIT {
        input.Shutdown();
    };
    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    auto& controller = *system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
    controller.SetButtonParam(Settings::NativeButton::Home,
                              Common::ParamPackage{InputCommon::GenerateKeyboardParam('H')});
    controller.SetButtonParam(Settings::NativeButton::Screenshot,
                              Common::ParamPackage{InputCommon::GenerateKeyboardParam('P')});

    constexpr u64 aruid = 1;
    auto applets = std::make_shared<AppletResource>(system);
    std::recursive_mutex shared_mutex;
    REQUIRE(applets->RegisterAppletResourceUserId(aruid, true).IsSuccess());
    REQUIRE(applets->CreateAppletResource(aruid).IsSuccess());
    SharedMemoryFormat* shared{};
    REQUIRE(applets->GetSharedMemoryFormat(&shared, aruid).IsSuccess());
    CaptureButton capture{system.HIDCore()};
    capture.SetAppletResource(applets, &shared_mutex);
    REQUIRE(capture.Activate().IsSuccess());

    const auto is_pressed = [&] {
        capture.OnUpdate(system.CoreTiming());
        return shared->capture_button.capture_lifo.ReadCurrentEntry().state.buttons.capture != 0;
    };
    auto& keyboard = *input.GetKeyboard();
    keyboard.PressKey('H');
    CHECK_FALSE(is_pressed());
    keyboard.ReleaseKey('H');
    keyboard.PressKey('P');
    CHECK(is_pressed());
}
