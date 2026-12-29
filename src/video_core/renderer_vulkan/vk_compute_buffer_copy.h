// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <span>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;

/// Buffer copies by a compute shader in place of vkCmdCopyBuffer. The NVIDIA proprietary driver
/// can hang the GPU at a small transfer copy next to a barrier on the graphics queue. These
/// copies take the places that do that often: the query value copies (QueryCacheRuntime::
/// SyncValues), the list slot copies (Nx2ListSlots) and the in-order upload batches
/// (UploadBatch). The barriers around them also name the compute shader stage (Barrier).
class ComputeBufferCopy {
public:
    /// The copier for device, or null when the device keeps transfer copies.
    [[nodiscard]] static std::unique_ptr<ComputeBufferCopy> Create(const Device& device);

    /// The usage the buffers of these copies need besides transfer (storage), or 0 without a
    /// copier.
    [[nodiscard]] static VkBufferUsageFlags BufferUsage(const ComputeBufferCopy* copier) {
        return copier != nullptr ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0;
    }

    /// A memory barrier next to these copies: as given without a copier; with one, its transfer
    /// stage and access also name the compute shader stage and shader access.
    static void Barrier(vk::CommandBuffer cmdbuf, const ComputeBufferCopy* copier,
                        VkPipelineStageFlags src_stages, VkPipelineStageFlags dst_stages,
                        VkMemoryBarrier barrier);

    /// The host conditional rendering of the command buffer recorded on this thread begins with
    /// info, or ends (null). A copy ends it around its dispatches and begins it again.
    static void NoteConditionalRendering(const VkConditionalRenderingBeginInfoEXT* info);

    explicit ComputeBufferCopy(const Device& device);
    ~ComputeBufferCopy();

    ComputeBufferCopy(const ComputeBufferCopy&) = delete;
    ComputeBufferCopy& operator=(const ComputeBufferCopy&) = delete;

    /// Copies regions from src to dst, outside a render pass. Of regions that write the same
    /// bytes, the last one is kept. A region that is 4-byte aligned moves by words, any other by
    /// bytes. A region must not overlap itself, as for vkCmdCopyBuffer.
    void Copy(vk::CommandBuffer cmdbuf, VkBuffer src, VkBuffer dst,
              std::span<const VkBufferCopy> regions) const;

private:
    struct Region {
        VkDeviceSize src_offset;
        VkDeviceSize dst_offset;
        VkDeviceSize size;
        bool bytes;
    };

    void Dispatch(vk::CommandBuffer cmdbuf, VkBuffer src, VkBuffer dst,
                  std::span<const Region> regions) const;

    vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout layout;
    vk::DescriptorUpdateTemplate update_template;
    vk::ShaderModule module;
    vk::Pipeline pipeline;
    VkDeviceSize alignment;
    VkDeviceSize max_range;
    VkDeviceSize row_items;
    u32 max_rows;
};

} // namespace Vulkan
