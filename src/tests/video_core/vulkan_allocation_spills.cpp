// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <new>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/literals.h"
#include "common/memory_numbers.h"
#include "common/scope_exit.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

TEST_CASE("Vulkan counts only device-local requests placed on host memory",
          "[vulkan_allocation_spills]") {
    using namespace Common::Literals;
    using Vulkan::AllocationKind;
    Vulkan::AllocationSpills spills;
    CHECK_FALSE(Vulkan::CountSpill(spills, AllocationKind::PoolBuffer, true,
                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1_MiB));
    CHECK_FALSE(Vulkan::CountSpill(spills, AllocationKind::PoolBuffer, true,
                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                   1_MiB));
    CHECK_FALSE(Vulkan::CountSpill(spills, AllocationKind::Staging, false,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 1_MiB));
    CHECK_FALSE(Vulkan::CountSpill(spills, AllocationKind::Count, true, 0, 1_MiB));
    CHECK(Vulkan::CountSpill(spills, AllocationKind::StorageImage, true,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                             3_MiB));
    CHECK(Vulkan::CountSpill(spills, AllocationKind::StorageImage, true, 0, 4_GiB));
    const auto index = [](AllocationKind kind) { return static_cast<size_t>(kind); };
    CHECK(spills.count[index(AllocationKind::StorageImage)].load() == 2);
    CHECK(spills.bytes[index(AllocationKind::StorageImage)].load() == 4_GiB + 3_MiB);
    CHECK(spills.count[index(AllocationKind::PoolBuffer)].load() == 0);
    CHECK(spills.count[index(AllocationKind::Staging)].load() == 0);
    CHECK(std::string_view{Vulkan::AllocationKindName(AllocationKind::Shadow)} == "shadows");
}

TEST_CASE("Vulkan keeps secondary allocations out of the device's pools",
          "[vulkan_allocation_spills]") {
    using namespace Common::Literals;
    using Vulkan::AllocationKind;
    using Vulkan::MemoryUsage;
    VideoCore::Tests::VulkanTestDevice test;
    const auto& device = *test.device;
    const VmaAllocator secondary = device.CreateThreadSafeAllocator();
    SCOPE_EXIT { vmaDestroyAllocator(secondary); };
    REQUIRE(secondary != device.GetAllocator());
    const auto allocations = [](VmaAllocator vma) {
        VmaTotalStatistics stats{};
        vmaCalculateStatistics(vma, &stats);
        return stats.total.statistics.allocationCount;
    };
    const auto original = allocations(device.GetAllocator());
    Vulkan::AllocationSpills spills;
    Vulkan::MemoryAllocator allocator{device, secondary};
    VkBufferCreateInfo buffer_ci{};
    buffer_ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer_ci.size = 64_KiB;
    buffer_ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VkImageCreateInfo image_ci{};
    image_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_ci.imageType = VK_IMAGE_TYPE_2D;
    image_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    image_ci.extent = {32, 32, 1};
    image_ci.mipLevels = 1;
    image_ci.arrayLayers = 1;
    image_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    image_ci.usage = VK_IMAGE_USAGE_STORAGE_BIT;
    for (bool strict : {false, true}) {
        allocator.TrackSpills(&spills, strict);
        // A speculative request over its own limit must not enter the replay fallback path.
        const auto pressure = allocator.MemoryPressureEvents();
        const auto failed = allocator.FailedImages();
        const auto exhausted = allocator.FailedPreparations();
        CHECK_FALSE(allocator.TryCreateImage(image_ci, false, 1));
        CHECK(allocator.MemoryPressureEvents() == pressure);
        CHECK(allocator.FailedImages() == failed);
        CHECK(allocator.FailedPreparations() == exhausted);
        CHECK(allocations(secondary) == 0);
        CHECK(allocations(device.GetAllocator()) == original);

        const auto plain = allocator.CreateBuffer(buffer_ci, MemoryUsage::DeviceLocal);
        const auto tagged = allocator.CreateBuffer(buffer_ci, MemoryUsage::DeviceLocal,
                                                   AllocationKind::PoolBuffer);
        const auto image = allocator.CreateImage(image_ci, false, AllocationKind::StorageImage);
        CHECK(allocations(secondary) == 3);
        CHECK(allocations(device.GetAllocator()) == original);
    }
    CHECK(allocations(secondary) == 0);
}

