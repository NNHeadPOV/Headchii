// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2024 Torzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <vulkan/vulkan_core.h>
#include "common/settings.h"
#include "video_core/framebuffer_config.h"
#include "video_core/present.h"
#include "video_core/test_watermark.h"
#include "video_core/renderer_vulkan/present/filters.h"
#include "video_core/renderer_vulkan/present/layer.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_blit_screen.h"
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

BlitScreen::BlitScreen(Tegra::MaxwellDeviceMemoryManager& device_memory_, const Device& device_, MemoryAllocator& memory_allocator_, PresentManager& present_manager_, Scheduler& scheduler_, const PresentFilters& filters_)
    : device_memory{device_memory_}
    , memory_allocator{memory_allocator_}
    , present_manager{present_manager_}
    , scheduler{scheduler_}
    , filters{filters_}
    , image_count{1}
    , image_index{0}
    , swapchain_view_format{VK_FORMAT_B8G8R8A8_UNORM}
{}

BlitScreen::~BlitScreen() = default;

void BlitScreen::WaitIdle(const Device& device) {
    present_manager.WaitPresent();
    scheduler.Finish();
    device.GetLogical().WaitIdle();
}

void BlitScreen::SetWindowAdaptPass(const Device& device) {
    layers.clear();
    layers_extent = {};
    scaling_filter = filters.get_scaling_filter();

    hdr10_composite.clear();
    hdr10_encode.reset();
    hdr10_ticks.clear();
    if (color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT) {
        // Layers are blended in linear light (scRGB) and the composite encoded to PQ, as alpha
        // blending PQ code values darkens translucent layers far beyond their alpha.
        window_adapt = MakeBilinear(device, VK_FORMAT_R16G16B16A16_SFLOAT);
        hdr10_ticks.resize(image_count);
        hdr10_encode.emplace(device, image_count, swapchain_view_format);
        return;
    }
    if (color_space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) {
        window_adapt = MakeBilinear(device, swapchain_view_format);
        return;
    }

    switch (scaling_filter) {
    case Settings::ScalingFilter::NearestNeighbor:
        window_adapt = MakeNearestNeighbor(device, swapchain_view_format);
        break;
    case Settings::ScalingFilter::Bicubic:
        window_adapt = MakeBicubic(device, swapchain_view_format, VK_CUBIC_FILTER_WEIGHTS_CATMULL_ROM_QCOM);
        break;
    case Settings::ScalingFilter::ZeroTangent:
        window_adapt = MakeBicubic(device, swapchain_view_format, VK_CUBIC_FILTER_WEIGHTS_ZERO_TANGENT_CARDINAL_QCOM);
        break;
    case Settings::ScalingFilter::BSpline:
        window_adapt = MakeBicubic(device, swapchain_view_format, VK_CUBIC_FILTER_WEIGHTS_B_SPLINE_QCOM);
        break;
    case Settings::ScalingFilter::Mitchell:
        window_adapt = MakeBicubic(device, swapchain_view_format, VK_CUBIC_FILTER_WEIGHTS_MITCHELL_NETRAVALI_QCOM);
        break;
    case Settings::ScalingFilter::Spline1:
        window_adapt = MakeSpline1(device, swapchain_view_format);
        break;
    case Settings::ScalingFilter::Gaussian:
        window_adapt = MakeGaussian(device, swapchain_view_format);
        break;
    case Settings::ScalingFilter::Lanczos:
        window_adapt = MakeLanczos(device, swapchain_view_format);
        break;
    case Settings::ScalingFilter::ScaleForce:
        window_adapt = MakeScaleForce(device, swapchain_view_format);
        break;
    case Settings::ScalingFilter::Area:
        window_adapt = MakeArea(device, swapchain_view_format);
        break;
    case Settings::ScalingFilter::Mmpx:
        window_adapt = MakeMmpx(device, swapchain_view_format);
        break;
    case Settings::ScalingFilter::Fsr:
    case Settings::ScalingFilter::Fsr3:
    case Settings::ScalingFilter::Sgsr:
    case Settings::ScalingFilter::SgsrEdge:
    case Settings::ScalingFilter::Bilinear:
    default:
        window_adapt = MakeBilinear(device, swapchain_view_format);
        break;
    }
}

