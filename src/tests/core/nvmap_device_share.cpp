// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <memory>
#include <span>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/literals.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/devices/nvhost_vic.h"
#include "core/hle/service/nvdrv/devices/nvmap.h"
#include "core/hle/service/nvnflinger/ui/graphic_buffer.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/host1x/host1x.h"

namespace {

class NvMapWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

} // namespace

TEST_CASE("NVMap shares guest pages until the last handle owner releases them",
          "[core][nvdrv][nvmap_device_share]") {
    using namespace Service::Nvidia;
    using Devices::nvmap;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    NvMapWindow window;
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
    SCOPE_EXIT { process->Close(kernel); };
    auto& table = process->GetPageTable();
    Kernel::KProcessAddress heap{};
    constexpr u32 size = 0x4000;
    REQUIRE(table.SetMaxHeapSize(size).IsSuccess());
    REQUIRE(table.SetHeapSize(&heap, size).IsSuccess());

    NvCore::Container container{system.Host1x()};
    nvmap device{system, container};
    const auto session = container.OpenSession(process);
    constexpr DeviceFD fd = 1;
    device.OnOpen(session, fd);
    SCOPE_EXIT {
        device.OnClose(fd);
        container.CloseSession(session);
    };
    const auto allocate = [&]() -> u32 {
        nvmap::IocCreateParams create{};
        create.size = size;
        REQUIRE(device.IocCreate(create, fd) == NvResult::Success);
        nvmap::IocAllocParams alloc{};
        alloc.handle = create.handle;
        alloc.address = GetInteger(heap);
        alloc.align = Kernel::PageSize;
        REQUIRE(device.IocAlloc(alloc, fd) == NvResult::Success);
        return create.handle;
    };
    const auto release = [&](u32 id) {
        nvmap::IocFreeParams free{};
        free.handle = id;
        REQUIRE(device.IocFree(free, fd) == NvResult::Success);
        CHECK(free.address == GetInteger(heap));
        CHECK(free.size == size);
    };
    const auto check_shares = [&](u16 count) {
        Kernel::KMemoryInfo info{};
        Kernel::Svc::PageInfo page{};
        REQUIRE(table.QueryInfo(&info, &page, heap).IsSuccess());
        CHECK(info.m_device_use_count == count);
        CHECK(info.m_attribute == (count ? Kernel::KMemoryAttribute::DeviceShared
                                         : Kernel::KMemoryAttribute::None));
        CHECK(info.m_permission == Kernel::KMemoryPermission::UserReadWrite);
        Kernel::KPageGroup group{kernel, table.GetBlockInfoManager()};
        constexpr auto owner = Kernel::ConvertToKMemoryPermission(Kernel::Svc::MemoryPermission::None);
        const auto result = table.LockForTransferMemory(&group, heap, size, owner);
        CHECK(result.raw == (count ? Kernel::ResultInvalidCurrentMemory : ResultSuccess).raw);
        if (result.IsSuccess()) {
            REQUIRE(table.UnlockForTransferMemory(heap, size, group).IsSuccess());
            group.Close(kernel);
        }
    };

    auto& file = container.GetNvMapFile();
    const u32 id = allocate();
    auto buffer = std::make_shared<Service::android::NvGraphicBuffer>();
    buffer->buffer_id = id;
    auto graphic = std::make_unique<Service::android::GraphicBuffer>(file, buffer);
    check_shares(1);
    SECTION("the guest releases first") {
        release(id);
        check_shares(1);
        graphic.reset();
    }
    SECTION("the display releases first") {
        graphic.reset();
        check_shares(1);
        release(id);
    }
    SECTION("a handle lookup outlives both releases") {
        auto held = file.GetHandle(id);
        REQUIRE(held);
        graphic.reset();
        release(id);
        check_shares(1);
        held.reset();
    }
    SECTION("another allocation of the same pages remains live") {
        const u32 other = allocate();
        check_shares(2);
        release(id);
        graphic.reset();
        check_shares(1);
        release(other);
    }
    SECTION("the session closes with imported references left") {
        nvmap::IocFromIdParams import{};
        import.id = id;
        REQUIRE(device.IocFromId(import, fd) == NvResult::Success);
        REQUIRE(device.IocFromId(import, fd) == NvResult::Success);
        graphic.reset();
        const auto released = file.UnmapAllHandles(session);
        CHECK(released.size() == 1);
        check_shares(1);
    }
    SECTION("the session closes with a handle it never allocated") {
        nvmap::IocCreateParams create{};
        create.size = size;
        REQUIRE(device.IocCreate(create, fd) == NvResult::Success);
        graphic.reset();
        (void)file.UnmapAllHandles(session);
        CHECK_FALSE(file.GetHandle(create.handle));
    }
    SECTION("another session holds imported references") {
        auto* importer = Kernel::KProcess::Create(kernel);
        REQUIRE(importer);
        REQUIRE(importer
                    ->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                    .IsSuccess());
        Kernel::KProcess::Register(kernel, importer);
        SCOPE_EXIT { importer->Close(kernel); };
        const auto importer_session = container.OpenSession(importer);
        REQUIRE(importer_session.id != session.id);
        constexpr DeviceFD importer_fd = 2;
        device.OnOpen(importer_session, importer_fd);
        SCOPE_EXIT {
            device.OnClose(importer_fd);
            container.CloseSession(importer_session);
        };
        nvmap::IocFromIdParams import{};
        import.id = id;
        REQUIRE(device.IocFromId(import, importer_fd) == NvResult::Success);
        REQUIRE(device.IocFromId(import, importer_fd) == NvResult::Success);
        graphic.reset();
        SECTION("the owner closes first") {
            (void)file.UnmapAllHandles(session);
            REQUIRE(file.GetHandle(id));
            CHECK(file.GetHandle(id)->dupes == 2);
            check_shares(1);
            (void)file.UnmapAllHandles(importer_session);
        }
        SECTION("the owner frees its reference and closes") {
            release(id);
            (void)file.UnmapAllHandles(session);
            CHECK(file.GetHandle(id));
            check_shares(1);
            (void)file.UnmapAllHandles(importer_session);
        }
        SECTION("the importer closes first") {
            (void)file.UnmapAllHandles(importer_session);
            REQUIRE(file.GetHandle(id));
            CHECK(file.GetHandle(id)->dupes == 1);
            check_shares(1);
            release(id);
        }
        SECTION("the importer frees more references than it holds") {
            nvmap::IocFreeParams free{};
            free.handle = id;
            REQUIRE(device.IocFree(free, importer_fd) == NvResult::Success);
            REQUIRE(device.IocFree(free, importer_fd) == NvResult::Success);
            CHECK(file.GetHandle(id)->dupes == 1);
            REQUIRE(device.IocFree(free, importer_fd) == NvResult::Success);
            REQUIRE(file.GetHandle(id));
            CHECK(file.GetHandle(id)->dupes == 1);
            check_shares(1);
            release(id);
        }
        SECTION("the importer frees one reference and closes") {
            nvmap::IocFreeParams free{};
            free.handle = id;
            REQUIRE(device.IocFree(free, importer_fd) == NvResult::Success);
            (void)file.UnmapAllHandles(importer_session);
            REQUIRE(file.GetHandle(id));
            CHECK(file.GetHandle(id)->dupes == 1);
            release(id);
        }
    }
    CHECK_FALSE(file.GetHandle(id));
    check_shares(0);
}

