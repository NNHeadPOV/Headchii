// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <mutex>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/nx2_video_input_queue.h"
#include "core/hle/service/nx2_video_ready.h"
#include "tests/core/system_test_context.h"

namespace {

Service::Nx2VideoInputQueue::Input Packet(u8 tag, u64 pts, bool end = false) {
    return {{tag}, pts, end};
}

void FillToWatermark(Service::Nx2VideoInputQueue& inputs) {
    while (inputs.BelowReadyWatermark()) {
        inputs.Push(Packet(static_cast<u8>(inputs.Size()), inputs.Size() * 16667));
    }
}

} // namespace

TEST_CASE("Stopped video decoders cannot re-signal submission readiness", "[nx2][video]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    std::optional<Kernel::KThread> thread{std::in_place, kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*thread, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&*thread);
    kernel.Initialize();
    {
        Service::KernelHelpers::ServiceContext context{system, "VideoReadyTest"};
        auto* event = context.CreateEvent("VideoReadyTest:Ready");
        Service::Nx2VideoReadyState ready;
        ready.event = event;
        ready.Signal(kernel);
        CHECK(event->GetReadableEvent().IsSignaled(kernel));

        ready.SetRunning(kernel, false);
        CHECK_FALSE(event->GetReadableEvent().IsSignaled(kernel));
        ready.room.store(false);
        ready.room.store(true);
        ready.Signal(kernel);
        CHECK_FALSE(event->GetReadableEvent().IsSignaled(kernel));

        ready.SetRunning(kernel, true);
        ready.Signal(kernel);
        CHECK(event->GetReadableEvent().IsSignaled(kernel));
        event->Clear(kernel);
        ready.room.store(false);
        ready.Signal(kernel);
        CHECK_FALSE(event->GetReadableEvent().IsSignaled(kernel));
        ready.room.store(true);
        ready.Signal(kernel);
        CHECK(event->GetReadableEvent().IsSignaled(kernel));

        ready.SetRunning(kernel, false);
        ready.Signal(kernel);
        CHECK_FALSE(event->GetReadableEvent().IsSignaled(kernel));
        ready.event = nullptr;
        context.CloseEvent(event);
        ready.Signal(kernel);
    }
    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&*thread);
    thread.reset();
}

TEST_CASE("Video ready UpdateRoom reports only a closed-to-open edge", "[nx2][video]") {
    Service::Nx2VideoReadyState ready;
    CHECK(ready.room.load());
    CHECK_FALSE(ready.UpdateRoom(true));
    CHECK_FALSE(ready.UpdateRoom(false));
    CHECK_FALSE(ready.room.load());
    CHECK(ready.UpdateRoom(true));
    CHECK(ready.room.load());
    CHECK_FALSE(ready.UpdateRoom(true));
}

TEST_CASE("Video ready follows the 1.3 watermark of eight queued inputs", "[nx2][video]") {
    Service::Nx2VideoInputQueue inputs;
    Service::Nx2VideoReadyState ready;
    FillToWatermark(inputs);
    REQUIRE(inputs.Size() == Service::Nx2VideoInputQueue::ReadyWatermark);
    CHECK_FALSE(inputs.BelowReadyWatermark());
    CHECK_FALSE(ready.UpdateRoom(inputs.BelowReadyWatermark()));
    CHECK_FALSE(ready.room.load());

    inputs.Pop();
    REQUIRE(inputs.Size() == Service::Nx2VideoInputQueue::ReadyWatermark - 1);
    CHECK(inputs.BelowReadyWatermark());
    CHECK(ready.UpdateRoom(inputs.BelowReadyWatermark()));
    CHECK(ready.room.load());

    inputs.Pop();
    CHECK_FALSE(ready.UpdateRoom(inputs.BelowReadyWatermark()));
    CHECK(ready.room.load());
}

