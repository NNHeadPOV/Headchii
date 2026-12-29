// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/cpu_features.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/shutdown_progress.h"
#include "core/core.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_auto_object.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet_manager.h"
#include "tests/core/system_test_context.h"

namespace {

class MemoryFailureWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        FAIL("Allocation failure must not initialize the renderer");
        return {};
    }

    bool IsShown() const override {
        return false;
    }
};

class FailingFile final : public FileSys::VectorVfsFile {
public:
    explicit FailingFile(std::function<bool()> fails_)
        : VectorVfsFile{std::vector<u8>(0x1000), "game.bin",
                        std::make_shared<FileSys::VectorVfsDirectory>()},
          fails{std::move(fails_)} {}

    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        if (fails()) {
            throw std::bad_alloc{};
        }
        return VectorVfsFile::Read(data, length, offset);
    }

private:
    std::function<bool()> fails;
};

/// A kernel object whose destruction fails during kernel shutdown, as an allocation can.
class ThrowingKernelObject final : public Kernel::KAutoObject {
public:
    explicit ThrowingKernelObject(Kernel::KernelCore& kernel) : KAutoObject{kernel} {}

    void Destroy(Kernel::KernelCore&) override {
        ++destroy_calls;
        throw std::runtime_error{"teardown failed"};
    }

    int destroy_calls{};
};

} // namespace

TEST_CASE("A failed load whose cleanup throws runs cleanup once",
          "[core][failed_load]") {
    ScopedSystemTestContext context;
    const bool previous_switch2 = Settings::CurrentProgramIsSwitch2();
    const auto previous_frequency = Common::g_wall_clock.GetGuestCNTFRQ();
    SCOPE_EXIT {
        Settings::SetCurrentProgramIsSwitch2(previous_switch2);
        Common::g_wall_clock.SetGuestCNTFRQ(previous_frequency);
    };

    std::optional<Core::System> system{std::in_place};
    REQUIRE(system->Initialize());
    ThrowingKernelObject object{system->Kernel()};
    Kernel::KAutoObject::Create(&object);
    system->Kernel().RegisterInUseObject(&object);

    MemoryFailureWindow window;
    Service::AM::FrontendAppletParameters params{};
    params.launch_type = Service::AM::LaunchType::ApplicationInitiated;

    const u64 progress = Common::ShutdownProgress();
    CHECK(system->TryLoad(window, "", params) == Core::SystemResultStatus::ErrorGetLoader);
    CHECK(Common::ShutdownProgress() - progress == 5);
    CHECK(object.destroy_calls == 1);
    CHECK(system->TryLoad(window, "", params) == Core::SystemResultStatus::ErrorKernelBusy);

    // Finish the kernel shutdown the synthetic failure interrupted, so the System can be destroyed.
    CHECK(system->Kernel().Shutdown());
    system.reset();
}

TEST_CASE("A failed load whose exception cleanup throws keeps the first error and cleans once",
          "[core][failed_load]") {
    ScopedSystemTestContext context;
    const bool previous_switch2 = Settings::CurrentProgramIsSwitch2();
    const auto previous_frequency = Common::g_wall_clock.GetGuestCNTFRQ();
    SCOPE_EXIT {
        Settings::SetCurrentProgramIsSwitch2(previous_switch2);
        Common::g_wall_clock.SetGuestCNTFRQ(previous_frequency);
    };

    std::optional<Core::System> system{std::in_place};
    REQUIRE(system->Initialize());
    auto& kernel = system->Kernel();
    const auto file = std::make_shared<FailingFile>(
        [&kernel] { return kernel.GetSystemResourceLimit() != nullptr; });
    system->SetFilesystem(std::make_shared<FileSys::VfsFilesystem>(
        std::make_shared<FileSys::VectorVfsDirectory>(
            std::vector<FileSys::VirtualFile>{file})));
    ThrowingKernelObject object{kernel};
    Kernel::KAutoObject::Create(&object);
    kernel.RegisterInUseObject(&object);

    MemoryFailureWindow window;
    Service::AM::FrontendAppletParameters params{};
    params.launch_type = Service::AM::LaunchType::ApplicationInitiated;

    const u64 progress = Common::ShutdownProgress();
    CHECK(system->TryLoad(window, "game.bin", params) ==
          Core::SystemResultStatus::ErrorMemoryAllocation);
    CHECK(Common::ShutdownProgress() - progress == 5);
    CHECK(object.destroy_calls == 1);
    CHECK(system->TryLoad(window, "game.bin", params) == Core::SystemResultStatus::ErrorKernelBusy);

    // Finish the kernel shutdown the synthetic failure interrupted, so the System can be destroyed.
    CHECK(kernel.Shutdown());
    system.reset();
}
