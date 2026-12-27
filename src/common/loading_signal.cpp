// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <utility>

#include "common/loading_signal.h"
#include "common/logging.h"

namespace Common::Loading {

namespace {
std::atomic<bool> active{};
std::atomic<bool> light{};
std::atomic<u64> gpu_busy_ns{};
std::atomic<float> gpu_load{};

u64 Advance(std::optional<u64>& last, u64 total) {
    const u64 previous = std::exchange(last, total).value_or(total);
    return total >= previous ? total - previous : 0;
}
}

bool Detector::Note(u64 total_draws, u64 total_dispatches, Clock::time_point now) {
    frame_draws = Advance(last_draws, total_draws);
    frame_dispatches = Advance(last_dispatches, total_dispatches);
    const bool light_frame =
        frame_draws <= LIGHT_FRAME_DRAWS && frame_dispatches <= LIGHT_FRAME_DISPATCHES;
    light_frames = light_frame ? (std::min)(light_frames + 1, LIGHT_FRAMES) : 0;
    const bool before = loading;
    if (frame_draws <= SIMPLE_FRAME_DRAWS && frame_dispatches == 0) {
        busy_frames = 0;
        if (!simple_since) {
            simple_since = now;
        }
        loading = loading || now - *simple_since >= SETTLE_TIME;
    } else {
        simple_since.reset();
        busy_frames = (std::min)(busy_frames + 1, BUSY_FRAMES);
        loading = loading && busy_frames < BUSY_FRAMES;
    }
    return loading != before;
}

void LoadMeter::Note(u64 total_busy_ns, Clock::time_point now) {
    if (window_start && now - *window_start < WINDOW) {
        return;
    }
    if (window_start) {
        share = static_cast<float>(total_busy_ns - busy_before) /
                static_cast<float>(std::chrono::nanoseconds{now - *window_start}.count());
    }
    window_start = now;
    busy_before = total_busy_ns;
}

float GpuLoad() noexcept {
    return gpu_load.load(std::memory_order_relaxed);
}

void NoteGpuBusy(u64 busy_ns) noexcept {
    gpu_busy_ns.fetch_add(busy_ns, std::memory_order_relaxed);
}

bool Active() noexcept {
    return active.load(std::memory_order_relaxed);
}

bool LightFrames() noexcept {
    return light.load(std::memory_order_relaxed);
}

void NoteFrame(u64 total_draws, u64 total_dispatches) {
    static std::mutex mutex;
    static Detector detector;
    static LoadMeter gpu;
    static u64 frames = 0;
    static u64 most_draws = 0;
    static u64 most_dispatches = 0;
    std::scoped_lock lock{mutex};
    const auto now = Detector::Clock::now();
    const bool changed = detector.Note(total_draws, total_dispatches, now);
    gpu.Note(gpu_busy_ns.load(std::memory_order_relaxed), now);
    gpu_load.store(gpu.Share(), std::memory_order_relaxed);
    light.store(detector.Light(), std::memory_order_relaxed);
    ++frames;
    most_draws = (std::max)(most_draws, detector.FrameDraws());
    most_dispatches = (std::max)(most_dispatches, detector.FrameDispatches());
    if (!changed) {
        return;
    }
    active.store(detector.Loading(), std::memory_order_relaxed);
    LOG_INFO(Common, "[loading] {} after {} frames of at most {} draws and {} dispatches",
             detector.Loading() ? "simple frames: background work may use more cores"
                                : "full frames: background work holds back",
             std::exchange(frames, 0), std::exchange(most_draws, 0),
             std::exchange(most_dispatches, 0));
}

}
