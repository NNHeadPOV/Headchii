// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <fmt/format.h>

#include "common/display_hdr.h"
#include "common/logging.h"
#include "common/settings.h"
#include "video_core/fsr.h"
#include "video_core/ocarina_hdr.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_fsr3_upscaler.h"
#include "video_core/renderer_vulkan/vk_fsr4_upscaler.h"
#include "video_core/renderer_vulkan/vk_host_pacer.h"
#include "video_core/host_shaders/ocarina_dlss_color_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_color_hdr_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_color_linear_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_output_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_output_hdr_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_output_test_comp_spv.h"
#include "video_core/host_shaders/ocarina_hdr_values_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_4k_composite_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_4k_reference_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_bias_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_effects_base_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_effects_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_glow_mark_comp_spv.h"
#include "video_core/host_shaders/ocarina_dlss_glow_motion_comp_spv.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#ifdef EGLANTINE_STREAMLINE
#include "video_core/renderer_vulkan/vk_streamline_dlss.h"
#include "video_core/vulkan_common/streamline.h"
#endif

#include "video_core/host_shaders/ocarina_camera_motion_comp_spv.h"
#include "video_core/host_shaders/ocarina_actor_motion_frag_spv.h"
#include "video_core/host_shaders/ocarina_actor_motion_vert_spv.h"
#include "video_core/host_shaders/ocarina_motion_view_comp_spv.h"
#include "video_core/host_shaders/ocarina_skinned_motion_frag_spv.h"
#include "video_core/host_shaders/ocarina_skinned_motion_vert_spv.h"
#include "video_core/renderer_vulkan/vk_ocarina_camera_motion.h"
#include "video_core/renderer_vulkan/vk_pass_end_hook.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/small_card.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {
namespace {

using Matrix = std::array<f32, 16>;

bool DlssExperimentEnabled(const char* name) {
    const char* const value = std::getenv(name);
    return value && std::string_view{value} == "1";
}

/// Reproject depth from the current clip space directly into the previous camera's clip space.
std::optional<Matrix> ClipToPreviousClip(const Matrix& current, const Matrix& previous) {
    std::array<std::array<f64, 8>, 4> rows{};
    for (size_t i = 0; i < 4; ++i) {
        std::copy_n(current.begin() + i * 4, 4, rows[i].begin());
        rows[i][i + 4] = 1.0;
    }
    for (size_t col = 0; col < 4; ++col) {
        const auto pivot = std::max_element(rows.begin() + col, rows.end(),
            [col](const auto& a, const auto& b) { return std::abs(a[col]) < std::abs(b[col]); });
        std::swap(rows[col], *pivot);
        const f64 divisor = rows[col][col];
        if (!std::isfinite(divisor) || std::abs(divisor) < 1e-10) {
            return std::nullopt;
        }
        for (f64& value : rows[col]) {
            value /= divisor;
        }
        for (size_t row = 0; row < 4; ++row) {
            if (row == col) {
                continue;
            }
            const f64 scale = rows[row][col];
            for (size_t i = 0; i < 8; ++i) {
                rows[row][i] -= scale * rows[col][i];
            }
        }
    }
    Matrix result{};
    for (size_t row = 0; row < 4; ++row) {
        for (size_t col = 0; col < 4; ++col) {
            f64 value{};
            for (size_t i = 0; i < 4; ++i) {
                value += previous[row * 4 + i] * rows[i][col + 4];
            }
            result[row * 4 + col] = static_cast<f32>(value);
        }
    }
    if (!std::ranges::all_of(result, [](f32 value) { return std::isfinite(value); })) {
        return std::nullopt;
    }
    return result;
}

constexpr VkFormat MOTION_FORMAT = VK_FORMAT_R16G16_SFLOAT;
constexpr std::array BINDINGS{
    VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                 VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                                 VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
};
constexpr std::array TEMPLATES{
    VkDescriptorUpdateTemplateEntry{0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                    0, sizeof(DescriptorUpdateEntry)},
    VkDescriptorUpdateTemplateEntry{1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                    sizeof(DescriptorUpdateEntry), sizeof(DescriptorUpdateEntry)},
};
constexpr DescriptorBankInfo BANK{.textures = 1, .images = 1, .score = 2};
struct CameraMotionParameters {
    Matrix clip_to_previous_clip;
    std::array<f32, 2> jitter; ///< the scene's viewport offset this frame (render pixels)
};
constexpr std::array PUSH_CONSTANTS{
    VkPushConstantRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CameraMotionParameters)},
};
constexpr VkImageSubresourceRange MOTION_RANGE{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

struct ActorTransforms {
    std::array<f32, 16> current;
    std::array<f32, 16> previous;
    std::array<f32, 4> current_origin;
    std::array<f32, 4> previous_origin;
    std::array<f32, 2> extent;
    std::array<f32, 2> jitter; ///< the scene's viewport offset this frame (render pixels)
};

vk::Buffer UploadActorData(MemoryAllocator& allocator, std::span<const std::byte> data,
                           VkBufferUsageFlags usage) {
    auto buffer = allocator.CreateBuffer(VkBufferCreateInfo{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = data.size(),
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    }, MemoryUsage::Upload);
    std::memcpy(buffer.Mapped().data(), data.data(), data.size());
    buffer.Flush();
    return buffer;
}

void UpdateActorData(vk::Buffer& buffer, std::span<const std::byte> data) {
    std::memcpy(buffer.Mapped().data(), data.data(), data.size());
    buffer.Flush();
}

struct ActorPipelineBuilds {
    using Clock = std::chrono::steady_clock;

    void Record(Clock::duration elapsed, u64 frame) {
        ++count;
        total += elapsed;
        if (elapsed > longest) {
            longest = elapsed;
            longest_frame = frame;
        }
    }

    void Report(Clock::time_point now, bool keep, bool final = false) {
        if (!start) {
            start = now;
        }
        const auto window = now - *start;
        if (window < std::chrono::seconds{10} && (!final || count == 0)) {
            return;
        }
        LOG_INFO(Render_Vulkan,
                 "Ocarina DLSS Link pipeline: keep={} window={:.2f}s builds={} "
                 "build_ms={:.3f} max_ms={:.3f} max_frame={}{}",
                 keep, std::chrono::duration<double>(window).count(), count,
                 std::chrono::duration<double, std::milli>(total).count(),
                 std::chrono::duration<double, std::milli>(longest).count(), longest_frame,
                 final ? " final" : "");
        *this = {};
        start = now;
    }

    std::optional<Clock::time_point> start;
    Clock::duration total{};
    Clock::duration longest{};
    u64 count{};
    u64 longest_frame{};
};

// Immutable after construction. A busy slot owns its pipeline and render pass until its tick
// completes, even when a different attachment format replaces the cached pipeline.
struct ActorPipeline {
    ActorPipeline(const Device& device, VkFormat format_, std::optional<VkExtent2D> fixed_extent,
                  ActorPipelineBuilds* builds, u64 frame)
        : format{format_}, dynamic_scissor{!fixed_extent} {
        const auto& logical = device.GetLogical();
        const std::array bindings{
            VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
            VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
            VkDescriptorSetLayoutBinding{2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
                                         VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT},
            VkDescriptorSetLayoutBinding{3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                         VK_SHADER_STAGE_FRAGMENT_BIT},
        };
        set_layout = logical.CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data(),
        });
        const VkDescriptorSetLayout raw_layout = *set_layout;
        const VkPushConstantRange depth_range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(u32)};
        layout = logical.CreatePipelineLayout({
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1, .pSetLayouts = &raw_layout,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &depth_range,
        });

        const VkAttachmentDescription attachment{
            .format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        const VkAttachmentReference color{0, VK_IMAGE_LAYOUT_GENERAL};
        const VkSubpassDescription subpass{
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1, .pColorAttachments = &color,
        };
        render_pass = logical.CreateRenderPass({
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = 1, .pAttachments = &attachment,
            .subpassCount = 1, .pSubpasses = &subpass,
        });
        const auto start = builds ? ActorPipelineBuilds::Clock::now()
                                  : ActorPipelineBuilds::Clock::time_point{};
        pipeline = MakePipeline(logical, fixed_extent.value_or(VkExtent2D{}));
        if (builds) {
            builds->Record(ActorPipelineBuilds::Clock::now() - start, frame);
        }
    }

    const VkFormat format;
    const bool dynamic_scissor;
    vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout layout;
    vk::RenderPass render_pass;
    vk::Pipeline pipeline;

private:
    vk::Pipeline MakePipeline(const vk::Device& logical, VkExtent2D extent) const {
        const auto vertex = logical.CreateShaderModule({
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(OCARINA_ACTOR_MOTION_VERT_SPV), .pCode = std::data(OCARINA_ACTOR_MOTION_VERT_SPV),
        });
        const auto fragment = logical.CreateShaderModule({
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(OCARINA_ACTOR_MOTION_FRAG_SPV), .pCode = std::data(OCARINA_ACTOR_MOTION_FRAG_SPV),
        });
        const std::array stages{
            VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                            nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, *vertex, "main"},
            VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                            nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, *fragment, "main"},
        };
        const VkVertexInputBindingDescription binding{0, 48, VK_VERTEX_INPUT_RATE_VERTEX};
        const std::array attributes{
            VkVertexInputAttributeDescription{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
            VkVertexInputAttributeDescription{4, 0, VK_FORMAT_R8G8B8A8_UNORM, 40},
            VkVertexInputAttributeDescription{5, 0, VK_FORMAT_R8G8B8A8_UNORM, 44},
            VkVertexInputAttributeDescription{6, 0, VK_FORMAT_R16G16B16A16_UINT, 12},
            VkVertexInputAttributeDescription{7, 0, VK_FORMAT_R16G16B16A16_UINT, 20},
        };
        const VkPipelineVertexInputStateCreateInfo vertex_input{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
            .vertexAttributeDescriptionCount = static_cast<u32>(attributes.size()),
            .pVertexAttributeDescriptions = attributes.data(),
        };
        const VkPipelineInputAssemblyStateCreateInfo assembly{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        };
        const VkRect2D scissor{{0, 0}, extent};
        const VkPipelineViewportStateCreateInfo viewport_state{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = 1, .pViewports = nullptr, .scissorCount = 1, .pScissors = dynamic_scissor ? nullptr : &scissor,
        };
        const std::array dynamic_states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        const VkPipelineDynamicStateCreateInfo dynamic{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .dynamicStateCount = dynamic_scissor ? 2U : 1U,
            .pDynamicStates = dynamic_states.data(),
        };
        const VkPipelineRasterizationStateCreateInfo raster{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
            .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1,
        };
        const VkPipelineMultisampleStateCreateInfo samples{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
        };
        const VkPipelineColorBlendAttachmentState write{
            .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT,
        };
        const VkPipelineColorBlendStateCreateInfo blend{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = 1, .pAttachments = &write,
        };
        return logical.CreateGraphicsPipeline({
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .stageCount = static_cast<u32>(stages.size()), .pStages = stages.data(),
            .pVertexInputState = &vertex_input, .pInputAssemblyState = &assembly,
            .pViewportState = &viewport_state, .pRasterizationState = &raster,
            .pMultisampleState = &samples, .pColorBlendState = &blend, .pDynamicState = &dynamic,
            .layout = *layout, .renderPass = *render_pass, .basePipelineIndex = -1,
        });
    }
};

