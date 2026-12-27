// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <new>
#include <span>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/settings.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

using VideoCore::Surface::PixelFormat;

struct ScopedResolution {
    explicit ScopedResolution(Settings::ResolutionSetup setup) {
        Settings::values.resolution_setup.SetValue(setup);
        Settings::values.UpdateRescalingInfo(0);
    }
    ~ScopedResolution() {
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    }

    const Settings::ResolutionSetup previous = Settings::values.resolution_setup.GetValue();
};

/// Watches a device: the layouts the barriers it records take each image from, the aspects they name
/// and the sizes of the framebuffers it makes, in order. It counts the depth and stencil clears, and
/// can run out of memory for framebuffers.
class DeviceWatch {
public:
    explicit DeviceWatch(Vulkan::Device& device)
        : dispatch{const_cast<Vulkan::vk::DeviceDispatch&>(device.GetDispatchLoader())} {
        original = dispatch;
        old_layouts.clear();
        aspects.clear();
        framebuffers.clear();
        zeta_clears = 0;
        no_framebuffers = false;
        dispatch.vkCmdPipelineBarrier = [](VkCommandBuffer cmdbuf, VkPipelineStageFlags src,
                                           VkPipelineStageFlags dst, VkDependencyFlags flags,
                                           u32 num_memory, const VkMemoryBarrier* memory,
                                           u32 num_buffers, const VkBufferMemoryBarrier* buffers,
                                           u32 num_images, const VkImageMemoryBarrier* images) {
            Note(std::span{images, num_images});
            original.vkCmdPipelineBarrier(cmdbuf, src, dst, flags, num_memory, memory, num_buffers,
                                          buffers, num_images, images);
        };
        if (original.vkCmdPipelineBarrier2) {
            dispatch.vkCmdPipelineBarrier2 = [](VkCommandBuffer cmdbuf,
                                                const VkDependencyInfo* info) {
                Note(std::span{info->pImageMemoryBarriers, info->imageMemoryBarrierCount});
                original.vkCmdPipelineBarrier2(cmdbuf, info);
            };
        }
        dispatch.vkCreateFramebuffer = [](VkDevice logical, const VkFramebufferCreateInfo* info,
                                          const VkAllocationCallbacks* callbacks,
                                          VkFramebuffer* framebuffer) {
            if (no_framebuffers) {
                throw std::bad_alloc{};
            }
            {
                std::scoped_lock lock{mutex};
                framebuffers.emplace_back(info->width, info->height);
            }
            return original.vkCreateFramebuffer(logical, info, callbacks, framebuffer);
        };
        dispatch.vkCmdClearDepthStencilImage = [](VkCommandBuffer cmdbuf, VkImage image,
                                                  VkImageLayout layout,
                                                  const VkClearDepthStencilValue* value,
                                                  u32 num_ranges,
                                                  const VkImageSubresourceRange* ranges) {
            ++zeta_clears;
            original.vkCmdClearDepthStencilImage(cmdbuf, image, layout, value, num_ranges, ranges);
        };
    }
    ~DeviceWatch() {
        dispatch = original;
    }

    std::vector<VkImageLayout> OldLayouts(VkImage image) const {
        std::scoped_lock lock{mutex};
        const auto it = old_layouts.find(image);
        return it == old_layouts.end() ? std::vector<VkImageLayout>{} : it->second;
    }

    std::vector<VkImageAspectFlags> Aspects(VkImage image) const {
        std::scoped_lock lock{mutex};
        const auto it = aspects.find(image);
        return it == aspects.end() ? std::vector<VkImageAspectFlags>{} : it->second;
    }

    /// How many images the barriers were for.
    size_t BarrierImages() const {
        std::scoped_lock lock{mutex};
        return old_layouts.size();
    }

    std::vector<std::pair<u32, u32>> Framebuffers() const {
        std::scoped_lock lock{mutex};
        return framebuffers;
    }

    static inline std::atomic<u32> zeta_clears;
    static inline std::atomic<bool> no_framebuffers;

private:
    template <typename Barrier>
    static void Note(std::span<const Barrier> barriers) {
        std::scoped_lock lock{mutex};
        for (const Barrier& barrier : barriers) {
            old_layouts[barrier.image].push_back(barrier.oldLayout);
            aspects[barrier.image].push_back(barrier.subresourceRange.aspectMask);
        }
    }

    static inline std::mutex mutex;
    static inline std::map<VkImage, std::vector<VkImageLayout>> old_layouts;
    static inline std::map<VkImage, std::vector<VkImageAspectFlags>> aspects;
    static inline std::vector<std::pair<u32, u32>> framebuffers;
    static inline Vulkan::vk::DeviceDispatch original;
    Vulkan::vk::DeviceDispatch& dispatch;
};

