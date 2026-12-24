// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <limits>
#include <vector>

#ifdef __ANDROID__
#include <android/api-level.h>
#endif

#include "common/logging.h"
#include "common/nx2_hitch.h"
#include "common/settings.h"
#include "common/settings_enums.h"
#include "video_core/nx2_perf.h"
#include "video_core/renderer_vulkan/headchi_acquire_timeout.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/vulkan_common/vk_enum_string_helper.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#include "vulkan/vulkan_core.h"

namespace Vulkan {

namespace {

constexpr VkSurfaceFormatKHR Hdr10{VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                   VK_COLOR_SPACE_HDR10_ST2084_EXT};
constexpr VkSurfaceFormatKHR Scrgb{VK_FORMAT_R16G16B16A16_SFLOAT,
                                   VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT};

VkFormat ViewFormat(VkFormat format) {
    switch (format) {
    case VK_FORMAT_B8G8R8A8_SRGB:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_R8G8B8A8_SRGB:
        return VK_FORMAT_R8G8B8A8_UNORM;
    default:
        return format;
    }
}

bool SupportsHdr(const vk::PhysicalDevice& physical, vk::Span<VkSurfaceFormatKHR> formats,
                 VkSurfaceFormatKHR pair) {
    if (!std::any_of(formats.begin(), formats.end(), [pair](const auto& f) {
            return f.format == pair.format && f.colorSpace == pair.colorSpace;
        })) {
        return false;
    }
    constexpr VkFormatFeatureFlags required =
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    constexpr VkFormatFeatureFlags composite =
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    return (physical.GetFormatProperties(pair.format).optimalTilingFeatures & required) == required &&
           (physical.GetFormatProperties(Scrgb.format).optimalTilingFeatures & composite) == composite;
}

std::optional<VkSurfaceFormatKHR> ChooseSdr(vk::Span<VkSurfaceFormatKHR> formats) {
    constexpr VkSurfaceFormatKHR preferred{FrameOutput{}.format, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    if (formats.size() == 1 && formats[0].format == VK_FORMAT_UNDEFINED &&
        formats[0].colorSpace == preferred.colorSpace) {
        return preferred;
    }
    // Never transfer SDR bytes into a differently tagged surface.
    for (const auto format : {preferred.format, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
                              VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB}) {
        for (const auto& f : formats) {
            if (f.colorSpace == preferred.colorSpace && f.format == format) {
                return f;
            }
        }
    }
    return std::nullopt;
}

static VkPresentModeKHR ChooseSwapPresentMode(bool has_imm, bool has_mailbox,
                                              bool has_fifo_relaxed) {
    // Mailbox doesn't lock the application like FIFO (vsync)
    // FIFO present mode locks the framerate to the monitor's refresh rate
    Settings::VSyncMode setting = [has_imm, has_mailbox]() {
        // Choose Mailbox or Immediate if unlocked and those modes are supported
        const auto mode = Settings::values.vsync_mode.GetValue();
        if (Settings::SpeedLimitEnabled() &&
            Settings::values.current_speed_mode.GetValue() != Settings::SpeedMode::Turbo) {
            return mode;
        }
        switch (mode) {
        case Settings::VSyncMode::Fifo:
        case Settings::VSyncMode::FifoRelaxed:
            if (has_mailbox) {
                return Settings::VSyncMode::Mailbox;
            } else if (has_imm) {
                return Settings::VSyncMode::Immediate;
            }
            [[fallthrough]];
        default:
            return mode;
        }
    }();
    if (setting == Settings::VSyncMode::Immediate && !has_imm) {
        setting = Settings::VSyncMode::Mailbox;
    }
    if ((setting == Settings::VSyncMode::Mailbox && !has_mailbox) ||
        (setting == Settings::VSyncMode::FifoRelaxed && !has_fifo_relaxed)) {
        setting = Settings::VSyncMode::Fifo;
    }

    switch (setting) {
    case Settings::VSyncMode::Immediate:
        return VK_PRESENT_MODE_IMMEDIATE_KHR;
    case Settings::VSyncMode::Mailbox:
        return VK_PRESENT_MODE_MAILBOX_KHR;
    case Settings::VSyncMode::Fifo:
        return VK_PRESENT_MODE_FIFO_KHR;
    case Settings::VSyncMode::FifoRelaxed:
        return VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    default:
        return VK_PRESENT_MODE_FIFO_KHR;
    }
}

VkExtent2D ChooseSwapExtent(const VkSurfaceCapabilitiesKHR& capabilities, u32 width, u32 height) {
    constexpr auto undefined_size{(std::numeric_limits<u32>::max)()};
    if (capabilities.currentExtent.width != undefined_size) {
        return capabilities.currentExtent;
    }
    VkExtent2D extent;
    extent.width = (std::max)(capabilities.minImageExtent.width,
                            (std::min)(capabilities.maxImageExtent.width, width));
    extent.height = (std::max)(capabilities.minImageExtent.height,
                             (std::min)(capabilities.maxImageExtent.height, height));
    return extent;
}

VkCompositeAlphaFlagBitsKHR ChooseAlphaFlags(const VkSurfaceCapabilitiesKHR& capabilities) {
    if (capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
        return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    } else if (capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
        return VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    } else {
        LOG_ERROR(Render_Vulkan, "Unknown composite alpha flags value {:#x}",
                  capabilities.supportedCompositeAlpha);
        return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    }
}

} // Anonymous namespace

Swapchain::Swapchain(
    VkSurfaceKHR_T* surface_,
    const Device& device_,
    Scheduler& scheduler_,
    u32 width_,
    u32 height_,
    void* window)
    : surface(surface_)
    , device{device_}
    , scheduler{scheduler_}
{
    try {
        RefreshOutput(window);
        Create(surface, width_, height_);
    } catch (...) {
        if (mode != Settings::HdrMode::Off) {
            Common::DisplayHdrMonitor::Instance().Watch(nullptr);
        }
        throw;
    }
}

Swapchain::~Swapchain() {
    if (mode != Settings::HdrMode::Off) {
        Common::DisplayHdrMonitor::Instance().Watch(nullptr);
    }
    Destroy();
}

bool Swapchain::RefreshOutput(void* window) {
    const auto next_mode = Settings::values.hdr_mode.GetValue();
    if (next_mode == Settings::HdrMode::Off && mode == next_mode) {
        return false;
    }
    auto& monitor = Common::DisplayHdrMonitor::Instance();
    const bool mode_change = mode != next_mode;
    mode = next_mode;
    monitor.Watch(mode == Settings::HdrMode::Off ? nullptr : window);
    const auto next_preference = Settings::values.hdr_swapchain.GetValue();
    const auto peak = Settings::values.hdr_peak_luminance.GetValue();
    const auto white = Settings::values.hdr_reference_white.GetValue();
    const u64 generation = monitor.Generation();
    bool retry_due = false;
    if (hdr_fallback_wait > 0 && --hdr_fallback_wait == 0) {
        retry_due = true;
    }
    if (!retry_due && !mode_change && preference == next_preference &&
        display_generation == generation && peak_setting == peak && white_setting == white) {
        return false;
    }

    display_generation = generation;
    const auto next_display = monitor.Current();
    const auto resolved = Common::ResolveHdrOutput(next_display, mode, peak, white);
    const bool moved = display.has_value() != next_display.has_value() ||
                       (display && next_display &&
                        (display->monitor != next_display->monitor ||
                         display->hdr_enabled != next_display->hdr_enabled));
    if (moved || mode_change || preference != next_preference) {
        hdr_fallback_latched = false;
        hdr_fallback_wait = 0;
        retry_due = false;
    }
    const bool recreate = retry_due || moved || mode_change || preference != next_preference ||
                          requested.enabled != resolved.enabled;
    display = next_display;
    preference = next_preference;
    peak_setting = peak;
    white_setting = white;
    const bool changed = requested != resolved;
    requested = resolved;
    if (recreate) {
        is_outdated = true;
    }
    return changed && swapchain && !is_outdated && requested.enabled &&
           surface_format.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
}

void Swapchain::PublishOutput() {
    const bool hdr = (surface_format.format == Hdr10.format &&
                      surface_format.colorSpace == Hdr10.colorSpace) ||
                     (surface_format.format == Scrgb.format &&
                      surface_format.colorSpace == Scrgb.colorSpace);
    const auto committed = hdr ? requested : Common::SdrOutput;
    if (hdr) {
        SetHdrMetadata(committed.peak_luminance, committed.reference_white);
    }
    output.store({ViewFormat(surface_format.format), committed.reference_white,
                  committed.peak_luminance}, std::memory_order_relaxed);
    if (HdrConfigured()) {
        Common::DisplayHdrMonitor::Instance().CommitOutput(committed);
    }
    if (hdr || !requested.enabled) {
        hdr_fallback_wait = 0;
        hdr_fallback_latched = false;
    } else if (hdr_create_rejected && !hdr_fallback_latched) {
        // One delayed retry after a recoverable advertised-HDR create rejection.
        hdr_fallback_wait = 30;
        hdr_fallback_latched = true;
    } else {
        hdr_fallback_wait = 0;
    }
}

void Swapchain::InvalidateOutput() {
    is_outdated = true;
    if (Output().ColorSpace() != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
        Common::DisplayHdrMonitor::Instance().CommitOutput(Common::SdrOutput);
        output.store(FrameOutput{}, std::memory_order_relaxed);
    }
}

void Swapchain::Retire() {
    if (swapchain) {
        std::scoped_lock lock{scheduler.submit_mutex};
        const VkResult result = device.GetLogical().WaitIdle();
        if (result == VK_ERROR_DEVICE_LOST) {
            device.ReportLoss();
        }
        vk::Check(result);
    }
    Destroy();
}

void Swapchain::Create(
    VkSurfaceKHR_T* surface_,
    u32 width_,
    u32 height_)
{
    is_outdated = true;
    is_suboptimal = false;
    width = width_;
    height = height_;
    surface = surface_;

    const auto physical_device = device.GetPhysical();
    const auto capabilities = physical_device.GetSurfaceCapabilitiesKHR(VkSurfaceKHR(surface));
    // Retire old acquire and render semaphores only after their last submission.
    Retire();
    if (!capabilities.maxImageExtent.width || !capabilities.maxImageExtent.height) {
        return;
    }

    try {
        CreateSwapchain(capabilities);
        if (!swapchain) {
            return;
        }
        CreateSemaphores();
        resource_ticks.assign(image_count, 0);
        is_outdated = false;
        surface_lost = false;
        PublishOutput();
    } catch (...) {
        Destroy();
        throw;
    }
}

bool Swapchain::AcquireNextImage(bool may_flush) {
    VkResult result;
    {
        const Common::Nx2Hitch::StallScope stall{"present: vkAcquireNextImageKHR"};
        result = device.GetLogical().AcquireNextImageKHR(
            *swapchain, HeadchiAcquire::TimeoutNs(), *present_semaphores[frame_index],
            VK_NULL_HANDLE, &image_index);
    }
    if (HeadchiAcquire::GaveNoImage(result)) [[unlikely]] {
        // HEADCHI_ACQUIRE_TIMEOUT_MS: no image taken, so the caller makes the swapchain again.
        LOG_WARNING(Render_Vulkan, "No window image within {} ms ({}), making the swapchain again",
                    HeadchiAcquire::TimeoutNs() / 1'000'000, string_VkResult(result));
        InvalidateOutput();
        return true;
    }
    switch (result) {
    case VK_SUCCESS:
        break;
    case VK_SUBOPTIMAL_KHR:
        is_suboptimal = true;
        break;
    case VK_ERROR_OUT_OF_DATE_KHR:
        InvalidateOutput();
        break;
    case VK_ERROR_SURFACE_LOST_KHR:
        InvalidateOutput();
        vk::Check(result);
        break;
    default:
        LOG_ERROR(Render_Vulkan, "vkAcquireNextImageKHR returned {}", string_VkResult(result));
        if (result == VK_ERROR_DEVICE_LOST) {
            device.ReportLoss();
        }
        throw vk::Exception(result);
    }
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        // No image was acquired, so image_index is stale: the caller recreates and tries again.
        return true;
    }
    // EDEN_NX2_STALL_SNAPSHOT: between acquire and present from here (Present ends it).
    Common::Nx2Hitch::StallAcquired();
    const Common::Nx2Hitch::StallScope image_stall{"present: wait for the image's last tick"};

