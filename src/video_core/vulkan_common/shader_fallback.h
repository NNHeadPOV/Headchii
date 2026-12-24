// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <span>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

/// The way back for a program that was changed after it was translated (HEADCHI_ROUTE_DIRECT): when
/// the driver refuses it, as a module or, more often, at pipeline creation, the untouched program
/// is built once instead. The untouched words are held as long as the changed module lives: every
/// pipeline build that can need them has that module, and it goes when its pipeline is built.
///
/// HEADCHI_ROUTE_DIRECT_FAIL (0 by default, for testing): 1 treats every changed module as refused,
/// 2 every pipeline built from one.
namespace Vulkan::vk::ShaderFallback {

struct Counts {
    u64 modules{};      ///< Changed modules the driver refused
    u64 pipelines{};    ///< Pipelines with a changed program the driver refused
    u64 failed{};       ///< Of those, not built from the untouched programs either
    u64 held_bytes{};   ///< Untouched words held now
    u64 most_bytes{};   ///< And the most at once
};
[[nodiscard]] Counts GetCounts();

/// A module of `changed`, or of `original` when the driver refuses that one.
[[nodiscard]] ShaderModule CreateModule(const Device& device, std::span<const u32> changed,
                                        std::span<const u32> original);

namespace Detail {
inline std::atomic<u32> modules_held{};
}

/// Whether any changed module lives. False at all times when no program is changed. A caller that
/// has a changed module always gets true: it was counted before the module was handed out.
[[nodiscard]] inline bool Holding() noexcept {
    return Detail::modules_held.load(std::memory_order_relaxed) != 0;
}

/// Before `module` is destroyed.
void Forget(VkShaderModule module) noexcept;

/// `result` and `pipeline` are the driver's answer to `ci`. Refused, and with a changed program in
/// it: built once more from the untouched programs, and that answer is given instead.
[[nodiscard]] VkResult Checked(VkDevice device, const DeviceDispatch& dld, VkPipelineCache cache,
                               const VkGraphicsPipelineCreateInfo& ci, VkResult result,
                               VkPipeline& pipeline);
[[nodiscard]] VkResult Checked(VkDevice device, const DeviceDispatch& dld, VkPipelineCache cache,
                               const VkComputePipelineCreateInfo& ci, VkResult result,
                               VkPipeline& pipeline);

} // namespace Vulkan::vk::ShaderFallback
