// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <cstring>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/common_types.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/vk_mesh_buffers.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

constexpr u64 MiB = 1ULL << 20;
constexpr auto DeviceLocal = Vulkan::MemoryUsage::DeviceLocal;

// Buffers over this size find no memory, on the card or in shared memory.
std::atomic<VkDeviceSize> largest_buffer{VK_WHOLE_SIZE};
std::atomic<bool> lost_device{};
std::atomic<u32> refusals{};
PFN_vkGetDeviceProcAddr get_device_proc_addr{};
PFN_vkCreateBuffer create_buffer{};

VKAPI_ATTR VkResult VKAPI_CALL CreateBuffer(VkDevice device, const VkBufferCreateInfo* info,
                                            const VkAllocationCallbacks* callbacks,
                                            VkBuffer* buffer) {
    if (lost_device) {
        return VK_ERROR_DEVICE_LOST;
    }
    if (info->size > largest_buffer) {
        ++refusals;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return create_buffer(device, info, callbacks, buffer);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name) {
    const PFN_vkVoidFunction function = get_device_proc_addr(device, name);
    if (std::strcmp(name, "vkCreateBuffer") == 0) {
        create_buffer = reinterpret_cast<PFN_vkCreateBuffer>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateBuffer);
    }
    return function;
}

// Its device is a second one: the memory allocator takes the functions when the device is made.
struct Harness {
    Harness() {
        get_device_proc_addr = dld.vkGetDeviceProcAddr;
        dld.vkGetDeviceProcAddr = &GetDeviceProcAddr;
        device.emplace(**test.instance, Vulkan::vk::PhysicalDevice(test.device->GetPhysical(), dld),
                       VK_NULL_HANDLE, dld);
        allocator.emplace(*device);
        scheduler.emplace(*device, tracker);
        staging.emplace(*device, *allocator, *scheduler, nullptr, 8);
        mesh.emplace(*device, *allocator, *scheduler, *staging);
        event = device->GetLogical().CreateEvent();
        const VkDevice handle = *device->GetLogical();
        set_event = reinterpret_cast<PFN_vkSetEvent>(get_device_proc_addr(handle, "vkSetEvent"));
        reset_event =
            reinterpret_cast<PFN_vkResetEvent>(get_device_proc_addr(handle, "vkResetEvent"));
    }
    ~Harness() {
        largest_buffer = VK_WHOLE_SIZE;
        lost_device = false;
        LetGpuRun();
        scheduler->Finish();
    }

    void LetGpuRun() {
        set_event(*device->GetLogical(), *event);
    }

    /// Submits, with the GPU held in it until LetGpuRun.
    void SubmitHeld() {
        reset_event(*device->GetLogical(), *event);
        scheduler->RequestOutsideRenderPassOperationContext();
        scheduler->Record([event_handle = *event](Vulkan::vk::CommandBuffer cmdbuf) {
            cmdbuf.WaitEvents(event_handle, VK_PIPELINE_STAGE_HOST_BIT,
                              VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, {}, {}, {});
        });
        scheduler->Flush();
    }

    /// Acquires an arena for one draw and submits it. The size of the arena, or 0 without one.
    u64 Draw(u64 frame) {
        const Vulkan::MeshArena* const arena = mesh->AcquireArena(frame);
        const u64 size = arena ? arena->size : 0;
        mesh->Release();
        scheduler->Finish();
        return size;
    }

    VideoCore::Tests::VulkanTestDevice test;
    Vulkan::vk::InstanceDispatch dld{test.dld};
    std::optional<Vulkan::Device> device;
    std::optional<Vulkan::MemoryAllocator> allocator;
    Vulkan::StateTracker tracker;
    std::optional<Vulkan::Scheduler> scheduler;
    std::optional<Vulkan::StagingBufferPool> staging;
    std::optional<Vulkan::MeshBuffers> mesh;
    Vulkan::vk::Event event;
    PFN_vkSetEvent set_event{};
    PFN_vkResetEvent reset_event{};
};

/// The words the submission's draws asked for, as the GPU leaves them in the counter.
void SetDemand(const Vulkan::MeshArena& arena, u64 bytes) {
    const u32 words = static_cast<u32>(bytes / sizeof(u32));
    std::memcpy(const_cast<Vulkan::MeshArena&>(arena).counter.Mapped().data(), &words,
                sizeof(words));
}

u32 Demand(const Vulkan::MeshArena& arena) {
    u32 words;
    std::memcpy(&words, arena.counter.Mapped().data(), sizeof(words));
    return words;
}

} // Anonymous namespace

TEST_CASE("Mesh buffers: with memory each unfinished submission has an arena of its own",
          "[video_core][mesh_buffers]") {
    Harness h;
    const Vulkan::MeshArena* const first = h.mesh->AcquireArena(0);
    REQUIRE(first);
    const VkBuffer first_buffer = *first->buffer;
    CHECK(first->size == 64 * MiB);
    CHECK(h.mesh->AcquireArena(0) == first);
    h.mesh->Release();
    h.SubmitHeld();

    const Vulkan::MeshArena* const second = h.mesh->AcquireArena(0);
    REQUIRE(second);
    CHECK(*second->buffer != first_buffer);
    CHECK(second->size == 64 * MiB);
    h.mesh->Release();
    h.LetGpuRun();
    h.scheduler->Finish();

    const Vulkan::MeshArena* const third = h.mesh->AcquireArena(0);
    REQUIRE(third);
    CHECK(*third->buffer == first_buffer);
    SetDemand(*third, 100 * MiB);
    CHECK(h.Draw(0) == 64 * MiB);
    CHECK(h.Draw(0) == 128 * MiB);
}