class ActorOverlay {
public:
    ActorOverlay(const Device& device, MemoryAllocator& allocator, const OcarinaActorMesh& mesh,
                 const ActorTransforms& transforms, VkImageView depth_view, VkSampler sampler,
                 VkImageView motion_view, VkExtent2D extent_,
                 std::shared_ptr<const ActorPipeline> draw_pipeline_)
        : draw_pipeline{std::move(draw_pipeline_)}, extent{extent_}, jitter{transforms.jitter},
          index_count{static_cast<u32>(mesh.indices.size())}, vertex_bytes{mesh.vertices.size()},
          vertices{UploadActorData(allocator, std::as_bytes(std::span{mesh.vertices}),
                                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)},
          indices{UploadActorData(allocator, std::as_bytes(std::span{mesh.indices}),
                                  VK_BUFFER_USAGE_INDEX_BUFFER_BIT)},
          current{UploadActorData(allocator, std::as_bytes(std::span{mesh.current_bones}),
                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)},
          previous{UploadActorData(allocator, std::as_bytes(std::span{mesh.previous_bones}),
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)},
          uniform{UploadActorData(allocator, std::as_bytes(std::span{&transforms, 1}),
                                  VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)} {
        const auto& logical = device.GetLogical();
        const std::array sizes{
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
        };
        descriptor_pool = logical.CreateDescriptorPool({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 1, .poolSizeCount = static_cast<u32>(sizes.size()), .pPoolSizes = sizes.data(),
        });
        const VkDescriptorSetLayout raw_layout = *draw_pipeline->set_layout;
        sets = descriptor_pool.Allocate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = *descriptor_pool, .descriptorSetCount = 1, .pSetLayouts = &raw_layout,
        });
        const VkDescriptorSet set = sets[0];
        const std::array buffers{
            VkDescriptorBufferInfo{*current, 0, VK_WHOLE_SIZE},
            VkDescriptorBufferInfo{*previous, 0, VK_WHOLE_SIZE},
            VkDescriptorBufferInfo{*uniform, 0, VK_WHOLE_SIZE},
        };
        const VkDescriptorImageInfo depth{sampler, depth_view, VK_IMAGE_LAYOUT_GENERAL};
        const std::array writes{
            VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[0]},
            VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
                                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[1]},
            VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
                                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &buffers[2]},
            VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1,
                                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depth},
        };
        logical.UpdateDescriptorSets(writes, {});
        framebuffer = logical.CreateFramebuffer({
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = *draw_pipeline->render_pass, .attachmentCount = 1, .pAttachments = &motion_view,
            .width = extent.width, .height = extent.height, .layers = 1,
        });
    }

    bool UsesPipeline(const ActorPipeline* candidate) const {
        return draw_pipeline.get() == candidate;
    }

    // Update only after the frame slot's tick retires. With the shared pipeline, a changed mesh
    // can reuse the framebuffer and descriptor set: vertex and index handles are bound at draw.
    bool Update(const Device& device, MemoryAllocator& allocator, const OcarinaActorMesh& mesh,
                const ActorTransforms& transforms, VkImageView depth_view, VkSampler sampler) {
        const auto vertex_data = std::as_bytes(std::span{mesh.vertices});
        const auto index_data = std::as_bytes(std::span{mesh.indices});
        const bool vertex_size_changed = vertex_data.size() != vertex_bytes;
        const bool index_size_changed = mesh.indices.size() != index_count;
        if (!draw_pipeline->dynamic_scissor && (vertex_size_changed || index_size_changed)) {
            return false;
        }
        if (vertex_size_changed) {
            vertices = UploadActorData(allocator, vertex_data, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
            vertex_bytes = vertex_data.size();
        } else {
            UpdateActorData(vertices, vertex_data);
        }
        if (index_size_changed) {
            indices = UploadActorData(allocator, index_data, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
            index_count = static_cast<u32>(mesh.indices.size());
        } else {
            UpdateActorData(indices, index_data);
        }
        UpdateActorData(current, std::as_bytes(std::span{mesh.current_bones}));
        UpdateActorData(previous, std::as_bytes(std::span{mesh.previous_bones}));
        UpdateActorData(uniform, std::as_bytes(std::span{&transforms, 1}));
        jitter = transforms.jitter;
        const VkDescriptorImageInfo depth{sampler, depth_view, VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet write{
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 3, 0, 1,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depth,
        };
        device.GetLogical().UpdateDescriptorSets(write, {});
        return true;
    }

    void Draw(vk::CommandBuffer cmd) const {
        cmd.BeginRenderPass({
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = *draw_pipeline->render_pass,
            .framebuffer = *framebuffer,
            .renderArea = {{0, 0}, extent},
        }, VK_SUBPASS_CONTENTS_INLINE);
        cmd.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *draw_pipeline->pipeline);
        cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *draw_pipeline->layout, 0, sets[0], {});
        // Offset like the game's jittered draws, so the replay rasterizes the same samples and its
        // depth matches the scene depth (unjittered, the depth test below dropped most of Link).
        const VkViewport viewport{jitter[0], static_cast<f32>(extent.height) + jitter[1],
                                  static_cast<f32>(extent.width), -static_cast<f32>(extent.height),
                                  0, 1};
        cmd.SetViewport(0, viewport);
        if (draw_pipeline->dynamic_scissor) {
            const VkRect2D scissor{{0, 0}, extent};
            cmd.SetScissor(0, scissor);
        }
        // Depth matches in the captured replay leveled off at 16 (FRITCHII_OOT_ACTOR_TOLERANCE).
        const u32 depth_tolerance = VideoCommon::OcarinaActorDepthTolerance();
        cmd.PushConstants(*draw_pipeline->layout, VK_SHADER_STAGE_FRAGMENT_BIT, depth_tolerance);
        cmd.BindVertexBuffer(0, *vertices, 0);
        cmd.BindIndexBuffer(*indices, 0, VK_INDEX_TYPE_UINT16);
        cmd.DrawIndexed(index_count, 1, 0, 0, 0);
        cmd.EndRenderPass();
    }

private:
    std::shared_ptr<const ActorPipeline> draw_pipeline;
    VkExtent2D extent;
    std::array<f32, 2> jitter; ///< ActorTransforms::jitter of the last upload
    u32 index_count;
    size_t vertex_bytes;
    vk::Buffer vertices, indices, current, previous, uniform;
    vk::DescriptorPool descriptor_pool;
    vk::DescriptorSets sets;
    vk::Framebuffer framebuffer;
};

/// HEADCHI_DLSS_ACTORS: ocarina_skinned_motion's Scene block.
struct SkinnedTransforms {
    std::array<f32, 16> view_projection;
    std::array<f32, 16> previous_view_projection;
    std::array<f32, 2> extent;
    std::array<f32, 2> jitter; ///< the scene's viewport offset this frame (render pixels)
};

/// ocarina_skinned_motion's Draw block.
struct SkinnedDrawConstants {
    u32 current;
    u32 previous;
    u32 bones;
    u32 vertices;
    u32 influences;
    u32 depth_tolerance;
    f32 most_step;
};
static_assert(sizeof(SkinnedDrawConstants) == 28);

/// HEADCHI_DLSS_ACTORS: what all frame slots share. One pipeline for every skinned mesh: the vertex
/// input is dynamic, the number of influences a constant of the draw. Built with the first upscaled
/// frame, never later.
struct SkinnedMotion {
    static constexpr VkShaderStageFlags STAGES =
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

    explicit SkinnedMotion(const Device& device) {
        const auto& logical = device.GetLogical();
        const std::array bindings{
            VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                         VK_SHADER_STAGE_VERTEX_BIT, nullptr},
            VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, STAGES, nullptr},
            VkDescriptorSetLayoutBinding{2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                         VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        };
        set_layout = logical.CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data(),
        });
        const VkDescriptorSetLayout raw_layout = *set_layout;
        const VkPushConstantRange constants{STAGES, 0, sizeof(SkinnedDrawConstants)};
        layout = logical.CreatePipelineLayout({
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1, .pSetLayouts = &raw_layout,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &constants,
        });
        const VkAttachmentDescription attachment{
            .format = MOTION_FORMAT, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        const VkAttachmentReference color{0, VK_IMAGE_LAYOUT_GENERAL};
        const VkSubpassDescription subpass{
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1, .pColorAttachments = &color,
        };
        render_pass = logical.CreateRenderPass({
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = 1, .pAttachments = &attachment,
            .subpassCount = 1, .pSubpasses = &subpass,
        });
        pipeline = MakePipeline(logical);
    }

    vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout layout;
    vk::RenderPass render_pass;
    vk::Pipeline pipeline;

private:
    vk::Pipeline MakePipeline(const vk::Device& logical) const {
        const auto vertex = logical.CreateShaderModule({
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(OCARINA_SKINNED_MOTION_VERT_SPV),
            .pCode = std::data(OCARINA_SKINNED_MOTION_VERT_SPV),
        });
        const auto fragment = logical.CreateShaderModule({
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(OCARINA_SKINNED_MOTION_FRAG_SPV),
            .pCode = std::data(OCARINA_SKINNED_MOTION_FRAG_SPV),
        });
        const std::array stages{
            VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                            nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, *vertex, "main"},
            VkPipelineShaderStageCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                            nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, *fragment, "main"},
        };
        const VkPipelineVertexInputStateCreateInfo vertex_input{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        };
        const VkPipelineInputAssemblyStateCreateInfo assembly{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        };
        const VkPipelineViewportStateCreateInfo viewport_state{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = 1, .scissorCount = 1,
        };
        const std::array dynamic_states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                        VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
        const VkPipelineDynamicStateCreateInfo dynamic{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
            .pDynamicStates = dynamic_states.data(),
        };
        const VkPipelineRasterizationStateCreateInfo raster{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
            .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1,
        };
        const VkPipelineMultisampleStateCreateInfo samples{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
        };
        const VkPipelineColorBlendAttachmentState write{
            .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT,
        };
        const VkPipelineColorBlendStateCreateInfo blend{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = 1, .pAttachments = &write,
        };
        return logical.CreateGraphicsPipeline({
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .stageCount = static_cast<u32>(stages.size()), .pStages = stages.data(),
            .pVertexInputState = &vertex_input, .pInputAssemblyState = &assembly,
            .pViewportState = &viewport_state, .pRasterizationState = &raster,
            .pMultisampleState = &samples, .pColorBlendState = &blend, .pDynamicState = &dynamic,
            .layout = *layout, .renderPass = *render_pass, .basePipelineIndex = -1,
        });
    }
};

