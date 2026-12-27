// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/engines/maxwell_3d.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/common/committed_guest_memory.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/gpu_split.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {
using VideoCommon::GpuSplit;

/// The buffer cache on a Vulkan driver, with GPURender owning the scheduler.
struct Harness {
    explicit Harness(bool follower = true,
                     Settings::GpuFenceBehavior behavior = Settings::GpuFenceBehavior::Accurate) {
        Settings::values.render_thread.SetValue(follower);
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);
        Settings::values.gpu_fence_behavior.SetValue(behavior);
        allocator.emplace(*test.device);
        scheduler.emplace(*test.device, tracker);
        if (follower && !scheduler->RenderRecordersEnabled()) {
            return;
        }
        staging.emplace(*test.device, *allocator, *scheduler, nullptr, 2);
        descriptors.emplace(*test.device, *scheduler);
        guest_queue.emplace(*test.device, 0x10000);
        pass_queue.emplace(*test.device, 0x1000);
        runtime.emplace(*test.device, *allocator, *scheduler, *staging, *guest_queue, *pass_queue,
                        *descriptors);
        cache = std::make_unique<Vulkan::BufferCache>(device_memory, *runtime);
        system.Initialize();
        auto& split = GpuSplit::Get();
        split.SetRenderFlushHook(
            [](void* argument) { static_cast<Vulkan::Scheduler*>(argument)->FlushDeferred(); },
            &*scheduler);
        split.ConfigureRenderFollower(follower, follower, follower);
        split.MaybeStart(system);
    }
    ~Harness() {
        auto& split = GpuSplit::Get();
        split.Stop();
        split.SetRenderFlushHook(nullptr, nullptr);
        split.ConfigureRenderFollower(false, false, false);
        if (scheduler) {
            scheduler->Finish();
        }
        Tegra::g_nx2_ampere.store(ampere);
        Settings::values.gpu_fence_behavior.SetValue(fences);
        Settings::values.renderer_backend.SetValue(backend);
        Settings::values.render_thread.SetValue(render_thread);
    }

    /// The buffer of a range, as a draw or a dispatch looks it up.
    Vulkan::Buffer& Find(DAddr address, u32 size) {
        return *cache
                    ->ObtainCPUBuffer(address, size,
                                      VideoCommon::ObtainBufferSynchronize::NoSynchronize,
                                      VideoCommon::ObtainBufferOperation::DoNothing)
                    .first;
    }

    // First: the test skips here without a driver, before anything is changed.
    VideoCore::Tests::VulkanTestDevice test;
    const bool render_thread = Settings::values.render_thread.GetValue();
    const Settings::RendererBackend backend = Settings::values.renderer_backend.GetValue();
    const Settings::GpuFenceBehavior fences = Settings::values.gpu_fence_behavior.GetValue();
    const bool ampere = Tegra::g_nx2_ampere.exchange(true);
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    std::optional<Vulkan::MemoryAllocator> allocator;
    Vulkan::StateTracker tracker;
    std::optional<Vulkan::Scheduler> scheduler;
    std::optional<Vulkan::StagingBufferPool> staging;
    std::optional<Vulkan::DescriptorPool> descriptors;
    std::optional<Vulkan::GuestDescriptorQueue> guest_queue;
    std::optional<Vulkan::ComputePassDescriptorQueue> pass_queue;
    std::optional<Vulkan::BufferCacheRuntime> runtime;
    std::unique_ptr<Vulkan::BufferCache> cache;
};

/// The buffer half of a draw or a dispatch, as the back collects it for GPURender.
struct Packet {
    VideoCommon::CommandArena commands;
    u64 stamp{};
};

constexpr DAddr Address = 0x100000;
constexpr u32 Size = 0x1000;

/// A dispatch that writes the buffer.
Packet Write(Harness& h, u32 value) {
    Packet packet;
    {
        const Vulkan::BufferArena::Collect collect{packet.commands};
        Vulkan::Buffer& buffer = h.Find(Address, Size);
        buffer.setWriteStamp(h.runtime->WriteStamp());
        h.runtime->ClearBuffer(buffer, 0, Size, value);
    }
    packet.stamp = h.runtime->Arena().CloseCollected();
    return packet;
}

/// A draw that reads it.
Packet Read(Harness& h) {
    Packet packet;
    {
        const Vulkan::BufferArena::Collect collect{packet.commands};
        (void)h.Find(Address, Size);
    }
    packet.stamp = h.runtime->Arena().CloseCollected();
    return packet;
}
} // Anonymous namespace


