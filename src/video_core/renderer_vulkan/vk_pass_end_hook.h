// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan {

class Scheduler;

/// HEADCHI_DLSS_ACTORS: called once when the render pass that is open now has ended, on the thread
/// that records, before anything else is recorded. It may record outside of a render pass and must
/// not begin one. `wanted` stays false while the switch is 0.
struct PassEndHook {
    bool wanted{};
    void (*run)(void* argument, Scheduler& scheduler){};
    void* argument{};
    const Scheduler* scheduler{}; ///< whose passes
};
inline PassEndHook g_pass_end_hook;

/// HEADCHI_DLSS_ACTORS: the two waits around the copies of what a pass's skinned draws read.
/// A write after a read is ordered by the stages alone ("Write-after-read hazards can be solved with
/// just an execution dependency", Vulkan specification, Execution and Memory Dependencies). The
/// reads in `written` add nothing to that: they name what else is waited for.
struct SkinnedCopyWait {
    VkPipelineStageFlags from;
    VkAccessFlags written; ///< and read
    VkPipelineStageFlags to;
    VkAccessFlags used;
};
/// The game's meshes and bone tables can be written by a shader of any stage, by transform feedback
/// and by copies: all of it is done and visible before the first copy reads. The last replay has
/// read the places the copies write: as vertices, as indices and in its vertex shader.
inline constexpr SkinnedCopyWait WaitBeforeSkinnedCopies{
    .from = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    .written = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
               VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
    .to = VK_PIPELINE_STAGE_TRANSFER_BIT,
    .used = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
};
/// And none of them writes the originals again before the last copy has read.
inline constexpr SkinnedCopyWait WaitAfterSkinnedCopies{
    .from = VK_PIPELINE_STAGE_TRANSFER_BIT,
    .written = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
    .to = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    .used = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
};

} // namespace Vulkan
