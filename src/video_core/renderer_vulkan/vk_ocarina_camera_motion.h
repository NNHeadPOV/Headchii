// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "video_core/ocarina_upscale.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Settings {
struct NvidiaDlssRuntimeSettings;
}

namespace Vulkan {

class DescriptorPool;
class Device;
class MemoryAllocator;
class Scheduler;
class StagingBufferPool;

/// The temporal upscaler Ocarina uses this session: the settings, EDEN_NX2_DLSS_REPLACEMENT,
/// DLSS availability, and native when FSR 3.1 is unsupported on the device.
[[nodiscard]] VideoCommon::OcarinaUpscaleBackend ResolveOcarinaUpscaler(const Device& device);

/// While DLSS upscales Ocarina: whether the game's glows and particles are marked for it
/// (VideoCommon::OcarinaDlssGlowWanted), with the preset read now. Only with preset M, and not
/// while DLSS Frame Generation is requested in an available session. EDEN_NX2_DLSS_GLOW=0 turns
/// it off. failed: the upscaler's EvaluationFailed(). The fog draw asks this to skip the work
/// early; OcarinaUpscaler::Record decides again with the preset the frame is evaluated with.
[[nodiscard]] bool OcarinaDlssGlow(bool failed);

/// Runs make, which creates the parts of an optional pass and records nothing, and gives the
/// error it ended with in place of throwing it: VK_SUCCESS, a Vulkan error, or
/// VK_ERROR_OUT_OF_HOST_MEMORY for std::bad_alloc. The caller goes on without the pass, and
/// reports VK_ERROR_DEVICE_LOST (Device::ReportLoss).
template <typename Make>
[[nodiscard]] VkResult TryOcarinaSetup(Make&& make) {
    try {
        std::forward<Make>(make)();
        return VK_SUCCESS;
    } catch (const vk::Exception& error) {
        return error.GetResult();
    } catch (const std::bad_alloc&) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
}

/// Makes the parts as one object: whole, or on an error not at all, with `parts` left as it was.
template <typename Parts, typename... Args>
[[nodiscard]] VkResult TryMakeOcarinaParts(std::unique_ptr<Parts>& parts, Args&&... args) {
    return TryOcarinaSetup(
        [&] { parts = std::make_unique<Parts>(std::forward<Args>(args)...); });
}

struct OcarinaActorMesh {
    std::vector<u8> vertices;
    std::vector<u16> indices;
    std::array<f32, 4> current_origin;
    std::array<f32, 4> previous_origin;
    std::array<f32, 280 * 12> current_bones;
    std::array<f32, 280 * 12> previous_bones;
};

class OcarinaUpscaler {
public:
    OcarinaUpscaler(const Device& device, Scheduler& scheduler, DescriptorPool& pool,
                   ComputePassDescriptorQueue& queue, MemoryAllocator& allocator,
                   StagingBufferPool& staging, VideoCommon::OcarinaUpscaleBackend backend);
    ~OcarinaUpscaler();

    [[nodiscard]] bool EvaluationFailed() const;
    /// Save the 1440p temporal scene copy before the game adds its HUD.
    void SaveSceneReference(VkImageView color);
    /// Composite the HUD from the guest image over the matching 4K scene.
    void Composite4k(VkImageView native_composite, u64 frame);
    /// Copy the scene colour once the fog is drawn, before the glows and particles that have no
    /// motion vectors of their own. Makes the passes and images for it first. A recoverable
    /// failure to make them (lack of memory, a shader or pipeline the driver refuses), or for
    /// DLSS to get a descriptor set, records nothing for the pass: this and every later call
    /// return false and the upscaler goes on without the marks, FSR without its mask. A lost
    /// device is reported and ends Lichii, as everywhere. scene must be a single-sample 2D view.
    [[nodiscard]] bool SaveEffectsBase(VkImageView scene, VkExtent2D extent, u64 frame);
    /// The frame's scene could not be saved after all: forget what was saved and marked in it.
    void DropEffectsBase(u64 frame);
    /// Mark the pixels those glows and particles changed since SaveEffectsBase, so Record can
    /// tell the temporal upscaler to use this frame's colour there.
    void MarkEffects(VkImageView scene, u64 frame);
    VkImage CompositedImage() const;
    VkImageView CompositedView() const;

    /// Queue motion, temporal evaluation and guest writeback for one frame. A false return leaves
    /// the guest dispatch in charge. The scheduler checks EvaluationFailed before skipping it.
    /// dlss_settings: the DLSS quality and preset the caller chose the frame's sizes by, so that
    /// the whole frame uses one reading of them; null reads them here.
    bool Record(VkImageView color, VkImageView depth, VkImageView target, VkExtent2D extent,
                VkExtent2D output_extent, VkExtent2D target_extent, const std::array<f32, 16>& current,
                const std::array<f32, 16>& previous, const OcarinaActorMesh& mesh,
                VkImage depth_image, u64 frame, std::array<f32, 2> jitter = {},
                VkExtent2D depth_extent = {},
                const Settings::NvidiaDlssRuntimeSettings* dlss_settings = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan
