// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>

#include <fmt/format.h>

#include "common/logging.h"
#include "video_core/renderer_vulkan/mesh_fallback.h"
#include "video_core/renderer_vulkan/vk_mesh_buffers.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {
namespace {
/// Each refused request waits for the GPU and frees the idle staging buffers.
constexpr u64 RetryFrames = 60;

/// The smallest arena worth a try: the draws that don't fit in it are cut off.
constexpr u64 MinArenaSize = 16ULL << 20;
} // Anonymous namespace

MeshBuffers::MeshBuffers(const Device& device_, MemoryAllocator& memory_allocator_,
                         Scheduler& scheduler_, StagingBufferPool& staging_pool_)
    : device{device_}, memory_allocator{memory_allocator_}, scheduler{scheduler_},
      staging_pool{staging_pool_} {}

const MeshArena* MeshBuffers::AcquireArena(u64 frame) {
    const u64 tick{scheduler.CurrentTick()};
    if (current_arena < arenas.size() && arenas[current_arena].tick == tick) {
        arena_used = true;
        return &arenas[current_arena];
    }
    // A finished submission's counter holds the words its draws asked for, including those
    // that did not fit: grow later arenas to hold them.
    const u64 max_size{MeshFallbackBufferLimit(device.GetMaxStorageBufferRange())};
    arena_size = (std::min)(arena_size, max_size);
    const bool may_allocate{frame >= arena_retry_frame};
    for (MeshArena& arena : arenas) {
        if (arena.counted || !scheduler.IsFree(arena.tick)) {
            continue;
        }
        arena.counted = true;
        arena.counter.Invalidate();
        u32 words;
        std::memcpy(&words, arena.counter.Mapped().data(), sizeof(words));
        const u64 needed{u64{words} * 4};
        if (may_allocate && needed > arena.size && arena_size < max_size) {
            arena_size = (std::min)(std::bit_ceil(needed + needed / 4), max_size);
            LOG_INFO(Render_Vulkan, "Mesh emulation: a submission needed {} MiB of output, arenas "
                                    "grow to {} MiB",
                     needed >> 20, arena_size >> 20);
        }
    }
    if (may_allocate) {
        std::erase_if(arenas, [&](const MeshArena& arena) {
            return arena.counted && arena.size < arena_size;
        });
    }
    auto it{std::ranges::find_if(arenas, [](const MeshArena& arena) { return arena.counted; })};
    if (it == arenas.end() && may_allocate) {
        if (TryCreateArena(arena_size)) {
            it = std::prev(arenas.end());
        } else {
            arena_retry_frame = frame + RetryFrames;
            RecoverArena();
            it = arenas.end();
        }
    }
    if (it == arenas.end()) {
        if (arenas.empty()) {
            return nullptr;
        }
        // No memory for another one: wait for the one the GPU is done with first.
        it = std::ranges::min_element(arenas, {}, &MeshArena::tick);
        scheduler.GetMasterSemaphore().Wait(it->tick);
        arena_size = it->size;
    }
    // The GPU is done with this arena, and this submission's commands have not been sent yet.
    const u32 zero{};
    std::memcpy(it->counter.Mapped().data(), &zero, sizeof(zero));
    it->counter.Flush();
    it->tick = tick;
    it->counted = false;
    current_arena = static_cast<size_t>(std::distance(arenas.begin(), it));
    arena_used = true;
    return &*it;
}

bool MeshBuffers::TryCreateArena(u64 size) {
    const auto make_buffer = [&](u64 bytes, MemoryUsage usage) {
        return memory_allocator.TryCreateBuffer(
            VkBufferCreateInfo{
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .size = bytes,
                .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
            },
            usage);
    };
    vk::Buffer buffer{make_buffer(size, MemoryUsage::DeviceLocal)};
    if (!buffer) {
        return false;
    }
    vk::Buffer counter{make_buffer(sizeof(u32), MemoryUsage::Download)};
    if (!counter) {
        return false;
    }
    arenas.push_back(MeshArena{
        .buffer = std::move(buffer),
        .counter = std::move(counter),
        .size = size,
    });
    return true;
}

void MeshBuffers::RecoverArena() {
    static std::atomic<u32> logged{};
    const u32 failures{logged.fetch_add(1, std::memory_order_relaxed)};
    if (failures == 0) {
        LogMemoryTrace(device);
    }
    staging_pool.ReleaseMemory();
    const size_t existing{arenas.size()};
    for (u64 size = arena_size; arenas.empty() && size >= MinArenaSize; size /= 2) {
        TryCreateArena(size);
    }
    if (failures < 32) {
        LOG_WARNING(Render_Vulkan,
                    "Mesh emulation: no memory for a {} MiB arena with {} in use; {}",
                    arena_size >> 20, existing,
                    existing != 0     ? "waiting for one of those"
                    : arenas.empty() ? "leaving its draws out"
                                     : fmt::format("using {} MiB", arenas.back().size >> 20));
    }
}

std::optional<StagingBufferRef> MeshBuffers::Request(size_t size, MemoryUsage usage, u64 frame) {
    if (frame >= staging_retry_frame) {
        refused_size = ~size_t{};
    }
    if (size >= refused_size) {
        return std::nullopt;
    }
    const auto ref{staging_pool.TryRequest(size, usage, true)};
    if (ref) {
        draw_buffers.push_back(*ref);
        return ref;
    }
    refused_size = size;
    staging_retry_frame = frame + RetryFrames;
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
        LOG_WARNING(Render_Vulkan,
                    "Mesh emulation: no memory for a {} byte buffer; leaving its draws out", size);
    }
    return std::nullopt;
}

void MeshBuffers::Release() {
    for (StagingBufferRef& ref : draw_buffers) {
        staging_pool.FreeDeferred(ref);
    }
    draw_buffers.clear();
    if (arena_used) {
        arena_used = false;
        arenas[current_arena].tick = scheduler.CurrentTick();
    }
}

} // namespace Vulkan
