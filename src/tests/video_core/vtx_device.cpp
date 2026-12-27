// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <string_view>
#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "video_core/renderer_base.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/nvn/nvn_scaled_copy.h"
#include "video_core/renderer_vulkan/vtx_device_requirements.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_memory_budget.h"

TEST_CASE("VTX requires timeline operations and a full compute warp", "[vtx]") {
    Vulkan::VtxDeviceCapabilities caps{
        .buffer_address = true,
        .shader_int64 = true,
        .timeline = true,
        .wait_semaphores = true,
        .get_counter = true,
        .subgroup_size = 32,
    };
    CHECK(caps.FallbackReason() == nullptr);
    SECTION("compute subgroup size") {
        caps.subgroup_size = 64;
        CHECK(caps.FallbackReason() == nullptr);
        caps.subgroup_size = 8;
        REQUIRE(caps.FallbackReason() != nullptr);
        CHECK(std::string_view{caps.FallbackReason()}.find("32") != std::string_view::npos);
        caps.subgroup_size = 16;
        CHECK(caps.FallbackReason() != nullptr);
        caps.compute_warp_control = true;
        CHECK(caps.FallbackReason() == nullptr);
    }
    SECTION("timeline support and dispatch") {
        caps.timeline = false;
        CHECK(caps.FallbackReason() != nullptr);
        caps.timeline = true;
        caps.wait_semaphores = false;
        REQUIRE(caps.FallbackReason() != nullptr);
        CHECK(std::string_view{caps.FallbackReason()}.find("vkWaitSemaphores") !=
              std::string_view::npos);
        caps.wait_semaphores = true;
        caps.get_counter = false;
        REQUIRE(caps.FallbackReason() != nullptr);
        CHECK(std::string_view{caps.FallbackReason()}.find("vkGetSemaphoreCounterValue") !=
              std::string_view::npos);
    }
    SECTION("original rejection takes priority") {
        caps.timeline = false;
        caps.buffer_address = false;
        constexpr std::string_view reason =
            "VTX-HLE requires Vulkan buffer device addresses and 64-bit shader integers.";
        CHECK(caps.FallbackReason() == reason);
        caps.buffer_address = true;
        caps.shader_int64 = false;
        CHECK(caps.FallbackReason() == reason);
    }
}

TEST_CASE("VTX honors the loader fallback before Vulkan device selection", "[vtx]") {
    const auto previous = Settings::GetNvnFallbackReason();
    SCOPE_EXIT { Settings::SetNvnFallbackReason(previous); };
    Settings::SetNvnFallbackReason("no NVN entry");
    VideoCore::Tests::VulkanTestDevice test;
    REQUIRE_FALSE(test.device->VtxRequested());
    REQUIRE_FALSE(test.device->IsBindlessTableSupported());
    REQUIRE_FALSE(test.device->IsExtExternalMemoryHostSupported());
}

TEST_CASE("VTX draw capabilities match enabled dynamic state commands", "[vtx]") {
    using EDS = Settings::ExtendedDynamicState;
    const auto switch2 = Settings::CurrentProgramIsSwitch2();
    const auto fallback = Settings::GetNvnFallbackReason();
    const auto path = Settings::values.graphics_path.GetValue();
    const auto level = Settings::values.dyna_state.GetValue();
    const auto library = Settings::values.nvn_pipeline_library.GetValue();
    SCOPE_EXIT {
        Settings::SetCurrentProgramIsSwitch2(switch2);
        Settings::SetNvnFallbackReason(fallback);
        Settings::values.graphics_path.SetValue(path);
        Settings::values.dyna_state.SetValue(level);
        Settings::values.nvn_pipeline_library.SetValue(library);
    };
    Settings::SetCurrentProgramIsSwitch2(true);
    Settings::SetNvnFallbackReason({});
    Settings::values.graphics_path.SetValue(Settings::GraphicsPath::Hle);

    const auto check = [](EDS state, bool gpl) {
        Settings::values.dyna_state.SetValue(state);
        Settings::values.nvn_pipeline_library.SetValue(gpl);
        VideoCore::Tests::VulkanTestDevice test;
        const auto& device = *test.device;
        const auto& dispatch = device.GetDispatchLoader();
        const bool enabled = device.IsExtExtendedDynamicState3Supported();
        const bool vtx = device.VtxRequested() && device.IsBufferDeviceAddressSupported() &&
                         device.IsShaderInt64Supported();
        if (vtx) {
            CHECK_FALSE((device.SupportsDynamicState3DepthClampEnable() &&
                         !dispatch.vkCmdSetDepthClampEnableEXT));
            CHECK_FALSE((device.SupportsDynamicState3AlphaToCoverageEnable() &&
                         !dispatch.vkCmdSetAlphaToCoverageEnableEXT));
            if (!enabled) {
                CHECK_FALSE(device.SupportsDynamicState3DepthClampEnable());
                CHECK_FALSE(device.SupportsDynamicState3AlphaToCoverageEnable());
                CHECK_FALSE(device.SupportsDynamicState3AlphaToOneEnable());
                CHECK_FALSE(device.SupportsDynamicState3LogicOpEnable());
                CHECK_FALSE(device.SupportsDynamicState3LineRasterizationMode());
                CHECK_FALSE(device.SupportsDynamicState3LineStippleEnable());
                CHECK_FALSE(device.SupportsDynamicState3ConservativeRasterizationMode());
            }
        }
        if (state != EDS::EDS3 && !(vtx && gpl && state == EDS::EDS2)) {
            CHECK_FALSE(enabled);
        }
        return vtx && enabled;
    };
    const bool eds3 = check(EDS::EDS3, true);
    const bool eds2 = check(EDS::EDS2, true);
    CHECK(eds2 == eds3);
    check(EDS::EDS2, false);
    check(EDS::EDS1, true);
    check(EDS::Disabled, true);
}