TEST_CASE("GPURender waits for a buffer's last GPU write, not the back that looks the buffer up",
          "[video_core][gpu_split][render_follower]") {
    const auto harness = std::make_unique<Harness>();
    Harness& h = *harness;
    if (!h.scheduler->RenderRecordersEnabled()) {
        SKIP("Render thread explicitly disabled in the environment");
    }
    auto& split = GpuSplit::Get();
    REQUIRE(split.Active());
    auto& arena = h.runtime->Arena();
    const u64 uses = split.RenderObjectUsesOnBack();
    u64 write_tick{};
    bool submitted_early{};
    bool complete{};
    split.Run([&] {
        split.PostOp(GpuSplit::PostedOp::IdleHook, [&, write = Write(h, 1)] {
            arena.PlayCollected(write.commands, write.stamp);
            write_tick = h.scheduler->CurrentTick();
        });
        Packet read = Read(h);
        split.PostOp(GpuSplit::PostedOp::IdleHook, [&, read = std::move(read)] {
            submitted_early = h.scheduler->IsSubmitted(write_tick);
            arena.PlayCollected(read.commands, read.stamp);
            complete = h.scheduler->IsFree(write_tick);
        });
        split.LendRender([] {});
    });
    CHECK(split.RenderObjectUsesOnBack() == uses);
    CHECK_FALSE(submitted_early);
    CHECK(complete);
}

TEST_CASE("Buffer lookups on the back never submit along with GPURender's idle submit",
          "[video_core][gpu_split][render_follower]") {
    const auto harness = std::make_unique<Harness>();
    Harness& h = *harness;
    if (!h.scheduler->RenderRecordersEnabled()) {
        SKIP("Render thread explicitly disabled in the environment");
    }
    auto& split = GpuSplit::Get();
    REQUIRE(split.Active());
    auto& arena = h.runtime->Arena();
    const u64 uses = split.RenderObjectUsesOnBack();
    split.Run([&] {
        for (u32 i = 0; i < 5000; ++i) {
            // The write's submit is deferred, as a fence's.
            split.PostOp(GpuSplit::PostedOp::IdleHook, [&, write = Write(h, i)] {
                arena.PlayCollected(write.commands, write.stamp);
                h.scheduler->DeferFlush();
            });
            // GPURender polls for 40 us before it submits and sleeps: look the buffer up about
            // then.
            const auto until = std::chrono::steady_clock::now() +
                               std::chrono::nanoseconds{30000 + (i * 37) % 30000};
            while (std::chrono::steady_clock::now() < until) {
            }
            split.PostOp(GpuSplit::PostedOp::IdleHook, [&, read = Read(h)] {
                arena.PlayCollected(read.commands, read.stamp);
            });
        }
    });
    CHECK(split.RenderObjectUsesOnBack() == uses);
}

TEST_CASE("A lent write without buffer commands is waited for once",
          "[video_core][gpu_split][render_follower]") {
    const auto harness = std::make_unique<Harness>();
    Harness& h = *harness;
    if (!h.scheduler->RenderRecordersEnabled()) {
        SKIP("Render thread explicitly disabled in the environment");
    }
    auto& split = GpuSplit::Get();
    REQUIRE(split.Active());
    u64 write_tick{};
    u64 waited_tick{};
    u64 last_tick{};
    bool complete{};
    split.Run([&] {
        split.LendRender([&] {
            Vulkan::Buffer& buffer = h.Find(Address, Size);
            h.scheduler->Finish();
            write_tick = h.scheduler->CurrentTick();
            buffer.setWriteStamp(h.runtime->WriteStamp());
            (void)h.Find(Address, Size);
            complete = h.scheduler->IsFree(write_tick);
            waited_tick = h.scheduler->CurrentTick();
            (void)h.Find(Address, Size);
            (void)h.Find(Address, Size);
            last_tick = h.scheduler->CurrentTick();
        });
    });
    CHECK(complete);
    CHECK(waited_tick == write_tick + 1);
    CHECK(last_tick == waited_tick);
}

