// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <optional>

#include "common/common_types.h"
#include "common/settings_enums.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_vulkan/present/frame_gen_pacer.h"
#include "video_core/renderer_vulkan/present/lsfg_chain.h"
#include "video_core/renderer_vulkan/present/lsfg_shaders.h"
#include "video_core/renderer_vulkan/present/optical_flow_frame_gen.h"
#ifdef HAS_LSFG4
#include "video_core/renderer_vulkan/present/lsfg4_frame_gen.h"
#endif
#ifdef HAS_FLYHIGH
#include "video_core/renderer_vulkan/present/flyhigh_frame_gen.h"
#endif
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {

class Device;
class PresentManager;
class Scheduler;
struct Frame;

class FrameGen {
public:
    explicit FrameGen(MemoryAllocator& memory_allocator, Scheduler& scheduler);
    ~FrameGen();

    void Process(const Device& device, Frame* frame, VkFormat format, VkExtent2D guest_extent,
                 PresentManager& present);

    [[nodiscard]] size_t GeneratedFrameCount() const;

    /// The measured time between real frames in seconds, or 0 while it is unknown.
    [[nodiscard]] f32 FrameInterval() const {
        return pacer.SmoothedInterval();
    }

    void GenerateInto(const Device& device, Frame* destination, size_t generation);
    void DrainSubmissions();

    [[nodiscard]] VideoCore::FrameGenStatus CurrentStatus() const {
        return {.state = state.load(std::memory_order_relaxed),
                .generated_frames = generated_frames.load(std::memory_order_relaxed)};
    }

private:
    void Rebuild(const Device& device, VkExtent2D extent, VkFormat format, f32 flow_scale,
                 Settings::FrameGenType type, u32 multiplier);
    [[nodiscard]] bool HasBackend() const;
    void ResetBackend();
    [[nodiscard]] bool HasFlyHigh() const;
    [[nodiscard]] bool FlyHighSettingsChanged() const;
    [[nodiscard]] bool FlyHighBlocked(VkColorSpaceKHR color_space) const;
    /// A backend switch can leave the status bar state at Running.
    void SetState(VideoCore::FrameGenState new_state, VkFormat format, bool backend_changed = false);
    /// Logs every 10 s how many frames were generated, when that changes.
    void LogActivity();
    void DumpDebugImages(u64 count);

    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;

    std::optional<LsfgShaders> shaders;
    std::optional<LsfgChain> chain;
    std::optional<OpticalFlowFrameGen> optical_flow_chain;
#ifdef HAS_LSFG4
    std::optional<Lsfg4FrameGen> lsfg4;
    size_t first_output{};
#endif
    bool lsfg4_failed{};
    u32 built_multiplier{};
#ifdef HAS_FLYHIGH
    std::optional<FlyHighFrameGen> flyhigh;
    bool flyhigh_failed{};
    FlyHighSettings built_flyhigh{};
#endif
    FrameGenPacer pacer;
    VkExtent2D peak_guest_extent{};
    VkExtent2D built_extent{};
    VkFormat built_format{VK_FORMAT_UNDEFINED};
    Settings::FrameGenType built_type{};
    f32 built_flow_scale{};
    u64 frame_count{};
    u64 last_count{};
    size_t last_generations{};
    u32 warm_streak{};
    bool generated{};
    bool dumped{};
    std::atomic<VideoCore::FrameGenState> state{VideoCore::FrameGenState::Pending};
    std::atomic<u64> generated_frames{};
    struct {
        std::chrono::steady_clock::time_point since{};
        u64 frames{};
        u64 generated{};
        f32 logged_per_frame{-1.0f};
    } activity;
};

} // namespace Vulkan