/// HEADCHI_DLSS_ACTORS: one frame slot's draws. Prepared on the recording thread while the slot is
/// free, read by the worker, and kept until the card is done with the slot. They read the scene's
/// copies and nothing of the game's buffers.
class SkinnedMotionFrame {
public:
    SkinnedMotionFrame(const Device& device, MemoryAllocator& allocator,
                       const SkinnedMotion& shared_, const SkinnedMotionScene& scene,
                       VkImageView motion_view, VkExtent2D extent_)
        : shared{shared_}, extent{extent_}, meshes{*scene.meshes},
          uniform{allocator.CreateBuffer(VkBufferCreateInfo{
              .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
              .size = sizeof(SkinnedTransforms),
              .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
              .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
          }, MemoryUsage::Upload)} {
        const auto& logical = device.GetLogical();
        const std::array sizes{
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
        };
        descriptor_pool = logical.CreateDescriptorPool({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 1, .poolSizeCount = static_cast<u32>(sizes.size()), .pPoolSizes = sizes.data(),
        });
        const VkDescriptorSetLayout raw_layout = *shared.set_layout;
        sets = descriptor_pool.Allocate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = *descriptor_pool, .descriptorSetCount = 1, .pSetLayouts = &raw_layout,
        });
        const std::array buffers{
            VkDescriptorBufferInfo{*scene.tables, 0, VK_WHOLE_SIZE},
            VkDescriptorBufferInfo{*uniform, 0, VK_WHOLE_SIZE},
        };
        const std::array writes{
            VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 0, 0, 1,
                                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[0]},
            VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 1, 0, 1,
                                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &buffers[1]},
        };
        logical.UpdateDescriptorSets(writes, {});
        framebuffer = logical.CreateFramebuffer({
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = *shared.render_pass, .attachmentCount = 1, .pAttachments = &motion_view,
            .width = extent.width, .height = extent.height, .layers = 1,
        });
        draws.reserve(VideoCommon::DlssActors::MaxDraws);
    }

    /// Only once the slot's last tick is done.
    void Prepare(const Device& device, const SkinnedMotionScene& scene,
                 const SkinnedTransforms& transforms, VkImageView depth_view, VkSampler sampler) {
        namespace Actors = VideoCommon::DlssActors;
        draws.clear();
        const auto planned = scene.planner.Draws();
        for (const Actors::Planner::Kept& kept : planned) {
            if (kept.doubt != Actors::Doubt::None) {
                continue;
            }
            const Actors::Planner::Kept& last = scene.planner.Previous(kept);
            const Actors::Layout& layout = kept.draw.layout;
            DrawCommand draw{
                .constants{
                    .current = kept.row,
                    .previous = last.row,
                    // As many in both: Doubt::OtherShape otherwise.
                    .bones = static_cast<u32>(kept.draw.bones.bytes / Actors::BoneBytes),
                    .vertices = (std::min)(layout.vertices, last.draw.layout.vertices),
                    .influences = layout.influences,
                    .depth_tolerance = VideoCommon::OcarinaActorDepthTolerance(),
                    // A limb, too, is wrong by no more than this if the figure is.
                    .most_step = kept.by_place ? Actors::CrowdStep : 0.0f,
                },
                .index_type = static_cast<VkIndexType>(layout.index_type),
                .index_offset = kept.at[Actors::Inputs],
                .index_count = kept.draw.mesh.index_count,
                .base_vertex = kept.draw.mesh.base_vertex,
                .offsets{},
                .sizes{},
                .strides{},
                .formats{},
            };
            // This frame's mesh, then last frame's, each as its own draw read it.
            size_t input = 0;
            for (const Actors::Planner::Kept* const from : {&kept, &last}) {
                const Actors::Layout& read = from->draw.layout;
                for (size_t i = 0; i < Actors::Inputs; ++i, ++input) {
                    draw.offsets[input] = from->at[i] + read.offsets[i];
                    draw.sizes[input] = from->draw.ranges[i].bytes - read.offsets[i];
                    draw.strides[input] = read.strides[i];
                    draw.formats[input] = static_cast<VkFormat>(read.formats[i]);
                }
            }
            draws.push_back(draw);
        }
        if (draws.empty()) {
            return;
        }
        std::memcpy(uniform.Mapped().data(), &transforms, sizeof(transforms));
        uniform.Flush();
        jitter = transforms.jitter;
        const VkDescriptorImageInfo depth{sampler, depth_view, VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet write{
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 2, 0, 1,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &depth,
        };
        device.GetLogical().UpdateDescriptorSets(write, {});
    }

    [[nodiscard]] bool HasDraws() const noexcept {
        return !draws.empty();
    }

    void Draw(vk::CommandBuffer cmd) const {
        // The copies SkinnedMotionScene::EndPass recorded behind this frame's passes and last
        // frame's.
        const VkMemoryBarrier copied{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT |
                             VK_ACCESS_SHADER_READ_BIT,
        };
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                            0, copied);
        cmd.BeginRenderPass({
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = *shared.render_pass,
            .framebuffer = *framebuffer,
            .renderArea = {{0, 0}, extent},
        }, VK_SUBPASS_CONTENTS_INLINE);
        cmd.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, *shared.pipeline);
        cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, *shared.layout, 0, sets[0], {});
        // Offset like the game's jittered draws (ActorOverlay::Draw).
        const VkViewport viewport{jitter[0], static_cast<f32>(extent.height) + jitter[1],
                                  static_cast<f32>(extent.width), -static_cast<f32>(extent.height),
                                  0, 1};
        cmd.SetViewport(0, viewport);
        const VkRect2D scissor{{0, 0}, extent};
        cmd.SetScissor(0, scissor);
        constexpr u32 inputs = static_cast<u32>(BothInputs);
        std::array<VkBuffer, inputs> buffers;
        buffers.fill(meshes);
        for (const DrawCommand& draw : draws) {
            // A binding of its own for each input.
            std::array<VkVertexInputBindingDescription2EXT, inputs> bindings{};
            std::array<VkVertexInputAttributeDescription2EXT, inputs> attributes{};
            for (u32 i = 0; i < inputs; ++i) {
                bindings[i] = {
                    .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
                    .pNext = nullptr,
                    .binding = i,
                    .stride = draw.strides[i],
                    .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
                    .divisor = 1,
                };
                attributes[i] = {
                    .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
                    .pNext = nullptr,
                    .location = i,
                    .binding = i,
                    .format = draw.formats[i],
                    .offset = 0,
                };
            }
            cmd.SetVertexInputEXT(bindings, attributes);
            cmd.BindVertexBuffers2EXT(0, inputs, buffers.data(), draw.offsets.data(),
                                      draw.sizes.data(), nullptr);
            cmd.BindIndexBuffer(meshes, draw.index_offset, draw.index_type);
            cmd.PushConstants(*shared.layout, SkinnedMotion::STAGES, draw.constants);
            cmd.DrawIndexed(draw.index_count, 1, 0, static_cast<u32>(draw.base_vertex), 0);
        }
        cmd.EndRenderPass();
    }

private:
    static constexpr size_t BothInputs = VideoCommon::DlssActors::Inputs * 2;
    struct DrawCommand {
        SkinnedDrawConstants constants;
        VkIndexType index_type;
        VkDeviceSize index_offset;
        u32 index_count;
        s32 base_vertex;
        std::array<VkDeviceSize, BothInputs> offsets;
        std::array<VkDeviceSize, BothInputs> sizes;
        std::array<u32, BothInputs> strides;
        std::array<VkFormat, BothInputs> formats;
    };

    const SkinnedMotion& shared;
    VkExtent2D extent;
    VkBuffer meshes;
    std::array<f32, 2> jitter{};
    vk::Buffer uniform;
    vk::DescriptorPool descriptor_pool;
    vk::DescriptorSets sets;
    vk::Framebuffer framebuffer;
    std::vector<DrawCommand> draws;
};

class CameraMotionPass final : public ComputePass {
public:
    CameraMotionPass(const Device& device_, Scheduler& scheduler, DescriptorPool& pool)
        : ComputePass(device_, scheduler, pool, BINDINGS, TEMPLATES, BANK, PUSH_CONSTANTS,
                      OCARINA_CAMERA_MOTION_COMP_SPV) {}

    /// Fill camera motion from depth, then overwrite visible actor pixels with skinned motion.
    void Record(Scheduler& scheduler, const void* descriptors,
                const CameraMotionParameters& parameters, VkImage motion, VkExtent2D size,
                const ActorOverlay* overlay, bool narrow_waits,
                const SkinnedMotionFrame* skinned) {
        scheduler.DisturbVertexBindings(); // its replay binds a vertex buffer
        scheduler.Record([this, descriptors, parameters, motion, size, overlay, narrow_waits, skinned]
                         (vk::CommandBuffer cmdbuf) {
            const bool replay = overlay != nullptr || skinned != nullptr;
            const VkMemoryBarrier read_depth{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = narrow_waits ? VkAccessFlags{VK_ACCESS_SHADER_READ_BIT}
                                              : VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
            };
            const VkImageMemoryBarrier init_motion{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = motion,
                .subresourceRange = MOTION_RANGE,
            };
            // The D32 depth image comes from depth attachments and texture-cache copies or
            // conversions. Camera compute and Link's fragment shader both sample it.
            constexpr VkPipelineStageFlags depth_writers =
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            const VkPipelineStageFlags readers = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                (replay || !narrow_waits ? VkPipelineStageFlags{VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT}
                                         : VkPipelineStageFlags{}) |
                (!narrow_waits ? VkPipelineStageFlags{VK_PIPELINE_STAGE_TRANSFER_BIT}
                               : VkPipelineStageFlags{});
            cmdbuf.PipelineBarrier(
                narrow_waits ? depth_writers : VkPipelineStageFlags{VK_PIPELINE_STAGE_ALL_COMMANDS_BIT},
                readers, 0, read_depth, {}, init_motion);
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors);
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, parameters);
            cmdbuf.Dispatch((size.width + 7) / 8, (size.height + 7) / 8, 1);
            const VkMemoryBarrier to_overlay{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            };
            if (replay || !narrow_waits) {
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, to_overlay);
            }
            if (skinned != nullptr) {
                skinned->Draw(cmdbuf);
                if (overlay) {
                    // Link's replay writes the same image after it.
                    const VkMemoryBarrier drawn{
                        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    };
                    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, drawn);
                }
            }
            if (overlay) {
                overlay->Draw(cmdbuf);
            }
        });
    }
};

constexpr VkImageSubresourceRange COLOR_RANGE{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr VkImageSubresourceRange DEPTH_RANGE{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};

VkImageMemoryBarrier ProbeBarrier(VkImage image, VkAccessFlags src, VkAccessFlags dst,
                                  VkImageLayout before, VkImageLayout after) {
    return {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = src,
        .dstAccessMask = dst,
        .oldLayout = before,
        .newLayout = after,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = COLOR_RANGE,
    };
}

class OcarinaColorPass final : public ComputePass {
public:
    OcarinaColorPass(const Device& device_, Scheduler& scheduler, DescriptorPool& pool,
                      std::span<const u32> code = OCARINA_DLSS_COLOR_COMP_SPV)
        : ComputePass(device_, scheduler, pool, BINDINGS, TEMPLATES, BANK, {},
                      code) {}

    void Record(Scheduler& scheduler, const void* descriptors, VkImage input,
                VkExtent2D extent, bool narrow_waits,
                const OcarinaUpscaler* require_success = nullptr) {
        scheduler.DisturbVertexBindings(); // its replay binds a vertex buffer
        scheduler.Record([this, descriptors, input, extent, narrow_waits,
                          require_success](vk::CommandBuffer cmd) {
            if (require_success && require_success->EvaluationFailed()) {
                return;
            }
            const VkImageMemoryBarrier prepare = ProbeBarrier(input, VK_ACCESS_MEMORY_READ_BIT |
                                                                VK_ACCESS_MEMORY_WRITE_BIT,
                                                                VK_ACCESS_SHADER_WRITE_BIT,
                             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            const VkMemoryBarrier sample_color{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            };
            // A scene reference reads temporal writeback and is sampled by compute composition.
            // The live color copy reads a guest image that graphics, compute or copies can write.
            const VkPipelineStageFlags writers = require_success
                ? VkPipelineStageFlags{VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT}
                : vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER;
            cmd.PipelineBarrier(
                narrow_waits ? writers : VkPipelineStageFlags{VK_PIPELINE_STAGE_ALL_COMMANDS_BIT},
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, sample_color, {}, prepare);
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors);
            cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmd.Dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
        });
    }
    void RecordOutput(Scheduler& scheduler, const void* descriptors,
                      const OcarinaUpscaler& upscaler, VkExtent2D extent, u64 frame,
                      bool reset, bool narrow_waits) {
        scheduler.DisturbVertexBindings(); // its replay binds a vertex buffer
        scheduler.Record([this, descriptors, &upscaler, extent, frame, reset,
                          narrow_waits](vk::CommandBuffer cmd) {
            if (upscaler.EvaluationFailed()) {
                return;
            }
            const VkMemoryBarrier before{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            };
            cmd.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                0, before);
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors);
            cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmd.Dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
            const VkMemoryBarrier after{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            };
            // The game can sample, overwrite or copy the writeback image.
            cmd.PipelineBarrier(
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                narrow_waits ? vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER
                             : VkPipelineStageFlags{VK_PIPELINE_STAGE_ALL_COMMANDS_BIT},
                0, after);
            static const bool trace = std::getenv("EDEN_NX2_DLSS_CONTRACT_TRACE") != nullptr;
            if (trace || reset || frame % 120 == 0) {
                LOG_INFO(Render_Vulkan, "Ocarina temporal writeback frame={} history_reset={}", frame, reset);
            }
        });
    }
};

