// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <mutex>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/applets/controller.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/service/am/frontend/applet_controller.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/memory.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/frontend/emulated_devices.h"
#include "hid_core/hid_core.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/mouse/jcms.h"
#include "hid_core/resources/mouse/nmouse.h"
#include "hid_core/resources/npad/npad.h"
#include "hid_core/resources/shared_memory_format.h"
#include "hid_core/resources/six_axis/six_axis.h"
#include "input_common/drivers/mouse.h"
#include "input_common/main.h"
#include "tests/core/system_test_context.h"

namespace {
class Window final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

Core::Frontend::ControllerParameters Request(u32 styles) {
    using namespace Service::AM::Frontend;
    return ConvertToFrontendParameters({.arg_private_size = 0x14,
                                        .arg_size = 0x430,
                                        .style_set = static_cast<Core::HID::NpadStyleSet>(styles),
                                        .joy_hold_type = 1},
                                       {.player_count_min = 1,
                                        .player_count_max = 1,
                                        .enable_take_over_connection = true,
                                        .enable_permit_joy_dual = true},
                                       false, {}, {});
}
} // namespace

TEST_CASE("Single Joy-Con 2 requests admit only the requested sides", "[hid][applet]") {
    for (const u32 mask : {0x2000u, 0x4000u, 0x6000u, 0x8000u, 0u}) {
        CAPTURE(mask);
        const auto request = Request(mask);
        CHECK(request.allow_left_joycon == ((mask & 0x2000) != 0));
        CHECK(request.allow_right_joycon == ((mask & 0x4000) != 0));
        CHECK_FALSE(request.AllowsJoyDual());
        CHECK_FALSE(request.allow_pro_controller);
    }
}

