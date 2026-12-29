// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <memory>
#include <span>
#include <thread>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/devices/nx2_stub_device.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "tests/core/switch2_metadata.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/gpu.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"

namespace {

class MappingWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

} // namespace

TEST_CASE("A closed session's address space hears of no more Switch 2 mappings",
          "[core][nvdrv][nx2_closed_session]") {
    using namespace Service::Nvidia;
    using Devices::Nx2GpuMemoryRegistry;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    MappingWindow window;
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

    constexpr u64 size = 0x4000;
    struct Program {
        Kernel::KProcess* process{};
        u64 heap{};
    };
    const auto start = [&](const FileSys::ProgramMetadata& metadata) {
        Program program{.process = Kernel::KProcess::Create(kernel)};
        REQUIRE(program.process);
        REQUIRE(program.process
                    ->LoadFromMetadata(kernel, metadata, 0x1000, {}, 0)
                    .IsSuccess());
        Kernel::KProcess::Register(kernel, program.process);
        auto& table = program.process->GetPageTable();
        Kernel::KProcessAddress heap{};
        REQUIRE(table.SetMaxHeapSize(size).IsSuccess());
        REQUIRE(table.SetHeapSize(&heap, size).IsSuccess());
        program.heap = GetInteger(heap);
        return program;
    };
    const bool switch2 = GENERATE(true, false);
    const Program applet = start(switch2 ? Switch2Metadata() : FileSys::ProgramMetadata::GetDefault());
    const Program next = start(Switch2Metadata());
    SCOPE_EXIT {
        applet.process->Close(kernel);
        next.process->Close(kernel);
    };

    auto module = std::make_unique<Module>(system);
    Devices::g_nx2_driver = true;
    SCOPE_EXIT {
        module.reset();
        Devices::g_nx2_driver = false;
        Nx2GpuMemoryRegistry::Get().Reset();
    };
    auto& container = module->GetContainer();
    auto& smmu = system.Host1x().MemoryManager();
    auto& registry = Nx2GpuMemoryRegistry::Get();

    const auto session = container.OpenSession(applet.process);
    const DeviceFD fd = module->Open("/dev/nvhost-as-gpu", session);
    Ioctl alloc_as_ex{};
    alloc_as_ex.group.Assign('A');
    alloc_as_ex.cmd.Assign(9);
    std::array<u8, 40> params{};
    REQUIRE(module->Ioctl1(fd, alloc_as_ex, params, params) == NvResult::Success);

    registry.Register(applet.heap, size / 2);
    const auto mapped = registry.DeviceAddressOf(applet.heap);
    if (!switch2) {
        // A Switch 1 library applet over the game: the game's mappings are none of its own.
        CHECK_FALSE(mapped);
        container.CloseSession(session);
        return;
    }
    REQUIRE(mapped);
    CHECK(smmu.GetPointer<u8>(*mapped) != nullptr);

    // The applet exits without closing its address space.
    container.CloseSession(session);

    SECTION("with no process in its place") {
        registry.Register(applet.heap + size / 2, size / 2);
    }
    SECTION("with another process in its place") {
        const auto reused = container.OpenSession(next.process);
        CHECK(reused.id == session.id);
        registry.Register(next.heap + size / 2, size / 2);
        CHECK_FALSE(registry.DeviceAddressOf(next.heap + size / 2));
        container.CloseSession(reused);
    }
}