/// A test device. Without S8_UINT it is made again on a driver that seems to have no such format.
struct TestDevice : VideoCore::Tests::VulkanTestDevice {
    explicit TestDevice(bool has_s8_uint) {
        if (has_s8_uint) {
            return;
        }
        get_format_properties = dld.vkGetPhysicalDeviceFormatProperties;
        dld.vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice physical, VkFormat format,
                                                     VkFormatProperties* properties) {
            get_format_properties(physical, format, properties);
            if (format == VK_FORMAT_S8_UINT) {
                *properties = {};
            }
        };
        const VkPhysicalDevice physical = device->GetPhysical();
        device.emplace(**instance, Vulkan::vk::PhysicalDevice(physical, dld), VK_NULL_HANDLE, dld);
    }

    static inline PFN_vkGetPhysicalDeviceFormatProperties get_format_properties;
};

struct Harness {
    explicit Harness(bool has_s8_uint = true) : test{has_s8_uint} {}

    TestDevice test;
    DeviceWatch watch{*test.device};
    Vulkan::MemoryAllocator allocator{*test.device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{*test.device, tracker};
    Vulkan::StagingBufferPool staging{*test.device, allocator, scheduler, nullptr, 8};
    Vulkan::DescriptorPool descriptors{*test.device, scheduler};
    Vulkan::BlitImageHelper blit{*test.device, scheduler, tracker, descriptors};
    Vulkan::RenderPassCache render_passes{*test.device};
    Vulkan::UpdateDescriptorQueue queue{*test.device,
                                        Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE};
    Vulkan::TextureCacheRuntime runtime{*test.device, scheduler,     allocator,   staging,
                                        blit,         render_passes, descriptors, queue};

    void Finish() {
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Finish();
    }
};

constexpr u32 Size = 32; ///< In samples

VideoCommon::ImageInfo MultisampledInfo(PixelFormat format) {
    VideoCommon::ImageInfo info;
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {Size, Size, 1};
    info.resources = {1, 1};
    info.num_samples = 4;
    return info;
}

std::vector<VideoCommon::BufferImageCopy> WholeCopy() {
    return {{
        .buffer_offset = 0,
        .buffer_size = Size * Size * sizeof(u32),
        .buffer_row_length = Size,
        .buffer_image_height = Size,
        .image_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
        .image_offset = {0, 0, 0},
        .image_extent = {Size, Size, 1},
    }};
}

} // Anonymous namespace

TEST_CASE("The upload of a new multisampled image gives it its layout first",
          "[video_core][vulkan][scale_draw]") {
    // There is no upload for stencil alone, but the image is drawn into all the same
    const PixelFormat format =
        GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT, PixelFormat::S8_UINT);
    Harness h;
    Vulkan::Image image(h.runtime, MultisampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const Vulkan::StagingBufferRef map = h.runtime.UploadStagingBuffer(copies[0].buffer_size);
    std::ranges::fill(map.mapped_span, u8{});
    image.UploadMemory(map, copies);
    image.UploadMemory(map, copies);
    h.Finish();
    const std::vector<VkImageLayout> layouts = h.watch.OldLayouts(image.Handle());
    REQUIRE_FALSE(layouts.empty());
    CHECK(layouts.front() == VK_IMAGE_LAYOUT_UNDEFINED);
    // The second upload keeps what the first one wrote
    CHECK(std::ranges::count(layouts, VK_IMAGE_LAYOUT_UNDEFINED) == 1);
    // Stencil alone gets zeros, once
    CHECK(h.watch.zeta_clears == (format == PixelFormat::S8_UINT ? 1U : 0U));
}

TEST_CASE("A multisampled image whose upload fails still gets zeros",
          "[video_core][vulkan][scale_draw]") {
    using VideoCommon::RecycledFill;
    const PixelFormat format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT);
    Harness h;
    Vulkan::Image image(h.runtime, MultisampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const Vulkan::StagingBufferRef map = h.runtime.UploadStagingBuffer(copies[0].buffer_size);
    std::ranges::fill(map.mapped_span, u8{});
    h.watch.no_framebuffers = true;
    REQUIRE_THROWS_AS(image.UploadMemory(map, copies), std::bad_alloc);
    // As the texture cache does then, for an image in another one's memory
    CHECK(h.runtime.DefineRecycledContents(image, false) == RecycledFill::Zeroed);
    // One with contents keeps them, though a later upload fails
    REQUIRE_THROWS_AS(image.UploadMemory(map, copies), std::bad_alloc);
    CHECK(h.runtime.DefineRecycledContents(image, false) == RecycledFill::HadContents);
    h.watch.no_framebuffers = false;
    image.UploadMemory(map, copies);
    h.Finish();
}