class OcarinaCompositePass final : public ComputePass {
    static constexpr auto bindings = [] {
        std::array<VkDescriptorSetLayoutBinding, 4> result{};
        for (u32 i = 0; i < 4; ++i) {
            result[i] = {i, i == 3 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE :
                                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        return result;
    }();
    static constexpr auto templates = [] {
        std::array<VkDescriptorUpdateTemplateEntry, 4> result{};
        for (u32 i = 0; i < 4; ++i) {
            result[i] = {i, 0, 1, bindings[i].descriptorType,
                         i * sizeof(DescriptorUpdateEntry), sizeof(DescriptorUpdateEntry)};
        }
        return result;
    }();
    static constexpr DescriptorBankInfo bank{.textures = 3, .images = 1, .score = 4};
    static constexpr std::array push{VkPushConstantRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(u32)}};

public:
    OcarinaCompositePass(const Device& device_, Scheduler& scheduler, DescriptorPool& pool)
        : ComputePass(device_, scheduler, pool, bindings, templates, bank, push,
                      OCARINA_DLSS_4K_COMPOSITE_COMP_SPV) {}

    void Record(Scheduler& scheduler, const void* descriptors, VkImage image,
                const OcarinaUpscaler& upscaler, u64 frame, VkExtent2D extent, bool narrow_waits) {
        scheduler.DisturbVertexBindings(); // its replay binds a vertex buffer
        scheduler.Record([this, descriptors, image, &upscaler, frame, extent,
                          narrow_waits](vk::CommandBuffer cmd) {
            const auto output = ProbeBarrier(image, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                             VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                             VK_IMAGE_LAYOUT_GENERAL);
            const VkMemoryBarrier inputs{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            };
            // The game draws, dispatches and copies its final image. DLSS and the scene
            // reference add compute writes; a previous composite can still be sampled.
            cmd.PipelineBarrier(
                narrow_waits ? vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER
                             : VkPipelineStageFlags{VK_PIPELINE_STAGE_ALL_COMMANDS_BIT},
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, inputs, {}, output);
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors);
            cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            const u32 enabled = !upscaler.EvaluationFailed();
            cmd.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, enabled);
            cmd.Dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
            const VkMemoryBarrier complete{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            };
            // The private composite image goes to presentation or capture.
            constexpr VkPipelineStageFlags present_readers =
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                VK_PIPELINE_STAGE_TRANSFER_BIT;
            cmd.PipelineBarrier(
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                narrow_waits ? present_readers : VkPipelineStageFlags{VK_PIPELINE_STAGE_ALL_COMMANDS_BIT},
                0, complete);
            if (enabled && (!logged || frame % 120 == 0)) {
                LOG_INFO(Render_Vulkan, "Ocarina temporal presented {}x{} frame={}", extent.width,
                         extent.height, frame);
                logged = true;
            }
        });
    }

private:
    bool logged{};
};

/// Reads Inputs images with texelFetch and writes one storage image of the same size.
template <u32 Inputs>
class OcarinaEffectsPass final : public ComputePass {
    static constexpr auto bindings = [] {
        std::array<VkDescriptorSetLayoutBinding, Inputs + 1> result{};
        for (u32 i = 0; i <= Inputs; ++i) {
            result[i] = {i, i == Inputs ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE :
                                         VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        return result;
    }();
    static constexpr auto templates = [] {
        std::array<VkDescriptorUpdateTemplateEntry, Inputs + 1> result{};
        for (u32 i = 0; i <= Inputs; ++i) {
            result[i] = {i, 0, 1, bindings[i].descriptorType,
                         i * sizeof(DescriptorUpdateEntry), sizeof(DescriptorUpdateEntry)};
        }
        return result;
    }();
    static constexpr DescriptorBankInfo bank{.textures = Inputs, .images = 1, .score = Inputs + 1};
    static constexpr std::array push{
        VkPushConstantRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(u32)}};

public:
    OcarinaEffectsPass(const Device& device_, Scheduler& scheduler, DescriptorPool& pool,
                       std::span<const u32> code)
        : ComputePass(device_, scheduler, pool, bindings, templates, bank, push, code) {}

    void Record(Scheduler& scheduler, const void* descriptors, VkImage output, VkExtent2D extent,
                u32 control = 0) {
        scheduler.DisturbVertexBindings(); // its replay binds a vertex buffer
        scheduler.Record([this, descriptors, output, extent, control](vk::CommandBuffer cmd) {
            const VkMemoryBarrier inputs{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            };
            const auto prepare = ProbeBarrier(output, VK_ACCESS_MEMORY_READ_BIT |
                                                          VK_ACCESS_MEMORY_WRITE_BIT,
                                              VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                              VK_IMAGE_LAYOUT_GENERAL);
            cmd.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, inputs, {}, prepare);
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors);
            cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmd.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, control);
            cmd.Dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
            // The game draws over or overwrites the inputs next.
            const VkMemoryBarrier complete{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            };
            cmd.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, complete);
        });
    }
};

struct DlssOutputTest {
    std::array<f32, 2> jitter;
    u32 linear_light;
    u32 repair;
};

/// The writeback with HEADCHI_DLSS_LINEAR or HEADCHI_DLSS_REPAIR: DLSS's picture and the one it got
/// go in. Otherwise as OcarinaColorPass::RecordOutput.
class DlssOutputTestPass final : public ComputePass {
    static constexpr std::array bindings{
        VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    static constexpr auto templates = [] {
        std::array<VkDescriptorUpdateTemplateEntry, 3> result{};
        for (u32 i = 0; i < 3; ++i) {
            result[i] = {i, 0, 1, bindings[i].descriptorType, i * sizeof(DescriptorUpdateEntry),
                         sizeof(DescriptorUpdateEntry)};
        }
        return result;
    }();
    static constexpr DescriptorBankInfo bank{.textures = 2, .images = 1, .score = 3};
    static constexpr std::array push{
        VkPushConstantRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DlssOutputTest)}};

public:
    DlssOutputTestPass(const Device& device_, Scheduler& scheduler, DescriptorPool& pool)
        : ComputePass(device_, scheduler, pool, bindings, templates, bank, push,
                      OCARINA_DLSS_OUTPUT_TEST_COMP_SPV) {}

    void Record(Scheduler& scheduler, const void* descriptors, const OcarinaUpscaler& upscaler,
                VkExtent2D extent, const DlssOutputTest& controls, u64 frame, bool reset) {
        scheduler.DisturbVertexBindings(); // its replay binds a vertex buffer
        scheduler.Record([this, descriptors, &upscaler, extent, controls, frame,
                          reset](vk::CommandBuffer cmd) {
            if (upscaler.EvaluationFailed()) {
                return;
            }
            const VkMemoryBarrier before{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            };
            cmd.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, before);
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors);
            cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmd.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, controls);
            cmd.Dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
            const VkMemoryBarrier after{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            };
            cmd.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, after);
            if (reset || frame % 120 == 0) {
                LOG_INFO(Render_Vulkan,
                         "Ocarina temporal test writeback frame={} history_reset={} linear={} "
                         "repair={}",
                         frame, reset, controls.linear_light, controls.repair);
            }
        });
    }
};

namespace Hdr = VideoCommon::OcarinaHdr;

/// HEADCHI_ZELDA_HDR=2 and 3: the numbers in the pictures around DLSS, into a buffer the CPU reads.
class HdrValuesPass final : public ComputePass {
    static constexpr std::array bindings{
        VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        VkDescriptorSetLayoutBinding{3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                     VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    static constexpr auto templates = [] {
        std::array<VkDescriptorUpdateTemplateEntry, 4> result{};
        for (u32 i = 0; i < 4; ++i) {
            result[i] = {i, 0, 1, bindings[i].descriptorType, i * sizeof(DescriptorUpdateEntry),
                         sizeof(DescriptorUpdateEntry)};
        }
        return result;
    }();
    static constexpr DescriptorBankInfo bank{.storage_buffers = 1, .textures = 3, .score = 4};
    static constexpr std::array push{
        VkPushConstantRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(u32)}};

public:
    static constexpr u32 WORDS = Hdr::MEASURED_PICTURES * Hdr::ValueWords;
    static constexpr VkDeviceSize SIZE = WORDS * sizeof(u32);

    HdrValuesPass(const Device& device_, Scheduler& scheduler, DescriptorPool& pool)
        : ComputePass(device_, scheduler, pool, bindings, templates, bank, push,
                      OCARINA_HDR_VALUES_COMP_SPV) {}

    /// `extent`: the largest of the measured pictures.
    void Record(Scheduler& scheduler, const void* descriptors, const OcarinaUpscaler& upscaler,
                VkExtent2D extent, bool square_dlss, VkBuffer values, VkBuffer readback) {
        scheduler.DisturbVertexBindings(); // its replay binds a vertex buffer
        scheduler.Record([this, descriptors, &upscaler, extent, square = square_dlss ? 1u : 0u,
                          values, readback](vk::CommandBuffer cmd) {
            const auto wait = [cmd](VkPipelineStageFlags from, VkAccessFlags written,
                                    VkPipelineStageFlags to, VkAccessFlags used) {
                cmd.PipelineBarrier(from, to, 0,
                                    VkMemoryBarrier{
                                        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                        .pNext = nullptr,
                                        .srcAccessMask = written,
                                        .dstAccessMask = used,
                                    });
            };
            constexpr VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            constexpr VkPipelineStageFlags transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
            wait(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, compute | transfer,
                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            // Zeros when DLSS failed: "not measured".
            cmd.FillBuffer(values, 0, SIZE, 0);
            wait(transfer, VK_ACCESS_TRANSFER_WRITE_BIT, compute | transfer,
                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
            if (!upscaler.EvaluationFailed()) {
                const VkDescriptorSet set = descriptor_allocator.Commit();
                device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors);
                cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
                cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
                cmd.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, square);
                // 8 x 8 invocations a group, 8 x 8 pixels each.
                cmd.Dispatch((extent.width + 63) / 64, (extent.height + 63) / 64, 1);
                wait(compute, VK_ACCESS_SHADER_WRITE_BIT, transfer, VK_ACCESS_TRANSFER_READ_BIT);
            }
            cmd.CopyBuffer(values, readback, VkBufferCopy{0, 0, SIZE});
            // The game may write the measured picture again.
            wait(compute | transfer, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                 VK_ACCESS_HOST_READ_BIT);
        });
    }
};

constexpr VkFormat LIVE_COLOR_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat EFFECTS_FORMAT = VK_FORMAT_R8_UNORM;
// Streamline has no R8_UNORM: it rejects such a mask as "undefined format" and DLSS never sees it.
constexpr VkFormat BIAS_FORMAT = VK_FORMAT_R16_SFLOAT;

vk::Image CreateOcarinaImage(MemoryAllocator& allocator, VkExtent2D extent, VkFormat format,
                            VkImageUsageFlags usage) {
    return allocator.CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {extent.width, extent.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    });
}

