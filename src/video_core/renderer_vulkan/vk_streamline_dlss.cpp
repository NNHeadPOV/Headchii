// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// NVIDIA DLSS (through NVIDIA Streamline) in place of a game's DLSS evaluation.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <optional>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "common/logging.h"
#include "common/settings.h"
#include "video_core/dlss_evaluation.h"
#include "video_core/dlss_mode.h"
#include "video_core/headchi_dlss_warm.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_vulkan/vk_ocarina_camera_motion.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_streamline_dlss.h"
#include "video_core/vulkan_common/streamline.h"
#include "video_core/vulkan_common/streamline_api.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {
namespace {

constexpr VkFormat OUTPUT_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat MASK_FORMAT = VK_FORMAT_R16_SFLOAT; // Streamline has no R8_UNORM
constexpr VkImageUsageFlags MASK_USAGE = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
// Streamline clears the output before DLSS writes it.
constexpr VkImageUsageFlags OUTPUT_USAGE = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_DST_BIT;

std::atomic<u64> evaluations{};
std::atomic<u32> last_evaluation{}; ///< Mode, requested mode and preset, a byte each
std::atomic<u32> last_sizes{};      ///< Render height (low 16 bits) and output height

// slEvaluateFeature returns eWarnOutOfVRAM after it has evaluated DLSS, when the VRAM budget is
// used up (commonInterface.cpp, slEvaluateFeatureInternal). The output is written; it is a warning.
bool Evaluated(sl::Result result) {
    return result == sl::Result::eOk || result == sl::Result::eWarnOutOfVRAM;
}

int EnvInt(const char* name, int fallback) {
    const char* const value = std::getenv(name);
    return value ? std::atoi(value) : fallback;
}

sl::DLSSMode ModeFor(Settings::NvidiaDlssQuality mode) {
    using Quality = Settings::NvidiaDlssQuality;
    switch (mode) {
    case Quality::Native:
        return sl::DLSSMode::eDLAA;
    case Quality::Quality:
        return sl::DLSSMode::eMaxQuality;
    case Quality::Balanced:
        return sl::DLSSMode::eBalanced;
    case Quality::Performance:
        return sl::DLSSMode::eMaxPerformance;
    case Quality::UltraPerformance:
        return sl::DLSSMode::eUltraPerformance;
    case Quality::Automatic:
        return sl::DLSSMode::eOff;
    }
    return sl::DLSSMode::eOff;
}

// FRITCHII_DLSS_LOW_VRAM_CNN (boot, default 0): the Auto preset draws with E on cards under 7 GiB.
bool LowVramCnnSwitch() {
    static const bool enabled = EnvInt("FRITCHII_DLSS_LOW_VRAM_CNN", 0) != 0;
    return enabled;
}

// The model for every mode: Graphics > DLSS preset, Auto (K) by default (NVIDIA's defaults for
// Performance/Ultra Performance, M and L, drew thin horizontal lines in Fire Emblem at 2x
// resolution scale). EDEN_NX2_DLSS_PRESET=E|J|K|L|M picks another model and
// EDEN_NX2_DLSS_PRESET=default leaves the choice to NVIDIA, over the setting.
sl::DLSSPreset PresetFor(Settings::DlssPreset preset) {
    switch (preset) {
    case Settings::DlssPreset::Default:
        return sl::DLSSPreset::eDefault;
    case Settings::DlssPreset::J:
        return sl::DLSSPreset::ePresetJ;
    case Settings::DlssPreset::L:
        return sl::DLSSPreset::ePresetL;
    case Settings::DlssPreset::M:
        return sl::DLSSPreset::ePresetM;
    case Settings::DlssPreset::E:
        return sl::DLSSPreset::ePresetE;
    case Settings::DlssPreset::K:
    case Settings::DlssPreset::Auto:
        break;
    }
    return sl::DLSSPreset::ePresetK;
}

// HEADCHI_DLSS_WARM: the game's first evaluation is still to be timed.
std::atomic<bool> time_first_evaluation{};

double Milliseconds(std::chrono::steady_clock::duration time) {
    return std::chrono::duration<double, std::milli>(time).count();
}

sl::float4x4 Identity() {
    sl::float4x4 matrix;
    matrix.setRow(0, {1.0f, 0.0f, 0.0f, 0.0f});
    matrix.setRow(1, {0.0f, 1.0f, 0.0f, 0.0f});
    matrix.setRow(2, {0.0f, 0.0f, 1.0f, 0.0f});
    matrix.setRow(3, {0.0f, 0.0f, 0.0f, 1.0f});
    return matrix;
}

VkImageMemoryBarrier Barrier(const StreamlineDlssUpscaler::Image& image, VkAccessFlags src_access,
                             VkAccessFlags dst_access, VkImageLayout old_layout,
                             VkImageLayout new_layout) {
    VkImageSubresourceRange range = image.range;
    range.aspectMask = image.barrier_aspect;
    return VkImageMemoryBarrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image.image,
        .subresourceRange = range,
    };
}