TEST_CASE("A multisampled image whose upload fails gives its scratch image back",
          "[video_core][vulkan][scale_draw]") {
    const PixelFormat format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT);
    Harness h;
    Vulkan::Image image(h.runtime, MultisampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
    const Vulkan::StagingBufferRef map = h.runtime.UploadStagingBuffer(copies[0].buffer_size);
    std::ranges::fill(map.mapped_span, u8{});
    h.watch.no_framebuffers = true;
    REQUIRE_THROWS_AS(image.UploadMemory(map, copies), std::bad_alloc);
    h.Finish();
    // The image and the scratch image its contents were copied to
    const size_t images = h.watch.BarrierImages();
    REQUIRE(images >= 2);
    // The GPU is done with the scratch image: the next upload takes it again
    REQUIRE_THROWS_AS(image.UploadMemory(map, copies), std::bad_alloc);
    h.Finish();
    CHECK(h.watch.BarrierImages() == images);
}

TEST_CASE("Stencil alone in a format with depth gets its layout with both aspects",
          "[video_core][vulkan][scale_draw]") {
    const bool upload = GENERATE(true, false);
    Harness h{false};
    if (Vulkan::MaxwellToVK::SurfaceFormat(*h.test.device, Vulkan::FormatType::Optimal, false,
                                           PixelFormat::S8_UINT)
            .format == VK_FORMAT_S8_UINT) {
        SKIP("No format with depth and stencil can take the place of S8_UINT");
    }
    Vulkan::Image image(h.runtime, MultisampledInfo(PixelFormat::S8_UINT), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    if (upload) {
        const std::vector<VideoCommon::BufferImageCopy> copies = WholeCopy();
        const Vulkan::StagingBufferRef map = h.runtime.UploadStagingBuffer(copies[0].buffer_size);
        image.UploadMemory(map, copies);
    } else {
        h.runtime.TransitionImageLayout(image);
    }
    h.Finish();
    const std::vector<VkImageAspectFlags> aspects = h.watch.Aspects(image.Handle());
    REQUIRE_FALSE(aspects.empty());
    constexpr VkImageAspectFlags Both = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    CHECK(std::ranges::count(aspects, Both) == std::ssize(aspects));
}

TEST_CASE("A new scaled image that is drawn gets its layout first",
          "[video_core][vulkan][scale_draw]") {
    const PixelFormat format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT);
    const ScopedResolution resolution{Settings::ResolutionSetup::Res2X};
    Harness h;
    Vulkan::Image image(h.runtime, MultisampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    const VkImage original = image.Handle();
    REQUIRE(image.ScaleUp());
    const VkImage scaled = image.Handle();
    REQUIRE(scaled != original);
    REQUIRE(image.ScaleDown());
    REQUIRE(image.ScaleUp());
    h.Finish();
    const std::vector<VkImageLayout> layouts = h.watch.OldLayouts(scaled);
    REQUIRE_FALSE(layouts.empty());
    CHECK(layouts.front() == VK_IMAGE_LAYOUT_UNDEFINED);
    CHECK(std::ranges::count(layouts, VK_IMAGE_LAYOUT_UNDEFINED) == 1);
}

TEST_CASE("Nothing is recorded for the scaled image of stencil alone, which is not scaled",
          "[video_core][vulkan][scale_draw]") {
    const ScopedResolution resolution{Settings::ResolutionSetup::Res2X};
    Harness h;
    Vulkan::Image image(h.runtime, MultisampledInfo(PixelFormat::S8_UINT), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    const VkImage original = image.Handle();
    h.Finish();
    REQUIRE_FALSE(h.watch.OldLayouts(original).empty());
    const size_t images = h.watch.BarrierImages();
    REQUIRE_FALSE(image.ScaleUp());
    // The scaled image was made: it is the draw into it that was turned down
    REQUIRE(image.HasScaled());
    CHECK(image.Handle() == original);
    h.Finish();
    CHECK(h.watch.BarrierImages() == images);
}

TEST_CASE("Images are scaled into framebuffers of their size", "[video_core][vulkan][scale_draw]") {
    const PixelFormat format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT);
    // The size in pixels of the scaled image
    const auto [setup, scaled] = GENERATE(std::pair{Settings::ResolutionSetup::Res2X, 32U},
                                          std::pair{Settings::ResolutionSetup::Res1_2X, 8U});
    const ScopedResolution resolution{setup};
    Harness h;
    Vulkan::Image image(h.runtime, MultisampledInfo(format), 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    h.runtime.TransitionImageLayout(image);
    REQUIRE(image.ScaleUp());
    REQUIRE(image.ScaleDown());
    h.Finish();
    const std::vector<std::pair<u32, u32>> sizes = h.watch.Framebuffers();
    REQUIRE(sizes.size() == 2);
    CHECK(sizes[0] == std::pair{scaled, scaled});
    CHECK(sizes[1] == std::pair{Size / 2, Size / 2});
}