vk::ImageView CreateOcarinaView(const Device& device, VkImage image, VkFormat format) {
    return device.GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .subresourceRange = COLOR_RANGE,
    });
}

struct OcarinaFrameSlot {
    OcarinaFrameSlot(const Device& device, MemoryAllocator& allocator, VkExtent2D extent_,
                     VkFormat motion_format_)
        : extent{extent_}, motion_format{motion_format_}, motion{CreateOcarinaImage(
                              allocator, extent, motion_format, VK_IMAGE_USAGE_STORAGE_BIT |
                                  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)},
          motion_view{CreateOcarinaView(device, *motion, motion_format)},
          // TRANSFER_SRC: the FSR 4 output check reads a few pixels of it.
          color{CreateOcarinaImage(allocator, extent, LIVE_COLOR_FORMAT,
                                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT)},
          color_view{CreateOcarinaView(device, *color, LIVE_COLOR_FORMAT)} {}

    VkExtent2D extent;
    VkFormat motion_format;
    u64 tick{};
    vk::Image motion;
    vk::ImageView motion_view;
    vk::Image color;
    vk::ImageView color_view;
    std::unique_ptr<ActorOverlay> overlay;
    std::unique_ptr<SkinnedMotionFrame> skinned; ///< HEADCHI_DLSS_ACTORS
};

/// The scene before its glows and particles, the pixels they changed in the last two frames and
/// the FSR bias mask made from those.
struct OcarinaEffects {
    OcarinaEffects(const Device& device, MemoryAllocator& allocator, VkExtent2D extent_)
        : extent{extent_},
          base{CreateOcarinaImage(allocator, extent, LIVE_COLOR_FORMAT, USAGE)},
          base_view{CreateOcarinaView(device, *base, LIVE_COLOR_FORMAT)},
          marks{CreateOcarinaImage(allocator, extent, EFFECTS_FORMAT, USAGE),
                CreateOcarinaImage(allocator, extent, EFFECTS_FORMAT, USAGE)},
          mark_views{CreateOcarinaView(device, *marks[0], EFFECTS_FORMAT),
                     CreateOcarinaView(device, *marks[1], EFFECTS_FORMAT)},
          bias{CreateOcarinaImage(allocator, extent, BIAS_FORMAT, USAGE)},
          bias_view{CreateOcarinaView(device, *bias, BIAS_FORMAT)} {}

    static constexpr VkImageUsageFlags USAGE =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

    VkExtent2D extent;
    vk::Image base;
    vk::ImageView base_view;
    std::array<vk::Image, 2> marks;
    std::array<vk::ImageView, 2> mark_views;
    vk::Image bias;
    vk::ImageView bias_view;
    vk::Image glow_motion; ///< HEADCHI_DLSS_GLOW
    vk::ImageView glow_motion_view;
    std::optional<u64> base_frame;
    std::optional<u64> marked_frame;
    std::optional<u64> previous_marked_frame;
};

} // namespace

struct OcarinaUpscaler::Impl {
    Impl(const Device& device_, Scheduler& scheduler_, DescriptorPool& pool,
         ComputePassDescriptorQueue& queue_, MemoryAllocator& allocator_, StagingBufferPool& staging,
         VideoCommon::OcarinaUpscaleBackend backend)
        : device{device_}, scheduler{scheduler_}, queue{queue_}, allocator{allocator_}, pool{pool},
          is_dlss{backend == VideoCommon::OcarinaUpscaleBackend::Dlss},
          keep_actor_pipeline{is_dlss && DlssExperimentEnabled("HEADCHI_DLSS_LINK_KEEP")},
          narrow_waits{is_dlss && DlssExperimentEnabled("HEADCHI_DLSS_WAITS")},
          motion_pass{device, scheduler, pool},
          // FRITCHII_DLSS_SANITIZE=0: the exact copy instead of the clamped input.
          color_pass{device, scheduler, pool,
                     VideoCommon::OcarinaDlssSanitize()
                         ? std::span<const u32>(OCARINA_DLSS_COLOR_COMP_SPV)
                         : std::span<const u32>(OCARINA_DLSS_EFFECTS_BASE_COMP_SPV)},
          output_pass{device, scheduler, pool, OCARINA_DLSS_OUTPUT_COMP_SPV} {
#ifdef EGLANTINE_STREAMLINE
        if (backend == VideoCommon::OcarinaUpscaleBackend::Dlss) {
            dlss = std::make_unique<StreamlineDlssUpscaler>(device, scheduler, allocator);
            return;
        }
#endif
        // FSR 4 when it's turned on and AMD's runtime offers it; FSR 3.1 stays the fallback (it
        // takes over if FSR 4 fails to create or dispatch).
        if (Fsr4Upscaler::IsWanted(device)) {
            try {
                fsr4 = std::make_unique<Fsr4Upscaler>(device, scheduler, allocator);
            } catch (const vk::Exception& error) {
                LOG_WARNING(Render_Vulkan, "Ocarina FSR 4 unavailable ({}); using FSR 3.1",
                            error.what());
            }
        }
        if (!Fsr3Upscaler::IsSupported(device)) {
            throw vk::Exception(VK_ERROR_FEATURE_NOT_PRESENT);
        }
        fsr = std::make_unique<Fsr3Upscaler>(device, scheduler, allocator, staging, pool, queue,
                                           Fsr3Upscaler::Profile::OcarinaLdr);
    }

    const Device& device;
    Scheduler& scheduler;
    ComputePassDescriptorQueue& queue;
    MemoryAllocator& allocator;
    DescriptorPool& pool;
#ifdef EGLANTINE_STREAMLINE
    std::unique_ptr<StreamlineDlssUpscaler> dlss;
#endif
    std::unique_ptr<Fsr3Upscaler> fsr;
    std::unique_ptr<Fsr4Upscaler> fsr4;
    /// The last recorded frame's output is FSR 4's. Kept per frame: a dispatch failure found on
    /// the worker thread must not switch that frame's writeback and 4K composite to FSR 3.1,
    /// which didn't evaluate it.
    bool output_fsr4{};
    std::optional<std::chrono::steady_clock::time_point> last_evaluation;

    bool UsesFsr4() const {
        return fsr4 && !fsr4->Failed();
    }

    bool Failed() const {
#ifdef EGLANTINE_STREAMLINE
        return dlss ? dlss->Failed() : !fsr;
#else
        return !fsr;
#endif
    }
    VkSampler PointSampler() const {
#ifdef EGLANTINE_STREAMLINE
        if (dlss) return dlss->PointSampler();
#endif
        return fsr->PointSampler();
    }
    VkImageView OutputView() const {
#ifdef EGLANTINE_STREAMLINE
        if (dlss) return dlss->OutputView();
#endif
        if (output_fsr4) return fsr4->OutputView();
        return fsr->OutputView();
    }
    const bool is_dlss;
    const bool keep_actor_pipeline;
    const bool narrow_waits;
    ActorPipelineBuilds actor_builds;
    std::shared_ptr<const ActorPipeline> actor_pipeline;
    std::unique_ptr<const SkinnedMotion> skinned_motion; ///< HEADCHI_DLSS_ACTORS; outlives slots
    CameraMotionPass motion_pass;
    OcarinaColorPass color_pass;
    OcarinaColorPass output_pass;
    std::unique_ptr<OcarinaColorPass> motion_view_pass; ///< FRITCHII_OOT_MOTION_VIEW
    std::unique_ptr<OcarinaColorPass> color_linear_pass; ///< HEADCHI_DLSS_LINEAR
    std::unique_ptr<DlssOutputTestPass> output_test_pass; ///< HEADCHI_DLSS_LINEAR, _REPAIR
    std::unique_ptr<OcarinaColorPass> color_hdr_pass;     ///< HEADCHI_ZELDA_HDR
    std::unique_ptr<OcarinaColorPass> output_hdr_pass;    ///< HEADCHI_ZELDA_HDR
    Hdr::Way hdr_way{Hdr::Way::SwitchOff};                ///< TakesHdr's last answer
    std::optional<std::tuple<Hdr::Way, bool, bool>> hdr_way_logged; ///< LogHdrWay
    bool recorded_hdr{};                                  ///< RecordedHdr
    // HEADCHI_ZELDA_HDR=2 and 3: the last measurement.
    std::unique_ptr<HdrValuesPass> values_pass;
    vk::Buffer values_buffer;
    vk::Buffer values_readback;
    u64 measured_tick{};
    u64 measured_frame{};
    bool measured_hdr{};
    bool measured_any{};
    bool measured_pending{};
    std::array<std::unique_ptr<OcarinaFrameSlot>, 4> slots;
    std::optional<u64> last_frame;
    Matrix last_view_projection{};
    vk::Image native_scene;
    vk::ImageView native_scene_view;
    vk::Image composite;
    vk::ImageView composite_view;
    VkExtent2D composite_extent{};
    /// The last recorded frame's output size (the composite's size).
    VkExtent2D last_output{3840, 2160};
    std::unique_ptr<OcarinaColorPass> reference_pass;
    std::unique_ptr<OcarinaCompositePass> composite_pass;
    vk::Sampler linear_sampler;
    std::optional<u64> composited_frame;
    std::unique_ptr<OcarinaEffects> effects;
    std::unique_ptr<OcarinaEffectsPass<1>> effects_base_pass;
    std::unique_ptr<OcarinaEffectsPass<2>> effects_mark_pass;
    std::unique_ptr<OcarinaEffectsPass<3>> effects_bias_pass;
    std::unique_ptr<OcarinaEffectsPass<3>> glow_motion_pass; ///< HEADCHI_DLSS_GLOW
    u32 glow_frames{};  ///< frames since the last glow log line
    u32 glow_applied{}; ///< of these, frames with a glow mask

    VkSampler LinearSampler() {
        if (!linear_sampler) {
            linear_sampler = device.GetLogical().CreateSampler(VkSamplerCreateInfo{
                .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                .magFilter = VK_FILTER_LINEAR,
                .minFilter = VK_FILTER_LINEAR,
                .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                .maxAnisotropy = 1.0f,
            });
        }
        return *linear_sampler;
    }

    /// HEADCHI_ZELDA_HDR, or without it the setting "HDR output".
    static Hdr::Mode HdrMode() {
        return Hdr::RunMode(Settings::values.hdr_mode.GetValue() != Settings::HdrMode::Off);
    }

    /// Whether this frame goes to DLSS as the game's HDR picture. The game draws
    /// that one while the display service tells it so, which follows the same committed output. Around
    /// a change a few frames can still hold the other picture: an SDR one goes through DLSS's HDR mode
    /// and its own exposure, an HDR one is cut at 1 as before.
    bool TakesHdr() {
#ifdef EGLANTINE_STREAMLINE
        const Hdr::Mode mode = HdrMode();
        if (mode == Hdr::Mode::Off) {
            return false;
        }
        hdr_way = Hdr::ChooseWay(mode, dlss != nullptr, VideoCommon::OcarinaMotionView(),
                                 StreamlineDlssUpscaler::HdrAllowed(),
                                 Common::DisplayHdrMonitor::Instance().CommittedOutput().enabled);
        return hdr_way == Hdr::Way::Hdr;
#else
        return false;
#endif
    }

