// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"

namespace VideoCommon {

/// Signs of life of the threads that run the guest GPU's work, for a wait on the guest's side that
/// has to tell a slow GPU from a stuck one (Service::Nx2FrameWaitLimit).
struct Nx2RenderProgress {
    std::atomic<u32> building{}; ///< Threads that hold the GPU's work up for a pipeline right now
    std::atomic<u64> built{};    ///< How often one of them was done
    std::atomic<u64> chunks{};   ///< Command chunks the Vulkan worker recorded
};

inline Nx2RenderProgress g_nx2_render_progress;

/// While it lives, the GPU's work waits here for a pipeline that is translated or compiled.
class Nx2PipelineHold {
public:
    Nx2PipelineHold() {
        g_nx2_render_progress.building.fetch_add(1, std::memory_order_relaxed);
    }
    ~Nx2PipelineHold() {
        g_nx2_render_progress.built.fetch_add(1, std::memory_order_relaxed);
        g_nx2_render_progress.building.fetch_sub(1, std::memory_order_relaxed);
    }
    Nx2PipelineHold(const Nx2PipelineHold&) = delete;
    Nx2PipelineHold& operator=(const Nx2PipelineHold&) = delete;
};

} // namespace VideoCommon
