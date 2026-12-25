// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// NVIDIA DLSS (through NVIDIA Streamline) in place of a game's DLSS
// evaluation. NVIDIA's DLLs come from the user's PC; see vulkan_common/streamline.h.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <functional>

#include "common/common_types.h"
#include "common/settings_enums.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCore {
struct DlssStatus;
}

namespace Vulkan {

class Device;
class MemoryAllocator;
class Scheduler;

class StreamlineDlssUpscaler {
public:
    struct Image {
        VkImageView view;
        VkImage image;
        VkFormat format;
        VkImageSubresourceRange range;     ///< The view's level and layer, with the view's aspect.
        VkImageAspectFlags barrier_aspect; ///< Every aspect of the image's format.
    };

    struct Inputs {
        Image color;          ///< Jittered colour at the render size.
        Image depth;          ///< Device depth (reversed) at the render size.
        Image motion_vectors; ///< Motion to the previous frame at the render size.
        VkExtent2D render_size;
        VkExtent2D upscale_size;
        /// This frame's sample offset in render pixels, as the game hands its own DLSS.
        std::array<f32, 2> jitter;
        /// Turns a motion vector into render pixels (the render size for UV offsets).
        std::array<f32, 2> motion_vector_scale;
        bool reset;
        bool depth_inverted = true;
        bool hdr = true; ///< Linear HDR colour. False for tonemapped, perceptually encoded colour.
        bool full_mask = false; ///< HEADCHI_DLSS_FULL_MASK: a "bias current colour" mask of 1.
    };

    /// Throws vk::Exception when Streamline has no DLSS for this device.
    /// `ahead`: for MakeDlssAhead, with a Streamline viewport of its own.
    explicit StreamlineDlssUpscaler(const Device& device, Scheduler& scheduler,
                                    MemoryAllocator& memory_allocator, bool ahead = false);
    ~StreamlineDlssUpscaler();

    struct Released {
        VkResult idle{VK_SUCCESS}; ///< vkDeviceWaitIdle
        int result{};              ///< slFreeResources (sl::Result), 0: taken
    };
    /// Waits for the device and gives the feature back; the destructor does it otherwise. Nothing may
    /// be evaluated after it. A taken release is no proof that NVIDIA's own release worked.
    Released Release();

    /// Records one evaluation into the output image (RGBA16F at the upscale size, GENERAL
    /// layout). Returns false when DLSS can't run, so the caller can fall back to FSR 3.1.
    bool Upscale(const Inputs& inputs);

    /// Whether Inputs::hdr reaches DLSS: EDEN_NX2_DLSS_HDR=0 keeps it in its SDR mode and
    /// EDEN_NX2_DLSS_AUTO_EXPOSURE=0 keeps its own exposure off.
    [[nodiscard]] static bool HdrAllowed();
    [[nodiscard]] static bool AutoExposureAllowed();

    [[nodiscard]] bool Failed() const noexcept {
        return failed.load();
    }

    /// Evaluations that succeeded in this process, for the status bar.
    [[nodiscard]] static VideoCore::DlssStatus Status();

    [[nodiscard]] VkImage OutputImage() const noexcept {
        return *output_image;
    }
    [[nodiscard]] VkImageView OutputView() const noexcept {
        return *output_view;
    }
    /// Nearest-neighbour clamp sampler (normalized coordinates), for reading the output.
    [[nodiscard]] VkSampler PointSampler() const noexcept {
        return *point_sampler;
    }
    [[nodiscard]] VkSampler LinearSampler() const noexcept {
        return *linear_sampler;
    }

private:
    void CreateOutput(VkExtent2D upscale_size);
    void CreateFullMask(VkExtent2D render_size);

    const Device& device;
    Scheduler& scheduler;
    MemoryAllocator& memory_allocator;
    bool released{};
    const bool ahead; ///< Not the game's: other log lines, and not in Status()
    void* set_options{}; ///< slDLSSSetOptions
    void* get_optimal_settings{}; ///< slDLSSGetOptimalSettings
    VkExtent2D render_extent{};
    VkExtent2D upscale_extent{};
    bool hdr_input = true;
    Settings::NvidiaDlssQuality quality_mode{};
    Settings::DlssPreset model_preset{}; ///< The model that draws (Auto resolved)
    u64 video_memory{}; ///< The main heap's size, 0 if unknown
    Settings::NvidiaDlssQuality evaluated_mode{}; ///< Recorded on the scheduler's worker
    u32 frame_index{};
    vk::Image output_image;
    vk::ImageView output_view;
    vk::Image mask_image; ///< Inputs::full_mask
    vk::ImageView mask_view;
    vk::Sampler point_sampler;
    vk::Sampler linear_sampler;
    std::atomic<bool> failed{};
    std::atomic<bool> vram_warned{};
};

/// HEADCHI_DLSS_WARM (video_core/headchi_dlss_warm.h). 1: draws one DLSS picture from black images
/// for Ocarina and returns when the card is done and everything is freed, so the driver compiles
/// the model here. Only before the game starts, on the thread that loads: the scheduler and
/// Streamline have no other user then, and nothing has been presented.
/// `tell`: for the loading screen, DlssWarm::LOADING_NOTE before the work and 0 after it. Not called
/// when nothing is made.
void MakeDlssAhead(const Device& device, Scheduler& scheduler, MemoryAllocator& memory_allocator,
                   u64 title_id, const std::function<void(std::size_t)>& tell);

} // namespace Vulkan
