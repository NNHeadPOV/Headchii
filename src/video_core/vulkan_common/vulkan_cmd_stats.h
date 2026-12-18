// SPDX-FileCopyrightText: Copyright 2026 Fritchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan::vk {

/// FRITCHII_SLOW_GPU (docs/fritchii/switches.md): what one main-queue submission's command
/// buffers hold, counted by the vk::CommandBuffer wrappers on the thread that records them (the
/// Vulkan worker) while t_cmd_stats points here. Every other thread leaves t_cmd_stats null and
/// pays one thread_local load and a branch a command. Reset for each submission.
struct CmdStats {
    static constexpr u32 MaxPrograms = 8;

    /// A pipeline bound in the submission, and the draws or dispatches recorded while it was.
    struct Program {
        VkPipeline handle{};
        u64 hash_a{};          ///< graphics: the vertex program; compute: the compute program
        u64 hash_b{};          ///< graphics: the fragment program
        const char* label{};   ///< an internal pass that names itself ("astc", ...)
        u32 uses{};
    };

    u32 draws{};
    u32 indirect_draws{};
    u32 dispatches{};
    u32 indirect_dispatches{};
    u32 render_passes{};
    u32 clears{};
    u32 fills{};
    u32 buffer_copies{};
    u32 image_uploads{};   ///< buffer to image copies
    u32 image_downloads{}; ///< image to buffer copies
    u32 image_copies{};    ///< image copies, blits and resolves
    u32 query_ops{};       ///< begin, end, reset, copy results, timestamps
    u32 barriers{};        ///< vkCmdPipelineBarrier calls
    u32 barrier_items{};   ///< memory, buffer and image barriers in them
    u32 pipeline_binds{};
    u32 texture_passes{};  ///< ASTC decodes, BC encodes
    u32 presents{};        ///< BlitScreen frames (window adapt, upscalers, anti-aliasing)
    u32 present_draws{};
    u32 present_dispatches{};
    u32 untracked_binds{}; ///< binds of pipelines past MaxPrograms
    u64 buffer_copy_bytes{};
    u64 fill_bytes{};
    bool in_present{};
    s8 graphics_current{-1};
    s8 compute_current{-1};
    u8 graphics_count{};
    u8 compute_count{};
    std::array<Program, MaxPrograms> graphics{};
    std::array<Program, MaxPrograms> compute{};

    void Bind(VkPipelineBindPoint point, VkPipeline handle) noexcept {
        ++pipeline_binds;
        const bool is_compute = point == VK_PIPELINE_BIND_POINT_COMPUTE;
        auto& table = is_compute ? compute : graphics;
        u8& count = is_compute ? compute_count : graphics_count;
        s8& current = is_compute ? compute_current : graphics_current;
        for (u8 i = 0; i < count; ++i) {
            if (table[i].handle == handle) {
                current = static_cast<s8>(i);
                return;
            }
        }
        if (count == MaxPrograms) {
            ++untracked_binds;
            current = -1;
            return;
        }
        table[count] = Program{.handle = handle};
        current = static_cast<s8>(count++);
    }

    /// Names the pipeline bound last at `point` (its program hashes, or a pass label).
    void Name(VkPipelineBindPoint point, u64 hash_a, u64 hash_b, const char* label) noexcept {
        const bool is_compute = point == VK_PIPELINE_BIND_POINT_COMPUTE;
        const s8 current = is_compute ? compute_current : graphics_current;
        if (current < 0) {
            return;
        }
        Program& program = (is_compute ? compute : graphics)[current];
        program.hash_a = hash_a;
        program.hash_b = hash_b;
        program.label = label;
    }

    void Draw(bool indirect) noexcept {
        ++draws;
        indirect_draws += indirect ? 1 : 0;
        present_draws += in_present ? 1 : 0;
        if (graphics_current >= 0) {
            ++graphics[graphics_current].uses;
        }
    }

    void Dispatch(bool indirect) noexcept {
        ++dispatches;
        indirect_dispatches += indirect ? 1 : 0;
        present_dispatches += in_present ? 1 : 0;
        if (compute_current >= 0) {
            ++compute[compute_current].uses;
        }
    }
};

/// Set on the Vulkan worker while FRITCHII_SLOW_GPU counts (vk_submit_times.cpp); null elsewhere.
inline thread_local CmdStats* t_cmd_stats{};

/// HEADCHI_GPU_PASSES (boot, default 0; vk_gpu_passes.h): what the command buffer wrappers tell
/// the per-pass card timer. Commands the wrappers record pass through here in recording order.
enum class PassEvent : u8 {
    BeginRenderPass, ///< before vkCmdBeginRenderPass
    EndRenderPass,   ///< after vkCmdEndRenderPass (its stores and resolves belong to the pass)
    Draw,
    Dispatch,        ///< amount: workgroups (x*y*z; 0 for indirect)
    Barrier,         ///< amount: memory + buffer + image barriers; extra: src stages << 32 | dst
    Clear,           ///< clear image (outside a pass) or clear attachments (inside)
    BufferCopy,      ///< amount: bytes
    Upload,          ///< buffer to image
    Download,        ///< image to buffer
    ImageCopy,       ///< image copy; amount: texels of the regions
    Blit,            ///< blit or resolve; amount: destination texels of the regions
    Fill,            ///< amount: bytes (0 for VK_WHOLE_SIZE)
};

