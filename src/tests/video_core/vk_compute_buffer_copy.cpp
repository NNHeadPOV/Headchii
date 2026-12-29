// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <iterator>
#include <numeric>
#include <random>
#include <span>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/upload_batch.h"
#include "video_core/renderer_vulkan/vk_compute_buffer_copy.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

using namespace Vulkan;

struct CopyTest {
    const Device& SupportedDevice() const {
        if (!test.device->IsKhrPushDescriptorSupported() ||
            !test.device->IsStorageBuffer8BitAccessSupported()) {
            SKIP("Compute copies require push descriptors and 8-bit storage");
        }
        return *test.device;
    }

    vk::Buffer Buffer(VkDeviceSize size, VkBufferUsageFlags extra = 0) const {
        return allocator.CreateBuffer(
            VkBufferCreateInfo{
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .size = size,
                .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                         ComputeBufferCopy::BufferUsage(&copier) | extra,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            },
            MemoryUsage::Download);
    }

    void Finish() {
        scheduler.Record([](vk::CommandBuffer cmdbuf) {
            constexpr VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT |
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_HOST_BIT, 0, barrier);
        });
        scheduler.Finish();
    }

    void Compare(std::span<const VkBufferCopy> regions) {
        VkDeviceSize src_size = 0;
        VkDeviceSize dst_size = 0;
        for (const auto& region : regions) {
            src_size = std::max(src_size, region.srcOffset + region.size);
            dst_size = std::max(dst_size, region.dstOffset + region.size);
        }
        auto src = Buffer(src_size);
        auto actual = Buffer(dst_size + 64);
        auto expected = Buffer(dst_size + 64);
        std::mt19937 random{3951};
        for (const auto& region : regions) {
            std::ranges::generate(src.Mapped().subspan(region.srcOffset, region.size),
                                  [&] { return static_cast<u8>(random()); });
        }
        std::ranges::fill(actual.Mapped(), 0xcd);
        std::ranges::fill(expected.Mapped(), 0xcd);
        src.Flush();
        actual.Flush();
        expected.Flush();

        scheduler.Record([&](vk::CommandBuffer cmdbuf) {
            copier.Copy(cmdbuf, *src, *actual, regions);
            constexpr VkMemoryBarrier order{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            };
            for (const auto& region : regions) {
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, order);
                cmdbuf.CopyBuffer(*src, *expected, region);
            }
        });
        Finish();
        actual.Invalidate();
        expected.Invalidate();
        const auto mismatch = std::ranges::mismatch(actual.Mapped(), expected.Mapped());
        CHECK(mismatch.in1 - actual.Mapped().begin() == std::ssize(actual.Mapped()));
    }

    VideoCore::Tests::VulkanTestDevice test;
    const Device& device{SupportedDevice()};
    MemoryAllocator allocator{device};
    StateTracker tracker;
    Scheduler scheduler{device, tracker};
    ComputeBufferCopy copier{device};
};

TEST_CASE_METHOD(CopyTest, "Compute buffer copies match ordered vkCmdCopyBuffer transfers",
                 "[video_core][vulkan][compute_buffer_copy]") {
    SECTION("Word and byte copies cross workgroups and the seven-region dispatch limit") {
        Compare(std::array<VkBufferCopy, 10>{{
            {80, 32, 260},
            {11, 300, 4},
            {32, 305, 8},
            {8, 316, 7},
            {2, 323, 1},
            {61, 325, 71},
            {0, 396, 4},
            {4, 400, 8},
            {7, 409, 11},
            {512, 424, 128},
        }});
    }
    SECTION("Later regions replace whole and partial earlier writes") {
        Compare(std::array<VkBufferCopy, 5>{{
            {64, 32, 64},
            {4, 39, 17},
            {20, 36, 25},
            {112, 81, 32},
            {0, 39, 2},
        }});
    }
    SECTION("A single byte copy needs more than one dispatch row") {
        const VkDeviceSize row = VkDeviceSize{device.GetMaxComputeWorkGroupCount()[0]} * 64;
        if (row > 16 * 1024 * 1024) {
            SKIP("The device's dispatch row exceeds the test buffer budget");
        }
        Compare(std::array<VkBufferCopy, 1>{{{5, 11, row + 67}}});
    }
    SECTION("Distant regions require different storage buffer bindings on lavapipe") {
        constexpr VkDeviceSize offset = 128 * 1024 * 1024;
        Compare(std::array<VkBufferCopy, 3>{{
            {0, 0, 64},
            {offset + 9, 65, 17},
            {offset + 48, 96, 4},
        }});
    }
}

TEST_CASE_METHOD(CopyTest, "A compute upload between dispatches is unconditional",
                 "[video_core][vulkan][compute_buffer_copy]") {
    enum class Predicate { Disabled, RemainsZero, Overwritten };
    const auto predicate =
        GENERATE(Predicate::Disabled, Predicate::RemainsZero, Predicate::Overwritten);
    CAPTURE(predicate);
    const bool conditional = predicate != Predicate::Disabled;
    if (conditional && !device.IsExtConditionalRendering()) {
        SKIP("No conditional rendering");
    }

    DescriptorPool pool{device, scheduler};
    ComputePassDescriptorQueue queue{device, UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE};
    DepthStencilReinterpretPass pass{device, scheduler, pool, queue};
    auto src = Buffer(1024);
    auto dst = Buffer(1024, conditional ? VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT : 0);
    auto expected = Buffer(1024);
    std::ranges::fill(src.Mapped(), 0xab);
    std::iota(src.Mapped().begin(), src.Mapped().begin() + 256, u8{0});
    std::ranges::fill(dst.Mapped(), 0);
    std::ranges::fill(expected.Mapped(), 0);
    src.Flush();
    dst.Flush();
    expected.Flush();

    pass.Stage(*src, 0, 512, 64, true);
    scheduler.Record([&](vk::CommandBuffer cmdbuf) {
        if (conditional) {
            const VkConditionalRenderingBeginInfoEXT begin{
                .sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT,
                .buffer = *dst,
                .offset = predicate == Predicate::Overwritten ? 0U : 1020U,
            };
            cmdbuf.BeginConditionalRenderingEXT(begin);
            ComputeBufferCopy::NoteConditionalRendering(&begin);
        }
        constexpr std::array<VkBufferCopy, 1> regions{{{512, 0, 512}}};
        const std::array<UploadBatch::Group, 1> groups{{{*src, *dst, 0, 1}}};
        UploadBatch::Record(cmdbuf, regions, groups, &copier);
        cmdbuf.CopyBuffer(*src, *expected, regions);
    });
    pass.Stage(*dst, 0, 512, 64, false);
    if (conditional) {
        scheduler.Record([](vk::CommandBuffer cmdbuf) {
            cmdbuf.EndConditionalRenderingEXT();
            ComputeBufferCopy::NoteConditionalRendering(nullptr);
        });
    }
    Finish();
    src.Invalidate();
    dst.Invalidate();
    expected.Invalidate();
    if (predicate != Predicate::RemainsZero) {
        std::ranges::copy(src.Mapped().first(256), expected.Mapped().begin() + 512);
    }
    CHECK(std::ranges::equal(dst.Mapped(), expected.Mapped()));
}

} // namespace
