// SPDX-FileCopyrightText: Copyright 2026 Headchii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Closing the emulator while services still start, and the guest's GPU event ids. The first case
// is from zortos293/Lichii #2250.

#include <array>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <span>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/hle/kernel/k_server_port.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/window_system.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/devices/nvhost_ctrl.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/os/process.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sm/sm.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "video_core/host1x/host1x.h"

TEST_CASE("Host service waits finish on registration or close", "[core][service][headchi]") {
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Service::SM::ServiceManager services{kernel};
    std::promise<bool> registered;
    std::promise<bool> missing;
    auto registered_result = registered.get_future();
    auto missing_result = missing.get_future();
    std::jthread registration_waiter;
    std::jthread close_waiter;
    SCOPE_EXIT {
        services.Close();
    };
    registration_waiter = kernel.RunOnHostCoreProcess(
        "sm-registration", [&] { registered.set_value(services.WaitForService("test:sm")); });
    close_waiter = kernel.RunOnHostCoreProcess(
        "sm-close", [&] { missing.set_value(services.WaitForService("missing")); });

    Kernel::KServerPort* port{};
    REQUIRE(services.RegisterService(&port, "test:sm", 1, {}).IsSuccess());
    SCOPE_EXIT {
        port->Close(kernel);
    };
    REQUIRE(registered_result.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
    CHECK(registered_result.get());
    CHECK(missing_result.wait_for(std::chrono::seconds{0}) == std::future_status::timeout);

    services.Close();
    REQUIRE(missing_result.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
    CHECK_FALSE(missing_result.get());
}

TEST_CASE("A server that starts after the services closed is refused and freed",
          "[core][service][headchi]") {
    // On the old code the second CloseServices, or the server's own destructor, waits forever for
    // a loop that never ran.
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    kernel.CloseServices();
    auto server = std::make_unique<Service::ServerManager>(context.system);
    Service::ServerManager::RunServer(std::move(server));
    CHECK(server == nullptr);
    kernel.CloseServices();

    // A server that gives up by itself (audio without set:sys).
    Service::ServerManager skipped{context.system};
    skipped.SkipLoop();
}

TEST_CASE("A close while AM starts the application leaves the next boot free",
          "[core][service][headchi]") {
    using namespace Service;
    SysmixTests::Context context;
    auto& system = context.system;
    auto& manager = system.GetAppletManager();
    AM::WindowSystem window_system{system};
    AM::FrontendAppletParameters params{};
    AM::FrontendAppletParameters taken{};
    params.program_id = 42;

    // AM takes the process and sleeps for a service; the guest core stops there for good.
    manager.CreateAndInsertByFrontendAppletParameters(std::make_unique<Process>(system), params);
    CHECK(manager.TakePendingProcess(&window_system, taken) != nullptr);
    CHECK(taken.program_id == 42);
    CHECK(manager.GetWindowSystem() == &window_system);

    // The window's exit request, the teardown and the next boot all need the lock. On another
    // thread, which could never have it if AM still did.
    auto closed = std::async(std::launch::async, [&] {
        manager.RequestExit();
        manager.DropPendingProcess();
    });
    REQUIRE(closed.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
    CHECK(manager.GetWindowSystem() == nullptr);
    CHECK_FALSE(manager.FinishStart());

    // The next boot, where the exit request comes while AM starts.
    params.program_id = 43;
    manager.CreateAndInsertByFrontendAppletParameters(std::make_unique<Process>(system), params);
    CHECK(manager.TakePendingProcess(&window_system, taken) != nullptr);
    CHECK(taken.program_id == 43);
    manager.RequestExit();
    CHECK(manager.FinishStart());
    CHECK_FALSE(manager.FinishStart());

    // A process AM never came for is released once.
    manager.CreateAndInsertByFrontendAppletParameters(std::make_unique<Process>(system), params);
    manager.DropPendingProcess();
    manager.DropPendingProcess();
}

TEST_CASE("Bad ids in the GPU event commands are refused", "[core][nvdrv][headchi]") {
    using namespace Service::Nvidia;
    SysmixTests::Context context;
    auto host = std::make_unique<Tegra::Host1x::Host1x>(context.system);
    NvCore::Container container{*host};
    // Only makes and frees events, which these commands never get to: the module is not touched.
    alignas(Module) std::array<std::byte, sizeof(Module)> no_module{};
    EventInterface events{*reinterpret_cast<Module*>(no_module.data())};
    Devices::nvhost_ctrl device{context.system, events, container};

    const auto run = [&](u32 cmd, auto words) {
        std::array<u8, sizeof(words)> in{};
        std::array<u8, sizeof(words)> out{};
        std::memcpy(in.data(), words.data(), sizeof(words));
        Ioctl command{};
        command.cmd.Assign(cmd);
        return device.Ioctl1(0, command, in, out);
    };
    // Clearing an event that was never registered: it has no kernel event to clear.
    CHECK(run(0x1c, std::array<u32, 1>{5}) == NvResult::BadParameter);
    CHECK(run(0x1c, std::array<u32, 1>{MaxNvEvents}) == NvResult::BadParameter);
    // Waits that return before the event id is checked: fence id, fence value, timeout, event id.
    CHECK(run(0x1e, std::array<u32, 4>{MaxSyncPoints, 1, 0, 0x00ffffff}) ==
          NvResult::BadParameter);
    CHECK(run(0x1e, std::array<u32, 4>{1, 0, 0, 0x00ffffff}) == NvResult::Success);
}