/// A render pass's targets, from the recording thread, just before its BeginRenderPass.
struct PassTarget {
    u32 width{};
    u32 height{};
    std::array<u8, 8> colors{}; ///< VideoCore::Surface::PixelFormat values (Invalid: none)
    u8 depth{};                 ///< the same for depth/stencil
    u8 samples{1};
    u8 color_clear_mask{};      ///< attachments loaded with CLEAR (others LOAD)
    u8 color_discard_mask{};    ///< attachments stored with DONT_CARE (others STORE)
    bool depth_clear{};
    bool depth_discard{};
    bool valid{};
};

/// Implemented by the per-pass card timer (renderer_vulkan/vk_gpu_passes.h). Off: never called.
class PassHook {
public:
    virtual void OnCommand(VkCommandBuffer cmdbuf, PassEvent event, u64 amount,
                           u64 extra) noexcept = 0;
    virtual void OnTarget(const PassTarget& target) noexcept = 0;
    virtual void OnProgram(VkPipelineBindPoint point, u64 hash_a, u64 hash_b,
                           const char* label) noexcept = 0;
    /// `cmdbuf` null: the main command buffer being recorded.
    virtual void OnLabel(VkCommandBuffer cmdbuf, const char* label, bool begin) noexcept = 0;
    /// The recording site ("file:line") of the commands that follow (Scheduler::Record).
    virtual void OnSite(const char* site) noexcept = 0;

protected:
    ~PassHook() = default;
};

/// Set on the Vulkan worker while HEADCHI_GPU_PASSES=1; null elsewhere and while off (one
/// thread_local load and a branch a wrapped command).
inline thread_local PassHook* t_pass_hook{};

/// HEADCHI_CARD_DISPATCH (vk_rasterizer.cpp): the scheduler worker numbers the recorded commands
/// it runs (Scheduler::CommandChunk::ExecuteAll; never reset, so 0 means none). A command
/// that ends with an in-order copy's barrier pair (all earlier work -> transfer, the copies,
/// transfer -> all later work) stores its number; a dispatch in the very next command needs no
/// barrier of its own. Both are cleared with each new command buffer (commands recorded
/// directly at a submission's edges are not numbered). Worker thread only.
inline thread_local u64 t_card_command_index{};
inline thread_local u64 t_card_covered_index{};
inline thread_local u64 t_card_dispatch_index{};

/// The command being run ends with a full copy barrier pair (see t_card_command_index).
inline void NoteCopyBarrierPairEnd() noexcept {
    t_card_covered_index = t_card_command_index;
}

inline void NotePassCommand(VkCommandBuffer cmdbuf, PassEvent event, u64 amount = 1,
                            u64 extra = 0) noexcept {
    if (PassHook* const hook = t_pass_hook) [[unlikely]] {
        hook->OnCommand(cmdbuf, event, amount, extra);
    }
}

/// HEADCHI_GPU_PASSES: the Scheduler::Record call (or buffer cache caller) whose commands follow.
inline void NoteRecordSite(const char* site) noexcept {
    if (PassHook* const hook = t_pass_hook) [[unlikely]] {
        hook->OnSite(site);
    }
}

inline void NotePassTarget(const PassTarget& target) noexcept {
    if (PassHook* const hook = t_pass_hook) [[unlikely]] {
        hook->OnTarget(target);
    }
}

/// From a pipeline's bind (on the recording thread, after cmdbuf.BindPipeline): its programs.
inline void NoteBoundProgram(VkPipelineBindPoint point, u64 hash_a, u64 hash_b) noexcept {
    if (CmdStats* const stats = t_cmd_stats) [[unlikely]] {
        stats->Name(point, hash_a, hash_b, nullptr);
    }
    if (PassHook* const hook = t_pass_hook) [[unlikely]] {
        hook->OnProgram(point, hash_a, hash_b, nullptr);
    }
}

/// From an internal pass's bind: its label; `texture_pass` counts it as a texture decode/encode.
inline void NoteBoundPass(VkPipelineBindPoint point, const char* label,
                          bool texture_pass) noexcept {
    if (CmdStats* const stats = t_cmd_stats) [[unlikely]] {
        stats->Name(point, 0, 0, label);
        stats->texture_passes += texture_pass ? 1 : 0;
    }
    if (PassHook* const hook = t_pass_hook) [[unlikely]] {
        hook->OnProgram(point, 0, 0, label);
    }
}

/// Brackets a frame's presentation passes (BlitScreen::DrawToFrame) in recording order.
inline void NotePresentPass(bool begin) noexcept {
    if (CmdStats* const stats = t_cmd_stats) [[unlikely]] {
        stats->presents += begin ? 1 : 0;
        stats->in_present = begin;
    }
    if (PassHook* const hook = t_pass_hook) [[unlikely]] {
        hook->OnLabel(VK_NULL_HANDLE, "present", begin);
    }
}

/// HEADCHI_GPU_PASSES: card work in recording order that the wrappers cannot see themselves
/// (Streamline records DLSS straight into the command buffer): `label` from begin to end.
inline void NoteLabelledWork(VkCommandBuffer cmdbuf, const char* label, bool begin) noexcept {
    if (PassHook* const hook = t_pass_hook) [[unlikely]] {
        hook->OnLabel(cmdbuf, label, begin);
    }
}

} // namespace Vulkan::vk
