// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <vector>

#include "common/common_types.h"
#include "common/display_hdr.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Layout {
struct FramebufferLayout;
}

namespace Vulkan {

class Device;
class Scheduler;

// One load on the render thread, even while the presenter is replacing the swapchain.
// Only these two non-SDR view formats can be published, each with one exact encoding.
struct FrameOutput {
#ifdef __ANDROID__
    VkFormat format{VK_FORMAT_R8G8B8A8_UNORM};
#else
    VkFormat format{VK_FORMAT_B8G8R8A8_UNORM};
#endif
    u16 reference_white{Common::SdrOutput.reference_white};
    u16 peak{Common::SdrOutput.peak_luminance};

    VkColorSpaceKHR ColorSpace() const {
        switch (format) {
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            return VK_COLOR_SPACE_HDR10_ST2084_EXT;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            return VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
        default:
            return VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        }
    }
};

class Swapchain {
public:
    explicit Swapchain(
        VkSurfaceKHR_T* surface,
        const Device& device,
        Scheduler& scheduler,
        u32 width,
        u32 height,
        void* window);
    ~Swapchain();

    // Present thread only, after construction.
    bool HdrConfigured() const {
        return mode != Settings::HdrMode::Off;
    }
    // True requests an in-place luminance update under the present-wait lock.
    bool RefreshOutput(void* window);
    void PublishOutput();
    void Retire();
    void InvalidateOutput();
    bool SurfaceLost() const {
        return surface_lost;
    }

    /// Creates (or recreates) the swapchain with a given size.
    void Create(
        VkSurfaceKHR_T* surface,
        u32 width,
        u32 height);

    /// Acquires the next image in the swapchain, waits as needed. Returns true when no image was
    /// acquired (out of date) and the swapchain has to be recreated first.
    /// `may_flush`: false on the async present thread (see Scheduler::Wait).
    bool AcquireNextImage(bool may_flush = true);

    /// Presents the rendered image to the swapchain. Returns its present id for
    /// vkWaitForPresentKHR, or 0 (no present wait support, or the present failed).
    u64 Present(VkSemaphore render_semaphore);

    VkSwapchainKHR Handle() const {
        return *swapchain;
    }

    VkPresentModeKHR PresentMode() const {
        return present_mode;
    }

    /// Returns true when the swapchain needs to be recreated.
    bool NeedsRecreation() const {
        return !swapchain || IsSubOptimal() || NeedsPresentModeUpdate();
    }

    bool IsCreated() const {
        return static_cast<bool>(swapchain);
    }

    /// Returns true when the swapchain is outdated.
    bool IsOutDated() const {
        return is_outdated;
    }

    /// Returns true when the swapchain is suboptimal.
    bool IsSubOptimal() const {
        return is_suboptimal;
    }

    VkExtent2D GetSize() const {
        return extent;
    }

    std::size_t GetImageCount() const {
        return image_count;
    }

    std::size_t GetImageIndex() const {
        return image_index;
    }

    std::size_t GetFrameIndex() const {
        return frame_index;
    }

    VkImage GetImageIndex(std::size_t index) const {
        return images[index];
    }

    VkImage CurrentImage() const {
        return images[image_index];
    }

    FrameOutput Output() const {
        return output.load(std::memory_order_relaxed);
    }

    VkFormat GetImageViewFormat() const {
        return Output().format;
    }

    VkFormat GetImageFormat() const {
        return surface_format.format;
    }

    VkSemaphore CurrentPresentSemaphore() const {
        return *present_semaphores[frame_index];
    }

    VkSemaphore CurrentRenderSemaphore() const {
        return *render_semaphores[image_index];
    }

    u32 GetWidth() const {
        return width;
    }

    u32 GetHeight() const {
        return height;
    }

    VkExtent2D GetExtent() const {
        return extent;
    }

private:
    void CreateSwapchain(const VkSurfaceCapabilitiesKHR& capabilities);
    void CreateSemaphores();
    void SetHdrMetadata(u16 peak_luminance, u16 reference_white) const;

    void Destroy();

    bool NeedsPresentModeUpdate() const;

    VkSurfaceKHR_T* surface;

    const Device& device;
    Scheduler& scheduler;

    vk::SwapchainKHR swapchain;

    std::size_t image_count{};
    std::vector<VkImage> images;
    std::vector<u64> resource_ticks;
    std::vector<vk::Semaphore> present_semaphores;
    std::vector<vk::Semaphore> render_semaphores;

    u32 width;
    u32 height;

    u32 image_index{};
    u32 frame_index{};
    u64 next_present_id{};

    std::atomic<FrameOutput> output{FrameOutput{}};
    Common::HdrOutput requested{Common::SdrOutput};
    Settings::HdrMode mode{Settings::HdrMode::Off};
    Settings::HdrSwapchain preference{Settings::HdrSwapchain::Hdr10};
    u16 peak_setting{};
    u16 white_setting{};
    u64 display_generation{};
    std::optional<Common::DisplayHdrInfo> display;
    bool hdr_create_rejected{};
    bool hdr_fallback_latched{};
    u8 hdr_fallback_wait{};
    bool surface_lost{};
    VkExtent2D extent{};
    VkPresentModeKHR present_mode{};
    VkSurfaceFormatKHR surface_format{};
    bool has_imm{false};
    bool has_mailbox{false};
    bool has_fifo_relaxed{false};

    bool is_outdated{};
    bool is_suboptimal{};
};

} // namespace Vulkan