    const auto wait_with_frame_pacing = [this, may_flush] {
    switch (Settings::values.frame_pacing_mode.GetValue()) {
    case Settings::FramePacingMode::Target_Auto:
        scheduler.Wait(resource_ticks[image_index], 0.0, may_flush);
        break;
    case Settings::FramePacingMode::Target_30:
        scheduler.Wait(resource_ticks[image_index], 30.0, may_flush);
        break;
    case Settings::FramePacingMode::Target_60:
        scheduler.Wait(resource_ticks[image_index], 60.0, may_flush);
        break;
    case Settings::FramePacingMode::Target_90:
        scheduler.Wait(resource_ticks[image_index], 90.0, may_flush);
        break;
    case Settings::FramePacingMode::Target_120:
        scheduler.Wait(resource_ticks[image_index], 120.0, may_flush);
        break;
    }
    };

#ifdef __ANDROID__
    if (android_get_device_api_level() >= 30) {
        scheduler.Wait(resource_ticks[image_index], 0.0, may_flush);
    } else {
        wait_with_frame_pacing();
    }
#else
    wait_with_frame_pacing();
#endif

    resource_ticks[image_index] = scheduler.CurrentTick();

    // A suboptimal acquire still acquired an image and signals its semaphore: present it, and let
    // NeedsRecreation() recreate at the next frame.
    return false;
}

u64 Swapchain::Present(VkSemaphore render_semaphore) {
    const auto present_queue{device.GetPresentQueue()};
    // Ids for vkWaitForPresentKHR (the host frame pacer). They only have to increase per
    // swapchain, so one counter serves every swapchain this object creates.
    const u64 present_id = device.IsKhrPresentWaitSupported() ? ++next_present_id : 0;
    const VkPresentIdKHR present_id_info{
        .sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR,
        .pNext = nullptr,
        .swapchainCount = 1,
        .pPresentIds = &present_id,
    };
    const VkPresentInfoKHR present_info{
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .pNext = present_id != 0 ? &present_id_info : nullptr,
        .waitSemaphoreCount = render_semaphore ? 1U : 0U,
        .pWaitSemaphores = &render_semaphore,
        .swapchainCount = 1,
        .pSwapchains = swapchain.address(),
        .pImageIndices = &image_index,
        .pResults = nullptr,
    };
    const auto lock_stall = Common::Nx2Hitch::StallEnter("present: wait for the submit lock");
    std::scoped_lock lock{scheduler.submit_mutex};
    Common::Nx2Hitch::StallLeave(lock_stall);
    const auto present_stall = Common::Nx2Hitch::StallEnter("present: vkQueuePresentKHR");
    const VkResult present_result = present_queue.Present(present_info);
    Common::Nx2Hitch::StallLeave(present_stall);
    Common::Nx2Hitch::StallPresented();
    bool queued = false;
    switch (const VkResult result = present_result) {
    case VK_SUCCESS:
        queued = true;
        break;
    case VK_SUBOPTIMAL_KHR:
        LOG_DEBUG(Render_Vulkan, "Suboptimal swapchain");
        queued = true;
        break;
    case VK_ERROR_OUT_OF_DATE_KHR:
        InvalidateOutput();
        break;
    case VK_ERROR_SURFACE_LOST_KHR:
        // The copy has consumed render_ready and owns present_done. Recover on the NEXT frame.
        surface_lost = true;
        InvalidateOutput();
        break;
    case VK_ERROR_DEVICE_LOST:
        device.ReportLoss();
        break;
    default:
        LOG_CRITICAL(Render_Vulkan, "Failed to present with error {}", string_VkResult(result));
        break;
    }
    ++frame_index;
    if (frame_index >= image_count) {
        frame_index = 0;
    }
    return queued ? present_id : 0;
}

void Swapchain::CreateSwapchain(const VkSurfaceCapabilitiesKHR& capabilities) {
    hdr_create_rejected = false;
    const auto physical_device{device.GetPhysical()};
    const auto formats{physical_device.GetSurfaceFormatsKHR(VkSurfaceKHR(surface))};
    const auto present_modes = physical_device.GetSurfacePresentModesKHR(VkSurfaceKHR(surface));

    has_mailbox = std::find(present_modes.begin(), present_modes.end(), VK_PRESENT_MODE_MAILBOX_KHR)
                  != present_modes.end();
    has_imm = std::find(present_modes.begin(), present_modes.end(),
                        VK_PRESENT_MODE_IMMEDIATE_KHR) != present_modes.end();
    has_fifo_relaxed = std::find(present_modes.begin(), present_modes.end(),
                                 VK_PRESENT_MODE_FIFO_RELAXED_KHR) != present_modes.end();

    const VkCompositeAlphaFlagBitsKHR alpha_flags{ChooseAlphaFlags(capabilities)};
    constexpr VkImageUsageFlags usage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((capabilities.supportedUsageFlags & usage) != usage) {
        return;
    }
    const auto sdr = ChooseSdr(formats);
    present_mode = ChooseSwapPresentMode(has_imm, has_mailbox, has_fifo_relaxed);
    // For Ocarina of Time's high refresh rate cap (nx2_gsv.h): only FIFO limits it to the display.
    VideoCommon::Nx2Perf::g_present_mode.store(
        static_cast<int>(present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? Settings::VSyncMode::Immediate
                         : present_mode == VK_PRESENT_MODE_MAILBOX_KHR ? Settings::VSyncMode::Mailbox
                         : present_mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR
                             ? Settings::VSyncMode::FifoRelaxed
                             : Settings::VSyncMode::Fifo),
        std::memory_order_relaxed);

    u32 requested_image_count{capabilities.minImageCount + 1};
    // Ensure Triple buffering if possible.
    if (capabilities.maxImageCount > 0) {
        if (requested_image_count > capabilities.maxImageCount) {
            requested_image_count = capabilities.maxImageCount;
        } else {
            requested_image_count =
                (std::max)(requested_image_count, (std::min)(3U, capabilities.maxImageCount));
        }
    } else {
        requested_image_count = (std::max)(requested_image_count, 3U);
    }
    VkSwapchainCreateInfoKHR swapchain_ci{
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .pNext = nullptr,
        .flags = 0,
        .surface = VkSurfaceKHR(surface),
        .minImageCount = requested_image_count,
        .imageFormat = VK_FORMAT_UNDEFINED,
        .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
        .imageExtent = {},
        .imageArrayLayers = 1,
        .imageUsage = usage,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
#ifdef __ANDROID__
        // On Android, do not allow surface rotation to deviate from the frontend.
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
#else
        .preTransform = capabilities.currentTransform,
#endif
        .compositeAlpha = alpha_flags,
        .presentMode = present_mode,
        .clipped = VK_FALSE,
        .oldSwapchain = VkSwapchainKHR{},
    };
    const u32 graphics_family{device.GetGraphicsFamily()};
    const u32 present_family{device.GetPresentFamily()};
    const std::array<u32, 2> queue_indices{graphics_family, present_family};
    if (graphics_family != present_family) {
        swapchain_ci.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        swapchain_ci.queueFamilyIndexCount = static_cast<u32>(queue_indices.size());
        swapchain_ci.pQueueFamilyIndices = queue_indices.data();
    }
    const auto create = [&](VkSurfaceFormatKHR pair) {
        swapchain_ci.imageFormat = pair.format;
        swapchain_ci.imageColorSpace = pair.colorSpace;
        const auto updated = physical_device.GetSurfaceCapabilitiesKHR(VkSurfaceKHR(surface));
        swapchain_ci.imageExtent = ChooseSwapExtent(updated, width, height);
        if (!swapchain_ci.imageExtent.width || !swapchain_ci.imageExtent.height) {
            return;
        }
        swapchain = device.GetLogical().CreateSwapchainKHR(swapchain_ci);
        surface_format = pair;
        extent = swapchain_ci.imageExtent;
    };

    if (requested.enabled && device.GetDispatchLoader().swapchain_color_space) {
        const bool pq = preference == Settings::HdrSwapchain::Hdr10;
        for (const auto pair : {pq ? Hdr10 : Scrgb, pq ? Scrgb : Hdr10}) {
            if (!SupportsHdr(physical_device, formats, pair)) {
                continue;
            }
            try {
                create(pair);
                if (swapchain) {
                    break;
                }
                hdr_create_rejected = true;
            } catch (const vk::Exception& error) {
                switch (error.GetResult()) {
                case VK_ERROR_SURFACE_LOST_KHR:
                case VK_ERROR_OUT_OF_DATE_KHR:
                case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR:
                case VK_ERROR_DEVICE_LOST:
                case VK_ERROR_OUT_OF_HOST_MEMORY:
                    throw;
                default:
                    hdr_create_rejected = true;
                    LOG_WARNING(Render_Vulkan, "HDR swapchain {} rejected ({})",
                                string_VkFormat(pair.format), error.what());
                }
            }
        }
    }
    if (!swapchain && sdr) {
        // Keep mutable SDR views within their compatibility class. HDR uses only its base format.
        const bool bgra = ViewFormat(sdr->format) == VK_FORMAT_B8G8R8A8_UNORM;
        const std::array views{ViewFormat(sdr->format),
                               bgra ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_R8G8B8A8_SRGB};
        const VkImageFormatListCreateInfo list{
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR,
            .pNext = nullptr,
            .viewFormatCount = static_cast<u32>(views.size()),
            .pViewFormats = views.data(),
        };
        if (device.IsKhrSwapchainMutableFormatEnabled()) {
            swapchain_ci.pNext = &list;
            swapchain_ci.flags |= VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
        }
        create(*sdr);
    }
    if (swapchain && surface_format.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
        hdr_create_rejected = false;
    }
    if (!swapchain) {
        return;
    }
    images = swapchain.GetImages();
    image_count = images.size();
    if (images.empty()) {
        swapchain.reset();
    }
}

void Swapchain::CreateSemaphores() {
    present_semaphores.resize(image_count);
    std::ranges::generate(present_semaphores,
                          [this] { return device.GetLogical().CreateSemaphore(); });
    render_semaphores.resize(image_count);
    std::ranges::generate(render_semaphores,
                          [this] { return device.GetLogical().CreateSemaphore(); });
}

void Swapchain::Destroy() {
    InvalidateOutput();
    image_index = 0;
    frame_index = 0;
    present_semaphores.clear();
    render_semaphores.clear();
    swapchain.reset();
}

void Swapchain::SetHdrMetadata(u16 peak_luminance, u16 reference_white) const {
    if (!device.IsExtHdrMetadataEnabled() ||
        surface_format.colorSpace != VK_COLOR_SPACE_HDR10_ST2084_EXT) {
        return;
    }
    // The game tone maps to the peak it was told about, so that is the brightest the stream
    // gets. Mastering primaries are BT.2020 with a D65 white (the colour space's own); the frame
    // average is not known.
    const VkHdrMetadataEXT metadata{
        .sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT,
        .pNext = nullptr,
        .displayPrimaryRed = {0.708f, 0.292f},
        .displayPrimaryGreen = {0.170f, 0.797f},
        .displayPrimaryBlue = {0.131f, 0.046f},
        .whitePoint = {0.3127f, 0.3290f},
        .maxLuminance = static_cast<float>(peak_luminance),
        .minLuminance = 0.0f,
        .maxContentLightLevel = static_cast<float>(peak_luminance),
        .maxFrameAverageLightLevel = 0.0f,
    };
    device.GetLogical().SetHdrMetadataEXT(*swapchain, metadata);
    LOG_INFO(Render_Vulkan, "HDR10 metadata: peak {} nits (reference white {} nits)",
             peak_luminance, reference_white);
}

bool Swapchain::NeedsPresentModeUpdate() const {
    const auto requested_mode = ChooseSwapPresentMode(has_imm, has_mailbox, has_fifo_relaxed);
    return present_mode != requested_mode;
}

} // namespace Vulkan