    /// Logs a new answer of TakesHdr, or other options for DLSS. `dlss_hdr` is the Inputs::hdr of this
    /// frame, which the test switch HEADCHI_DLSS_LINEAR sets as well.
    void LogHdrWay([[maybe_unused]] bool dlss_hdr) {
#ifdef EGLANTINE_STREAMLINE
        const Hdr::Mode mode = HdrMode();
        if (mode == Hdr::Mode::Off) {
            return;
        }
        // As StreamlineDlssUpscaler::Upscale sets them.
        const bool sends_hdr = dlss_hdr && StreamlineDlssUpscaler::HdrAllowed();
        const bool sends_exposure = dlss_hdr && StreamlineDlssUpscaler::AutoExposureAllowed();
        const std::tuple now{hdr_way, sends_hdr, sends_exposure};
        if (hdr_way_logged == now) {
            return;
        }
        hdr_way_logged = now;
        const auto output = Common::DisplayHdrMonitor::Instance().CommittedOutput();
        LOG_INFO(Render_Vulkan,
                 "Ocarina HDR (HEADCHI_ZELDA_HDR={}{}): {} (display told as {}, peak {} nits, paper "
                 "white {} nits; DLSS gets HDR mode {}, own exposure {})",
                 static_cast<u32>(mode),
                 Hdr::SwitchValue() == Hdr::NOT_SET ? " from the setting HDR output" : "",
                 Hdr::WayText(hdr_way), output.enabled ? "HDR" : "SDR",
                 output.peak_luminance, output.reference_white, sends_hdr ? "on" : "off",
                 sends_exposure ? "on" : "off");
#endif
    }

    /// Whether this frame's pictures are measured: one in 60, once the last result is read.
    bool Measures(u64 frame) const {
        return is_dlss && Hdr::Measuring() && !VideoCommon::OcarinaMotionView() &&
               !measured_pending && (!measured_any || frame >= measured_frame + 60);
    }

    /// Records the measurement of the game's picture, DLSS's input and DLSS's output.
    void Measure(VkImageView game_picture, VkImageView dlss_input, VkExtent2D render_size,
                 VkExtent2D output_size, const OcarinaUpscaler& upscaler, u64 frame, bool hdr,
                 bool square_dlss) {
        if (!values_pass) {
            values_pass = std::make_unique<HdrValuesPass>(device, scheduler, pool);
            const auto create = [this](VkBufferUsageFlags usage, MemoryUsage memory) {
                return allocator.CreateBuffer(
                    VkBufferCreateInfo{
                        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                        .pNext = nullptr,
                        .flags = 0,
                        .size = HdrValuesPass::SIZE,
                        .usage = usage,
                        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                        .queueFamilyIndexCount = 0,
                        .pQueueFamilyIndices = nullptr,
                    },
                    memory);
            };
            values_buffer = create(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                   MemoryUsage::DeviceLocal);
            values_readback = create(VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUsage::Download);
        }
        const VkSampler sampler = PointSampler();
        queue.Acquire(scheduler, 4);
        queue.AddSampledImage(game_picture, sampler);
        queue.AddSampledImage(dlss_input, sampler);
        queue.AddSampledImage(OutputView(), sampler);
        queue.AddBuffer(*values_buffer, 0, HdrValuesPass::SIZE);
        const VkExtent2D largest{std::max(render_size.width, output_size.width),
                                 std::max(render_size.height, output_size.height)};
        values_pass->Record(scheduler, queue.UpdateData(), upscaler, largest, square_dlss,
                            *values_buffer, *values_readback);
        measured_tick = scheduler.CurrentTick();
        measured_frame = frame;
        measured_hdr = hdr;
        measured_any = true;
        measured_pending = true;
        Hdr::g_probe.measured_frame = frame;
    }

    /// Logs the last measurement once the card is done with it. Never waits.
    void LogMeasured() {
        if (!measured_pending || !scheduler.IsFree(measured_tick)) {
            return;
        }
        measured_pending = false;
        values_readback.Invalidate();
        std::array<u32, HdrValuesPass::WORDS> words{};
        std::memcpy(words.data(), values_readback.Mapped().data(), HdrValuesPass::SIZE);
        const auto text = [&words](u32 picture) {
            std::array<u32, Hdr::ValueWords> own{};
            std::copy_n(words.begin() + picture * Hdr::ValueWords, own.size(), own.begin());
            const Hdr::PictureValues values = Hdr::ReadValues(own);
            return values.pixels == 0
                       ? std::string{"not measured"}
                       : fmt::format("largest {:.4f}, of {} pixels {} above 1, {} above 1.5, {} "
                                     "broken, mean of the others {:.4f}",
                                     values.largest, values.pixels, values.above_one,
                                     values.well_above, values.not_finite, values.mean);
        };
        LOG_INFO(Render_Vulkan,
                 "Ocarina HDR values frame={} way={} (linear, 1 in nits not known): the game's "
                 "picture: {}; DLSS input: {}; DLSS output: {}",
                 measured_frame, measured_hdr ? "HDR" : "as before", text(0), text(1), text(2));
    }
};

OcarinaUpscaler::OcarinaUpscaler(const Device& device, Scheduler& scheduler, DescriptorPool& pool,
                               ComputePassDescriptorQueue& queue, MemoryAllocator& allocator,
                               StagingBufferPool& staging, VideoCommon::OcarinaUpscaleBackend backend)
    : impl{std::make_unique<Impl>(device, scheduler, pool, queue, allocator, staging, backend)} {}

OcarinaUpscaler::~OcarinaUpscaler() {
    if (impl->is_dlss) {
        impl->actor_builds.Report(ActorPipelineBuilds::Clock::now(), impl->keep_actor_pipeline, true);
    }
}

bool OcarinaUpscaler::EvaluationFailed() const {
    return impl->Failed();
}

bool OcarinaUpscaler::RecordedHdr() const {
    return impl->recorded_hdr;
}