// The game queues work for the GPU thread and closes the address space before it runs.
TEST_CASE("Queued GPU maps outlive the Switch 2 address space they were made for",
          "[core][nvdrv][nx2_closed_address_space]") {
    using namespace Service::Nvidia;
    using Devices::Nx2GpuMemoryRegistry;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    MappingWindow window;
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

    constexpr u64 size = 0x4000;
    auto* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process);
    REQUIRE(process->LoadFromMetadata(kernel, Switch2Metadata(), 0x1000, {}, 0).IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    SCOPE_EXIT { process->Close(kernel); };
    Kernel::KProcessAddress heap_start{};
    REQUIRE(process->GetPageTable().SetMaxHeapSize(size).IsSuccess());
    REQUIRE(process->GetPageTable().SetHeapSize(&heap_start, size).IsSuccess());
    const u64 heap = GetInteger(heap_start);

    auto module = std::make_unique<Module>(system);
    Devices::g_nx2_driver = true;
    auto& gpu = system.GPU();
    auto& registry = Nx2GpuMemoryRegistry::Get();
    SCOPE_EXIT {
        gpu.NotifyShutdown();
        module.reset();
        Devices::g_nx2_driver = false;
        registry.Reset();
    };
    auto& container = module->GetContainer();
    const auto session = container.OpenSession(process);
    SCOPE_EXIT { container.CloseSession(session); };
    const DeviceFD fd = module->Open("/dev/nvhost-as-gpu", session);
    Ioctl alloc_as_ex{};
    alloc_as_ex.group.Assign('A');
    alloc_as_ex.cmd.Assign(9);
    std::array<u8, 40> params{};
    REQUIRE(module->Ioctl1(fd, alloc_as_ex, params, params) == NvResult::Success);

    // The GPU thread hasn't started, so all of it is still queued when the address space closes.
    constexpr u64 sparse = 0x2100000000;
    constexpr u64 sparse_size = 0x20000;
    SECTION("a map") {
        registry.Register(heap, size);
    }
    SECTION("an unmap") {
        registry.Unmap(heap, size);
    }
    SECTION("a sparse region") {
        registry.CreateSparse(sparse, sparse_size);
    }
    SECTION("a destroyed sparse region") {
        registry.CreateSparse(sparse, sparse_size);
        registry.DestroySparse(sparse, sparse_size);
    }
    REQUIRE(module->Close(fd) == NvResult::Success);

    gpu.Start();
    CHECK(gpu.WaitForIdle());
    CHECK_FALSE(gpu.IsMapPending(heap, size));
    CHECK_FALSE(gpu.IsMapPending(sparse, sparse_size));
}