sl::Resource Resource(VkImage image, VkImageView view, VkFormat format, VkImageLayout layout,
                      VkExtent2D size, VkImageUsageFlags usage) {
    sl::Resource resource{sl::ResourceType::eTex2d, image, nullptr, view,
                          static_cast<uint32_t>(layout)};
    resource.width = size.width;
    resource.height = size.height;
    resource.nativeFormat = static_cast<uint32_t>(format);
    resource.mipLevels = 1;
    resource.arrayLayers = 1;
    resource.flags = 0;
    resource.usage = usage;
    return resource;
}

} // Anonymous namespace

StreamlineDlssUpscaler::StreamlineDlssUpscaler(const Device& device_, Scheduler& scheduler_,
                                               MemoryAllocator& memory_allocator_, bool ahead_)
    : device{device_}, scheduler{scheduler_}, memory_allocator{memory_allocator_}, ahead{ahead_} {
    if (!Streamline::IsDlssAvailable()) {
        throw vk::Exception(VK_ERROR_FEATURE_NOT_PRESENT);
    }
    const sl::Result result = Streamline::GetApi().get_feature_function(
        sl::kFeatureDLSS, "slDLSSSetOptions", set_options);
    if (result != sl::Result::eOk || !set_options) {
        LOG_ERROR(Render_Vulkan, "Streamline's DLSS has no slDLSSSetOptions (result {})",
                  static_cast<int>(result));
        throw vk::Exception(VK_ERROR_FEATURE_NOT_PRESENT);
    }
    Streamline::GetApi().get_feature_function(sl::kFeatureDLSS, "slDLSSGetOptimalSettings",
                                              get_optimal_settings);
    if (!get_optimal_settings) {
        LOG_ERROR(Render_Vulkan, "Streamline's DLSS has no slDLSSGetOptimalSettings");
        throw vk::Exception(VK_ERROR_FEATURE_NOT_PRESENT);
    }
    // The main heap's size, with EDEN_NX2_VRAM_LIMIT_MIB's simulated card applied.
    u64 heap_usage{};
    u64 heap_budget{};
    if (!device.MainHeapNumbers(video_memory, heap_usage, heap_budget)) {
        video_memory = 0;
    }
    if (VideoCommon::DlssMode::ResolvePreset(Settings::DlssPreset::Auto, LowVramCnnSwitch(),
                                             video_memory) == Settings::DlssPreset::E) {
        LOG_INFO(Render_Vulkan,
                 "NVIDIA DLSS: {} MiB of video memory: the Automatic model is the CNN preset E "
                 "(FRITCHII_DLSS_LOW_VRAM_CNN); choosing K in the settings keeps K",
                 video_memory >> 20);
    }
    VkSamplerCreateInfo sampler_info{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .mipLodBias = 0.0f,
        .anisotropyEnable = VK_FALSE,
        .maxAnisotropy = 1.0f,
        .compareEnable = VK_FALSE,
        .compareOp = VK_COMPARE_OP_NEVER,
        .minLod = 0.0f,
        .maxLod = VK_LOD_CLAMP_NONE,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
        .unnormalizedCoordinates = VK_FALSE,
    };
    point_sampler = device.GetLogical().CreateSampler(sampler_info);
    sampler_info.magFilter = VK_FILTER_LINEAR;
    sampler_info.minFilter = VK_FILTER_LINEAR;
    linear_sampler = device.GetLogical().CreateSampler(sampler_info);
}

StreamlineDlssUpscaler::~StreamlineDlssUpscaler() {
    void(Release());
}