void OcarinaUpscaler::SaveSceneReference(VkImageView color) {
    auto& state = *impl;
    constexpr VkExtent2D extent{2560, 1440};
    if (!state.native_scene_view) {
        constexpr VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
        state.native_scene = CreateOcarinaImage(state.allocator, extent, format,
                                               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        state.native_scene_view = CreateOcarinaView(state.device, *state.native_scene, format);
        state.reference_pass = std::make_unique<OcarinaColorPass>(
            state.device, state.scheduler, state.pool, OCARINA_DLSS_4K_REFERENCE_COMP_SPV);
    }
    state.queue.Acquire(state.scheduler, 2);
    state.queue.AddSampledImage(color, state.PointSampler());
    state.queue.AddImage(*state.native_scene_view);
    state.reference_pass->Record(state.scheduler, state.queue.UpdateData(), *state.native_scene,
                                 extent, state.narrow_waits, this);
    state.scheduler.InvalidateState();
}

void OcarinaUpscaler::Composite4k(VkImageView native_composite, u64 frame) {
    auto& state = *impl;
    if (state.composited_frame == frame) {
        return;
    }
    const VkExtent2D extent = state.last_output;
    if (!state.composite_pass) {
        state.composite_pass = std::make_unique<OcarinaCompositePass>(
            state.device, state.scheduler, state.pool);
    }
    // The composite reads the upscaler's output pixel for pixel: it has the output's size
    // (oot_upscale_output; 4K before).
    if (!state.composite || state.composite_extent.width != extent.width ||
        state.composite_extent.height != extent.height) {
        if (state.composite) {
            state.scheduler.Finish(); // the old image may still be read by a present
        }
        constexpr VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
        state.composite = CreateOcarinaImage(state.allocator, extent, format,
                                            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        state.composite_view = CreateOcarinaView(state.device, *state.composite, format);
        state.composite_extent = extent;
    }
    state.scheduler.RequestOutsideRenderPassOperationContext();
    state.queue.Acquire(state.scheduler, 4);
    const auto sampler = state.LinearSampler();
    state.queue.AddSampledImage(state.OutputView(), sampler);
    state.queue.AddSampledImage(*state.native_scene_view, sampler);
    state.queue.AddSampledImage(native_composite, sampler);
    state.queue.AddImage(*state.composite_view);
    state.composite_pass->Record(state.scheduler, state.queue.UpdateData(), *state.composite,
                                 *this, frame, extent, state.narrow_waits);
    state.scheduler.InvalidateState();
    state.composited_frame = frame;
}

void OcarinaUpscaler::SaveEffectsBase(VkImageView scene, VkExtent2D extent, u64 frame) {
    auto& state = *impl;
    if (!state.effects_base_pass) {
        state.effects_base_pass = std::make_unique<OcarinaEffectsPass<1>>(
            state.device, state.scheduler, state.pool, OCARINA_DLSS_EFFECTS_BASE_COMP_SPV);
        state.effects_mark_pass = std::make_unique<OcarinaEffectsPass<2>>(
            state.device, state.scheduler, state.pool,
            state.is_dlss && VideoCommon::OcarinaDlssGlow() == 3
                ? std::span<const u32>(OCARINA_DLSS_GLOW_MARK_COMP_SPV)
                : std::span<const u32>(OCARINA_DLSS_EFFECTS_COMP_SPV));
        state.effects_bias_pass = std::make_unique<OcarinaEffectsPass<3>>(
            state.device, state.scheduler, state.pool, OCARINA_DLSS_BIAS_COMP_SPV);
    }
    if (!state.effects || state.effects->extent.width != extent.width ||
        state.effects->extent.height != extent.height) {
        if (state.effects) {
            state.scheduler.Finish(); // the old images may still be in use
        }
        state.effects = std::make_unique<OcarinaEffects>(state.device, state.allocator, extent);
    }
    auto& effects = *state.effects;
    state.scheduler.RequestOutsideRenderPassOperationContext();
    state.queue.Acquire(state.scheduler, 2);
    state.queue.AddSampledImage(scene, state.PointSampler());
    state.queue.AddImage(*effects.base_view);
    state.effects_base_pass->Record(state.scheduler, state.queue.UpdateData(), *effects.base,
                                    extent);
    state.scheduler.InvalidateState();
    effects.base_frame = frame;
}

void OcarinaUpscaler::MarkEffects(VkImageView scene, u64 frame) {
    auto& state = *impl;
    if (!state.effects || state.effects->base_frame != frame) {
        return;
    }
    auto& effects = *state.effects;
    const VkSampler sampler = state.PointSampler();
    state.scheduler.RequestOutsideRenderPassOperationContext();
    state.queue.Acquire(state.scheduler, 3);
    state.queue.AddSampledImage(*effects.base_view, sampler);
    state.queue.AddSampledImage(scene, sampler);
    state.queue.AddImage(*effects.mark_views[frame % 2]);
    state.effects_mark_pass->Record(state.scheduler, state.queue.UpdateData(),
                                    *effects.marks[frame % 2], effects.extent);
    state.scheduler.InvalidateState();
    effects.previous_marked_frame = effects.marked_frame;
    effects.marked_frame = frame;
}

VkImage OcarinaUpscaler::CompositedImage() const {
    return *impl->composite;
}

VkImageView OcarinaUpscaler::CompositedView() const {
    return *impl->composite_view;
}

VkExtent2D OcarinaUpscaler::CompositedExtent() const {
    return impl->composite_extent;
}

bool OcarinaUpscaler::Follows(u64 frame, const Matrix& previous) const {
    const auto& state = *impl;
    return state.last_frame && frame == *state.last_frame + 1 &&
           std::ranges::equal(previous, state.last_view_projection,
                              [](f32 a, f32 b) { return std::abs(a - b) < 0.001f; });
}

SkinnedMotionScene::SkinnedMotionScene(MemoryAllocator& allocator, const Scheduler& scheduler,
                                       VideoCommon::DlssActors::Switch mode_)
    : mode{mode_}, on{VideoCommon::DlssActors::Records(mode_)},
      planner{VideoCommon::DlssActors::TakesEveryone(mode_)} {
    if (on) {
        const auto make = [&allocator](VkDeviceSize size, VkBufferUsageFlags usage) {
            return allocator.CreateBuffer(VkBufferCreateInfo{
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .size = size,
                .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | usage,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            }, MemoryUsage::DeviceLocal);
        };
        tables = make(VideoCommon::DlssActors::TablesBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        meshes = make(VideoCommon::DlssActors::MeshesBytes,
                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    }
    g_pass_end_hook = {
        .wanted = false,
        .run = [](void* scene, Scheduler& ended) {
            static_cast<SkinnedMotionScene*>(scene)->EndPass(ended);
        },
        .argument = this,
        .scheduler = &scheduler,
    };
}

SkinnedMotionScene::~SkinnedMotionScene() {
    g_pass_end_hook = {};
}

void SkinnedMotionScene::EndPass(Scheduler& scheduler) {
    const auto planned = planner.EndPass();
    if (!on || planned.empty()) {
        return;
    }
    scheduler.Record([table_buffer = *tables, mesh_buffer = *meshes,
                      copies = std::vector<VideoCommon::DlssActors::Copy>(
                          planned.begin(), planned.end())](vk::CommandBuffer cmdbuf) {
        const auto wait = [cmdbuf](const SkinnedCopyWait& what) {
            cmdbuf.PipelineBarrier(what.from, what.to, 0,
                                   VkMemoryBarrier{
                                       .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                       .pNext = nullptr,
                                       .srcAccessMask = what.written,
                                       .dstAccessMask = what.used,
                                   });
        };
        // For the writes of what is copied, and for the last replay's reads of the places written
        // now.
        wait(WaitBeforeSkinnedCopies);
        for (const VideoCommon::DlssActors::Copy& copy : copies) {
            const VkBufferCopy region{copy.from.offset, copy.to, copy.from.bytes};
            cmdbuf.CopyBuffer(reinterpret_cast<VkBuffer>(copy.from.buffer),
                              copy.table ? table_buffer : mesh_buffer, region);
        }
        // What writes the originals next waits until they are read.
        wait(WaitAfterSkinnedCopies);
    });
}

bool OcarinaUpscaler::Record(VkImageView color, VkImageView depth, VkImageView target, VkExtent2D extent,
                            VkExtent2D output_extent, VkExtent2D target_extent,
                            const Matrix& current, const Matrix& previous,
                            const OcarinaActorMesh& mesh, VkImage depth_image, u64 frame,
                            std::array<f32, 2> jitter, const SkinnedMotionScene* skinned) {
    auto& state = *impl;
    if (state.is_dlss) {
        state.actor_builds.Report(ActorPipelineBuilds::Clock::now(), state.keep_actor_pipeline);
    }
    if (state.last_frame == frame || state.Failed()) {
        return false;
    }
    const auto transform = ClipToPreviousClip(current, previous);
    const f32 projection_y = std::hypot(current[4], current[5], current[6]);
    if (!transform || !std::isfinite(projection_y) || projection_y < 0.01f) {
        return false;
    }
    state.scheduler.GetMasterSemaphore().Refresh();
    state.LogMeasured();
    const auto slot = std::ranges::find_if(state.slots, [&](const auto& entry) {
        return !entry || state.scheduler.IsFree(entry->tick);
    });
    if (slot == state.slots.end()) {
        return false;
    }
    if (!*slot || (*slot)->extent.width != extent.width || (*slot)->extent.height != extent.height ||
        (*slot)->motion_format != MOTION_FORMAT) {
        *slot = std::make_unique<OcarinaFrameSlot>(state.device, state.allocator, extent, MOTION_FORMAT);
    }
    auto& resources = **slot;
    const VkSampler sampler = state.PointSampler();
    const ActorTransforms actor_transforms{
        current, previous, mesh.current_origin, mesh.previous_origin,
        {static_cast<f32>(extent.width), static_cast<f32>(extent.height)}, jitter,
    };
    // An empty pose records camera motion alone, even if the slot still owns an overlay.
    const bool has_pose = !mesh.indices.empty();
    if (!has_pose) {
        if (!state.keep_actor_pipeline) {
            resources.overlay.reset();
        }
    } else {
        auto* const builds = state.is_dlss ? &state.actor_builds : nullptr;
        if (state.keep_actor_pipeline &&
            (!state.actor_pipeline || state.actor_pipeline->format != resources.motion_format)) {
            state.actor_pipeline = std::make_shared<ActorPipeline>(
                state.device, resources.motion_format, std::nullopt, builds, frame);
        }
        if (!resources.overlay ||
            (state.keep_actor_pipeline && !resources.overlay->UsesPipeline(state.actor_pipeline.get())) ||
            !resources.overlay->Update(state.device, state.allocator, mesh, actor_transforms, depth, sampler)) {
            auto pipeline = state.keep_actor_pipeline
                ? state.actor_pipeline
                : std::make_shared<ActorPipeline>(state.device, resources.motion_format, extent,
                                                  builds, frame);
            resources.overlay = std::make_unique<ActorOverlay>(
                state.device, state.allocator, mesh, actor_transforms, depth, sampler,
                *resources.motion_view, extent, std::move(pipeline));
        }
    }
    const SkinnedMotionFrame* skinned_frame = nullptr;
    if (skinned != nullptr) {
        if (!state.skinned_motion) {
            state.skinned_motion = std::make_unique<const SkinnedMotion>(state.device);
        }
        if (!resources.skinned) {
            resources.skinned = std::make_unique<SkinnedMotionFrame>(
                state.device, state.allocator, *state.skinned_motion, *skinned,
                *resources.motion_view, extent);
        }
        resources.skinned->Prepare(
            state.device, *skinned,
            {current, previous,
             {static_cast<f32>(extent.width), static_cast<f32>(extent.height)}, jitter},
            depth, sampler);
        skinned_frame = resources.skinned->HasDraws() ? resources.skinned.get() : nullptr;
    }

    state.scheduler.RequestOutsideRenderPassOperationContext();
    state.queue.Acquire(state.scheduler, 2);
    state.queue.AddSampledImage(depth, sampler);
    state.queue.AddImage(*resources.motion_view);
    resources.tick = state.scheduler.CurrentTick();
    state.motion_pass.Record(state.scheduler, state.queue.UpdateData(), {*transform, jitter},
                             *resources.motion, extent, has_pose ? resources.overlay.get() : nullptr,
                             state.narrow_waits, skinned_frame);
    const bool zelda_hdr = target && state.TakesHdr();
    bool dlss_linear = false;
    u32 dlss_repair = 0;
#ifdef EGLANTINE_STREAMLINE
    // The test switches LINEAR and REPAIR know the SDR picture only.
    if (state.dlss && target && !zelda_hdr && !VideoCommon::OcarinaMotionView() &&
        extent.width == output_extent.width && extent.height == output_extent.height &&
        extent.width == target_extent.width && extent.height == target_extent.height) {
        dlss_linear = VideoCommon::OcarinaDlssLinear();
        dlss_repair = VideoCommon::OcarinaDlssRepair();
    }
#endif
    if (target) {
        state.LogHdrWay(dlss_linear || zelda_hdr);
    }
    if (dlss_linear && !state.color_linear_pass) {
        state.color_linear_pass = std::make_unique<OcarinaColorPass>(
            state.device, state.scheduler, state.pool, OCARINA_DLSS_COLOR_LINEAR_COMP_SPV);
    }
    if (zelda_hdr && !state.output_hdr_pass) {
        state.color_hdr_pass = std::make_unique<OcarinaColorPass>(
            state.device, state.scheduler, state.pool, OCARINA_DLSS_COLOR_HDR_COMP_SPV);
        state.output_hdr_pass = std::make_unique<OcarinaColorPass>(
            state.device, state.scheduler, state.pool, OCARINA_DLSS_OUTPUT_HDR_COMP_SPV);
    }
    state.queue.Acquire(state.scheduler, 2);
    state.queue.AddSampledImage(color, sampler);
    state.queue.AddImage(*resources.color_view);
    (zelda_hdr     ? *state.color_hdr_pass
     : dlss_linear ? *state.color_linear_pass
                   : state.color_pass).Record(state.scheduler, state.queue.UpdateData(), *resources.color,
                            extent, state.narrow_waits);

    VkImageView bias_view{};
    VkImage bias_image{};
    VkImageView motion_view = *resources.motion_view;
    [[maybe_unused]] VkImage motion_image = *resources.motion;
    const bool has_effects = state.effects && state.effects->marked_frame == frame &&
                             state.effects->extent.width == extent.width &&
                             state.effects->extent.height == extent.height;
    if (state.is_dlss) {
        // DLSS gets no mask: NVIDIA's guide says its current models do not read one. With
        // HEADCHI_DLSS_GLOW the motion says it instead.
        if (const u32 mode = VideoCommon::OcarinaDlssGlow(); mode != 0) {
            const bool usable = has_effects && resources.motion_format == MOTION_FORMAT;
            if (usable) {
                auto& effects = *state.effects;
                if (!state.glow_motion_pass) {
                    state.glow_motion_pass = std::make_unique<OcarinaEffectsPass<3>>(
                        state.device, state.scheduler, state.pool,
                        OCARINA_DLSS_GLOW_MOTION_COMP_SPV);
                }
                if (!effects.glow_motion) {
                    effects.glow_motion = CreateOcarinaImage(state.allocator, extent, MOTION_FORMAT,
                                                             OcarinaEffects::USAGE);
                    effects.glow_motion_view =
                        CreateOcarinaView(state.device, *effects.glow_motion, MOTION_FORMAT);
                }
                const bool has_previous = effects.previous_marked_frame == frame - 1;
                const u64 previous_mark = has_previous ? frame - 1 : frame;
                state.queue.Acquire(state.scheduler, 4);
                state.queue.AddSampledImage(*effects.mark_views[frame % 2], sampler);
                state.queue.AddSampledImage(*effects.mark_views[previous_mark % 2], sampler);
                state.queue.AddSampledImage(*resources.motion_view, sampler);
                state.queue.AddImage(*effects.glow_motion_view);
                state.glow_motion_pass->Record(state.scheduler, state.queue.UpdateData(),
                                               *effects.glow_motion, extent,
                                               (has_previous ? 1u : 0u) | (mode == 2 ? 2u : 0u) |
                                                   (mode == 3 ? 4u : 0u));
                motion_view = *effects.glow_motion_view;
                motion_image = *effects.glow_motion;
                ++state.glow_applied;
            }
            if (++state.glow_frames == 120) {
                LOG_INFO(Render_Vulkan,
                         "Ocarina DLSS glow motion: mode {}, a glow mask in {} of 120 frames", mode,
                         state.glow_applied);
                state.glow_frames = 0;
                state.glow_applied = 0;
            }
        }
    } else if (has_effects) {
        auto& effects = *state.effects;
        const bool has_previous = effects.previous_marked_frame == frame - 1;
        state.queue.Acquire(state.scheduler, 4);
        state.queue.AddSampledImage(*effects.mark_views[frame % 2], sampler);
        const u64 previous_mark = has_previous ? frame - 1 : frame;
        state.queue.AddSampledImage(*effects.mark_views[previous_mark % 2], sampler);
        state.queue.AddSampledImage(*resources.motion_view, sampler);
        state.queue.AddImage(*effects.bias_view);
        state.effects_bias_pass->Record(state.scheduler, state.queue.UpdateData(), *effects.bias,
                                        extent, has_previous ? 1 : 0);
        bias_view = *effects.bias_view;
        bias_image = *effects.bias;
    }

    const bool reset = !Follows(frame, previous);
#ifdef EGLANTINE_STREAMLINE
    if (state.dlss && !state.dlss->Upscale({
            .color = {*resources.color_view, *resources.color, LIVE_COLOR_FORMAT, COLOR_RANGE,
                      VK_IMAGE_ASPECT_COLOR_BIT},
            .depth = {depth, depth_image, VK_FORMAT_D32_SFLOAT, DEPTH_RANGE, VK_IMAGE_ASPECT_DEPTH_BIT},
            .motion_vectors = {motion_view, motion_image, resources.motion_format,
                               COLOR_RANGE, VK_IMAGE_ASPECT_COLOR_BIT},
            .render_size = extent,
            .upscale_size = output_extent,
            // The offset the scene moved by this frame, in render pixels with y down (0 when the
            // DLSS jitter is off: no scene draw was offset). The convention of NVIDIA's own
            // Streamline sample (Donut: projection + (2x / w, -2y / h), the same values to
            // sl::Constants::jitterOffset) and of AMD's FSR, so it goes as is to both, and to
            // NGX's InJitterOffset. EDEN_NX2_DLSS_JITTER=2 flips y, as a test only.
            .jitter = {jitter[0], VideoCommon::OcarinaDlssJitterFlipY() ? -jitter[1] : jitter[1]},
            .motion_vector_scale = {1.0f, 1.0f},
            .reset = reset || VideoCommon::OcarinaDlssNoHistory(),
            .depth_inverted = false,
            .hdr = dlss_linear || zelda_hdr,
            .full_mask = VideoCommon::OcarinaDlssFullMask(),
        })) {
        state.scheduler.InvalidateState();
        return false;
    }
#endif
    bool used_fsr4 = false;
    if (state.UsesFsr4()) {
        const auto now = std::chrono::steady_clock::now();
        const f32 elapsed = state.last_evaluation
            ? std::chrono::duration<f32, std::milli>(now - *state.last_evaluation).count() : 16.67f;
        const f32 sharpness = FSR::RcasSharpnessFromStops(
            static_cast<f32>(Settings::values.fsr_sharpening_slider.GetValue()) / 100.0f);
        used_fsr4 = state.fsr4->Upscale({
            .color = {*resources.color, LIVE_COLOR_FORMAT, COLOR_RANGE, VK_IMAGE_ASPECT_COLOR_BIT},
            .depth = {depth_image, VK_FORMAT_D32_SFLOAT, DEPTH_RANGE, VK_IMAGE_ASPECT_DEPTH_BIT},
            .motion_vectors = {*resources.motion, resources.motion_format, COLOR_RANGE,
                               VK_IMAGE_ASPECT_COLOR_BIT},
            .reactive = bias_image ? std::optional{Fsr4Upscaler::Image{
                bias_image, BIAS_FORMAT, COLOR_RANGE, VK_IMAGE_ASPECT_COLOR_BIT}} : std::nullopt,
            .render_size = extent,
            .upscale_size = output_extent,
            .frame_time_ms = elapsed,
            .reset = reset || elapsed > 250.0f,
            .sharpen = sharpness > 0.0f,
            .sharpness = sharpness,
            .vertical_fov = 2.0f * std::atan(1.0f / projection_y),
            .jitter = jitter,
        });
        if (used_fsr4) {
            state.last_evaluation = now;
            static const bool trace = std::getenv("EDEN_NX2_DLSS_CONTRACT_TRACE") != nullptr;
            if (trace || frame % 120 == 0 || reset) {
                LOG_INFO(Render_Vulkan,
                         "Ocarina FSR 4 evaluated frame={} {}x{} -> {}x{} reset={} effects={} "
                         "jitter=({:.3f},{:.3f})",
                         frame, extent.width, extent.height, output_extent.width,
                         output_extent.height, reset || elapsed > 250.0f,
                         bias_image != VK_NULL_HANDLE, jitter[0], jitter[1]);
            }
        }
    }
    if (state.fsr && !used_fsr4) {
        const auto now = std::chrono::steady_clock::now();
        const f32 elapsed = state.last_evaluation
            ? std::chrono::duration<f32, std::milli>(now - *state.last_evaluation).count() : 16.67f;
        const f32 sharpness = FSR::RcasSharpnessFromStops(
            static_cast<f32>(Settings::values.fsr_sharpening_slider.GetValue()) / 100.0f);
        // Taking over from FSR 4: FSR 3.1 has no history of the frames FSR 4 drew.
        const bool fsr_reset = reset || elapsed > 250.0f || state.output_fsr4;
        state.fsr->Upscale({
            .color = *resources.color_view,
            .depth = depth,
            .motion_vectors = *resources.motion_view,
            .render_size = extent,
            .upscale_size = output_extent,
            .jitter = jitter,
            .motion_vector_scale = {1.0f, 1.0f},
            .frame_time_ms = elapsed,
            .reset = fsr_reset,
            .sharpen = sharpness > 0.0f,
            .sharpness = sharpness,
            .reactive_mask = bias_view,
            .transparency_mask = bias_view,
            .vertical_fov = 2.0f * std::atan(1.0f / projection_y),
        });
        state.last_evaluation = now;
        static const bool trace = std::getenv("EDEN_NX2_DLSS_CONTRACT_TRACE") != nullptr;
        if (trace || frame % 120 == 0 || fsr_reset) {
            LOG_INFO(Render_Vulkan,
                     "Ocarina FSR 3.1 evaluated frame={} {}x{} -> {}x{} reset={} effects={} "
                     "jitter=({:.3f},{:.3f})",
                     frame, extent.width, extent.height, output_extent.width, output_extent.height,
                     fsr_reset, bias_view != VK_NULL_HANDLE, jitter[0], jitter[1]);
        }
    }
    state.output_fsr4 = used_fsr4;
    // A resize can submit the inputs before recording evaluation, so keep the later tick.
    resources.tick = state.scheduler.CurrentTick();
    if (dlss_linear || dlss_repair != 0) { // only with a target
        if (!state.output_test_pass) {
            state.output_test_pass = std::make_unique<DlssOutputTestPass>(
                state.device, state.scheduler, state.pool);
        }
        const VkSampler linear_sampler = state.LinearSampler();
        state.queue.Acquire(state.scheduler, 3);
        state.queue.AddSampledImage(state.OutputView(), linear_sampler);
        state.queue.AddSampledImage(*resources.color_view, linear_sampler);
        state.queue.AddImage(target);
        state.output_test_pass->Record(state.scheduler, state.queue.UpdateData(), *this,
                                       target_extent, {jitter, dlss_linear, dlss_repair}, frame,
                                       reset);
    } else if (target) {
        state.queue.Acquire(state.scheduler, 2);
        const bool same_size = output_extent.width == target_extent.width &&
                               output_extent.height == target_extent.height;
        const auto output_sampler = same_size ? sampler : state.LinearSampler();
        if (VideoCommon::OcarinaMotionView()) {
            if (!state.motion_view_pass) {
                state.motion_view_pass = std::make_unique<OcarinaColorPass>(
                    state.device, state.scheduler, state.pool, OCARINA_MOTION_VIEW_COMP_SPV);
            }
            state.queue.AddSampledImage(motion_view, sampler);
            state.queue.AddImage(target);
            state.motion_view_pass->RecordOutput(state.scheduler, state.queue.UpdateData(), *this,
                                                 target_extent, frame, reset, state.narrow_waits);
        } else {
            state.queue.AddSampledImage(state.OutputView(), output_sampler);
            state.queue.AddImage(target);
            (zelda_hdr ? *state.output_hdr_pass : state.output_pass)
                .RecordOutput(state.scheduler, state.queue.UpdateData(), *this, target_extent, frame,
                              reset, state.narrow_waits);
        }
    }
    if (target && state.Measures(frame)) {
        state.Measure(color, *resources.color_view, extent, output_extent, *this, frame, zelda_hdr,
                      !zelda_hdr && !dlss_linear);
        resources.tick = state.scheduler.CurrentTick();
    }
    state.scheduler.InvalidateState();
    state.recorded_hdr = zelda_hdr;
    state.last_frame = frame;
    state.last_view_projection = current;
    state.last_output = output_extent;
    return true;
}
VideoCommon::OcarinaUpscaleBackend ResolveOcarinaUpscaler(const Device& device) {
    const char* value = std::getenv("EDEN_NX2_DLSS_REPLACEMENT");
    bool dlss_available = false;
#ifdef EGLANTINE_STREAMLINE
    dlss_available = Streamline::IsDlssAvailable();
#endif
    auto backend = VideoCommon::SelectOcarinaUpscaler(
        Settings::values.oot_anti_aliasing.GetValue(), Settings::values.nvidia_dlss.GetValue(),
        dlss_available, value ? value : "");
    // oot_render_height: the patch is applied at boot, before it is known whether DLSS runs.
    // When it doesn't, FSR 3.1 rebuilds the smaller scene instead of the game stretching it.
    if (backend == VideoCommon::OcarinaUpscaleBackend::Native &&
        Settings::AppliedOcarinaRenderHeight() && (value == nullptr || std::string_view{value} != "native")) {
        backend = VideoCommon::OcarinaUpscaleBackend::Fsr;
    }
    if (backend == VideoCommon::OcarinaUpscaleBackend::Fsr && !Fsr3Upscaler::IsSupported(device)) {
        return VideoCommon::OcarinaUpscaleBackend::Native;
    }
    return backend;
}

VideoCommon::OcarinaOutputSetting OcarinaUpscaleOutput(const Device& device, u64* vram) {
    // The main heap's size, as the driver reports it (EDEN_NX2_VRAM_LIMIT_MIB lowers it for
    // small card tests). GetDeviceLocalMemory is the texture cache's capped share, not the card.
    u64 size = 0;
    u64 usage = 0;
    u64 budget = 0;
    if (!device.MainHeapNumbers(size, usage, budget)) {
        size = 0;
    }
    if (vram != nullptr) {
        *vram = size;
    }
    return VideoCommon::ResolveOcarinaUpscaleOutput(Settings::values.oot_upscale_output.GetValue(),
                                                    size, VideoCore::SmallCard::Active());
}

bool OcarinaFsrOutputsGameSize(VideoCommon::OcarinaUpscaleBackend backend) {
    static const int mode = VideoCommon::OcarinaFsrOutputMode();
    static const u32 display_height = mode == 2 ? PrimaryDisplayHeight() : 0;
    const bool game_size = VideoCommon::OcarinaFsrOutputsGameSize(mode, backend, display_height);
    static std::atomic<bool> logged{false};
    if (backend == VideoCommon::OcarinaUpscaleBackend::Fsr && mode != 0 && !logged.exchange(true)) {
        LOG_INFO(Render_Vulkan, "Ocarina FSR output (FRITCHII_FSR_OUTPUT={}): {}{}", mode,
                 game_size ? "the game's 2560x1440 picture, no 4K composite" : "3840x2160",
                 mode == 2 ? fmt::format(" (primary display {} pixels tall)", display_height)
                           : std::string{});
    }
    return game_size;
}

} // namespace Vulkan
