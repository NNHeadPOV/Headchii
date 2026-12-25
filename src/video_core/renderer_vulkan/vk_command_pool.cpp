// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstddef>

#include "video_core/renderer_vulkan/vk_command_pool.h"
#include "video_core/renderer_vulkan/vk_submit_lean.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

struct CommandPool::Pool {
    vk::CommandPool handle;
    std::vector<VkCommandBuffer> cmdbufs;
};

CommandPool::CommandPool(MasterSemaphore& master_semaphore_, const Device& device_)
    : ResourcePool(master_semaphore_, SubmitLean::PoolSize()), device{device_} {}

CommandPool::~CommandPool() = default;

void CommandPool::Allocate(size_t begin, size_t end) {
    // Command buffers are going to be committed, recorded, executed every single usage cycle.
    // They are also going to be reset when committed.
    const size_t pool_size = SubmitLean::PoolSize();
    Pool& pool = pools.emplace_back();
    pool.handle = device.GetLogical().CreateCommandPool({
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags =
            VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = device.GetGraphicsFamily(),
    });
    const vk::CommandBuffers cmdbufs = pool.handle.Allocate(pool_size);
    pool.cmdbufs.assign(cmdbufs.data(), cmdbufs.data() + cmdbufs.size());
}

VkCommandBuffer CommandPool::Commit() {
    const size_t pool_size = SubmitLean::PoolSize();
    const size_t index = CommitResource();
    const auto pool_index = index / pool_size;
    const auto sub_index = index % pool_size;
    Pool& pool = pools[pool_index];
    VkCommandBuffer& cmdbuf = pool.cmdbufs[sub_index];
    // Lichii #3830: the driver keeps state of the last recording in a reused command buffer.
    if (device.HasStaleTaskDrawsInReusedCommandBuffers()) [[unlikely]] {
        pool.handle.Free(cmdbuf);
        cmdbuf = pool.handle.Allocate(1)[0];
    }
    return cmdbuf;
}

} // namespace Vulkan