TEST_CASE("Single Joy-Con 2 input reaches only its own guest rings", "[hid][npad][jcms][nmouse]") {
    using namespace Service::HID;
    using Core::HID::NpadButton;
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleIndex;
    using Core::HID::NpadStyleSet;
    using InputCommon::MouseButton;

    ScopedSystemTestContext environment;
    InputCommon::InputSubsystem input;
    input.Initialize();
    SCOPE_EXIT {
        input.Shutdown();
    };
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT {
        Settings::values.renderer_backend.SetValue(backend);
    };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Window window;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
    SCOPE_EXIT {
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    auto* process = Kernel::KProcess::Create(kernel);
    REQUIRE(process);
    REQUIRE(process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    SCOPE_EXIT {
        process->Close(kernel);
    };
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, process).IsSuccess());
    kernel.SetCurrentEmuThread(&client);
    SCOPE_EXIT {
        kernel.SetCurrentEmuThread(&bootstrap);
        process->UnregisterThread(kernel, &client);
        process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };
    Kernel::KProcessAddress heap{};
    REQUIRE(process->GetPageTable().SetMaxHeapSize(0x200000).IsSuccess());
    REQUIRE(process->GetPageTable().SetHeapSize(&heap, 0x200000).IsSuccess());
    const auto transfer = [&](u64 address, u64 size) {
        auto* object = Kernel::KTransferMemory::Create(kernel);
        REQUIRE(object);
        REQUIRE(object->Initialize(kernel, address, size, Kernel::Svc::MemoryPermission::None)
                    .IsSuccess());
        Kernel::KTransferMemory::Register(kernel, object);
        return object;
    };
    const u64 sensor_base = GetInteger(heap);
    const u64 pointer_base = sensor_base + JcmsTransferMemorySize;
    auto* sensor = transfer(sensor_base, JcmsTransferMemorySize);
    SCOPE_EXIT {
        sensor->Close(kernel);
    };
    auto* pointer = transfer(pointer_base, 0x9000);
    SCOPE_EXIT {
        pointer->Close(kernel);
    };
    const auto aruid = process->GetProcessId();
    auto& hid = system.HIDCore();
    hid.GetEmulatedDevices()->ReloadFromSettings();
    Service::KernelHelpers::ServiceContext context{system, "single-joycon2"};
    auto applets = std::make_shared<AppletResource>(system);
    std::recursive_mutex mutex;
    auto nmouse = std::make_shared<Nmouse>(hid);
    auto jcms = std::make_shared<Jcms>(hid);
    auto npad = std::make_shared<NPad>(hid, context);
    npad->SetNpadExternals(applets, &mutex, std::make_shared<HandheldConfig>(), nullptr, nullptr,
                           nullptr, nmouse, jcms);
    REQUIRE(applets->RegisterAppletResourceUserId(aruid, true).IsSuccess());
    REQUIRE(applets->CreateAppletResource(aruid).IsSuccess());
    REQUIRE(npad->RegisterAppletResourceUserId(aruid).IsSuccess());
    REQUIRE(npad->ActivateNpadResource(aruid).IsSuccess());
    REQUIRE(npad->Activate().IsSuccess());
    REQUIRE(npad->Activate(aruid).IsSuccess());
    applets->EnablePadInput(aruid, true);
    SixAxis motion{hid, npad};
    motion.SetAppletResource(applets, &mutex);
    REQUIRE(motion.Activate().IsSuccess());
    SharedMemoryFormat* shared{};
    REQUIRE(applets->GetSharedMemoryFormat(&shared, aruid).IsSuccess());
    auto& state = shared->npad.npad_entry[0].internal_state;
    constexpr auto player = NpadIdType::Player1;
    auto* controller = hid.GetEmulatedController(player);
    controller->Disconnect();
    Kernel::KReadableEvent* event{};
    REQUIRE(npad->AcquireNpadStyleSetUpdateEventHandle(kernel, aruid, &event, player).IsSuccess());
    const auto signaled = [&] {
        Kernel::KScopedSchedulerLock lock{kernel};
        return event->IsSignaled(kernel);
    };
    const auto sample = [&] {
        system.CoreTiming().AddTicks(30'000'000);
        npad->OnUpdate(kernel);
        motion.OnUpdate(system.CoreTiming());
    };
    const auto read = [&]<typename T>(u64 address, T& dest) {
        REQUIRE(process->GetMemory().ReadBlock(address, &dest, sizeof(dest)));
    };
    JcmsTransferMemoryLayout sensors;
    NmouseWire::DeviceLifo cursor;
    auto* mouse = input.GetMouse();
    REQUIRE(jcms->Initialize(aruid, JcmsTransferMemorySize, sensor, JcmsHand::Left).IsSuccess());
    REQUIRE(nmouse->Initialize(aruid, *pointer, 0x9000, 800, 600, true).IsSuccess());
    REQUIRE(jcms->SetStarted(aruid, 0, true).IsSuccess());
    REQUIRE(jcms->SetStarted(aruid, 0x100, true).IsSuccess());
    hid.SetNmouseHostActive(true);
    for (const bool left : {true, false}) {
        CAPTURE(left);
        const auto legacy = left ? NpadStyleSet::JoyLeft : NpadStyleSet::JoyRight;
        const auto single = static_cast<NpadStyleSet>(left ? 0x2000 : 0x4000);
        const auto side = left ? NpadStyleIndex::JoyconLeft : NpadStyleIndex::JoyconRight;
        const auto& pad = left ? state.joy_left_lifo : state.joy_right_lifo;
        const auto& pose = left ? state.sixaxis_left_lifo : state.sixaxis_right_lifo;
        const auto& hand = sensors.rings[left ? 0 : 1];
        const auto& other = sensors.rings[left ? 1 : 0];
        controller->Disconnect();
        REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, single).IsSuccess());
        controller->SetNpadStyleIndex(NpadStyleIndex::JoyconDual);
        controller->Connect();
        CHECK_FALSE(controller->IsConnected());
        controller->SetNpadStyleIndex(left ? NpadStyleIndex::JoyconRight
                                           : NpadStyleIndex::JoyconLeft);
        controller->Connect();
        CHECK_FALSE(controller->IsConnected());
        REQUIRE(event->Clear(kernel).IsSuccess());
        controller->EnableConfiguration();
        controller->SetNpadStyleIndex(side);
        controller->Connect(true);
        controller->DisableConfiguration();
        REQUIRE(controller->IsConnected());
        CHECK(signaled());
        CHECK(state.style_tag.raw == (single | legacy));
        CHECK(state.assignment_mode == NpadJoyAssignmentMode::Single);
        CHECK(state.applet_footer_type == (left ? AppletFooterUiType::JoyLeftHorizontal
                                                : AppletFooterUiType::JoyRightHorizontal));
        REQUIRE(event->Clear(kernel).IsSuccess());
        REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, static_cast<NpadStyleSet>(0x6000))
                    .IsSuccess());
        CHECK_FALSE(signaled());
        CHECK(state.style_tag.raw == (single | legacy));
        NpadStyleSet request{};
        REQUIRE(npad->GetSupportedNpadStyleSet(kernel, aruid, request).IsSuccess());
        CHECK(request == static_cast<NpadStyleSet>(0x6000));
        mouse->MouseMove(0.25f, 0.25f);
        sample();
        mouse->MouseMove(0.5f, 0.75f);
        mouse->PressMouseButton(MouseButton::Left);
        mouse->PressMouseButton(MouseButton::Right);
        mouse->PressMouseButton(MouseButton::Wheel);
        mouse->PressMouseButton(MouseButton::Backward);
        sample();
        CHECK(hid.IsJoycon2GuestMouseActive());
        CHECK(hid.GetJoycon2SensorsPlaced() == (left ? 1 : 2));
        CHECK(pose.lifo.ReadCurrentEntry().state.accel[0] == (left ? 1.0f : -1.0f));
        read(sensor_base, sensors);
        CHECK(hand.ReadCurrentEntry().state.attributes == 3);
        CHECK(hand.ReadCurrentEntry().state.dx == 800);
        CHECK(hand.ReadCurrentEntry().state.dy == 1200);
        CHECK(other.ReadCurrentEntry().state.attributes == 0);
        NmouseWire::Info info{};
        read(pointer_base + NmouseWire::InfoOffset, info);
        CHECK(info.type_set == (left ? 2 : 4));
        read(pointer_base + NmouseWire::LifoOffset, cursor);
        CHECK(cursor.ReadCurrentEntry().state.attributes == 3);
        CHECK(cursor.ReadCurrentEntry().state.x == 400);
        CHECK(cursor.ReadCurrentEntry().state.y == 450);
        CHECK(cursor.ReadCurrentEntry().state.buttons == 3);
        read(pointer_base + NmouseWire::LifoOffset + sizeof(cursor), cursor);
        CHECK(cursor.ReadCurrentEntry().state.buttons == 3);
        const auto clicks = left ? NpadButton::L | NpadButton::ZL : NpadButton::R | NpadButton::ZR;
        CHECK(pad.ReadCurrentEntry().state.connection_status.raw == (left ? 5 : 17));
        CHECK(pad.ReadCurrentEntry().state.npad_buttons.raw == clicks);
        npad->OnUpdate(kernel, false);
        CHECK(pad.ReadCurrentEntry().state.npad_buttons.raw == clicks);
        hid.SetNmouseHostActive(false);
        sample();
        read(sensor_base, sensors);
        CHECK(hand.ReadCurrentEntry().state.attributes == 1);
        CHECK(other.ReadCurrentEntry().state.attributes == 0);
        CHECK(pad.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::None);
        hid.SetNmouseHostActive(true);
        sample();
        CHECK(pad.ReadCurrentEntry().state.npad_buttons.raw == clicks);
        controller->Disconnect();
        controller->SetNpadStyleIndex(left ? NpadStyleIndex::JoyconRight
                                           : NpadStyleIndex::JoyconLeft);
        controller->Connect();
        npad->OnUpdate(kernel, false);
        CHECK(state.system_ext_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::None);
        controller->Disconnect();
        controller->SetNpadStyleIndex(side);
        controller->Connect();
        sample();
        REQUIRE(event->Clear(kernel).IsSuccess());
        REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, legacy).IsSuccess());
        CHECK(signaled());
        CHECK(state.style_tag.raw == legacy);
        CHECK(pad.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::None);
        CHECK_FALSE(hid.IsJoycon2GuestMouseActive());
        CHECK(hid.GetJoycon2SensorsPlaced() == 0);
        REQUIRE(event->Clear(kernel).IsSuccess());
        REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, single).IsSuccess());
        CHECK(signaled());
        CHECK(state.style_tag.raw == (single | legacy));
        sample();
        CHECK(pad.ReadCurrentEntry().state.npad_buttons.raw == clicks);
        mouse->ReleaseButton(MouseButton::Left);
        mouse->ReleaseButton(MouseButton::Right);
        mouse->ReleaseButton(MouseButton::Wheel);
        mouse->ReleaseButton(MouseButton::Backward);
        controller->Disconnect();
        controller->Connect();
        REQUIRE(controller->IsConnected());
        npad->OnUpdate(kernel, false);
        CHECK(pad.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::None);
        sample();
        CHECK(pad.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::None);
        REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::All).IsSuccess());
        CHECK(state.style_tag.raw == legacy);
        CHECK_FALSE(hid.IsJoycon2GuestMouseActive());
    }

    const Core::Frontend::DefaultControllerApplet frontend{hid};
    const auto select = [&](u32 mask) {
        bool accepted = false;
        frontend.ReconfigureControllers([&](bool success) { accepted = success; }, Request(mask));
        return accepted;
    };
    REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::Fullkey).IsSuccess());
    CHECK_FALSE(select(0x18));
    const auto right_only = static_cast<NpadStyleSet>(0x4000);
    REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, right_only).IsSuccess());
    CHECK_FALSE(select(0x2000));
    REQUIRE(select(0x6000));
    CHECK(controller->GetNpadStyleIndex() == NpadStyleIndex::JoyconRight);
    sample();
    nmouse->Finalize(aruid);
    REQUIRE(jcms->SetStarted(aruid, 0x100, false).IsSuccess());
    sample();
    CHECK_FALSE(hid.IsJoycon2GuestMouseActive());
    CHECK(hid.GetJoycon2SensorsPlaced() == 0);
    REQUIRE(jcms->SetStarted(aruid, 0x100, true).IsSuccess());
    sample();
    CHECK(hid.IsJoycon2RelativeMouse());
    hid.AddJoycon2Motion(0.25, -0.25);
    mouse->PressMouseButton(MouseButton::Left);
    sample();
    read(sensor_base, sensors);
    CHECK(sensors.rings[1].ReadCurrentEntry().state.dx == 1920);
    CHECK(sensors.rings[1].ReadCurrentEntry().state.dy == -1080);
    CHECK(state.joy_right_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::R);
    jcms->Finalize(aruid);
    sample();
    CHECK_FALSE(hid.IsJoycon2GuestMouseActive());
    CHECK_FALSE(hid.IsJoycon2RelativeMouse());
    CHECK(hid.GetJoycon2SensorsPlaced() == 0);
    CHECK(state.joy_right_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::None);
    REQUIRE(jcms->Initialize(aruid, JcmsTransferMemorySize, sensor, JcmsHand::Left).IsSuccess());
    REQUIRE(jcms->SetStarted(aruid, 0, true).IsSuccess());
    REQUIRE(jcms->SetStarted(aruid, 0x100, true).IsSuccess());
    REQUIRE(nmouse->Initialize(aruid, *pointer, 0x9000, 800, 600, true).IsSuccess());
    sample();
    CHECK(hid.GetJoycon2SensorsPlaced() == 2);
    CHECK(state.joy_right_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::R);
    REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::JoyDual2).IsSuccess());
    REQUIRE(select(0x1000));
    sample();
    CHECK(state.style_tag.raw == (NpadStyleSet::JoyDual | NpadStyleSet::JoyDual2));
    CHECK(hid.GetJoycon2SensorsPlaced() == 1);
    CHECK(state.joy_dual_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::L);
}