void BlitScreen::DrawToFrame(const Device& device, RasterizerVulkan& rasterizer, Frame* frame,
                             std::span<const Tegra::FramebufferConfig> framebuffers,
                             const Layout::FramebufferLayout& layout,
                             size_t current_swapchain_image_count,
                             VkFormat current_swapchain_view_format, const HdrPresent& output) {
    bool resource_update_required = false;
    bool presentation_recreate_required = false;

    if (!window_adapt || color_space != output.color_space ||
        (!output.IsHdr() && scaling_filter != filters.get_scaling_filter())) {
        color_space = output.color_space;
        resource_update_required = true;
    }

    if (image_count != current_swapchain_image_count) {
        resource_update_required = true;
        image_count = current_swapchain_image_count;
    }

    // Standalone capture images have their own SDR format and no presentation semaphore.
    const VkFormat image_format =
        frame->render_ready ? present_manager.GetFrameImageFormat(current_swapchain_view_format)
                            : current_swapchain_view_format;
    if (swapchain_view_format != current_swapchain_view_format ||
        frame->format != current_swapchain_view_format ||
        frame->image_format != image_format ||
        layout.width != frame->width || layout.height != frame->height) {
        resource_update_required = true;
        presentation_recreate_required = true;
        swapchain_view_format = current_swapchain_view_format;
    }

    if (resource_update_required) {
        WaitIdle(device);
        SetWindowAdaptPass(device);

        if (presentation_recreate_required) {
            present_manager.RecreateFrame(frame, layout.width, layout.height, swapchain_view_format,
                                          FrameRenderPass());
        }

        image_index = 0;
    }

    const VkExtent2D window_size{
        .width = layout.screen.GetWidth(),
        .height = layout.screen.GetHeight(),
    };

    // A fresh capture frame already has the requested dimensions, but a cached
    // layer can still own upscaler targets sized for an earlier thumbnail.
    const bool resized = layers_extent.width != window_size.width ||
                         layers_extent.height != window_size.height;
    if (layers.size() != framebuffers.size() || resized) {
        if (resized && !layers.empty()) {
            WaitIdle(device);
        }
        layers.clear();
        layers_extent = window_size;
        for (size_t i = 0; i < framebuffers.size(); ++i) {
            layers.emplace_back(device, memory_allocator, scheduler, device_memory, image_count,
                                window_size, window_adapt->GetDescriptorSetLayout(), filters,
                                output.IsHdr());
        }
    }

    // FRITCHII_SLOW_GPU: the frame's presentation passes (window adapt, upscalers, anti-aliasing)
    // count apart, bracketed in recording order on the worker (one TLS load each while off).
    scheduler.Record([](vk::CommandBuffer) { vk::NotePresentPass(true); });
    if (hdr10_encode) {
        // The direct and composite paths share the encode descriptor set for this slot.
        // Wait even if the layer count changed or the previous draw had no layers.
        scheduler.Wait(hdr10_ticks[image_index]);
        DrawHdr10(device, rasterizer, frame, framebuffers, layout, output);
        hdr10_ticks[image_index] = scheduler.CurrentTick();
    } else {
        window_adapt->Draw(device, memory_allocator, rasterizer, scheduler, image_index, layers,
                           framebuffers, layout, *frame->framebuffer,
                           VkExtent2D{frame->width, frame->height}, output);
    }
    scheduler.Record([](vk::CommandBuffer) { vk::NotePresentPass(false); });

    if (++image_index >= image_count) {
        image_index = 0;
    }
}

vk::Framebuffer BlitScreen::CreateFramebuffer(const Device& device, const Layout::FramebufferLayout& layout,
                                              VkImageView image_view,
                                              VkFormat current_view_format) {
    bool format_updated = swapchain_view_format != current_view_format;
    swapchain_view_format = current_view_format;

    if (!window_adapt || scaling_filter != filters.get_scaling_filter() || format_updated) {
        WaitIdle(device);
        SetWindowAdaptPass(device);
        image_index = 0;
    }

    const VkExtent2D extent{
        .width = layout.width,
        .height = layout.height,
    };

    return CreateFramebuffer(device, image_view, extent, FrameRenderPass());
}

VkRenderPass BlitScreen::FrameRenderPass() const {
    return hdr10_encode ? hdr10_encode->RenderPass() : window_adapt->GetRenderPass();
}

