// SPDX-FileCopyrightText: Copyright 2026 Headchii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <mutex>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/kernel_helpers.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_util.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/npad/npad.h"
#include "hid_core/resources/shared_memory_format.h"
#include "tests/core/system_test_context.h"

// Two programs listen to the pads. The first does not take a Pro Controller, so for it the pad
// never was connected: before Lichii #2931 the update stopped there and the second program kept
// the pad after it was gone.
TEST_CASE("A pad that goes away is gone for every program", "[hid][npad]") {
    using namespace Service::HID;
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleIndex;
    using Core::HID::NpadStyleSet;

    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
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

    constexpr u64 first = 1;
    constexpr u64 second = 2;
    constexpr auto player = NpadIdType::Player1;
    Service::KernelHelpers::ServiceContext service_context{system, "npad-test"};
    auto applet_resource = std::make_shared<AppletResource>(system);
    std::recursive_mutex shared_mutex;
    NPad npad{system.HIDCore(), service_context};
    npad.SetNpadExternals(applet_resource, &shared_mutex, std::make_shared<HandheldConfig>(),
                          nullptr, nullptr, nullptr);
    for (const u64 aruid : {first, second}) {
        REQUIRE(applet_resource->RegisterAppletResourceUserId(aruid, true).IsSuccess());
        REQUIRE(applet_resource->CreateAppletResource(aruid).IsSuccess());
        REQUIRE(npad.RegisterAppletResourceUserId(aruid).IsSuccess());
        REQUIRE(npad.ActivateNpadResource(aruid).IsSuccess());
        REQUIRE(npad.Activate(aruid).IsSuccess());
    }
    // The pads themselves take the styles of the last call.
    REQUIRE(npad.SetSupportedNpadStyleSet(kernel, first, NpadStyleSet::JoyDual).IsSuccess());
    REQUIRE(npad.SetSupportedNpadStyleSet(kernel, second, NpadStyleSet::Fullkey).IsSuccess());

    const auto style_of = [&](u64 aruid) {
        SharedMemoryFormat* shared_memory{};
        REQUIRE(applet_resource->GetSharedMemoryFormat(&shared_memory, aruid).IsSuccess());
        REQUIRE(shared_memory != nullptr);
        return shared_memory->npad.npad_entry[NpadIdTypeToIndex(player)]
            .internal_state.style_tag.raw;
    };

    auto* const pad = system.HIDCore().GetEmulatedController(player);
    pad->SetNpadStyleIndex(NpadStyleIndex::Fullkey);
    pad->Connect();
    REQUIRE(pad->IsConnected());
    REQUIRE(style_of(first) == NpadStyleSet::None);
    REQUIRE(style_of(second) == NpadStyleSet::Fullkey);

    pad->Disconnect();
    REQUIRE_FALSE(pad->IsConnected());
    CHECK(style_of(first) == NpadStyleSet::None);
    CHECK(style_of(second) == NpadStyleSet::None);
}
