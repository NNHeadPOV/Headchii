// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/event_observer.h"
#include "core/hle/service/am/window_system.h"
#include "core/hle/service/os/process.h"
#include "core/loader/loader.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace Service::AM;
using namespace std::chrono_literals;

/// Loads a process without any code, which never runs.
class EmptyLoader final : public Loader::AppLoader {
public:
    EmptyLoader() : AppLoader(nullptr) {}

    Loader::FileType GetFileType() const override {
        return Loader::FileType::Unknown;
    }

    LoadResult Load(Kernel::KProcess& process, Core::System& system) override {
        auto& kernel = system.Kernel();
        if (process
                .Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                            kernel.GetSystemResourceLimit(), false)
                .IsError()) {
            return {Loader::ResultStatus::ErrorNotInitialized, {}};
        }
        return {Loader::ResultStatus::Success, LoadParameters{}};
    }
};

template <typename Condition>
bool WaitUntil(std::chrono::milliseconds limit, Condition condition) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!condition()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

/// A kernel whose guest cores don't run, and a dummy thread of it for the caller.
struct KernelEnvironment {
    KernelEnvironment() {
        REQUIRE(system.Initialize());
        // The kernel's objects need a thread before the kernel can make one.
        bootstrap.emplace(system.Kernel());
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*bootstrap, nullptr).IsSuccess());
        system.Kernel().SetCurrentEmuThread(&*bootstrap);
        system.Kernel().Initialize();
        // The observer waits for the application the frontend starts. Its process stays empty.
        system.GetAppletManager().CreateAndInsertByFrontendAppletParameters(
            std::make_unique<Service::Process>(system), {.applet_id = AppletId::Application});
    }

    ~KernelEnvironment() {
        auto& kernel = system.Kernel();
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&*bootstrap);
    }

    std::shared_ptr<Applet> MakeApplet(u64 pid, bool with_process) {
        // Freed without its process, which it would take off the HID service's list: there is none.
        std::shared_ptr<Applet> applet{
            new Applet{system, std::make_unique<Service::Process>(system), false},
            [this](Applet* it) {
                it->process->Finalize();
                if (CanLock(*it)) {
                    delete it;
                } else {
                    // Left alone: whoever holds the lock has yet to release it.
                    freed_with_lock_held = true;
                }
                ++freed;
            }};
        applet->aruid.pid = pid;
        if (with_process) {
            StartProcess(*applet);
        }
        return applet;
    }

    void StartProcess(Applet& applet) {
        EmptyLoader loader;
        Loader::ResultStatus result{};
        REQUIRE(applet.process->Initialize(loader, result));
    }

    void EndProcess(Applet& applet) {
        auto* const process = applet.process->GetHandle();
        // Termination closes the reference a running process holds on itself.
        process->Open(system.Kernel());
        process->DoWorkerTaskImpl(system.Kernel());
    }

    /// Whether nobody holds the applet's lock. A thread of its own asks: one can't try a lock that
    /// it already holds.
    static bool CanLock(Applet& applet) {
        bool locked = false;
        std::thread{[&] {
            std::unique_lock lk{applet.lock, std::try_to_lock};
            locked = lk.owns_lock();
        }}.join();
        return locked;
    }

    /// Whether the observer sleeps until this process, or anything else it waits for, signals.
    bool IsWaitedFor(Kernel::KProcess& process) {
        return !process.GetWaitingThreadsForDebugging(system.Kernel()).empty();
    }

    ScopedSystemTestContext environment;
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
    std::atomic<int> freed{};
    std::atomic<bool> freed_with_lock_held{};
};

} // Anonymous namespace

// The window system lets go of an applet once its process has ended. The observer used to go on
// with the freed applet if it had yet to see the last signal of that process.
TEST_CASE("The observer keeps an applet until it has seen its process end",
          "[core][am][event_observer]") {
    // What has the window system updated when the applet's process ends
    const bool by_process = GENERATE(true, false);
    CAPTURE(by_process);

    KernelEnvironment env;
    const auto other = env.MakeApplet(1, true);
    auto applet = env.MakeApplet(2, true);
    const auto last = env.MakeApplet(3, false);
    WindowSystem window_system{env.system};
    EventObserver observer{env.system, window_system};
    window_system.TrackApplet(other, false);
    window_system.TrackApplet(applet, false);
    window_system.TrackApplet(last, false);
    REQUIRE(WaitUntil(10s, [&] { return env.IsWaitedFor(*applet->process->GetHandle()); }));

    // The update goes through the applets in order. It is held at this one until its process has
    // ended, and at the next one until the test has looked.
    std::unique_lock hold_last{last->lock};
    {
        std::scoped_lock lk{applet->lock};
        if (by_process) {
            env.EndProcess(*other);
        } else {
            observer.RequestUpdate();
        }
        env.EndProcess(*applet);
    }
    REQUIRE(WaitUntil(10s, [&] {
        std::scoped_lock lk{applet->lock};
        return applet->is_completed;
    }));
    // The window system has let go of it. Only the observer and the test can still have it.
    REQUIRE_FALSE(WaitUntil(100ms, [&] { return applet.use_count() == 1; }));

    const std::weak_ptr<Applet> left = applet;
    applet.reset();
    CHECK_FALSE(left.expired());
    hold_last.unlock();
    CHECK(WaitUntil(10s, [&] { return left.expired(); }));
}

TEST_CASE("The observer tells an applet's old process from the one started after it",
          "[core][am][event_observer]") {
    KernelEnvironment env;
    auto& kernel = env.system.Kernel();
    const auto applet = env.MakeApplet(1, true);
    WindowSystem window_system{env.system};
    EventObserver observer{env.system, window_system};
    window_system.TrackApplet(applet, false);
    auto* const old_process = applet->process->GetHandle();
    old_process->Open(kernel);
    SCOPE_EXIT {
        old_process->Close(kernel);
    };
    REQUIRE(WaitUntil(10s, [&] { return env.IsWaitedFor(*old_process); }));
    {
        // As the window system does to an applet that made room for another one
        std::scoped_lock lk{applet->lock};
        env.EndProcess(*applet);
        env.StartProcess(*applet);
        observer.TrackAppletProcess(applet);
    }
    // It doesn't wait for the old process again, whose signal stays.
    CHECK(WaitUntil(10s, [&] { return env.IsWaitedFor(*applet->process->GetHandle()); }));
    CHECK_FALSE(env.IsWaitedFor(*old_process));
    CHECK(old_process->GetReferenceCount() == 1);
    env.EndProcess(*applet);
    CHECK(WaitUntil(10s, [&] {
        std::scoped_lock lk{applet->lock};
        return applet->is_completed;
    }));
}

TEST_CASE("The window system unlocks an applet that only it holds before freeing it",
          "[core][am][event_observer]") {
    KernelEnvironment env;
    auto applet = env.MakeApplet(1, false);
    WindowSystem window_system{env.system};
    EventObserver observer{env.system, window_system};
    // Without a process yet, so the observer doesn't wait for it and keeps no share of it.
    window_system.TrackApplet(applet, false);
    {
        // No update gets past it until only the window system has it.
        auto* const only = applet.get();
        std::scoped_lock lk{only->lock};
        env.StartProcess(*only);
        env.EndProcess(*only);
        applet.reset();
        REQUIRE(env.freed.load() == 0);
    }

    observer.RequestUpdate();
    REQUIRE(WaitUntil(10s, [&] { return env.freed.load() == 1; }));
    CHECK_FALSE(env.freed_with_lock_held.load());
}