StreamlineDlssUpscaler::Released StreamlineDlssUpscaler::Release() {
    Released out;
    if (released) {
        return out;
    }
    released = true;
    // Not scheduler.Finish(): this runs when the renderer goes away, after the game's channels are
    // released, and a submit would touch their state. Nothing more gets recorded by then.
    out.idle = device.GetLogical().WaitIdle();
    if (Streamline::IsDlssAvailable()) {
        out.result = static_cast<int>(Streamline::GetApi().free_resources(
            sl::kFeatureDLSS, sl::ViewportHandle{ahead ? 1u : 0u}));
    }
    return out;
}

void StreamlineDlssUpscaler::CreateOutput(VkExtent2D upscale_size) {
    if (output_image) {
        scheduler.Finish(); // the old output may still be in use
    }
    output_image = memory_allocator.CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = OUTPUT_FORMAT,
        .extent = {upscale_size.width, upscale_size.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = OUTPUT_USAGE,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
    output_view = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = *output_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = OUTPUT_FORMAT,
        .components{},
        .subresourceRange{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    });
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([image = *output_image](vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                               VkImageMemoryBarrier{
                                   .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .pNext = nullptr,
                                   .srcAccessMask = 0,
                                   .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                   .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = image,
                                   .subresourceRange{
                                       .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                       .baseMipLevel = 0,
                                       .levelCount = 1,
                                       .baseArrayLayer = 0,
                                       .layerCount = 1,
                                   },
                               });
    });
}

