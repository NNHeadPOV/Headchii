// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later


#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "common/boot_counter.h"
#include "common/logging.h"
#include "common/settings.h"
#include "video_core/host_shaders/blit_color_float_frag_spv.h"
#include "video_core/host_shaders/blit_color_srgb_to_linear_frag_spv.h"
#include "video_core/host_shaders/full_screen_triangle_vert_spv.h"
#include "video_core/renderer_vulkan/nvn/nvn_command_stream.h"
#include "video_core/renderer_vulkan/nvn/nvn_compute_chain.h"
#include "video_core/renderer_vulkan/nvn/nvn_draw.h"
#include "video_core/renderer_vulkan/nvn/nvn_format.h"
#include "video_core/renderer_vulkan/present/fsr.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/surface.h"
#include "video_core/upscaler.h"

namespace Vulkan::Nvn {

namespace {

void TimeUpscale(std::optional<GpuProf::Scope>& scope, GpuProf::Flight* flight, DrawHost& host,
                 u64 part, u32 width, u32 height) {
    scope.reset();
    if (flight != nullptr) {
        scope.emplace(flight, host.HostCmd(),
                      GpuProf::Tag{.kind = GpuProf::Kind::Copy,
                                   .count = 1,
                                   .hash_a = part,
                                   .width = width,
                                   .height = height});
    }
}

void LogUpscaleStage(std::string_view what, const char* stage) {
    static Common::BootCounter boot;
    static std::set<std::pair<std::string, std::string>> logged;
    if (boot.First()) {
        logged.clear();
    }
    if (logged.emplace(what, stage).second) {
        LOG_INFO(Render_Vulkan, "[nvn] {} replaced by {} stage", what, stage);
    }
}

void LogNetworkReplacement(const char* stage, const VideoCore::Upscaler::Rect& input,
                           const VideoCore::Upscaler::Rect& output, std::string_view basis,
                           bool decodes_srgb) {
    static Common::BootCounter boot;
    static std::set<std::string> logged;
    if (boot.First()) {
        logged.clear();
    }
    std::string line = fmt::format("NDSR upscale replaced by {} (input {}x{} -> {}x{} {}", stage,
                                   input.width, input.height, output.width, output.height, basis);
    if (decodes_srgb) {
        line += ", sRGB decode";
    }
    line += ')';
    if (logged.insert(line).second) {
        LOG_INFO(Render_Vulkan, "[nvn] {}", line);
    }
}

void LogMovieReplacement(const char* stage, const VideoCore::Upscaler::Rect& input,
                         const VideoCore::Upscaler::Rect& output, VkFormat in_fmt,
                         VkFormat out_fmt) {
    static Common::BootCounter boot;
    static std::set<std::string> logged;
    if (boot.First()) {
        logged.clear();
    }
    std::string line = fmt::format(
        "movie upscale network replaced by {} (input {}x{} fmt {} -> {}x{} fmt {})", stage,
        input.width, input.height, static_cast<u32>(in_fmt), output.width, output.height,
        static_cast<u32>(out_fmt));
    if (logged.insert(line).second) {
        LOG_INFO(Render_Vulkan, "[nvn] {}", line);
    }
}

[[nodiscard]] u32 LevelSize(u32 size, u32 level) {
    return (std::max)(size >> level, 1u);
}

void NoteUpscale(Context::Impl& impl, const auto& job, std::string_view stage) {
    using VideoCore::GameFrameSize::Stage;
    const bool keep_scene_stage = !impl.game_dlss_outputs.empty() && !job.game_dlss;
    impl.ndsr_upscaled_since_present = true;
    if (job.game_dlss) {
        impl.game_dlss_outputs.push_back(job.output_rect);
    }
    if (!keep_scene_stage) {
        impl.upscaled_stage = stage == "FSR1" ? Stage::Fsr1 : Stage::Bilinear;
        impl.upscaled_input_width = job.input_rect.width;
        impl.upscaled_input_height = job.input_rect.height;
        const u64 size = u64{job.input_rect.width} << 32 | job.input_rect.height;
        const u64 previous = impl.stats.render_size.exchange(size, std::memory_order_relaxed);
        if (previous != 0 && previous != size) {
            impl.stats.render_size_changes.fetch_add(1, std::memory_order_relaxed);
        }
    }
    impl.upscaled_output_width = job.output_rect.width;
    impl.upscaled_output_height = job.output_rect.height;
}

[[nodiscard]] VkFormat ViewFormat(const Texture& texture, VkFormat requested) {
    return requested != VK_FORMAT_UNDEFINED ? requested : texture.host.format;
}

struct UpscaleDecodePushConstants {
    std::array<f32, 2> tex_scale;
    std::array<f32, 2> tex_offset;
};
static_assert(sizeof(UpscaleDecodePushConstants) == 16);

struct UpscaleDecodeDescriptors {
    vk::DescriptorPool pool;
    vk::DescriptorSets sets;
};

}

UpscaleDecodePipelines::UpscaleDecodePipelines(const Device& device) {
    vert = BuildShader(device, FULL_SCREEN_TRIANGLE_VERT_SPV);
    const VkDescriptorSetLayoutBinding binding{
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        .pImmutableSamplers = nullptr,
    };
    set_layout = device.GetLogical().CreateDescriptorSetLayout({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .bindingCount = 1,
        .pBindings = &binding,
    });
    const VkPushConstantRange range{
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
        .offset = 0,
        .size = sizeof(UpscaleDecodePushConstants),
    };
    layout = device.GetLogical().CreatePipelineLayout({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = set_layout.address(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    });
}

VkPipeline UpscaleDecodePipelines::Get(const Device& device, VkRenderPass render_pass,
                                       bool decode_srgb) {
    auto& pipelines = variants[decode_srgb];
    for (auto& [existing, pipeline] : pipelines) {
        if (existing == render_pass) {
            return *pipeline;
        }
    }
    const auto frag = decode_srgb ? BuildShader(device, BLIT_COLOR_SRGB_TO_LINEAR_FRAG_SPV)
                                  : BuildShader(device, BLIT_COLOR_FLOAT_FRAG_SPV);
    const std::array<VkPipelineShaderStageCreateInfo, 2> stages{{
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = *vert,
            .pName = "main",
            .pSpecializationInfo = nullptr,
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = *frag,
            .pName = "main",
            .pSpecializationInfo = nullptr,
        },
    }};
    const VkPipelineVertexInputStateCreateInfo vertex_input{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .vertexBindingDescriptionCount = 0,
        .pVertexBindingDescriptions = nullptr,
        .vertexAttributeDescriptionCount = 0,
        .pVertexAttributeDescriptions = nullptr,
    };
    const VkPipelineInputAssemblyStateCreateInfo input_assembly{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .primitiveRestartEnable = VK_FALSE,
    };
    const VkPipelineViewportStateCreateInfo viewport{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .viewportCount = 1,
        .pViewports = nullptr,
        .scissorCount = 1,
        .pScissors = nullptr,
    };
    const VkPipelineRasterizationStateCreateInfo rasterization{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .depthClampEnable = VK_FALSE,
        .rasterizerDiscardEnable = VK_FALSE,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_CLOCKWISE,
        .depthBiasEnable = VK_FALSE,
        .depthBiasConstantFactor = 0.0f,
        .depthBiasClamp = 0.0f,
        .depthBiasSlopeFactor = 0.0f,
        .lineWidth = 1.0f,
    };
    const VkPipelineMultisampleStateCreateInfo multisample{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
        .sampleShadingEnable = VK_FALSE,
        .minSampleShading = 0.0f,
        .pSampleMask = nullptr,
        .alphaToCoverageEnable = VK_FALSE,
        .alphaToOneEnable = VK_FALSE,
    };
    const VkPipelineColorBlendAttachmentState attachment{
        .blendEnable = VK_FALSE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = 0xf,
    };
    const VkPipelineColorBlendStateCreateInfo blend{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .logicOpEnable = VK_FALSE,
        .logicOp = VK_LOGIC_OP_COPY,
        .attachmentCount = 1,
        .pAttachments = &attachment,
        .blendConstants = {0.0f, 0.0f, 0.0f, 0.0f},
    };
    static constexpr std::array dynamic_states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };
    vk::Pipeline pipeline = device.GetLogical().CreateGraphicsPipeline({
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .stageCount = static_cast<u32>(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pTessellationState = nullptr,
        .pViewportState = &viewport,
        .pRasterizationState = &rasterization,
        .pMultisampleState = &multisample,
        .pDepthStencilState = nullptr,
        .pColorBlendState = &blend,
        .pDynamicState = &dynamic,
        .layout = *layout,
        .renderPass = render_pass,
        .subpass = 0,
        .basePipelineHandle = VK_NULL_HANDLE,
        .basePipelineIndex = 0,
    });
    pipelines.emplace_back(render_pass, std::move(pipeline));
    return *pipelines.back().second;
}

bool DrawContext::UpscaleDecodeSrgb(const UpscaleJob& job, VkImageView source_view,
                                    const VideoCore::Upscaler::Rect& source_rect,
                                    VkExtent2D source_extent) {
    Texture& output = *job.output.texture;
    Storage& storage = *output.storage;
    if (source_view == VK_NULL_HANDLE || !output.host.attachable ||
        storage.type != VK_IMAGE_TYPE_2D || source_extent.width == 0 ||
        source_extent.height == 0) {
        return false;
    }
    const VkFormat output_format = ViewFormat(output, job.output.format);
    if (!storage.FormatListAllows(output_format) || storage.pending_unrestricted_formats) {
        if (!host->HostUpgradeImageCaps(storage, false, true)) {
            return false;
        }
    }
    const u32 output_width = LevelSize(output.desc.width, job.output.level);
    const u32 output_height = LevelSize(output.desc.height, job.output.level);
    if (job.output_rect.x > output_width || job.output_rect.y > output_height ||
        job.output_rect.width > output_width - job.output_rect.x ||
        job.output_rect.height > output_height - job.output_rect.y) {
        return false;
    }
    ViewKey output_key{
        .format = output_format,
        .type = VK_IMAGE_VIEW_TYPE_2D,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .base_level = job.output.level,
        .levels = 1,
        .base_layer = job.output.layer,
        .layers = 1,
    };
    const VkImageView output_view = resources.GetView(output, output_key, true);
    if (!output_view) {
        return false;
    }
    RenderPassKey pass_key{};
    pass_key.color[0] = static_cast<s32>(output_format);
    pass_key.samples = static_cast<u32>(VK_SAMPLE_COUNT_1_BIT);
    const VkRenderPass render_pass = resources.Cache().GetRenderPass(pass_key);
    if (!render_pass) {
        return false;
    }
    const VkPipeline decode_pipeline =
        resources.upscale_decode.Get(impl.device, render_pass, job.decode_srgb);
    if (!decode_pipeline) {
        return false;
    }
    const VkPipelineLayout layout = *resources.upscale_decode.layout;
    auto descriptors = std::make_shared<UpscaleDecodeDescriptors>();
    auto framebuffer = std::make_shared<vk::Framebuffer>();
    try {
        const vk::Device& logical = impl.device.GetLogical();
        const VkDescriptorPoolSize pool_size{
            .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
        };
        descriptors->pool = logical.CreateDescriptorPool({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .maxSets = 1,
            .poolSizeCount = 1,
            .pPoolSizes = &pool_size,
        });
        const VkDescriptorSetLayout set_layout = *resources.upscale_decode.set_layout;
        descriptors->sets = descriptors->pool.Allocate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .pNext = nullptr,
            .descriptorPool = *descriptors->pool,
            .descriptorSetCount = 1,
            .pSetLayouts = &set_layout,
        });
        if (descriptors->sets.IsOutOfPoolMemory()) {
            return false;
        }
        const VkDescriptorImageInfo source_info{
            .sampler = *resources.fallback_sampler,
            .imageView = source_view,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        const VkWriteDescriptorSet write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = descriptors->sets[0],
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &source_info,
            .pBufferInfo = nullptr,
            .pTexelBufferView = nullptr,
        };
        logical.UpdateDescriptorSets(write, {});
        *framebuffer = logical.CreateFramebuffer({
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .renderPass = render_pass,
            .attachmentCount = 1,
            .pAttachments = &output_view,
            .width = output_width,
            .height = output_height,
            .layers = 1,
        });
    } catch (const vk::Exception& exception) {
        LOG_ERROR(Render_Vulkan, "[nvn] sRGB decode pass setup failed: {}", exception.what());
        return false;
    }
    host->HostTransition(storage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    host->HostFlushBarrier();
    const VkRect2D rect{
        .offset = {static_cast<s32>(job.output_rect.x), static_cast<s32>(job.output_rect.y)},
        .extent = {job.output_rect.width, job.output_rect.height},
    };
    const VkRenderPassBeginInfo begin{
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .pNext = nullptr,
        .renderPass = render_pass,
        .framebuffer = **framebuffer,
        .renderArea = rect,
        .clearValueCount = 0,
        .pClearValues = nullptr,
    };
    host->HostBarrierBeforePass();
    vk::CommandBuffer cmd = host->HostCmd();
    cmd.BeginRenderPass(begin, VK_SUBPASS_CONTENTS_INLINE);
    cmd.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, decode_pipeline);
    const VkDescriptorSet descriptor_set = descriptors->sets[0];
    cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, descriptor_set, {});
    const VkViewport viewport{
        .x = static_cast<f32>(rect.offset.x),
        .y = static_cast<f32>(rect.offset.y),
        .width = static_cast<f32>(rect.extent.width),
        .height = static_cast<f32>(rect.extent.height),
        .minDepth = 0.0f,
        .maxDepth = 1.0f,
    };
    cmd.SetViewport(0, std::span{&viewport, 1});
    cmd.SetScissor(0, std::span{&rect, 1});
    const UpscaleDecodePushConstants push{
        .tex_scale = {static_cast<f32>(source_rect.width) / source_extent.width,
                      static_cast<f32>(source_rect.height) / source_extent.height},
        .tex_offset = {static_cast<f32>(source_rect.x) / source_extent.width,
                       static_cast<f32>(source_rect.y) / source_extent.height},
    };
    cmd.PushConstants(layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push), &push);
    cmd.Draw(3, 1, 0, 0);
    cmd.EndRenderPass();
    host->HostFlight().keepalive.push_back(std::move(descriptors));
    host->HostFlight().keepalive.push_back(std::move(framebuffer));
    host->HostMarkWritten();
    host->HostTransition(storage, VK_IMAGE_LAYOUT_GENERAL);
    host->HostNoteTouched(job.output.texture->storage);
    return true;
}

