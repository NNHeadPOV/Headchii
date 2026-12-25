// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <vector>

#include "common/common_types.h"
#include "video_core/headchi_dlss_actors.h"
#include "video_core/ocarina_upscale.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class DescriptorPool;
class Device;
class MemoryAllocator;
class Scheduler;
class StagingBufferPool;

/// The temporal upscaler Ocarina uses this session: the settings, EDEN_NX2_DLSS_REPLACEMENT,
/// DLSS availability, and native when FSR 3.1 is unsupported on the device.
[[nodiscard]] VideoCommon::OcarinaUpscaleBackend ResolveOcarinaUpscaler(const Device& device);

/// Whether OoT's FSR draws the game's own 2560x1440 picture instead of a 4K one this session
/// (FRITCHII_FSR_OUTPUT; the display is looked at once).
[[nodiscard]] bool OcarinaFsrOutputsGameSize(VideoCommon::OcarinaUpscaleBackend backend);

/// oot_upscale_output as this session starts with it: the setting checked against the card's
/// main video memory heap and the small card profile (VideoCommon::ResolveOcarinaUpscaleOutput).
/// `vram` gets the heap's size (0 = unknown).
[[nodiscard]] VideoCommon::OcarinaOutputSetting OcarinaUpscaleOutput(const Device& device,
                                                                     u64* vram = nullptr);

struct OcarinaActorMesh {
    std::vector<u8> vertices;
    std::vector<u16> indices;
    std::array<f32, 4> current_origin;
    std::array<f32, 4> previous_origin;
    std::array<f32, 280 * 12> current_bones;
    std::array<f32, 280 * 12> previous_bones;
};

/// HEADCHI_DLSS_ACTORS: the skinned scene draws of two frames, and at 1 the card's own copies of
/// what they were drawn with. Filled by RasterizerVulkan::NoteSkinnedDraw.
struct SkinnedMotionScene {
    /// `mode`: HEADCHI_DLSS_ACTORS, not Off.
    SkinnedMotionScene(MemoryAllocator& allocator, const Scheduler& scheduler,
                       VideoCommon::DlssActors::Switch mode_);
    ~SkinnedMotionScene();
    SkinnedMotionScene(const SkinnedMotionScene&) = delete;
    SkinnedMotionScene& operator=(const SkinnedMotionScene&) = delete;

    /// The pass with the draws noted since the last call has ended: copies what they read.
    void EndPass(Scheduler& scheduler);

    const VideoCommon::DlssActors::Switch mode;
    const bool on;   ///< record, else only plan
    u32 instances{}; ///< of the draw being prepared
    VideoCommon::DlssActors::Planner planner;
    VideoCommon::DlssActors::Counters counters;
    vk::Buffer tables; ///< bone tables of this frame and the last (none unless `on`)
    vk::Buffer meshes; ///< vertices and indices of this frame and the last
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
    /// Composite the HUD from the guest image over the matching upscaled scene, at the size of
    /// the last recorded output (4K, or the one the player picked: oot_upscale_output).
    void Composite4k(VkImageView native_composite, u64 frame);
    /// Copy the scene colour once the fog is drawn, before the glows and particles that have no
    /// motion vectors of their own.
    void SaveEffectsBase(VkImageView scene, VkExtent2D extent, u64 frame);
    /// Mark the pixels those glows and particles changed since SaveEffectsBase, so Record can
    /// tell the temporal upscaler to use this frame's colour there.
    void MarkEffects(VkImageView scene, u64 frame);
    VkImage CompositedImage() const;
    VkImageView CompositedView() const;
    /// The composited image's size (Composite4k).
    VkExtent2D CompositedExtent() const;

    /// Queue motion, temporal evaluation and guest writeback for one frame. A false return leaves
    /// the guest dispatch in charge. The scheduler checks EvaluationFailed before skipping it.
    /// `skinned`: HEADCHI_DLSS_ACTORS=1's draws of this frame, already paired.
    bool Record(VkImageView color, VkImageView depth, VkImageView target, VkExtent2D extent,
                VkExtent2D output_extent, VkExtent2D target_extent, const std::array<f32, 16>& current,
                const std::array<f32, 16>& previous, const OcarinaActorMesh& mesh,
                VkImage depth_image, u64 frame, std::array<f32, 2> jitter = {},
                const SkinnedMotionScene* skinned = nullptr);

    /// Whether a frame with this last camera follows the last one recorded: Record's own test for
    /// keeping the upscaler's history (false: a gap, or the camera was cut).
    [[nodiscard]] bool Follows(u64 frame, const std::array<f32, 16>& previous) const;

    /// Whether the last recorded frame's temporal output is linear light with values above 1
    /// (HEADCHI_ZELDA_HDR). The 4K composite knows the SDR picture only.
    [[nodiscard]] bool RecordedHdr() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan
