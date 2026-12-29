// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <optional>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "common/logging.h"
#include "video_core/host_shaders/buffer_copy_regions_comp_spv.h"
#include "video_core/renderer_vulkan/vk_compute_buffer_copy.h"
#include "video_core/renderer_vulkan/vk_query_copy.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {
namespace {

constexpr u32 LocalSize = 64;
constexpr u32 RegionsPerDispatch = 7;

/// buffer_copy_regions.comp's push constants: a header and RegionsPerDispatch regions.
struct RegionConstants {
    std::array<u32, 4> header;
    std::array<std::array<u32, 4>, RegionsPerDispatch> regions;
};
static_assert(sizeof(RegionConstants) == 128);

thread_local std::optional<VkConditionalRenderingBeginInfoEXT> conditional_rendering;

bool HasOverlap(std::span<const VkBufferCopy> regions) {
    if (regions.size() < 2) {
        return false;
    }
    boost::container::small_vector<std::pair<VkDeviceSize, VkDeviceSize>, 16> spans;
    for (const VkBufferCopy& region : regions) {
        spans.emplace_back(region.dstOffset, region.dstOffset + region.size);
    }
    std::ranges::sort(spans);
    VkDeviceSize reach = spans.front().second;
    for (size_t index = 1; index < spans.size(); ++index) {
        if (spans[index].first < reach) {
            return true;
        }
        reach = std::max(reach, spans[index].second);
    }
    return false;
}

} // Anonymous namespace

std::unique_ptr<ComputeBufferCopy> ComputeBufferCopy::Create(const Device& device) {
    if (device.GetDriverID() != VK_DRIVER_ID_NVIDIA_PROPRIETARY ||
        !device.IsKhrPushDescriptorSupported() || !device.IsStorageBuffer8BitAccessSupported()) {
        return nullptr;
    }
    LOG_INFO(Render_Vulkan, "Query value, list slot and upload batch copies by compute shader "
                            "(NVIDIA proprietary driver)");
    return std::make_unique<ComputeBufferCopy>(device);
}

void ComputeBufferCopy::Barrier(vk::CommandBuffer cmdbuf, const ComputeBufferCopy* copier,
                                VkPipelineStageFlags src_stages, VkPipelineStageFlags dst_stages,
                                VkMemoryBarrier barrier) {
    if (copier != nullptr) {
        if ((src_stages & VK_PIPELINE_STAGE_TRANSFER_BIT) != 0) {
            src_stages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        }
        if ((dst_stages & VK_PIPELINE_STAGE_TRANSFER_BIT) != 0) {
            dst_stages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        }
        if ((barrier.srcAccessMask & VK_ACCESS_TRANSFER_WRITE_BIT) != 0) {
            barrier.srcAccessMask |= VK_ACCESS_SHADER_WRITE_BIT;
        }
        if ((barrier.dstAccessMask & VK_ACCESS_TRANSFER_READ_BIT) != 0) {
            barrier.dstAccessMask |= VK_ACCESS_SHADER_READ_BIT;
        }
        if ((barrier.dstAccessMask & VK_ACCESS_TRANSFER_WRITE_BIT) != 0) {
            barrier.dstAccessMask |= VK_ACCESS_SHADER_WRITE_BIT;
        }
    }
    cmdbuf.PipelineBarrier(src_stages, dst_stages, 0, barrier);
}

void ComputeBufferCopy::NoteConditionalRendering(const VkConditionalRenderingBeginInfoEXT* info) {
    if (info != nullptr) {
        conditional_rendering = *info;
    } else {
        conditional_rendering.reset();
    }
}

ComputeBufferCopy::ComputeBufferCopy(const Device& device) {
    const vk::Device& logical = device.GetLogical();
    static constexpr std::array<VkDescriptorSetLayoutBinding, 4> bindings{{
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    }};
    set_layout = logical.CreateDescriptorSetLayout({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    });
    static constexpr VkPushConstantRange push_range{VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                                    sizeof(RegionConstants)};
    layout = logical.CreatePipelineLayout({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = set_layout.address(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    });
    // The source and the destination range, each as a word view and a byte view.
    static constexpr size_t InfoSize = sizeof(VkDescriptorBufferInfo);
    static constexpr std::array<VkDescriptorUpdateTemplateEntry, 4> entries{{
        {0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, InfoSize},
        {1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, InfoSize, InfoSize},
        {2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, InfoSize},
        {3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, InfoSize, InfoSize},
    }};
    update_template = logical.CreateDescriptorUpdateTemplate({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .descriptorUpdateEntryCount = static_cast<u32>(entries.size()),
        .pDescriptorUpdateEntries = entries.data(),
        .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR,
        .descriptorSetLayout = *set_layout,
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE,
        .pipelineLayout = *layout,
        .set = 0,
    });
    module = BuildShader(device, BUFFER_COPY_REGIONS_COMP_SPV);
    pipeline = logical.CreateComputePipeline(
        VkComputePipelineCreateInfo{
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = *module,
                .pName = "main",
                .pSpecializationInfo = nullptr,
            },
            .layout = *layout,
            .basePipelineHandle = {},
            .basePipelineIndex = 0,
        },
        device.StaticPipelineCache());
    alignment = std::max<VkDeviceSize>(device.GetStorageBufferAlignment(), 4);
    // Byte indices relative to a binding are 32-bit.
    max_range = std::min<VkDeviceSize>(device.GetMaxStorageBufferRange(), 0xFFFFFFFFu);
    row_items = VkDeviceSize{device.GetMaxComputeWorkGroupCount()[0]} * LocalSize;
    max_rows = std::min(RegionsPerDispatch, device.GetMaxComputeWorkGroupCount()[1]);
}