bool DrawContext::RunUpscale(const UpscaleJob& job, const char*& stage) {
    Texture& input = *job.input.texture;
    Texture& output = *job.output.texture;
    if (!input.storage->image || !output.storage->image) {
        return false;
    }
    const VideoCore::Upscaler::Rect& input_rect = job.input_rect;
    const VideoCore::Upscaler::Rect& output_rect = job.output_rect;
    const VkImageSubresourceLayers input_layers{VK_IMAGE_ASPECT_COLOR_BIT, job.input.level,
                                                job.input.layer, 1};
    const VkImageSubresourceLayers output_layers{VK_IMAGE_ASPECT_COLOR_BIT, job.output.level,
                                                 job.output.layer, 1};
    const bool same_extent =
        input_rect.width == output_rect.width && input_rect.height == output_rect.height;
    const bool use_fsr = job.ndsr_backend == VideoCore::Upscaler::Backend::Fsr && !same_extent;
    stage = same_extent ? "copy (1:1)" : use_fsr ? "bilinear (FSR unavailable)" : "bilinear";
    const bool reinterpret_view = ViewFormat(input, job.input.format) != input.storage->host.format ||
                                  ViewFormat(output, job.output.format) != output.storage->host.format;
    const bool draw_output =
        job.decode_srgb || reinterpret_view ||
        (job.ndsr_backend &&
         (!impl.device.IsFormatSupported(input.storage->host.format, VK_FORMAT_FEATURE_BLIT_SRC_BIT,
                                         FormatType::Optimal) ||
          !impl.device.IsFormatSupported(output.storage->host.format, VK_FORMAT_FEATURE_BLIT_DST_BIT,
                                         FormatType::Optimal)));
    const bool attachable = output.host.attachable &&
                            (output.storage->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0;
    if (job.ndsr_backend && (!same_extent || draw_output) &&
        !impl.device.IsFormatSupported(input.host.format,
                                       VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT,
                                       FormatType::Optimal)) {
        return false;
    }
    const auto input_view_of = [&]() -> VkImageView {
        ViewKey key{
            .format = ViewFormat(input, job.input.format),
            .type = VK_IMAGE_VIEW_TYPE_2D,
            .aspect = input.storage->aspect,
            .base_level = job.input.level,
            .levels = 1,
            .base_layer = job.input.layer,
            .layers = 1,
        };
        if ((!input.storage->FormatListAllows(key.format) ||
             input.storage->pending_unrestricted_formats) &&
            !host->HostUpgradeImageCaps(*input.storage, false, true)) {
            return VK_NULL_HANDLE;
        }
        return resources.GetView(input, key);
    };
    std::optional<GpuProf::Scope> timed;
    VkImageView source_view = VK_NULL_HANDLE;
    if (use_fsr || draw_output) {
        source_view = input_view_of();
        if (!input.storage->image) {
            return false;
        }
    }
    host->HostTransition(*input.storage, VK_IMAGE_LAYOUT_GENERAL);
    const VkExtent2D input_extent{LevelSize(input.desc.width, job.input.level),
                                  LevelSize(input.desc.height, job.input.level)};
    if (use_fsr && source_view && attachable) {
        const VkExtent2D extent{output_rect.width, output_rect.height};
        try {
            auto& fsr = resources.ndsr_fsr;
            if (!fsr || fsr->Extent().width != extent.width || fsr->Extent().height != extent.height) {
                fsr = std::make_shared<FSR>(impl.device, *impl.allocator, 1, extent);
            }
            host->HostFlight().keepalive.push_back(fsr);
            host->HostFlushBarrier();
            TimeUpscale(timed, ProfFlight(), *host, GpuProf::SUB_UPSCALE_RUN, extent.width,
                        extent.height);
            const VkRect2D crop{
                .offset = {static_cast<s32>(input_rect.x), static_cast<s32>(input_rect.y)},
                .extent = {input_rect.width, input_rect.height},
            };
            if (auto recording = fsr->Record(impl.device, host->HostCmd(), source_view,
                                             input_extent, crop)) {
                host->HostFlight().keepalive.push_back(recording);
                TimeUpscale(timed, ProfFlight(), *host, GpuProf::SUB_UPSCALE_OUTPUT, extent.width,
                            extent.height);
                if (UpscaleDecodeSrgb(job, recording->result, {0, 0, extent.width, extent.height},
                                      extent)) {
                    stage = "FSR1";
                    return true;
                }
            }
        } catch (const vk::Exception& exception) {
            if (exception.GetResult() == VK_ERROR_DEVICE_LOST) {
                throw;
            }
            LOG_WARNING(Render_Vulkan, "[nvn] NDSR FSR1 setup failed: {}", exception.what());
        }
    }
    TimeUpscale(timed, ProfFlight(), *host, GpuProf::SUB_UPSCALE_OUTPUT, output_rect.width,
                output_rect.height);
    if (source_view && draw_output && (!job.ndsr_backend || attachable)) {
        host->HostFlushBarrier();
        if (UpscaleDecodeSrgb(job, source_view, input_rect, input_extent)) {
            return true;
        }
    }
    if (job.ndsr_backend && draw_output) {
        return false;
    }
    host->HostTransition(*output.storage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    host->HostFlushBarrier();
    const VkFilter filter = same_extent ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    const VkImageBlit region{
        .srcSubresource = input_layers,
        .srcOffsets = {{static_cast<s32>(input_rect.x), static_cast<s32>(input_rect.y), 0},
                       {static_cast<s32>(input_rect.x + input_rect.width),
                        static_cast<s32>(input_rect.y + input_rect.height), 1}},
        .dstSubresource = output_layers,
        .dstOffsets = {{static_cast<s32>(output_rect.x), static_cast<s32>(output_rect.y), 0},
                       {static_cast<s32>(output_rect.x + output_rect.width),
                        static_cast<s32>(output_rect.y + output_rect.height), 1}},
    };
    host->HostCmd().BlitImage(*input.storage->image, VK_IMAGE_LAYOUT_GENERAL,
                              *output.storage->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              region, filter);
    host->HostTransition(*output.storage, VK_IMAGE_LAYOUT_GENERAL);
    host->HostNoteTouched(job.output.texture->storage);
    return true;
}

bool DrawContext::UpscaleTwinOf(Texture& texture, u32 level, std::shared_ptr<Texture>& out,
                                const char** why) {
    const auto refuse = [&](const char* reason) {
        if (why != nullptr) {
            *why = reason;
        }
        return false;
    };
    Storage& storage = *texture.storage;
    if (!storage.scaled) {
        return refuse("the image was never drawn at the scaled size");
    }
    if (storage.scale_owner != nullptr) {
        return refuse("the image is itself a twin");
    }
    if (level != 0) {
        return refuse("mip level above 0");
    }
    if (!Rescale::TwinIsCurrent(storage.scale_state)) {
        return refuse("the twin is stale: the guest-sized image was written after it");
    }
    if (host->HostNeedsNativeUpdate(storage)) {
        return refuse("the twin lacks guest bytes written to the image");
    }
    out = impl.ScaledTextureOf(texture);
    if (out == nullptr || !impl.EnsureImage(*out->storage)) {
        return refuse("the twin image could not be created");
    }
    return true;
}

VideoCore::Upscaler::Backend DrawContext::SelectedUpscaleBackend(
    Settings::Upscaler requested) const {
    return VideoCore::Upscaler::SelectBackend(requested, false);
}

void DrawContext::NoteComputeChain(const VC::DescriptorLayout& layout) {
    const auto entry = ComputeChainEntryOf(
        layout.bindings, [&](const VC::DescriptorBinding& binding, u32 element) -> u64 {
            const VC::HandleRef texture_ref = VC::HandleElement(binding.texture, element);
            const VC::HandleRef sampler_ref = VC::HandleElement(binding.sampler, element);
            const auto kind = binding.kind == VC::DescriptorKind::StorageImage
                                  ? VC::HandleWordKind::Image
                                  : VC::HandleWordKind::Texture;
            const auto word =
                IsUniformHandlePair(texture_ref, sampler_ref)
                    ? ReadUniformHandlePair(STAGE_COMPUTE, texture_ref, sampler_ref, kind)
                    : ReadBindingHandleWord(layout, binding, texture_ref, kind, element);
            const auto& texture = TextureOfId(VC::TextureIdOf(word.value_or(0)));
            return texture ? VideoCore::Upscaler::NetworkTextureSerial(texture->serial,
                                                                      texture->desc.view_of)
                           : 0;
        });
    impl.compute_chain[impl.compute_chain_next] = entry;
    impl.compute_chain_next = (impl.compute_chain_next + 1) % impl.compute_chain.size();
    impl.compute_chain_count =
        (std::min)(impl.compute_chain_count + 1, static_cast<u32>(impl.compute_chain.size()));
}

bool DrawContext::ComputeProgramUsesTensorMath(u64 hash, const std::vector<u8>& code,
                                               u32 instruction_bytes) {
    const auto [it, inserted] = impl.program_tensor_math.try_emplace(hash, false);
    if (inserted) {
        const size_t bytes = (std::min<size_t>)(code.size(), instruction_bytes);
        it->second = VideoCore::Upscaler::CodeUsesTensorMath({code.data(), bytes});
    }
    return it->second;
}

bool DrawContext::ComputeProgramDecodesSrgb(u64 hash, const std::vector<u8>& code,
                                            u32 instruction_bytes) {
    const auto [it, inserted] = impl.program_decodes_srgb.try_emplace(hash, false);
    if (inserted) {
        const size_t bytes = (std::min<size_t>)(code.size(), instruction_bytes);
        it->second = VideoCore::Upscaler::CodeDecodesSrgb({code.data(), bytes});
    }
    return it->second;
}

bool DrawContext::UpscaleNetwork(const VideoCore::Upscaler::Rect& input_rect,
                                 const VideoCore::Upscaler::Rect& output_rect, u32 output_id,
                                 bool decodes_srgb) {
    const StageBindings& bound = stages[STAGE_COMPUTE];
    if (bound.combined.empty()) {
        return false;
    }
    const u32 input_id = VideoCommon::Nvn::TextureIdOf(static_cast<u32>(bound.combined[0]));
    const std::shared_ptr<Texture> network_input = TextureOfId(input_id);
    const std::shared_ptr<Texture> output = TextureOfId(output_id);
    if (!network_input || !output || !network_input->storage || !output->storage) {
        static Common::BootCounter resource_logged;
        if (resource_logged.First()) {
            LOG_INFO(Render_Vulkan,
                     "[nvn] NDSR replacement skipped (resources): input={} output={} "
                     "input storage={} output storage={}",
                     network_input != nullptr, output != nullptr,
                     network_input && network_input->storage, output && output->storage);
        }
        return false;
    }
    const auto is_colour = [&](u64 serial) {
        const auto it = impl.textures.find(serial);
        if (it == impl.textures.end() || !it->second || !it->second->storage) {
            return false;
        }
        const Texture& texture = *it->second;
        const Storage& storage = *texture.storage;
        return (storage.aspect & VK_IMAGE_ASPECT_COLOR_BIT) != 0 && !texture.host.depth &&
               !VideoCore::Surface::IsPixelFormatInteger(texture.host.pixel_format) &&
               storage.type == VK_IMAGE_TYPE_2D && storage.samples == VK_SAMPLE_COUNT_1_BIT &&
               texture.desc.width >= input_rect.x + input_rect.width &&
               texture.desc.height >= input_rect.y + input_rect.height;
    };
    std::array<VideoCore::Upscaler::ComputeChainEntry, 16> chain;
    const u32 chain_size = static_cast<u32>(impl.compute_chain.size());
    for (u32 i = 0; i < impl.compute_chain_count; ++i) {
        chain[i] = impl.compute_chain[(impl.compute_chain_next + chain_size - 1 - i) % chain_size];
    }
    const u64 colour_serial = VideoCore::Upscaler::FindNetworkColour(
        {chain.data(), impl.compute_chain_count}, network_input->serial, is_colour);
    const auto colour_it = colour_serial != 0 ? impl.textures.find(colour_serial) : impl.textures.end();
    std::shared_ptr<Texture> colour = colour_it != impl.textures.end() ? colour_it->second : nullptr;
    if (!colour || !is_colour(colour_serial)) {
        static Common::BootCounter no_colour_logged;
        const u64 count = no_colour_logged.Next() + 1;
        if (std::has_single_bit(count)) {
            std::string seen;
            for (u32 i = 0; i < impl.compute_chain_count; ++i) {
                if (std::ranges::find(chain[i].written, network_input->serial) ==
                    chain[i].written.end()) {
                    continue;
                }
                for (const u64 serial : chain[i].sampled) {
                    if (serial == 0) {
                        continue;
                    }
                    const auto it = impl.textures.find(serial);
                    const Texture* texture =
                        it != impl.textures.end() ? it->second.get() : nullptr;
                    const auto writer = std::find_if(
                        chain.begin(), chain.begin() + impl.compute_chain_count,
                        [&](const auto& entry) {
                            return std::ranges::find(entry.written, serial) != entry.written.end();
                        });
                    seen += fmt::format(
                        " t{:x} {}x{} format {}{}{}", serial, texture ? texture->desc.width : 0,
                        texture ? texture->desc.height : 0,
                        texture ? static_cast<u32>(texture->host.format) : 0,
                        is_colour(serial) ? "" : " not a colour",
                        writer != chain.begin() + impl.compute_chain_count
                            ? fmt::format(" written {} dispatches ago", writer - chain.begin() + 1)
                            : std::string{});
                }
                break;
            }
            LOG_WARNING(Render_Vulkan,
                        "[nvn] NDSR upscale not replaced (#{}): no scene colour behind the "
                        "network's input t{:x} {}x{} (format {}); its writer samples:{}; the "
                        "game's own network runs",
                        count, network_input->serial, network_input->desc.width,
                        network_input->desc.height, static_cast<u32>(network_input->host.format),
                        seen.empty() ? " nothing" : seen);
        }
        return false;
    }
    if (output->storage->type != VK_IMAGE_TYPE_2D ||
        output->storage->samples != VK_SAMPLE_COUNT_1_BIT ||
        output->storage->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        VideoCore::Surface::IsPixelFormatInteger(output->host.pixel_format)) {
        return false;
    }
    const bool covers_output = output_rect.x == 0 && output_rect.y == 0 &&
                               output->storage->levels == 1 && output->storage->layers == 1 &&
                               output_rect.width == output->desc.width &&
                               output_rect.height == output->desc.height;
    if (!host->HostEnsureContents(*colour->storage, false) ||
        !host->HostEnsureContents(*output->storage, covers_output)) {
        return false;
    }
    const u64 seq = host->HostFlight().seq;
    impl.NoteUse(*colour, seq);
    impl.NoteUse(*output, seq);

    UpscaleJob job;
    job.input.texture = colour.get();
    job.output.texture = output.get();
    job.input_rect = input_rect;
    job.output_rect = output_rect;
    job.decode_srgb = decodes_srgb;
    job.ndsr_backend = VideoCore::Upscaler::IsUpscaledSize(input_rect, impl.game_dlss_outputs)
                           ? VideoCore::Upscaler::Backend::Bilinear
                           : SelectedUpscaleBackend(VideoCore::Upscaler::Effective());
    const Rescale::Factor factor = impl.RescaleFactor();
    std::shared_ptr<Texture> twin;
    std::string basis = "native";
    if (factor.Active()) {
        const Rescale::Rect scaled = Rescale::ScaleRect(
            factor, {static_cast<s32>(input_rect.x), static_cast<s32>(input_rect.y),
                     input_rect.width, input_rect.height});
        const char* twin_refusal = nullptr;
        if (scaled.width == 0 || scaled.height == 0) {
            basis = "native: empty scaled input rectangle";
        } else if (!VideoCore::Upscaler::UpscaleInputFitsOutput(
                       scaled.width, scaled.height, output_rect.width, output_rect.height)) {
            basis = fmt::format("native: the scaled input {}x{} does not fit the {}x{} output",
                                scaled.width, scaled.height, output_rect.width,
                                output_rect.height);
        } else if (!UpscaleTwinOf(*colour, 0, twin, &twin_refusal) || twin == nullptr) {
            basis = fmt::format("native: no usable colour twin ({})",
                                twin_refusal != nullptr ? twin_refusal : "none");
        } else {
            job.input.texture = twin.get();
            job.input_rect = {static_cast<u32>(scaled.x), static_cast<u32>(scaled.y), scaled.width,
                              scaled.height};
            basis = "twin";
        }
    }
    const char* stage = nullptr;
    if (!RunUpscale(job, stage)) {
        return false;
    }
    NoteUpscale(impl, job, stage);
    LogNetworkReplacement(stage, job.input_rect, job.output_rect, basis, job.decode_srgb);
    return true;
}

bool DrawContext::UpscaleMovieNetwork(Texture& input, Texture& output) {
    if (!input.storage || !output.storage) {
        return false;
    }
    const bool covers_output = output.storage->levels == 1 && output.storage->layers == 1 &&
                               output.desc.width == output.storage->extent.width &&
                               output.desc.height == output.storage->extent.height;
    if (!host->HostEnsureContents(*input.storage, false) ||
        !host->HostEnsureContents(*output.storage, covers_output)) {
        return false;
    }
    const u64 seq = host->HostFlight().seq;
    impl.NoteUse(input, seq);
    impl.NoteUse(output, seq);

    UpscaleJob job;
    job.input.texture = &input;
    job.output.texture = &output;
    job.input_rect = {0, 0, input.desc.width, input.desc.height};
    job.output_rect = {0, 0, output.desc.width, output.desc.height};
    if (input.storage->host.format == VK_FORMAT_A8B8G8R8_UNORM_PACK32 &&
        output.storage->host.format == VK_FORMAT_A8B8G8R8_SRGB_PACK32) {
        job.input.format = VK_FORMAT_A8B8G8R8_SRGB_PACK32;
    }
    const char* stage = nullptr;
    if (!RunUpscale(job, stage)) {
        return false;
    }
    host->HostMarkWritten();
    NoteUpscale(impl, job, stage);
    LogMovieReplacement(stage, job.input_rect, job.output_rect,
                        ViewFormat(input, job.input.format), output.storage->host.format);
    return true;
}

void DrawContext::EvaluateDlssOp(const VC::EvaluateDlssPayload& p) {
    std::array<std::shared_ptr<Texture>, 2> held;
    const auto resolve = [&](size_t slot, const VC::RenderTargetRef& ref, UpscaleImage& image) {
        image = {};
        if (ref.texture.serial == 0) {
            return false;
        }
        const auto it = impl.textures.find(ref.texture.serial);
        if (it == impl.textures.end() || !it->second || !it->second->storage) {
            return false;
        }
        impl.NoteUse(*it->second, host->HostFlight().seq);
        held[slot] = it->second;
        image.texture = it->second.get();
        image.level = ref.texture.level;
        image.layer = ref.texture.layer;
        if (ref.view.set_format) {
            if (const auto format = ResolveHostFormat(impl.device, ref.view.format)) {
                image.format = format->format;
            }
        }
        return true;
    };
    UpscaleJob job;
    if (!resolve(0, p.input, job.input) || !resolve(1, p.output, job.output)) {
        host->HostFailed("EvaluateDlss", "the input or the output texture is not a live texture");
        return;
    }

    const auto usable = [](const UpscaleImage& image) {
        const Storage& storage = *image.texture->storage;
        return image.level < storage.levels && image.layer < storage.layers &&
               storage.type == VK_IMAGE_TYPE_2D && storage.samples == VK_SAMPLE_COUNT_1_BIT;
    };
    const auto level_width = [](const UpscaleImage& image) {
        return LevelSize(image.texture->desc.width, image.level);
    };
    const auto level_height = [](const UpscaleImage& image) {
        return LevelSize(image.texture->desc.height, image.level);
    };
    if (!usable(job.input) || !usable(job.output)) {
        host->HostFailed("EvaluateDlss",
                         fmt::format("the input (level {} layer {}) or the output (level {} layer "
                                     "{}) is not a single-sample 2D level of its texture",
                                     job.input.level, job.input.layer, job.output.level,
                                     job.output.layer));
        return;
    }
    const VideoCore::Upscaler::GameRect game_input{p.input_base.x, p.input_base.y, p.input_width,
                                                   p.input_height};
    const VideoCore::Upscaler::GameRect game_output{p.output_base.x, p.output_base.y,
                                                    p.output_width, p.output_height};
    const auto rects = VideoCore::Upscaler::ClipUpscaleRects(
        game_input, game_output, level_width(job.input), level_height(job.input),
        level_width(job.output), level_height(job.output));
    if (!rects) {
        host->HostFailed(
            "EvaluateDlss",
            fmt::format("input rectangle {},{} {}x{} or output rectangle {},{} {}x{} has no part "
                        "inside its texture level",
                        p.input_base.x, p.input_base.y, p.input_width, p.input_height,
                        p.output_base.x, p.output_base.y, p.output_width, p.output_height));
        return;
    }
    if (rects->clipped) {
        static Common::BootCounter clip_logged;
        if (clip_logged.First()) {
            LOG_WARNING(Render_Vulkan,
                        "[nvn] EvaluateDlss: input rectangle {},{} {}x{} -> output rectangle "
                        "{},{} {}x{} lies partly outside its texture level; upscaling {},{} {}x{} "
                        "-> {},{} {}x{}",
                        p.input_base.x, p.input_base.y, p.input_width, p.input_height,
                        p.output_base.x, p.output_base.y, p.output_width, p.output_height,
                        rects->input.x, rects->input.y, rects->input.width, rects->input.height,
                        rects->output.x, rects->output.y, rects->output.width,
                        rects->output.height);
        }
    }
    job.input_rect = rects->input;
    job.output_rect = rects->output;
    std::shared_ptr<Texture> twin;
    const Rescale::Factor factor = impl.RescaleFactor();
    if (factor.Active()) {
        const Rescale::Rect scaled = Rescale::ScaleRect(
            factor, {static_cast<s32>(job.input_rect.x), static_cast<s32>(job.input_rect.y),
                     job.input_rect.width, job.input_rect.height});
        if (scaled.width && scaled.height && scaled.width <= job.output_rect.width &&
            scaled.height <= job.output_rect.height &&
            UpscaleTwinOf(*job.input.texture, job.input.level, twin)) {
            job.input.texture = twin.get();
            job.input_rect = {static_cast<u32>(scaled.x), static_cast<u32>(scaled.y), scaled.width,
                              scaled.height};
        }
    }

    if ((job.input.texture->storage->aspect & VK_IMAGE_ASPECT_COLOR_BIT) == 0 ||
        (job.output.texture->storage->aspect & VK_IMAGE_ASPECT_COLOR_BIT) == 0) {
        host->HostUnsupported("EvaluateDlss", "the input or the output texture is not a colour image");
        return;
    }
    if (job.input.texture->storage == job.output.texture->storage &&
        job.input.level == job.output.level && job.input.layer == job.output.layer) {
        host->HostFailed("EvaluateDlss", "the input and the output are the same image");
        return;
    }
    const Storage& output_storage = *job.output.texture->storage;
    const bool covers_output =
        job.output_rect.x == 0 && job.output_rect.y == 0 && output_storage.levels == 1 &&
        output_storage.layers == 1 && job.output_rect.width == level_width(job.output) &&
        job.output_rect.height == level_height(job.output);
    if (!host->HostEnsureContents(*job.input.texture->storage, false) ||
        !host->HostEnsureContents(*job.output.texture->storage, covers_output)) {
        host->HostFailed("EvaluateDlss", "the input or the output image could not be created");
        return;
    }

    job.game_dlss = true;

    const char* stage = nullptr;
    if (!RunUpscale(job, stage)) {
        host->HostFailed("EvaluateDlss", "no upscale could be recorded for the output");
        return;
    }
    host->HostMarkWritten();
    NoteUpscale(impl, job, stage);
    LogUpscaleStage("game DLSS evaluation", stage);
}

}