TEST_CASE("An imported NVMap handle stays usable after its owner's session closes",
          "[core][nvdrv][nvmap_device_share]") {
    using namespace Common::Literals;
    using namespace Service::Nvidia;
    using Devices::nvmap;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    NvMapWindow window;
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
    const auto create_process = [&] {
        auto* process = Kernel::KProcess::Create(kernel);
        REQUIRE(process);
        REQUIRE(process
                    ->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                    .IsSuccess());
        Kernel::KProcess::Register(kernel, process);
        return process;
    };
    auto* owner = create_process();
    auto* importer = create_process();
    auto* other = create_process();
    SCOPE_EXIT {
        owner->Close(kernel);
        importer->Close(kernel);
        other->Close(kernel);
    };

    // A session maps the handles of a heap this big through one area set aside for it.
    const bool heap_area = GENERATE(false, true);
    const bool pinned_before = GENERATE(false, true);
    CAPTURE(heap_area, pinned_before);
    const size_t heap_size = heap_area ? 32_MiB : 2_MiB;
    Kernel::KProcessAddress heap{};
    REQUIRE(owner->GetPageTable().SetMaxHeapSize(heap_size).IsSuccess());
    REQUIRE(owner->GetPageTable().SetHeapSize(&heap, heap_size).IsSuccess());

    NvCore::Container container{system.Host1x()};
    nvmap device{system, container};
    Devices::nvhost_vic video{system, container};
    auto& file = container.GetNvMapFile();
    auto& smmu = system.Host1x().MemoryManager();
    constexpr DeviceFD owner_fd = 1;
    constexpr DeviceFD importer_fd = 2;
    const auto owner_session = container.OpenSession(owner);
    const auto importer_session = container.OpenSession(importer);
    const u32 owner_asid = static_cast<u32>(container.GetSession(owner_session)->asid.id);
    REQUIRE(container.GetSession(owner_session)->has_preallocated_area == heap_area);
    device.OnOpen(owner_session, owner_fd);
    device.OnOpen(importer_session, importer_fd);

    constexpr u32 size = 0x4000;
    nvmap::IocCreateParams create{};
    create.size = size;
    REQUIRE(device.IocCreate(create, owner_fd) == NvResult::Success);
    const u32 id = create.handle;
    CHECK(file.PinHandle(id, false) == 0);
    CHECK(file.GetHandle(id)->pins == 0);
    nvmap::IocAllocParams alloc{};
    alloc.handle = id;
    alloc.address = GetInteger(heap);
    alloc.align = 0x1000;
    REQUIRE(device.IocAlloc(alloc, owner_fd) == NvResult::Success);
    nvmap::IocFromIdParams import{};
    import.id = id;
    REQUIRE(device.IocFromId(import, importer_fd) == NvResult::Success);
    const DAddr before = pinned_before ? file.PinHandle(id, false) : 0;
    REQUIRE((before != 0) == pinned_before);

    device.OnClose(owner_fd);
    container.CloseSession(owner_session);
    // Another process takes the closed session's place, but not its registration.
    const auto other_session = container.OpenSession(other);
    REQUIRE(other_session.id == owner_session.id);
    CHECK(container.GetSession(other_session)->asid.id != owner_asid);

    REQUIRE(file.GetHandle(id));
    CHECK(file.GetHandle(id)->pins == (pinned_before ? 1 : 0));
    const DAddr address = file.PinHandle(id, false);
    REQUIRE(address != 0);
    if (pinned_before) {
        CHECK(address == before);
    }
    CHECK(smmu.MappingProvenanceForDiagnostics(address) == owner_asid + 1);
    CHECK(smmu.GetPointer<u8>(address) == owner->GetMemory().GetPointer(GetInteger(heap)));

    // The caches still track the pages where they are: in the owner's page table.
    const auto page_type = [&] {
        return owner->GetPageTable()
            .GetImpl()
            .entries.GetOrDefault(GetInteger(heap) >> Core::Memory::LICHII_PAGEBITS)
            .Type();
    };
    CHECK(page_type() == Common::PageType::Memory);
    smmu.UpdatePagesCachedCount(address, size, 1);
    CHECK(page_type() == Common::PageType::RasterizerCachedMemory);
    smmu.UpdatePagesCachedCount(address, size, -1);
    CHECK(page_type() == Common::PageType::Memory);

    // The video devices pin all the handles of a request or none.
    const auto map_buffers = [&](u32 second) {
        std::array<u32, 7> request{2, 0, 0, id, 0, second, 0};
        Ioctl command{};
        command.cmd.Assign(0x9);
        const std::span<u8> bytes{reinterpret_cast<u8*>(request.data()), sizeof(request)};
        return video.Ioctl1(importer_fd, command, bytes, bytes);
    };
    const s64 pins = file.GetHandle(id)->pins;
    CHECK(map_buffers(id + 0x1000) == NvResult::BadValue);
    CHECK(file.GetHandle(id)->pins == pins);
    CHECK(map_buffers(id) == NvResult::Success);
    CHECK(file.GetHandle(id)->pins == pins + 2);
    for (s64 i = 0; i < pins + 2; ++i) {
        file.UnpinHandle(id);
    }
    CHECK(file.GetHandle(id)->pins == 0);

    device.OnClose(importer_fd);
    container.CloseSession(importer_session);
    CHECK_FALSE(file.GetHandle(id));
    CHECK(smmu.MappingProvenanceForDiagnostics(address) == 0);
    // Now the registration is free too: it is the last one given back but one, the importer's.
    const auto first = container.OpenSession(importer);
    const auto second = container.OpenSession(owner);
    CHECK(container.GetSession(first)->asid.id != container.GetSession(second)->asid.id);
    CHECK((container.GetSession(first)->asid.id == owner_asid ||
           container.GetSession(second)->asid.id == owner_asid));
    container.CloseSession(second);
    container.CloseSession(first);
    container.CloseSession(other_session);
}