TEST_CASE("Vulkan preserves non-memory errors from a preparation probe",
          "[vulkan_allocation_spills][texture_ahead]") {
    VideoCore::Tests::VulkanTestDevice test;
    auto& device = *test.device;
    Vulkan::MemoryAllocator allocator{device};
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {32, 32, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    {
        auto& dispatch = const_cast<Vulkan::vk::DeviceDispatch&>(device.GetDispatchLoader());
        const auto create = dispatch.vkCreateImage;
        SCOPE_EXIT {
            dispatch.vkCreateImage = create;
        };
        static thread_local VkResult failure;
        dispatch.vkCreateImage = [](VkDevice, const VkImageCreateInfo*,
                                    const VkAllocationCallbacks*, VkImage*) { return failure; };
        failure = VK_ERROR_UNKNOWN;
        try {
            static_cast<void>(allocator.TryCreateImage(ci, false, 1));
            FAIL("The preparation probe hid a non-memory error");
        } catch (const Vulkan::vk::Exception& error) {
            CHECK(error.GetResult() == failure);
        }
        CHECK(allocator.FailedPreparations() == 0);
        failure = VK_ERROR_OUT_OF_HOST_MEMORY;
        CHECK_FALSE(allocator.TryCreateImage(ci, false, 1));
        CHECK(allocator.FailedPreparations() == 1);
        failure = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        CHECK_FALSE(allocator.TryCreateImage(ci, false, 1));
        CHECK(allocator.FailedPreparations() == 2);
        CHECK(allocator.FailedImages() == 0);
        CHECK(allocator.MemoryPressureEvents() == 0);
    }
    CHECK(allocator.TryCreateImage(ci));
}

TEST_CASE("Vulkan abandons a prepared image if a later storage view runs out of memory",
          "[vulkan_allocation_spills]") {
    VideoCore::Tests::VulkanTestDevice test;
    const auto& device = *test.device;
    Vulkan::MemoryAllocator allocator{device};
    SCOPE_EXIT { Common::MemoryNumbers::ForgetRefused(); };
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {32, 32, 1};
    ci.mipLevels = 2;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_STORAGE_BIT;

    for (const auto result : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                              VK_SUCCESS}) {
        auto image = allocator.CreateImage(ci);
        std::vector<Vulkan::vk::ImageView> views;
        const auto before = allocator.FailedPreparations();
        bool first_view_created{};
        allocator.PrepareImageViews(image, views, [&] {
            VkImageViewCreateInfo view{};
            view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            view.image = *image;
            view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            view.format = ci.format;
            view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            views.push_back(device.GetLogical().CreateImageView(view));
            first_view_created = true;
            Vulkan::vk::Check(result);
            view.subresourceRange.baseMipLevel = 1;
            views.push_back(device.GetLogical().CreateImageView(view));
        });
        REQUIRE(first_view_created);
        if (result == VK_SUCCESS) {
            REQUIRE(image);
            CHECK(views.size() == 2);
            CHECK(allocator.FailedPreparations() == before);
        } else {
            CHECK(views.empty());
            CHECK_FALSE(image);
            CHECK(allocator.FailedPreparations() == before + 1);
        }
    }

    auto image = allocator.CreateImage(ci);
    std::vector<Vulkan::vk::ImageView> views;
    CHECK_THROWS_AS(allocator.PrepareImageViews(image, views, [] {
                        Vulkan::vk::Check(VK_ERROR_FORMAT_NOT_SUPPORTED);
                    }),
                    Vulkan::vk::Exception);
    CHECK(image);
    CHECK(allocator.FailedPreparations() == 2);
    allocator.PrepareImageViews(image, views, [] { throw std::bad_alloc{}; });
    CHECK_FALSE(image);
    CHECK(allocator.FailedPreparations() == 3);
    CHECK(allocator.FailedImages() == 0);
    CHECK(allocator.MemoryPressureEvents() == 0);
}