void BlitScreen::DrawHdr10(const Device& device, RasterizerVulkan& rasterizer, Frame* frame,
                           std::span<const Tegra::FramebufferConfig> framebuffers,
                           const Layout::FramebufferLayout& layout, const HdrPresent& output) {
    const VkExtent2D extent{frame->width, frame->height};
    // One opaque layer has nothing to blend in linear light: it is converted to PQ and scaled
    // into the frame in one draw, without the linear composite (two 4K passes fewer). Its clear
    // is black, so a coloured background around a frame that doesn't fill the screen keeps the
    // composite path.
    const bool fills_frame = layout.screen.left == 0 && layout.screen.top == 0 &&
                             layout.screen.GetWidth() == extent.width &&
                             layout.screen.GetHeight() == extent.height;
    const bool black_background = Settings::values.bg_red.GetValue() == 0 &&
                                  Settings::values.bg_green.GetValue() == 0 &&
                                  Settings::values.bg_blue.GetValue() == 0;
    // A stamped test copy draws its watermark as part of the linear composition.
    const bool has_mark = VideoCore::TestWatermark::Mode() != 0 &&
                          !VideoCore::TestWatermark::Build(layout.screen, extent.width,
                                                           extent.height).text.empty();
    if (!has_mark && framebuffers.size() == 1 && layers.size() == 1 &&
        framebuffers[0].blending == Tegra::BlendMode::Opaque &&
        layout.screen.GetWidth() != 0 && layout.screen.GetHeight() != 0 &&
        layout.screen.right <= extent.width && layout.screen.bottom <= extent.height &&
        (fills_frame || black_background)) {
        const Tegra::FramebufferConfig& framebuffer = framebuffers[0];
        const Layer::DirectSource source =
            layers.front().PrepareDirectSource(device, rasterizer, image_index, framebuffer);
        HdrConvertParams params = MakeHdrConvertParams(framebuffer, output);
        params.output = HdrEncoding::Pq;
        const auto& screen = layout.screen;
        const HdrConvertPass::Region region{
            .source = source.region,
            .destination =
                {
                    .offset = {static_cast<s32>(screen.left), static_cast<s32>(screen.top)},
                    .extent = {screen.GetWidth(), screen.GetHeight()},
                },
        };
        hdr10_encode->Record(device, scheduler, image_index, params, source.image,
                             source.image_view, *frame->image, *frame->framebuffer, extent,
                             region);
        layers.front().MarkUsed(image_index, scheduler.CurrentTick());
        return;
    }
    if (hdr10_composite.size() != image_count || hdr10_composite_extent.width != extent.width ||
        hdr10_composite_extent.height != extent.height) {
        if (!hdr10_composite.empty()) {
            for (const u64 tick : hdr10_ticks) {
                scheduler.Wait(tick);
            }
        }
        hdr10_composite.clear();
        hdr10_composite_extent = extent;
        hdr10_composite.reserve(image_count);
        for (size_t i = 0; i < image_count; ++i) {
            auto& composite = hdr10_composite.emplace_back();
            composite.image =
                CreateWrappedImage(memory_allocator, extent, VK_FORMAT_R16G16B16A16_SFLOAT);
            composite.image_view =
                CreateWrappedImageView(device, composite.image, VK_FORMAT_R16G16B16A16_SFLOAT);
            composite.framebuffer = CreateFramebuffer(device, *composite.image_view, extent,
                                                      window_adapt->GetRenderPass());
        }
    }
    auto& composite = hdr10_composite[image_index];

    HdrPresent linear{output};
    linear.color_space = VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
    window_adapt->Draw(device, memory_allocator, rasterizer, scheduler, image_index, layers,
                       framebuffers, layout, *composite.framebuffer, extent, linear);
    hdr10_encode->Record(device, scheduler, image_index,
                         {
                             .input = HdrEncoding::Scrgb,
                             .output = HdrEncoding::Pq,
                             .reference_white = output.reference_white,
                             .peak = output.peak,
                             .nits_per_unit = 80.0f,
                         },
                         *composite.image, *composite.image_view, *frame->image,
                         *frame->framebuffer, extent);
}

vk::Framebuffer BlitScreen::CreateFramebuffer(const Device& device, const VkImageView& image_view, VkExtent2D extent,
                                              VkRenderPass render_pass) {
    return device.GetLogical().CreateFramebuffer(VkFramebufferCreateInfo{
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .renderPass = render_pass,
        .attachmentCount = 1,
        .pAttachments = &image_view,
        .width = extent.width,
        .height = extent.height,
        .layers = 1,
    });
}

} // namespace Vulkan
