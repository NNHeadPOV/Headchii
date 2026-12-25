// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <string>

#include "common/common_types.h"
#include "common/frame_limit.h"

// Where each frame's time goes, for the performance overlay's time rows (Fritchii 2026-11-16).
// The overlay turns the rows on with SetWanted; until then nothing here runs but one relaxed
// load per Vulkan submission, per presented frame and per wait that found nothing to do. Then:
//  - the Vulkan scheduler writes one timestamp pair per submission (start of its upload command
//    buffer, end of its main one) and, without waiting, reads back finished submissions. Their
//    union on the GPU's clock is the GPU's busy time (AddGpuBusy).
//  - the threads that set the frame rate register by name (RegisterThread, from
//    SetCurrentThreadName): the GPU front ("GPU"), the back ("GPUBack", "GPUBackE2"), the render
//    thread ("GPURender"), the Vulkan worker ("VulkanWorker") and the game's cores ("CPUCore_N").
//    Take reads their CPU time.
//  - those threads mark their waits (WaitScope, SleepScope). They spin before they sleep, so
//    their CPU time alone reads close to a full frame on every one of them: Take subtracts the
//    spinning, limits work to time outside waits, and follows overlapping waits from Front
//    through Back and Render to the GPU to find the stage that holds the frame rate
//    (common/frame_limit.h).
// Take, from the overlay about twice a second, returns shares of the wall time since the
// previous Take; times the frame time they are milliseconds per frame. Every 10 s it writes the
// raw numbers to the log ("Frame budget (overlay raw numbers)").
namespace Common::FrameBudget {

/// The threads with a time on the overlay are the first Groups stages, the Vulkan worker the last.
using Group = Stage;
inline constexpr size_t Groups = static_cast<size_t>(Stage::Worker) + 1;

namespace Detail {
inline std::atomic<bool> g_wanted{};
inline std::atomic<u64> g_gpu_busy_ns{};
/// 0: no GPU measurement yet, 1: timestamps work, 2: the GPU or driver can't time the queue.
inline std::atomic<u8> g_gpu_state{};

/// The calling thread's wait starts or ends; false when it is not a registered thread or a wait
/// of it is open already (the outer one counts).
bool BeginWait(Stage target);
void EndWait();
/// The open wait blocks in the OS from here to EndSleep; false when no wait is open.
bool BeginSleep();
void EndSleep();
void NoteFrame();
} // namespace Detail

/// From the overlay: the time rows are on screen (true) or not.
inline void SetWanted(bool wanted) {
    Detail::g_wanted.store(wanted, std::memory_order_relaxed);
}

/// Whether anything shows the rows (the scheduler times submissions only then).
[[nodiscard]] inline bool Wanted() {
    return Detail::g_wanted.load(std::memory_order_relaxed);
}

/// Around the slow path of a wait, once the first look found nothing: `target` is who ends it.
/// Never per packet. About two clock reads while the rows show, one relaxed load while they don't.
class WaitScope {
public:
    explicit WaitScope(Stage target, bool really = true) {
        if (Wanted() && really) [[unlikely]] {
            open = Detail::BeginWait(target);
        }
    }
    ~WaitScope() {
        End();
    }
    void End() {
        if (open) [[unlikely]] {
            open = false;
            Detail::EndWait();
        }
    }
    WaitScope(const WaitScope&) = delete;
    WaitScope& operator=(const WaitScope&) = delete;

private:
    bool open{};
};

/// Inside a WaitScope, around the call that blocks in the OS: that time costs no CPU, so it is a
/// wait but not taken off the thread's CPU time.
class SleepScope {
public:
    SleepScope() {
        if (Wanted()) [[unlikely]] {
            asleep = Detail::BeginSleep();
        }
    }
    ~SleepScope() {
        if (asleep) [[unlikely]] {
            Detail::EndSleep();
        }
    }
    SleepScope(const SleepScope&) = delete;
    SleepScope& operator=(const SleepScope&) = delete;

private:
    bool asleep{};
};

/// From the renderer's end of each game frame.
inline void NoteFrame() {
    if (Wanted()) [[unlikely]] {
        Detail::NoteFrame();
    }
}

/// From the scheduler: GPU busy time from submissions that finished.
inline void AddGpuBusy(u64 ns) {
    Detail::g_gpu_busy_ns.fetch_add(ns, std::memory_order_relaxed);
    Detail::g_gpu_state.store(1, std::memory_order_relaxed);
}

/// From the scheduler: timestamps are unsupported or failed; the overlay shows "n/a".
inline void SetGpuUnsupported() {
    Detail::g_gpu_state.store(2, std::memory_order_relaxed);
}

/// From SetCurrentThreadName: keeps the threads above, ignores the rest.
void RegisterThread(const char* name);

struct Sample {
    bool valid{};      ///< false on the first Take after a pause (no window yet)
    double seconds{};  ///< wall time since the previous Take
    double frame_ms{}; ///< mean frame time over the same window, 0 when no frame ended in it
    double gpu = -1;   ///< GPU busy share of the wall time, -1 when not measured
    bool gpu_unsupported{};
    double cpu = -1;   ///< Fritchii's CPU time over (wall time x logical CPUs), -1 when unknown
    /// Working share (CPU time without the spinning) of the busiest thread in each group, -1 when
    /// the group has no thread.
    std::array<double, Groups> busy{-1, -1, -1, -1, -1};
    Loads loads{};     ///< every stage's work and waits
    Verdict verdict{}; ///< current scores, stabilized labels. The overlay checks the cap first.
};

/// Shares since the previous call. One caller (the overlay, on the UI thread).
[[nodiscard]] Sample Take();

/// HEADCHI_FRAME_SPLIT, from the game's present, one thread: what each thread above did since the
/// previous call, in ms. `text` false (a frame of ordinary length) only moves the start and returns
/// nothing. Reads the same marks as Take and changes none of its numbers; never waits for it.
[[nodiscard]] std::string SplitFrame(bool text);

/// Forgets the previous Take, so the next one starts a new window (after a pause or a hide).
void Reset();

} // namespace Common::FrameBudget
