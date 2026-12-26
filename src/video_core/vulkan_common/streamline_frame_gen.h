// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// NVIDIA DLSS Frame Generation's per-frame work. Everything here does nothing unless
// FrameGenSession(). One frame index runs through all of it: the upscaler's constants and tags,
// the Reflex and PCL markers and the frame Composite presents.

#pragma once

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan::Streamline {

/// The guest frame being rendered.
[[nodiscard]] u32 FrameGenIndex();

/// Begins the current frame unless that was done: Reflex sleep, then the simulation and
/// render-submit start markers.
void FrameGenBeginFrame();

struct FrameGenFrame {
    u32 index{};
    bool inputs{}; ///< DLSS-G has depth, motion vectors and camera constants for it
};

/// Ends the frame Composite is about to present. A frame the upscaler gave no constants (menus,
/// movies and loading run without DLSS) gets the last ones with reset set, and a frame without
/// DLSS-G inputs gets its depth and motion tags cleared, so interpolation pauses.
[[nodiscard]] FrameGenFrame FrameGenEndFrame();

/// Moves on to the next guest frame and begins it.
void FrameGenNextFrame();

/// Frames in a row with or without DLSS-G inputs before DLSS-G turns on or off.
inline constexpr u32 FRAMES_TO_TURN_ON = 3;
inline constexpr u32 FRAMES_TO_TURN_OFF = 3;

/// Whether DLSS-G is given a frame's depth and motion tags: the upscaler had the camera, and
/// the motion is the scene's. Motion that points outside the picture in places, for DLSS alone,
/// would move those pixels in a generated frame, so such a frame counts as one without inputs
/// (FrameGenFrame::inputs) and its tags are withheld.
[[nodiscard]] constexpr bool FrameGenTakesInputs(bool camera, bool motion_cut) {
    return camera && !motion_cut;
}

/// The present thread's counts of frames in a row with and without DLSS-G inputs, taken before
/// each present. They count the frames' input flags, not completed presents or accepted tags.
constexpr void CountFrameGenPresent(bool inputs, u32& with_inputs, u32& without_inputs) {
    if (inputs) {
        ++with_inputs;
        without_inputs = 0;
    } else {
        ++without_inputs;
        with_inputs = 0;
    }
}

/// From off, DLSS-G may be asked to turn on at this present: the last FRAMES_TO_TURN_ON frames
/// in a row had inputs, so none of them had its motion cut. The request still waits out a retry
/// pause and can fail. Once on, DLSS-G stays on through fewer than FRAMES_TO_TURN_OFF frames
/// without inputs.
[[nodiscard]] constexpr bool FrameGenMayTurnOn(u32 with_inputs) {
    return with_inputs >= FRAMES_TO_TURN_ON;
}

struct FrameGenPresent {
    FrameGenFrame frame;
    VkRect2D guest_rect;         ///< Where the guest image is in the frame
    VkExtent2D frame_extent;     ///< The frame, which is scaled to the swapchain image
    VkExtent2D swapchain_extent;
    VkFormat swapchain_format;
    u32 swapchain_images;
};

/// Present thread, right before the frame's vkQueuePresentKHR: turns DLSS-G on or off, tags
/// where the guest image is in the swapchain image and sets the present start marker.
void FrameGenBeforePresent(const FrameGenPresent& present);

/// Present thread, right after: the present end marker, and DLSS-G's state for the log.
void FrameGenAfterPresent(u32 index);

/// Present thread, once the frame is presented or dropped: sets the present markers
/// FrameGenBeforePresent and FrameGenAfterPresent did not, so every frame's token is closed.
void FrameGenClosePresent(u32 index);

/// DLSS-G presents SDR and HDR10 swapchains; NVIDIA's DLSS-G guide rules out FP16 scRGB.
[[nodiscard]] bool FrameGenSupportsSwapchain(VkFormat format);

/// numFramesToGenerateMax: frames this system can generate per rendered frame, 0 while unknown.
[[nodiscard]] u32 FrameGenMaxGenerated();

/// Frames DLSS-G generates per rendered frame: the frame generation multiplier less one, capped at
/// FrameGenMaxGenerated() (1 while that is unknown).
[[nodiscard]] u32 FrameGenGenerated();

/// Turns DLSS-G off before the swapchain is recreated or destroyed (present thread).
void FrameGenSuspend();

struct FrameGenRates {
    f64 real_fps{};    ///< Frames the emulator presented
    f64 shown_fps{};   ///< Frames on screen, generated ones included
    bool generating{}; ///< DLSS-G is on and added frames at the last present
};

/// Any thread: the present rates over about the last second.
[[nodiscard]] FrameGenRates FrameGenRecentRates();

} // namespace Vulkan::Streamline