TEST_CASE("A Switch 1 applet over a Switch 2 game gets Maxwell channels of its own",
          "[core][nvdrv][applet_channel]") {
    using namespace Service::Nvidia;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    MappingWindow window;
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

    const auto start = [&](const FileSys::ProgramMetadata& metadata) {
        auto* const process = Kernel::KProcess::Create(kernel);
        REQUIRE(process);
        REQUIRE(process->LoadFromMetadata(kernel, metadata, 0x1000, {}, 0).IsSuccess());
        Kernel::KProcess::Register(kernel, process);
        return process;
    };
    auto* const game = start(Switch2Metadata());
    // The firmware's error screen.
    constexpr u64 error_applet = 0x0100000000001005;
    auto applet_metadata = FileSys::ProgramMetadata::GetDefault();
    applet_metadata.LoadManual(true, FileSys::ProgramAddressSpaceType::Is39Bit, 0x2c, 0, 0x100000,
                               error_applet, ~0ULL, 0, {0x30043F7});
    auto* const applet = start(applet_metadata);
    SCOPE_EXIT {
        game->Close(kernel);
        applet->Close(kernel);
    };

    auto module = std::make_unique<Module>(system);
    Devices::g_nx2_driver = true;
    Tegra::g_nx2_ampere = true;
    auto& gpu = system.GPU();
    SCOPE_EXIT {
        // As at a shutdown: the GPU thread stops before the services go.
        gpu.NotifyShutdown();
        module.reset();
        Devices::g_nx2_driver = false;
        Tegra::g_nx2_ampere = false;
        Devices::Nx2GpuMemoryRegistry::Get().Reset();
    };
    gpu.Start();

    const auto ioctl = [&](DeviceFD fd, char group, u32 cmd, auto& params) {
        Ioctl command{};
        command.group.Assign(group);
        command.cmd.Assign(cmd);
        const std::span<u32> words{params};
        const std::span<u8> bytes{reinterpret_cast<u8*>(words.data()), words.size_bytes()};
        return module->Ioctl1(fd, command, bytes, bytes);
    };
    struct Channel {
        DeviceFD fd;
        std::shared_ptr<Tegra::Control::ChannelState> state;
    };
    const auto open = [&](Kernel::KProcess* process) {
        const auto session = module->GetContainer().OpenSession(process);
        const DeviceFD address_space_fd = module->Open("/dev/nvhost-as-gpu", session);
        Channel channel{.fd = module->Open("/dev/nvhost-gpu", session),
                        .state = gpu.Channels().back()};
        std::array<u32, 10> address_space{};
        REQUIRE(ioctl(address_space_fd, 'A', 0x9, address_space) == NvResult::Success);
        std::array<u32, 1> bind{static_cast<u32>(channel.fd)};
        REQUIRE(ioctl(address_space_fd, 'A', 0x1, bind) == NvResult::Success);
        std::array<u32, 8> gpfifo{};
        REQUIRE(ioctl(channel.fd, 'H', 0x1a, gpfifo) == NvResult::Success);
        REQUIRE(channel.state->initialized);
        return channel;
    };
    const Channel game_channel = open(game);
    const Channel applet_channel = open(applet);
    CHECK(game_channel.state->UsesAmpere());
    CHECK(game_channel.state->memory_manager->UsesNativeTiling());
    CHECK_FALSE(applet_channel.state->UsesAmpere());
    CHECK_FALSE(applet_channel.state->memory_manager->UsesNativeTiling());

    using Tegra::BufferMethods;
    constexpr u32 fence_increment = 1U << 1;
    const auto finish = [&](const Channel& channel) {
        std::array<u32, 6> submit{0, 0, 0, fence_increment, 0, 0};
        REQUIRE(ioctl(channel.fd, 'H', 0x8, submit) == NvResult::Success);
        const auto& syncpoints = system.Host1x().GetSyncpointManager();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (syncpoints.GetHostSyncpointValue(submit[4]) != submit[5] &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        return syncpoints.GetHostSyncpointValue(submit[4]) == submit[5];
    };

    // Both upload a macro to the same place. Each keeps its own, and the game's still runs once
    // the applet has drawn.
    constexpr u32 load_mme = 0x45;
    constexpr u32 first_macro = 0xe00;
    constexpr u32 game_result = 0xd10;
    constexpr u32 applet_result = 0xd11;
    using Words = boost::container::small_vector<Tegra::CommandHeader, 512>;
    const auto write = [](Words& words, u32 method, std::span<const u32> values,
                          Tegra::SubmissionMode mode) {
        words.push_back(Tegra::BuildCommandHeader(static_cast<BufferMethods>(method),
                                                  static_cast<u32>(values.size()), mode));
        for (const u32 value : values) {
            words.push_back({value});
        }
    };
    const auto upload = [&](const Channel& channel, std::span<const u32> code) {
        Words words;
        const std::array<u32, 1> start_of_ram{0};
        const std::array<u32, 2> entry{0, 0};
        write(words, load_mme, start_of_ram, Tegra::SubmissionMode::Increasing);
        write(words, load_mme + 1, code, Tegra::SubmissionMode::NonIncreasing);
        write(words, load_mme + 2, entry, Tegra::SubmissionMode::Increasing);
        gpu.PushGPUEntries(channel.state->bind_id, Tegra::CommandList{std::move(words)});
        REQUIRE(finish(channel));
    };
    const auto call = [&](const Channel& channel, u32 parameter, u32 result) {
        Words words;
        write(words, first_macro, std::array{parameter}, Tegra::SubmissionMode::Increasing);
        gpu.PushGPUEntries(channel.state->bind_id, Tegra::CommandList{std::move(words)});
        REQUIRE(finish(channel));
        return channel.state->payload->maxwell_3d.regs.reg_array[result];
    };
    // MME64: the parameter to game_result and end, then an empty instruction.
    const std::array<u32, 6> game_macro{0x00740003, 0x18c00344, 0x318c0001,
                                       0x00000003, 0x18c00000, 0x318c0000};
    // Maxwell: the method to applet_result, the parameter to it and exit, then an empty one.
    const std::array<u32, 6> applet_macro{0x03444221, 0x00000ac1, 0x00000011,
                                         0x00000011, 0x00000011, 0x00000011};
    upload(game_channel, game_macro);
    CHECK(call(game_channel, 0x1111, game_result) == 0x1111);
    upload(applet_channel, applet_macro);
    CHECK(call(applet_channel, 0x2222, applet_result) == 0x2222);
    CHECK(call(game_channel, 0x3333, game_result) == 0x3333);

    // The applet waits for a value nothing has released yet. The game shares the GPU thread, and
    // its work goes on.
    gpu.PushGPUEntries(
        applet_channel.state->bind_id,
        Tegra::CommandList{boost::container::small_vector<Tegra::CommandHeader, 512>{
            Tegra::BuildCommandHeader(BufferMethods::SemaphoreAddressHigh, 2,
                                      Tegra::SubmissionMode::Increasing),
            {0},
            {0x10000},
            Tegra::BuildCommandHeader(BufferMethods::SemaphoreAcquire, 1,
                                      Tegra::SubmissionMode::Increasing),
            {0x1234},
        }});
    CHECK(finish(game_channel));
    CHECK(gpu.HasSuspendedChannels());
}