ComputeBufferCopy::~ComputeBufferCopy() = default;

void ComputeBufferCopy::Copy(vk::CommandBuffer cmdbuf, VkBuffer src, VkBuffer dst,
                             std::span<const VkBufferCopy> regions) const {
    // The rows of a dispatch run in no order, so two regions must not write the same bytes.
    std::vector<VkBufferCopy> disjoint;
    if (HasOverlap(regions)) {
        disjoint = NonOverlappingQueryCopies(regions);
        regions = disjoint;
    }
    // Conditional rendering would skip the dispatches.
    if (conditional_rendering) {
        cmdbuf.EndConditionalRenderingEXT();
    }
    // A piece of a region fits one binding after its offset is aligned down.
    const VkDeviceSize piece_size = (max_range - alignment) & ~VkDeviceSize{3};
    const auto span = [this](VkDeviceSize begin, VkDeviceSize end) {
        return end - begin / alignment * alignment;
    };
    boost::container::small_vector<Region, 16> group;
    VkDeviceSize src_begin = 0;
    VkDeviceSize src_end = 0;
    VkDeviceSize dst_begin = 0;
    VkDeviceSize dst_end = 0;
    for (const VkBufferCopy& region : regions) {
        const bool bytes = region.srcOffset % 4 != 0 || region.dstOffset % 4 != 0 ||
                           region.size % 4 != 0;
        for (VkDeviceSize done = 0; done < region.size;) {
            const VkDeviceSize size = std::min(region.size - done, piece_size);
            const Region piece{region.srcOffset + done, region.dstOffset + done, size, bytes};
            done += size;
            if (!group.empty() &&
                (span(std::min(src_begin, piece.src_offset),
                      std::max(src_end, piece.src_offset + size)) > max_range ||
                 span(std::min(dst_begin, piece.dst_offset),
                      std::max(dst_end, piece.dst_offset + size)) > max_range)) {
                Dispatch(cmdbuf, src, dst, group);
                group.clear();
            }
            if (group.empty()) {
                src_begin = piece.src_offset;
                src_end = piece.src_offset + size;
                dst_begin = piece.dst_offset;
                dst_end = piece.dst_offset + size;
            } else {
                src_begin = std::min(src_begin, piece.src_offset);
                src_end = std::max(src_end, piece.src_offset + size);
                dst_begin = std::min(dst_begin, piece.dst_offset);
                dst_end = std::max(dst_end, piece.dst_offset + size);
            }
            group.push_back(piece);
        }
    }
    if (!group.empty()) {
        Dispatch(cmdbuf, src, dst, group);
    }
    if (conditional_rendering) {
        // The copy can write the predicate that the conditional rendering reads. All graphics
        // stages include its stage, whose own bit needs the conditionalRendering feature.
        static constexpr VkMemoryBarrier PREDICATE_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 0, PREDICATE_BARRIER);
        cmdbuf.BeginConditionalRenderingEXT(*conditional_rendering);
    }
}

void ComputeBufferCopy::Dispatch(vk::CommandBuffer cmdbuf, VkBuffer src, VkBuffer dst,
                                 std::span<const Region> regions) const {
    VkDeviceSize src_begin = ~VkDeviceSize{0};
    VkDeviceSize dst_begin = ~VkDeviceSize{0};
    VkDeviceSize src_end = 0;
    VkDeviceSize dst_end = 0;
    for (const Region& region : regions) {
        src_begin = std::min(src_begin, region.src_offset);
        dst_begin = std::min(dst_begin, region.dst_offset);
        src_end = std::max(src_end, region.src_offset + region.size);
        dst_end = std::max(dst_end, region.dst_offset + region.size);
    }
    const VkDeviceSize src_base = src_begin / alignment * alignment;
    const VkDeviceSize dst_base = dst_begin / alignment * alignment;
    cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
    const std::array<VkDescriptorBufferInfo, 2> infos{{
        {src, src_base, src_end - src_base},
        {dst, dst_base, dst_end - dst_base},
    }};
    cmdbuf.PushDescriptorSetWithTemplateKHR(*update_template, *layout, 0, infos.data());
    RegionConstants constants{};
    u32 rows = 0;
    VkDeviceSize widest = 0;
    const auto dispatch = [&] {
        if (rows == 0) {
            return;
        }
        constants.header = {rows, 0, 0, 0};
        cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
        cmdbuf.Dispatch(static_cast<u32>((widest + LocalSize - 1) / LocalSize), rows, 1);
        rows = 0;
        widest = 0;
    };
    for (const Region& region : regions) {
        const VkDeviceSize unit = region.bytes ? 1 : 4;
        const VkDeviceSize count = region.size / unit;
        for (VkDeviceSize done = 0; done < count;) {
            const VkDeviceSize items = std::min(count - done, row_items);
            constants.regions[rows] = {
                static_cast<u32>((region.src_offset - src_base) / unit + done),
                static_cast<u32>((region.dst_offset - dst_base) / unit + done),
                static_cast<u32>(items),
                region.bytes ? 1U : 0U,
            };
            widest = std::max(widest, items);
            done += items;
            if (++rows == max_rows) {
                dispatch();
            }
        }
    }
    dispatch();
}

} // namespace Vulkan