TEST_CASE("Mesh buffers: a refused arena leaves the draws out until a later try",
          "[video_core][mesh_buffers][mesh_buffers_oom]") {
    Harness h;
    largest_buffer = 1 * MiB;
    refusals = 0;
    CHECK(h.Draw(5) == 0);
    const u32 first_try = refusals;
    CHECK(first_try > 0);
    for (u64 frame = 5; frame < 65; ++frame) {
        CHECK(h.mesh->AcquireArena(frame) == nullptr);
        CHECK(h.Draw(frame) == 0);
    }
    CHECK(refusals == first_try);

    CHECK(h.Draw(65) == 0);
    CHECK(refusals > first_try);

    largest_buffer = VK_WHOLE_SIZE;
    CHECK(h.Draw(124) == 0);
    CHECK(h.Draw(125) == 64 * MiB);
}

TEST_CASE("Mesh buffers: a refused arena is tried smaller and grows once there is memory",
          "[video_core][mesh_buffers][mesh_buffers_oom]") {
    Harness h;
    largest_buffer = 32 * MiB;
    refusals = 0;
    const Vulkan::MeshArena* arena = h.mesh->AcquireArena(0);
    REQUIRE(arena);
    REQUIRE(arena->size == 32 * MiB);
    const u32 first_try = refusals;
    SetDemand(*arena, 100 * MiB);
    h.mesh->Release();
    h.scheduler->Finish();

    // Too small for the draws, but a larger one was just refused.
    arena = h.mesh->AcquireArena(1);
    REQUIRE(arena);
    CHECK(arena->size == 32 * MiB);
    CHECK(Demand(*arena) == 0);
    CHECK(refusals == first_try);
    SetDemand(*arena, 100 * MiB);
    h.mesh->Release();
    h.scheduler->Finish();

    largest_buffer = VK_WHOLE_SIZE;
    CHECK(h.Draw(60) == 128 * MiB);
}

TEST_CASE("Mesh buffers: an arena that can't grow keeps its size",
          "[video_core][mesh_buffers][mesh_buffers_oom]") {
    Harness h;
    const Vulkan::MeshArena* const arena = h.mesh->AcquireArena(0);
    REQUIRE(arena);
    SetDemand(*arena, 100 * MiB);
    h.mesh->Release();
    h.scheduler->Finish();

    largest_buffer = 64 * MiB;
    CHECK(h.Draw(0) == 64 * MiB);
    refusals = 0;
    CHECK(h.Draw(1) == 64 * MiB);
    CHECK(refusals == 0);
}

TEST_CASE("Mesh buffers: a refused arena waits for one the GPU still uses",
          "[video_core][mesh_buffers][mesh_buffers_oom]") {
    Harness h;
    const Vulkan::MeshArena* arena = h.mesh->AcquireArena(0);
    REQUIRE(arena);
    const VkBuffer buffer = *arena->buffer;

    largest_buffer = 1 * MiB;
    refusals = 0;
    u32 first_try = 0;
    for (u64 frame = 0; frame < 3; ++frame) {
        SetDemand(*arena, 4096);
        h.mesh->Release();
        const u64 tick = h.scheduler->CurrentTick();
        h.SubmitHeld();
        std::jthread gpu{[&h] {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
            h.LetGpuRun();
        }};
        arena = h.mesh->AcquireArena(frame);
        REQUIRE(arena);
        CHECK(h.scheduler->IsFree(tick));
        CHECK(*arena->buffer == buffer);
        CHECK(arena->size == 64 * MiB);
        CHECK(arena->tick == h.scheduler->CurrentTick());
        CHECK(Demand(*arena) == 0);
        if (frame == 0) {
            first_try = refusals;
            CHECK(first_try > 0);
        }
    }
    CHECK(refusals == first_try);
    h.mesh->Release();
}

TEST_CASE("Mesh buffers: a draw's refused staging buffer is not asked for again at once",
          "[video_core][mesh_buffers][mesh_buffers_oom]") {
    Harness h;
    largest_buffer = 1 * MiB;
    const auto held = h.mesh->Request(64 * 1024, DeviceLocal, 0);
    REQUIRE(held);
    refusals = 0;
    CHECK_FALSE(h.mesh->Request(4 * MiB, DeviceLocal, 0));
    const u32 first_try = refusals;
    CHECK(first_try > 0);
    h.mesh->Release();
    h.scheduler->Finish();

    // The draw that was left out gave its other buffer back, and smaller draws go on.
    const auto again = h.mesh->Request(64 * 1024, DeviceLocal, 1);
    REQUIRE(again);
    CHECK(again->index == held->index);
    CHECK_FALSE(h.mesh->Request(4 * MiB, DeviceLocal, 59));
    CHECK_FALSE(h.mesh->Request(8 * MiB, DeviceLocal, 59));
    CHECK(refusals == first_try);

    largest_buffer = VK_WHOLE_SIZE;
    CHECK(h.mesh->Request(4 * MiB, DeviceLocal, 60));
    h.mesh->Release();
}

TEST_CASE("Mesh buffers: a lost device is not taken for a lack of memory",
          "[video_core][mesh_buffers][mesh_buffers_oom]") {
    Harness h;
    lost_device = true;
    CHECK_THROWS_AS(h.mesh->AcquireArena(0), Vulkan::vk::Exception);
}
