// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include "video_core/capture.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/textures/decoders.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

void PresentManager::EnablePresentThread() {
    if (!use_present_thread) {
        StartPresentThread();
    }
}

Frame* PresentManager::TryGetRenderFrame() {
    std::unique_lock lock{free_mutex, std::try_to_lock};
    if (!lock) {
        return nullptr;
    }
    for (auto it = free_queue.begin(); it != free_queue.end(); ++it) {
        Frame* frame = *it;
        const VkResult status = frame->present_done.GetStatus();
        if (status == VK_NOT_READY) {
            continue;
        }
        if (status == VK_ERROR_DEVICE_LOST) {
            device.ReportLoss();
        }
        vk::Check(status);
        frame->ResetForRender();
        free_queue.erase(it);
        return frame;
    }
    return nullptr;
}

void PresentManager::PresentSubmitted(Frame* frame) {
#ifdef LICHII_ENABLE_VTX_HLE
    frame->external_submission = true;
#endif
    if (use_present_thread) {
        std::scoped_lock lock{queue_mutex};
        present_queue.push_back(frame);
        frame_cv.notify_one();
    } else {
        CopyToSwapchain(frame);
        RecycleFrame(frame);
    }
}

#ifdef LICHII_ENABLE_VTX_HLE
std::vector<u8> PresentManager::CaptureSubmittedFrame() {
    using namespace VideoCore::Capture;
    WaitPresent();
    std::unique_lock lock{free_mutex};
    const auto last = std::find_if(free_queue.rbegin(), free_queue.rend(),
                                   [](const Frame* frame) { return frame->external_submission; });
    if (last == free_queue.rend() || (*last)->present_done.Wait() != VK_SUCCESS) {
        return {};
    }
    const Frame& frame = **last;
    const auto [offset, extent] = frame.submitted_picture;
    if (!frame.image || !extent.width || !extent.height) {
        return {};
    }

    constexpr VkExtent3D size{LinearWidth, LinearHeight, LinearDepth};
    const auto image = memory_allocator.CreateImage({
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
        .extent = size,
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    });
    const auto buffer = CreateWrappedBuffer(memory_allocator, TiledSize, MemoryUsage::Download);
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([&](vk::CommandBuffer cmd) {
        const VkImageMemoryBarrier prepare{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *image,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                            prepare);
        constexpr VkImageSubresourceLayers color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        const VkImageBlit blit{
            .srcSubresource = color,
            .srcOffsets = {{offset.x, offset.y, 0},
                           {offset.x + static_cast<s32>(extent.width),
                            offset.y + static_cast<s32>(extent.height), 1}},
            .dstSubresource = color,
            .dstOffsets = {{0, 0, 0}, {LinearWidth, LinearHeight, 1}},
        };
        cmd.BlitImage(*frame.image, VK_IMAGE_LAYOUT_GENERAL, *image, VK_IMAGE_LAYOUT_GENERAL, blit,
                      VK_FILTER_NEAREST);
        DownloadColorImage(cmd, *image, *buffer, size);
    });
    scheduler.Finish();
    lock.unlock();

    buffer.Invalidate();
    std::vector<u8> out(TiledSize);
    Tegra::Texture::SwizzleTexture(out, buffer.Mapped(), BytesPerPixel, LinearWidth, LinearHeight,
                                   LinearDepth, BlockHeight, BlockDepth);
    return out;
}
#endif

void PresentManager::ReturnFrame(Frame* frame) {
#ifdef LICHII_ENABLE_VTX_HLE
    frame->external_submission = false;
#endif
    // Acquisition reset present_done. Signal it without waiting on the unused render_ready.
    const VkSubmitInfo submit_info{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO};
    {
        std::scoped_lock submit_lock{scheduler.submit_mutex};
        vk::Check(device.GetGraphicsQueue().Submit(submit_info, *frame->present_done));
    }
    RecycleFrame(frame);
}

void PresentManager::RecycleFrame(Frame* frame) {
    std::scoped_lock lock{free_mutex};
    free_queue.push_back(frame);
    free_cv.notify_one();
}

void PresentManager::DrainForResize() {
    WaitPresent();
    std::scoped_lock submit_lock{scheduler.submit_mutex};
    vk::Check(device.GetLogical().WaitIdle());
}

void PresentManager::RecreateFrame(Frame* frame, u32 width, u32 height, VkFormat frame_image_format,
                                   VkFormat image_view_format, VkRenderPass rd, bool storage,
                                   MemoryAllocator* allocator) {
    frame->framebuffer = {};
    frame->storage_view = {};
    frame->image_view = {};
    CreateFrame(frame, width, height, frame_image_format, image_view_format, rd, storage,
                allocator ? *allocator : memory_allocator);
}

} // namespace Vulkan
