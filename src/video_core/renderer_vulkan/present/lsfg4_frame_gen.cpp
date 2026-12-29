// SPDX-License-Identifier: GPL-3.0-only

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <vector>

#include "common/logging.h"
#include "video_core/frame_gen/lossless_dll.h"
#include "video_core/renderer_vulkan/present/lsfg4_frame_gen.h"
#include "video_core/renderer_vulkan/present/lsfg_common.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

#include <ff4/session.hpp>

namespace Vulkan {

namespace {

std::vector<u8> ReadModel() {
    using namespace VideoCore::FrameGen;
    std::vector<u8> bytes;
    const auto status = ReadLsfg4Model(GetLosslessDllPath(), bytes);
    if (status == LosslessStatus::MissingShaders) {
        throw std::runtime_error{"Lossless.dll does not contain a supported LSFG 4.0 model"};
    }
    if (status != LosslessStatus::Ok) {
        throw std::runtime_error{"Missing or unreadable Lossless.dll"};
    }
    return bytes;
}

void CheckDevice(const Device& device, const ff4::Device& runtime, VkFormat format) {
    const auto physical = device.GetPhysical();
    const auto families = physical.GetQueueFamilyProperties();
    const auto family = device.GetGraphicsFamily();
    if (family >= families.size() || !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
        throw std::runtime_error{"LSFG 4.0 needs compute on the graphics queue"};
    }
    if (device.ApiVersion() < VK_API_VERSION_1_2 &&
        (!device.IsKhrShaderFloatControlsSupported() ||
         device.SupportedSpirvVersion() < 0x00010400U)) {
        throw std::runtime_error{
            "LSFG 4.0 on Vulkan 1.1 needs KHR_shader_float_controls and KHR_spirv_1_4"};
    }
    if (!device.IsVulkanMemoryModelSupported()) {
        throw std::runtime_error{"LSFG 4.0 needs vulkanMemoryModel enabled on the device"};
    }
    if (!device.IsRobustBufferAccessEnabled() || !device.IsStorageImageExtendedFormatsSupported() ||
        !ff4::supports(runtime)) {
        throw std::runtime_error{
            "LSFG 4.0 needs Vulkan 1.1+, robust buffer access, extended storage "
            "image formats and formatless storage image writes"};
    }

    // A raw RGBA copy preserves the encoded bytes, even for an sRGB surface. Blitting
    // BGRA sRGB into UNORM would silently linearize the input and lose shadow detail.
    if (format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB) {
        return;
    }
    constexpr VkFormatFeatureFlags blit =
        VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if (format != VK_FORMAT_B8G8R8A8_UNORM ||
        !device.IsFormatSupported(format, blit, FormatType::Optimal) ||
        !device.IsFormatSupported(LSFG_DEFAULT_FORMAT, blit, FormatType::Optimal)) {
        throw std::runtime_error{"Unsupported LSFG 4.0 presentation format"};
    }
}

vk::Image CreateImage(MemoryAllocator& allocator, VkExtent2D extent, VkImageUsageFlags usage) {
    return allocator.CreateImage({
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = LSFG_DEFAULT_FORMAT,
        .extent = {extent.width, extent.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
}

VkImageMemoryBarrier Transition(VkImage image, VkAccessFlags src_access, VkAccessFlags dst_access,
                                VkImageLayout old_layout, VkImageLayout new_layout) {
    return {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
}

void Transfer(vk::CommandBuffer cmd, VkImage src, VkImage dst, VkExtent2D extent,
              bool swap_channels) {
    constexpr VkImageSubresourceLayers layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    if (!swap_channels) {
        const VkImageCopy region{
            .srcSubresource = layers,
            .dstSubresource = layers,
            .extent = {extent.width, extent.height, 1},
        };
        cmd.CopyImage(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region);
        return;
    }
    const VkOffset3D end{static_cast<s32>(extent.width), static_cast<s32>(extent.height), 1};
    const VkImageBlit region{
        .srcSubresource = layers,
        .srcOffsets = {{0, 0, 0}, end},
        .dstSubresource = layers,
        .dstOffsets = {{0, 0, 0}, end},
    };
    cmd.BlitImage(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region, VK_FILTER_NEAREST);
}

} // Anonymous namespace

Lsfg4FrameGen::Lsfg4FrameGen(const Device& device, MemoryAllocator& allocator, VkExtent2D size,
                             VkFormat format, f32 flow_scale, u32 multiplier)
    : extent{size}, swap_channels{format == VK_FORMAT_B8G8R8A8_UNORM} {
    if (multiplier < 2 || multiplier > LSFG_MAX_GENERATIONS + 1 ||
        (std::max)(size.width, size.height) > 4096 ||
        !(flow_scale >= 0.25f && flow_scale <= 1.0f) ||
        std::round((std::min)(size.width, size.height) * flow_scale) < 128.0f) {
        throw std::runtime_error{"Unsupported LSFG 4.0 extent, flow scale or multiplier"};
    }
    ff4::Device runtime{device.GetPhysical(), *device.GetLogical(), &device.GetDispatchLoader()};
    CheckDevice(device, runtime, format);
    const auto model = ReadModel();

    // The session keeps its own history. The scheduler orders all transfers and compute
    // on the same queue, so no second set of full-resolution images is needed.
    input = CreateImage(allocator, extent,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    ff4::Images images{.input = *input, .outputs = {}};
    outputs.reserve(multiplier - 1);
    for (u32 i = 1; i < multiplier; ++i) {
        outputs.emplace_back(CreateImage(
            allocator, extent, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT));
        images.outputs.push_back(*outputs.back());
    }
    runtime.mixedWeightDots = device.ApiVersion() >= VK_API_VERSION_1_2 &&
                              device.IsHostFloat16Supported() &&
                              ff4::supportsMixedPrecision(runtime);
    session = std::make_unique<ff4::Session>(runtime, ff4::Config{extent, flow_scale, multiplier},
                                             images, model);
    LOG_INFO(Render_Vulkan, "LSFG 4.0 initialized at {}x{}, {}x, scale {:.2f}, {}", extent.width,
             extent.height, multiplier, flow_scale,
             runtime.mixedWeightDots ? "mixed FP16" : "FP32");
}

Lsfg4FrameGen::~Lsfg4FrameGen() = default;

void Lsfg4FrameGen::Process(Scheduler& scheduler, VkImage source, u64 count, bool generate) {
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([this, source, count, generate](vk::CommandBuffer cmd) {
        const std::array before{
            Transition(source, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
            Transition(*input, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
        };
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, {}, {}, before);
        Transfer(cmd, source, *input, extent, swap_channels);

        std::array<VkImageMemoryBarrier, 2 + LSFG_MAX_GENERATIONS> after{
            Transition(source, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
            Transition(*input, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
        };
        size_t barrier_count = 2;
        const auto prior_access =
            count == 0 ? VkAccessFlags{} : VkAccessFlags{VK_ACCESS_SHADER_WRITE_BIT};
        // A reduced presentation budget may have left some outputs unconsumed.
        // Order their writes as well as the images copied by Generate.
        if (count == 0 || generate) {
            for (const auto& output : outputs) {
                after[barrier_count++] =
                    Transition(*output, prior_access, VK_ACCESS_SHADER_WRITE_BIT,
                               count == 0 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
                               VK_IMAGE_LAYOUT_GENERAL);
            }
        }
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0, {}, {}, {after.data(), barrier_count});
        const auto step = count == 0 ? ff4::Step::seed
                          : generate ? ff4::Step::interpolate
                                     : ff4::Step::advance;
        session->record(*cmd, static_cast<u32>(count % 2), step);
    });
}

void Lsfg4FrameGen::Generate(Scheduler& scheduler, VkImage destination, size_t generation) {
    const VkImage output = *outputs.at(generation);
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([output, destination, size = extent,
                      swap = swap_channels](vk::CommandBuffer cmd) {
        const std::array before{
            Transition(output, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
            Transition(destination, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
        };
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                            {}, {}, before);
        Transfer(cmd, output, destination, size, swap);
        const std::array after{
            Transition(output, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
            Transition(destination, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
        };
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0, {}, {}, after);
    });
}

} // namespace Vulkan