TEST_CASE("A delayed video ready signal rechecks room after the queue fills again", "[nx2][video]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    std::optional<Kernel::KThread> thread{std::in_place, kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*thread, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&*thread);
    kernel.Initialize();
    {
        Service::KernelHelpers::ServiceContext context{system, "VideoReadyWakeTest"};
        auto* event = context.CreateEvent("VideoReadyWakeTest:Ready");
        Service::Nx2VideoReadyState ready;
        Service::Nx2VideoInputQueue inputs;
        ready.event = event;
        FillToWatermark(inputs);
        ready.room.store(inputs.BelowReadyWatermark());
        event->Clear(kernel);
        ready.Signal(kernel);
        CHECK_FALSE(event->GetReadableEvent().IsSignaled(kernel));

        inputs.Pop();
        const bool notify_ready = ready.UpdateRoom(inputs.BelowReadyWatermark());
        REQUIRE(notify_ready);
        std::thread worker{[&] {
            system.RegisterHostThread();
            if (notify_ready) {
                ready.Signal(kernel);
            }
        }};
        worker.join();
        CHECK(event->GetReadableEvent().IsSignaled(kernel));

        event->Clear(kernel);
        inputs.Push(Packet(0xAB, 99));
        ready.room.store(inputs.BelowReadyWatermark());
        ready.Signal(kernel);
        CHECK_FALSE(event->GetReadableEvent().IsSignaled(kernel));

        inputs.Pop();
        REQUIRE(ready.UpdateRoom(inputs.BelowReadyWatermark()));
        inputs.Push(Packet(0xCD, 100));
        ready.room.store(inputs.BelowReadyWatermark());
        ready.Signal(kernel);
        CHECK_FALSE(event->GetReadableEvent().IsSignaled(kernel));

        inputs.Pop();
        REQUIRE(ready.UpdateRoom(inputs.BelowReadyWatermark()));
        ready.SetRunning(kernel, false);
        ready.Signal(kernel);
        CHECK_FALSE(event->GetReadableEvent().IsSignaled(kernel));

        ready.SetRunning(kernel, true);
        ready.Signal(kernel);
        CHECK(event->GetReadableEvent().IsSignaled(kernel));
        event->Clear(kernel);
        inputs.Pop();
        CHECK_FALSE(ready.UpdateRoom(inputs.BelowReadyWatermark()));
        CHECK_FALSE(event->GetReadableEvent().IsSignaled(kernel));
        ready.Signal(kernel);
        CHECK(event->GetReadableEvent().IsSignaled(kernel));
        event->Clear(kernel);
        ready.room.store(false);
        ready.Signal(kernel);
        CHECK_FALSE(event->GetReadableEvent().IsSignaled(kernel));
        ready.event = nullptr;
        context.CloseEvent(event);
        ready.Signal(kernel);
    }
    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&*thread);
    thread.reset();
}

TEST_CASE("Video ready pop against push keeps room equal to the watermark", "[nx2][video]") {
    Service::Nx2VideoInputQueue inputs;
    Service::Nx2VideoReadyState ready;
    std::mutex mutex;
    FillToWatermark(inputs);
    ready.room.store(inputs.BelowReadyWatermark());
    REQUIRE_FALSE(ready.room.load());

    for (int i = 0; i < 1000; ++i) {
        std::atomic<bool> go{false};
        std::atomic<bool> notify{false};
        std::thread popper{[&] {
            while (!go.load(std::memory_order_acquire)) {
            }
            std::scoped_lock lk{mutex};
            inputs.Pop();
            notify.store(ready.UpdateRoom(inputs.BelowReadyWatermark()), std::memory_order_relaxed);
        }};
        std::thread pusher{[&] {
            while (!go.load(std::memory_order_acquire)) {
            }
            std::scoped_lock lk{mutex};
            inputs.Push(Packet(0xEE, static_cast<u64>(i)));
            ready.room.store(inputs.BelowReadyWatermark(), std::memory_order_relaxed);
        }};
        go.store(true, std::memory_order_release);
        popper.join();
        pusher.join();

        CHECK(inputs.Size() == Service::Nx2VideoInputQueue::ReadyWatermark);
        CHECK(ready.room.load() == inputs.BelowReadyWatermark());
        CHECK_FALSE(ready.room.load());
        if (notify.load(std::memory_order_relaxed)) {
            CHECK_FALSE(ready.room.load());
        }

        std::scoped_lock lk{mutex};
        inputs.Pop();
        CHECK(ready.UpdateRoom(inputs.BelowReadyWatermark()));
        inputs.Push(Packet(0xEF, static_cast<u64>(i)));
        ready.room.store(inputs.BelowReadyWatermark(), std::memory_order_relaxed);
        CHECK_FALSE(ready.room.load());
    }
}