TEST_CASE("A one-page overlap with a large buffer preserves GPU writes across ordering",
          "[video_core][gpu_split][render_follower][large_drop]") {
    using Fence = Settings::GpuFenceBehavior;
    using Sync = VideoCommon::ObtainBufferSynchronize;
    using Op = VideoCommon::ObtainBufferOperation;
    const auto fences = GENERATE(Fence::Default, Fence::Balanced, Fence::Accurate);
    const bool follower = GENERATE(true, false);
    CAPTURE(fences, follower);
    const auto vram = Settings::values.vram_usage_mode.GetValue();
    SCOPE_EXIT {
        Settings::values.vram_usage_mode.SetValue(vram);
    };
    Settings::values.vram_usage_mode.SetValue(Settings::VramUsageMode::Aggressive);
    const auto harness = std::make_unique<Harness>(follower, fences);
    Harness& h = *harness;
    if (h.scheduler->RenderRecordersEnabled() != follower) {
        SKIP("Render thread overridden in the environment");
    }
    auto& split = GpuSplit::Get();
    REQUIRE(split.Active());
    Tegra::GPU gpu{h.system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    Tegra::MemoryManager memory{h.system, h.device_memory, 32, 1ULL << 31, 16};
    Tegra::Control::ChannelState state{0};
    state.memory_manager = &memory;
    state.payload.emplace(h.system, memory, state);
    h.cache->CreateChannel(state);
    h.cache->BindToChannel(0);

    constexpr u32 large = 128U << 20;
    constexpr DAddr edge = Address + large - Size;
    constexpr u32 value = 0x12345678;
    Tests::CommitFixtureMemory(h.physical);
    auto process = std::make_unique<Kernel::KProcess>(h.system.Kernel());
    auto& table = process->GetPageTable().GetImpl();
    table.Resize(24, 12);
    auto* bytes = h.physical.GetPointerFromRaw<u32>(0x10000);
    for (u32 page = 0; page < 2; ++page) {
        table.entries.GetAndFault(0x10 + page)
            .Store(false, Common::PageType::Memory, 1, reinterpret_cast<uintptr_t>(bytes) - 0x10000);
    }
    process->GetMemory().SetCurrentPageTable(*process);
    const auto asid = h.device_memory.RegisterProcess(&process->GetMemory());
    h.device_memory.BindInterface(&rasterizer);
    h.device_memory.Map(edge, 0x10000, 2 * Size, asid);
    SCOPE_EXIT {
        h.device_memory.Unmap(edge, 2 * Size);
        h.device_memory.UnregisterProcess(asid);
        h.system.Kernel().UnregisterKernelObject(process.get());
    };

    bool ordered = false;
    bool evicted = false;
    const u64 uses = split.RenderObjectUsesOnBack();
    split.Run([&] {
        split.LendRender([&] {
            (void)h.Find(Address, large);
            auto [buffer, offset] =
                h.cache->ObtainCPUBuffer(edge, Size, Sync::FullSynchronize, Op::MarkAsWritten);
            h.runtime->ClearBuffer(*buffer, offset, Size, value);
            h.cache->TickFrame();
        });
        Packet read;
        {
            std::scoped_lock lock{h.cache->mutex};
            std::optional<Vulkan::BufferArena::Collect> collect;
            if (follower) {
                split.PostOp(GpuSplit::PostedOp::WaitForIdle, [&] {
                    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
                    std::unique_lock ordering{h.cache->mutex, std::defer_lock};
                    while (!ordering.try_lock()) {
                        if (std::chrono::steady_clock::now() >= until) {
                            return;
                        }
                        std::this_thread::yield();
                    }
                    h.cache->AccumulateFlushes();
                    ordered = true;
                });
                collect.emplace(read.commands);
            }
            auto [buffer, offset] =
                h.cache->ObtainCPUBuffer(edge, 2 * Size, Sync::FullSynchronize, Op::DoNothing);
            const VideoCommon::BufferCopy copy{offset, offset + Size, Size};
            h.runtime->CopyBuffer(*buffer, *buffer, std::span{&copy, 1}, true);
            (void)h.cache->ObtainCPUBuffer(edge + Size, Size, Sync::NoSynchronize,
                                           Op::MarkAsWritten);
            (void)h.Find(edge + Size, 0x11000);
        }
        if (follower) {
            auto& arena = h.runtime->Arena();
            read.stamp = arena.CloseCollected();
            split.PostOp(GpuSplit::PostedOp::IdleHook, [&, read = std::move(read)] {
                arena.PlayCollected(read.commands, read.stamp);
            });
        }
        split.LendRender([&] {
            if (h.cache->NeedsFullFrameTick()) {
                h.cache->TickFrame();
            }
            evicted = !h.cache->IsRegionRegistered(Address, Size);
            h.cache->DownloadMemory(edge, 2 * Size);
        });
    });
    CHECK((!follower || ordered));
    CHECK(evicted);
    CHECK(split.RenderObjectUsesOnBack() == uses);
    CHECK(bytes[0] == value);
    CHECK(bytes[Size / sizeof(u32)] == value);
}