TEST_CASE("VTX scaled texture conversions require push descriptors", "[vtx]") {
    VideoCore::Tests::VulkanTestDevice test;
    auto dld = test.dld;
    static thread_local PFN_vkEnumerateDeviceExtensionProperties enumerate;
    enumerate = dld.vkEnumerateDeviceExtensionProperties;
    dld.vkEnumerateDeviceExtensionProperties =
        [](VkPhysicalDevice physical, const char* layer, u32* count, VkExtensionProperties* out) {
            const auto result = enumerate(physical, layer, count, out);
            if (result == VK_SUCCESS && out) {
                for (u32 i = 0; i < *count; ++i) {
                    if (std::string_view{out[i].extensionName} ==
                        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) {
                        out[i].extensionName[0] = '\0';
                    }
                }
            }
            return result;
        };
    const Vulkan::Device device{**test.instance, {test.device->GetPhysical(), dld}, VK_NULL_HANDLE,
                                dld};
    REQUIRE_FALSE(device.IsKhrPushDescriptorSupported());
    REQUIRE_FALSE(device.GetDispatchLoader().vkCmdPushDescriptorSetKHR);
    CHECK_FALSE(Vulkan::Nvn::ScaledCopyGpu::Supported(device, VK_FORMAT_R8G8B8A8_UNORM,
                                                      VK_FORMAT_R16G16B16A16_SFLOAT));
}

TEST_CASE("VTX replay allocations use their own allocator and retire before it", "[vtx]") {
    VideoCore::Tests::VulkanTestDevice test;
    const auto& device = *test.device;
    CHECK(device.VtxRequested() ==
          (Settings::ResolveNvnHle().hle && Settings::GetNvnFallbackReason().empty()));
    VmaAllocator replay = device.CreateThreadSafeAllocator();
    SCOPE_EXIT { vmaDestroyAllocator(replay); };
    REQUIRE(replay != device.GetAllocator());
    Vulkan::MemoryAllocator allocator(device, replay);
    Vulkan::AllocationSpills spills;
    allocator.TrackSpills(&spills, true);
    constexpr VkBufferCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 4096,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    const auto count = [&] {
        VmaTotalStatistics stats{};
        vmaCalculateStatistics(replay, &stats);
        return stats.total.statistics.allocationCount;
    };
    {
        const auto backing = allocator.CreateBuffer(info, Vulkan::MemoryUsage::DeviceLocal);
        const auto pool = allocator.CreateBuffer(info, Vulkan::MemoryUsage::DeviceLocal,
                                                 Vulkan::AllocationKind::PoolBuffer);
        const auto staging = allocator.CreateBuffer(info, Vulkan::MemoryUsage::Upload,
                                                    Vulkan::AllocationKind::Staging);
        REQUIRE(backing);
        REQUIRE(pool);
        REQUIRE(staging.Mapped().size() == info.size);
        REQUIRE(count() == 3);
    }
    REQUIRE(count() == 0);

    constexpr VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    const auto pool = device.GetLogical().CreateDescriptorPool({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &size,
    });
    REQUIRE_NOTHROW(pool.Reset());
}

TEST_CASE("VTX accounts for replay slack only on the main heap", "[vtx]") {
    constexpr std::array<size_t, 2> heaps{0, 1};
    constexpr std::array<VkDeviceSize, 2> usage{50, 80};
    std::array<VmaBudget, 2> renderer{};
    renderer[0].statistics.blockBytes = 30;
    renderer[0].statistics.allocationBytes = 10;
    std::array<VmaBudget, 2> replay{};
    replay[1].statistics.blockBytes = 45;
    replay[1].statistics.allocationBytes = 35;
    const auto pressure =
        Vulkan::CalculateDeviceMemoryPressure(heaps, 1, 100, usage, renderer, replay);
    REQUIRE(pressure.budget == 130);
    REQUIRE(pressure.occupied == 110);
    REQUIRE(pressure.replay_allocator_slack == 10);

    renderer[0].statistics.blockBytes = 80;
    const auto empty = Vulkan::CalculateDeviceMemoryPressure(heaps, 1, 100, usage, renderer, {});
    REQUIRE(empty.budget == 100);
    REQUIRE(empty.occupied == 80);
    REQUIRE(empty.replay_allocator_slack == 0);
}

TEST_CASE("VTX releases deferred screenshot requests and completes failed requests once", "[vtx]") {
    VideoCore::RendererSettings settings;
    REQUIRE_FALSE(settings.ClaimScreenshot());
    settings.screenshot_requested = true;
    REQUIRE(settings.ClaimScreenshot());
    REQUIRE_FALSE(settings.ClaimScreenshot());
    settings.ReleaseScreenshotClaim();
    REQUIRE(settings.ClaimScreenshot());
    int completions{};
    settings.screenshot_complete_callback = [&](bool) { ++completions; };
    settings.FailScreenshot("readback failed");
    REQUIRE(completions == 1);
    REQUIRE_FALSE(settings.ClaimScreenshot());
    settings.screenshot_requested = true;
    REQUIRE(settings.ClaimScreenshot());
    settings.FinishScreenshot();
    REQUIRE_FALSE(settings.ClaimScreenshot());
}
