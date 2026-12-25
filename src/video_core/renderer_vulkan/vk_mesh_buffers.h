// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class MemoryAllocator;
class Scheduler;

/// Mesh emulation with a task program: the output arena every task draw of a submission
/// allocates its mesh workgroups from, and its host-visible counter of allocated words.
struct MeshArena {
    vk::Buffer buffer;
    vk::Buffer counter;
    u64 size{};
    u64 tick{};
    bool counted{}; ///< the counter of its last submission was read
};

/// The buffers emulated mesh draws write their output and task data to.
class MeshBuffers {
public:
    explicit MeshBuffers(const Device& device, MemoryAllocator& memory_allocator,
                         Scheduler& scheduler, StagingBufferPool& staging_pool);

    /// The current submission's arena, after its counter is reset. Without memory for another one,
    /// one of an earlier submission once the GPU is done with it, or a smaller one. Null when there
    /// is none of those either: the draw is left out.
    const MeshArena* AcquireArena(u64 frame);

    /// A staging buffer for the draw being prepared. Nothing when there is no memory for it, nor for
    /// one as large in the next frames: the draw is left out.
    std::optional<StagingBufferRef> Request(size_t size, MemoryUsage usage, u64 frame);

    /// Gives back what the draw held, once its commands are recorded.
    void Release();

private:
    bool TryCreateArena(u64 size);

    /// After a refused arena: frees what can be freed, then makes the largest arena there is memory
    /// for, unless an earlier submission's can be reused.
    void RecoverArena();

    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;
    StagingBufferPool& staging_pool;

    std::vector<MeshArena> arenas;
    size_t current_arena{~size_t{}};
    u64 arena_size{64ULL << 20};
    u64 arena_retry_frame{};
    size_t refused_size{~size_t{}}; ///< of a staging buffer, until staging_retry_frame
    u64 staging_retry_frame{};
    /// The draw's staging buffers, held until its commands are recorded. Configure can submit (an
    /// ASTC decode, a full descriptor buffer ring), so the tick when they were requested may be
    /// older than the submission that writes them.
    boost::container::small_vector<StagingBufferRef, 4> draw_buffers;
    bool arena_used{};
};

} // namespace Vulkan