void StreamlineDlssUpscaler::CreateFullMask(VkExtent2D render_size) {
    constexpr VkImageSubresourceRange range{
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
    mask_image = memory_allocator.CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = MASK_FORMAT,
        .extent = {render_size.width, render_size.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = MASK_USAGE,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
    mask_view = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = *mask_image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = MASK_FORMAT,
        .components{},
        .subresourceRange = range,
    });
    LOG_INFO(Render_Vulkan, "NVIDIA DLSS: full mask {}x{}", render_size.width, render_size.height);
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([image = Image{*mask_view, *mask_image, MASK_FORMAT, range,
                                    VK_IMAGE_ASPECT_COLOR_BIT},
                      range](vk::CommandBuffer cmdbuf) {
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                               Barrier(image, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                       VK_IMAGE_LAYOUT_UNDEFINED,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
        cmdbuf.ClearColorImage(image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               VkClearColorValue{.float32 = {1.0f, 1.0f, 1.0f, 1.0f}}, range);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0,
                               Barrier(image, VK_ACCESS_TRANSFER_WRITE_BIT,
                                       VK_ACCESS_SHADER_READ_BIT,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
    });
}

bool StreamlineDlssUpscaler::HdrAllowed() {
    return EnvInt("EDEN_NX2_DLSS_HDR", 1) != 0;
}

bool StreamlineDlssUpscaler::AutoExposureAllowed() {
    return EnvInt("EDEN_NX2_DLSS_AUTO_EXPOSURE", 1) != 0;
}

bool StreamlineDlssUpscaler::Upscale(const Inputs& in) {
    if (failed) {
        return false;
    }
    const bool extent_changed = !output_image || in.render_size.width != render_extent.width ||
                                in.render_size.height != render_extent.height ||
                                in.upscale_size.width != upscale_extent.width ||
                                in.upscale_size.height != upscale_extent.height;
    auto settings = Settings::GetNvidiaDlssRuntimeSettings();
    // From here on the model that really draws: the status bar shows it too.
    settings.preset = VideoCommon::DlssMode::ResolvePreset(settings.preset, LowVramCnnSwitch(),
                                                           video_memory);
    const bool options_changed = extent_changed || in.hdr != hdr_input ||
                                 quality_mode != settings.quality ||
                                 model_preset != settings.preset;
    const bool reset = in.reset || options_changed;
    if (options_changed && !extent_changed) {
        scheduler.Finish();
    }
    if (extent_changed) {
        CreateOutput(in.upscale_size); // the old images are idle after it
        if (in.full_mask) {
            CreateFullMask(in.render_size);
        }
        render_extent = in.render_size;
        upscale_extent = in.upscale_size;
    }
    hdr_input = in.hdr;
    quality_mode = settings.quality;
    model_preset = settings.preset;

    // Keep the existing HDR controls for linear input such as Fortune's Weave. Tonemapped
    // input such as Ocarina's already has its exposure applied.
    sl::DLSSOptions options{};
    options.outputWidth = in.upscale_size.width;
    options.outputHeight = in.upscale_size.height;
    options.colorBuffersHDR = in.hdr && HdrAllowed() ? sl::eTrue : sl::eFalse;
    options.useAutoExposure = in.hdr && AutoExposureAllowed() ? sl::eTrue : sl::eFalse;
    const char* const preset_override = std::getenv("EDEN_NX2_DLSS_PRESET");
    const auto effective_preset = VideoCommon::DlssMode::ApplyPresetOverride(
        settings.preset, preset_override ? preset_override : "");
    const sl::DLSSPreset preset = PresetFor(effective_preset);
    options.dlaaPreset = preset;
    options.qualityPreset = preset;
    options.balancedPreset = preset;
    options.performancePreset = preset;
    options.ultraPerformancePreset = preset;
    options.ultraQualityPreset = preset;

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([this, in, reset, options, options_changed, requested = settings.quality,
                      preset_setting = settings.preset, effective_preset, index = frame_index++,
                      output_image_handle = *output_image,
                      output_view_handle = *output_view, mask_image_handle = *mask_image,
                      mask_view_handle = *mask_view](vk::CommandBuffer cmdbuf) {
        const Streamline::Api& api = Streamline::GetApi();
        const sl::ViewportHandle viewport{ahead ? 1u : 0u};
        // The caller draws the output this frame even when DLSS writes nothing to it: clear it
        // then, rather than show undefined contents (FSR 3.1 takes over from the next frame).
        const auto clear_output = [&] {
            const VkImageSubresourceRange range{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            };
            const auto barrier = [&](VkAccessFlags src_access, VkAccessFlags dst_access) {
                return VkImageMemoryBarrier{
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = src_access,
                    .dstAccessMask = dst_access,
                    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = output_image_handle,
                    .subresourceRange = range,
                };
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                   barrier(VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                           VK_ACCESS_TRANSFER_WRITE_BIT));
            cmdbuf.ClearColorImage(output_image_handle, VK_IMAGE_LAYOUT_GENERAL,
                                   VkClearColorValue{}, range);
            cmdbuf.PipelineBarrier(
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                barrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT));
        };
        sl::FrameToken* frame{};

        constexpr VkAccessFlags WRITES =
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        // The inputs come from the game's draws and dispatches and stay in GENERAL otherwise;
        // DLSS reads them as sampled images.
        const std::array to_read{
            Barrier(in.color, WRITES, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL),
            Barrier(in.depth, WRITES, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL),
            Barrier(in.motion_vectors, WRITES, VK_ACCESS_SHADER_READ_BIT,
                    VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL),
        };

        // DLSS super resolution only reads the jitter, motion and depth conventions; it doesn't
        // use the camera fields.
        const f32 rw = static_cast<f32>(in.render_size.width);
        const f32 rh = static_cast<f32>(in.render_size.height);
        sl::Constants constants{};
        constants.cameraViewToClip = Identity();
        constants.clipToCameraView = Identity();
        constants.clipToLensClip = Identity();
        constants.clipToPrevClip = Identity();
        constants.prevClipToClip = Identity();
        constants.jitterOffset = {in.jitter[0], in.jitter[1]};
        // Streamline wants motion in [-1,1] screen units; ours turns into render pixels.
        constants.mvecScale = {in.motion_vector_scale[0] / rw, in.motion_vector_scale[1] / rh};
        constants.cameraPinholeOffset = {0.0f, 0.0f};
        constants.cameraPos = {0.0f, 0.0f, 0.0f};
        constants.cameraUp = {0.0f, 1.0f, 0.0f};
        constants.cameraRight = {1.0f, 0.0f, 0.0f};
        constants.cameraFwd = {0.0f, 0.0f, 1.0f};
        constants.cameraNear = 0.1f;
        constants.cameraFar = 1000.0f;
        constants.cameraFOV = 1.0f;
        constants.cameraAspectRatio = rw / rh;
        constants.depthInverted = in.depth_inverted ? sl::eTrue : sl::eFalse;
        constants.cameraMotionIncluded = sl::eTrue;
        constants.motionVectors3D = sl::eFalse;
        constants.reset = reset ? sl::eTrue : sl::eFalse;
        constants.motionVectorsJittered = sl::eFalse;

        sl::Resource color = Resource(in.color.image, in.color.view, in.color.format,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, in.render_size,
                                      VK_IMAGE_USAGE_SAMPLED_BIT);
        sl::Resource depth = Resource(in.depth.image, in.depth.view, in.depth.format,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, in.render_size,
                                      VK_IMAGE_USAGE_SAMPLED_BIT);
        sl::Resource motion = Resource(in.motion_vectors.image, in.motion_vectors.view,
                                       in.motion_vectors.format,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, in.render_size,
                                       VK_IMAGE_USAGE_SAMPLED_BIT);
        sl::Resource output = Resource(output_image_handle, output_view_handle, OUTPUT_FORMAT,
                                       VK_IMAGE_LAYOUT_GENERAL, in.upscale_size, OUTPUT_USAGE);
        const sl::Extent render_area{0, 0, in.render_size.width, in.render_size.height};
        const sl::Extent output_area{0, 0, in.upscale_size.width, in.upscale_size.height};
        // Local tags: everything stays put until the evaluation is recorded.
        sl::ResourceTag color_tag{&color, sl::kBufferTypeScalingInputColor,
                                  sl::ResourceLifecycle::eValidUntilEvaluate, &render_area};
        sl::ResourceTag depth_tag{&depth, sl::kBufferTypeDepth,
                                  sl::ResourceLifecycle::eValidUntilEvaluate, &render_area};
        sl::ResourceTag motion_tag{&motion, sl::kBufferTypeMotionVectors,
                                   sl::ResourceLifecycle::eValidUntilEvaluate, &render_area};
        sl::ResourceTag output_tag{&output, sl::kBufferTypeScalingOutputColor,
                                   sl::ResourceLifecycle::eValidUntilEvaluate, &output_area};
        // Of the masks, Streamline 2.14.16 only keeps the content of this one: it takes the
        // others' layout as undefined (dlssEntry.cpp, cacheState without a state).
        sl::Resource mask = Resource(mask_image_handle, mask_view_handle, MASK_FORMAT,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, in.render_size,
                                     MASK_USAGE);
        sl::ResourceTag mask_tag{&mask, sl::kBufferTypeBiasCurrentColorHint,
                                 sl::ResourceLifecycle::eValidUntilEvaluate, &render_area};
        const sl::BaseStructure* inputs[] = {&viewport,   &color_tag,  &depth_tag,
                                             &motion_tag, &output_tag, &mask_tag};
        const u32 input_count = static_cast<u32>(std::size(inputs)) - (in.full_mask ? 0 : 1);
        const std::array to_general{
            Barrier(in.color, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | WRITES,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
            Barrier(in.depth, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | WRITES,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
            Barrier(in.motion_vectors, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | WRITES,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
        };
        const VkMemoryBarrier output_written{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        };
        sl::Result api_result = sl::Result::eOk;
        const auto result = VideoCommon::RecordDlssEvaluation(
            [&] {
                if (!options_changed) {
                    return true;
                }
                namespace Mode = VideoCommon::DlssMode;
                auto validated = options;
                const auto selection = Mode::Select(
                    requested, {in.render_size.width, in.render_size.height},
                    {in.upscale_size.width, in.upscale_size.height},
                    [&](Settings::NvidiaDlssQuality mode) -> std::optional<Mode::Range> {
                        validated.mode = ModeFor(mode);
                        sl::DLSSOptimalSettings optimal{};
                        const auto query =
                            reinterpret_cast<PFun_slDLSSGetOptimalSettings*>(get_optimal_settings);
                        api_result = query(validated, optimal);
                        if (api_result != sl::Result::eOk) {
                            return std::nullopt;
                        }
                        return Mode::Range{{optimal.renderWidthMin, optimal.renderHeightMin},
                                           {optimal.renderWidthMax, optimal.renderHeightMax}};
                    });
                if (selection.fallback) {
                    const Mode::Range range = selection.requested_range.value_or(Mode::Range{});
                    LOG_WARNING(
                        Render_Vulkan,
                        "NVIDIA DLSS requested {} but using {} for {}x{} -> {}x{}; "
                        "requested range {}x{} to {}x{} (query {})",
                        Settings::CanonicalizeEnum(requested),
                        selection.mode ? Settings::CanonicalizeEnum(*selection.mode) : "FSR 3.1",
                        in.render_size.width, in.render_size.height, in.upscale_size.width,
                        in.upscale_size.height, range.min.width, range.min.height, range.max.width,
                        range.max.height, selection.requested_range ? "supported" : "unavailable");
                }
                if (!selection.mode) {
                    // What each mode takes for this output (a tester's 1440p -> 8K found none,
                    // 2026-11-18; Ultra Performance should take exactly 3x).
                    std::string ranges;
                    for (const auto mode :
                         {Settings::NvidiaDlssQuality::Quality, Settings::NvidiaDlssQuality::Balanced,
                          Settings::NvidiaDlssQuality::Performance,
                          Settings::NvidiaDlssQuality::UltraPerformance}) {
                        auto probe = options;
                        probe.mode = ModeFor(mode);
                        sl::DLSSOptimalSettings optimal{};
                        const auto query =
                            reinterpret_cast<PFun_slDLSSGetOptimalSettings*>(get_optimal_settings);
                        const sl::Result probe_result = query(probe, optimal);
                        ranges += fmt::format(
                            "{}{}: {}", ranges.empty() ? "" : "; ",
                            Settings::CanonicalizeEnum(mode),
                            probe_result == sl::Result::eOk
                                ? fmt::format("optimal {}x{}, {}x{} to {}x{}",
                                              optimal.optimalRenderWidth,
                                              optimal.optimalRenderHeight, optimal.renderWidthMin,
                                              optimal.renderHeightMin, optimal.renderWidthMax,
                                              optimal.renderHeightMax)
                                : fmt::format("query result {}", static_cast<int>(probe_result)));
                    }
                    LOG_WARNING(Render_Vulkan,
                                "No NVIDIA DLSS mode accepts {}x{} -> {}x{} (output asked {}x{}): {}",
                                in.render_size.width, in.render_size.height, in.upscale_size.width,
                                in.upscale_size.height, options.outputWidth, options.outputHeight,
                                ranges);
                    return false;
                }
                validated.mode = ModeFor(*selection.mode);
                evaluated_mode = *selection.mode;
                LOG_INFO(Render_Vulkan,
                         "NVIDIA DLSS ({}): {}x{} -> {}x{}, mode {}, preset {} ({}), {}",
                         ahead ? "ahead of the game" : "Streamline", in.render_size.width,
                         in.render_size.height, in.upscale_size.width, in.upscale_size.height,
                         Settings::CanonicalizeEnum(*selection.mode),
                         static_cast<int>(validated.dlaaPreset),
                         Settings::CanonicalizeEnum(effective_preset),
                         validated.colorBuffersHDR == sl::eTrue ? "HDR" : "LDR");
                const auto set = reinterpret_cast<PFun_slDLSSSetOptions*>(set_options);
                api_result = set(viewport, validated);
                return api_result == sl::Result::eOk;
            },
            [&] {
                api_result = api.get_new_frame_token(frame, &index);
                return api_result == sl::Result::eOk && frame;
            },
            [&] {
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, {}, {}, to_read);
            },
            [&] {
                api_result = api.set_constants(constants, *frame, viewport);
                return api_result == sl::Result::eOk;
            },
            [&] {
                // HEADCHI_GPU_PASSES: Streamline records straight into the command buffer.
                const bool timed = options_changed && (ahead || (time_first_evaluation.load() &&
                                                                 time_first_evaluation.exchange(false)));
                vk::NoteLabelledWork(*cmdbuf, "dlss", true);
                const auto start = timed ? std::chrono::steady_clock::now()
                                         : std::chrono::steady_clock::time_point{};
                api_result = api.evaluate_feature(sl::kFeatureDLSS, *frame, inputs, input_count,
                                                  reinterpret_cast<sl::CommandBuffer*>(*cmdbuf));
                const auto end = timed ? std::chrono::steady_clock::now() : start;
                vk::NoteLabelledWork(*cmdbuf, "dlss", false);
                if (timed) {
                    LOG_INFO(Render_Vulkan,
                             "NVIDIA DLSS: {} took {:.1f} ms in slEvaluateFeature, Streamline "
                             "result {}",
                             ahead ? "the evaluation ahead of the game"
                                   : "the game's first evaluation",
                             Milliseconds(end - start), static_cast<int>(api_result));
                }
                if (api_result == sl::Result::eWarnOutOfVRAM && !vram_warned.exchange(true)) {
                    LOG_WARNING(Render_Vulkan, "NVIDIA DLSS: Streamline reports the VRAM budget is "
                                               "used up; DLSS stays on");
                }
                return Evaluated(api_result);
            },
            [&] {
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, output_written, {},
                                       to_general);
            });
        if (result != VideoCommon::DlssEvaluationResult::Succeeded && !failed.exchange(true)) {
            LOG_ERROR(Render_Vulkan,
                      "NVIDIA DLSS failed at stage {} (Streamline result {}): {}",
                      static_cast<int>(result), static_cast<int>(api_result),
                      ahead ? "not made ahead, the first 3D scene makes it"
                            : "it is off for the rest of this session");
        }
        if (result != VideoCommon::DlssEvaluationResult::Succeeded) {
            clear_output();
            return;
        }
        if (ahead) {
            return;
        }
        last_evaluation.store(static_cast<u32>(evaluated_mode) |
                                  (static_cast<u32>(requested) << 8) |
                                  (static_cast<u32>(preset_setting) << 16),
                              std::memory_order_relaxed);
        last_sizes.store((in.render_size.height & 0xffff) | (in.upscale_size.height << 16),
                         std::memory_order_relaxed);
        evaluations.fetch_add(1, std::memory_order_release);
    });
    // DLSS binds its own pipelines and descriptors on the command buffer.
    scheduler.InvalidateState();
    scheduler.DisturbVertexBindings(); // conservative: its recording is not ours
    return true;
}

VideoCore::DlssStatus StreamlineDlssUpscaler::Status() {
    const u64 count = evaluations.load(std::memory_order_acquire);
    const u32 last = last_evaluation.load(std::memory_order_relaxed);
    const u32 sizes = last_sizes.load(std::memory_order_relaxed);
    return {
        .evaluations = count,
        .mode = static_cast<Settings::NvidiaDlssQuality>(last & 0xff),
        .requested = static_cast<Settings::NvidiaDlssQuality>((last >> 8) & 0xff),
        .preset = static_cast<Settings::DlssPreset>((last >> 16) & 0xff),
        .render_height = sizes & 0xffff,
        .output_height = sizes >> 16,
    };
}

void MakeDlssAhead(const Device& device, Scheduler& scheduler, MemoryAllocator& memory_allocator,
                   u64 title_id, const std::function<void(std::size_t)>& tell) {
    namespace Warm = VideoCommon::DlssWarm;
    const auto mode = Warm::ParseSwitch(std::getenv("HEADCHI_DLSS_WARM"));
    time_first_evaluation = mode != Warm::Switch::Off;
    if (mode != Warm::Switch::Warm || title_id != 0x0400486024DEC000ULL ||
        !Streamline::IsDlssAvailable() ||
        ResolveOcarinaUpscaler(device) != VideoCommon::OcarinaUpscaleBackend::Dlss) {
        return;
    }
    const Warm::LoadingNote note{tell};
    const auto start = std::chrono::steady_clock::now();
    const Warm::Sizes sizes = Warm::OcarinaSizes(
        Settings::OcarinaMaxResolutionOn(),
        Settings::OcarinaRenderHeightFor(Settings::AppliedOcarinaRenderHeight()),
        OcarinaUpscaleOutput(device).height,
        Settings::GetNvidiaDlssRuntimeSettings().quality == Settings::NvidiaDlssQuality::Native);
    const VkExtent2D render{sizes.render_width, sizes.render_height};

    // Colour, depth and motion, in the formats of vk_ocarina_camera_motion.cpp.
    struct Input {
        VkFormat format;
        VkImageAspectFlags aspect;
        VkImageUsageFlags usage;
    };
    static constexpr std::array INPUTS{
        Input{VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, 0},
        Input{VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT,
              VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT},
        Input{VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, 0},
    };
    std::array<vk::Image, INPUTS.size()> images;
    std::array<vk::ImageView, INPUTS.size()> views;
    std::array<StreamlineDlssUpscaler::Image, INPUTS.size()> inputs;
    std::optional<StreamlineDlssUpscaler> upscaler;
    // Whatever was recorded has to leave the card before anything above goes, on every way out: this
    // stands below the objects it protects, so it runs first. A failed wait (a lost device, no
    // memory) ends the process as it does in a game, the reason logged by the semaphore: noexcept,
    // so that nothing the card may still use is destroyed on the way.
    struct Drain {
        Scheduler& scheduler;
        bool done{};
        void Now() noexcept {
            if (!done) {
                done = true;
                scheduler.Finish();
                scheduler.WaitWorker(); // its thread has left vkQueueSubmit: Release waits for idle
            }
        }
        ~Drain() {
            Now();
        }
    } drain{scheduler};
    bool accepted = false;
    try {
        upscaler.emplace(device, scheduler, memory_allocator, true);
        for (size_t i = 0; i < INPUTS.size(); ++i) {
            const VkImageSubresourceRange range{
                .aspectMask = INPUTS[i].aspect,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            };
            images[i] = memory_allocator.CreateImage(VkImageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = INPUTS[i].format,
                .extent = {render.width, render.height, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                         INPUTS[i].usage,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            });
            views[i] = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .image = *images[i],
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = INPUTS[i].format,
                .components{},
                .subresourceRange = range,
            });
            inputs[i] = {*views[i], *images[i], INPUTS[i].format, range, INPUTS[i].aspect};
        }
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([inputs](vk::CommandBuffer cmdbuf) {
            const auto all = [&](VkAccessFlags src, VkAccessFlags dst, VkImageLayout from,
                                 VkImageLayout to) {
                return std::array{Barrier(inputs[0], src, dst, from, to),
                                  Barrier(inputs[1], src, dst, from, to),
                                  Barrier(inputs[2], src, dst, from, to)};
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, {}, {},
                                   all(0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL));
            cmdbuf.ClearColorImage(inputs[0].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   VkClearColorValue{}, inputs[0].range);
            cmdbuf.ClearDepthStencilImage(inputs[1].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          VkClearDepthStencilValue{1.0f, 0}, inputs[1].range);
            cmdbuf.ClearColorImage(inputs[2].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   VkClearColorValue{}, inputs[2].range);
            // GENERAL is how Upscale() takes them from the game.
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, {}, {},
                                   all(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       VK_IMAGE_LAYOUT_GENERAL));
        });
        // As OcarinaCameraMotion asks for it, with its colour already tonemapped.
        accepted = upscaler->Upscale({
            .color = inputs[0],
            .depth = inputs[1],
            .motion_vectors = inputs[2],
            .render_size = render,
            .upscale_size = {sizes.output_width, sizes.output_height},
            .jitter = {0.0f, 0.0f},
            .motion_vector_scale = {1.0f, 1.0f},
            .reset = true,
            .depth_inverted = false,
            .hdr = false,
        });
    } catch (const std::exception& error) { // vk::Exception, or no memory while recording
        accepted = false;
        LOG_WARNING(Render_Vulkan, "NVIDIA DLSS ahead of the game: {}", error.what());
    }
    drain.Now();
    accepted = accepted && upscaler && !upscaler->Failed(); // written by the recorded commands, all done now
    StreamlineDlssUpscaler::Released released;
    if (upscaler) {
        released = upscaler->Release();
        upscaler.reset();
    }
    const Warm::Ahead ahead =
        Warm::Judge(accepted, released.idle == VK_SUCCESS && released.result == 0);
    const auto text = fmt::format(
        "NVIDIA DLSS ahead of the game (HEADCHI_DLSS_WARM=1): {}. {:.1f} ms of the loading screen, "
        "vkDeviceWaitIdle result {}, slFreeResources result {}",
        Warm::Text(ahead), Milliseconds(std::chrono::steady_clock::now() - start),
        static_cast<int>(released.idle), released.result);
    if (ahead == Warm::Ahead::Unconfirmed) {
        LOG_INFO(Render_Vulkan, "{}", text);
    } else {
        LOG_WARNING(Render_Vulkan, "{}", text);
    }
}

} // namespace Vulkan
