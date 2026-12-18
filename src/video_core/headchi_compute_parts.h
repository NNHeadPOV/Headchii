// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Diagnostic counters for compute dispatches on the engine thread (with or without GPU split)
// spends 168 ms/s on, split into parts, and the first exact cut.
//
// HEADCHI_COMPUTE_PARTS=1 (boot, default 0; a dry timer, changes nothing): ms/s and us each,
// every 10 s, of the parts below. Nested parts are inside the one named; the rest of a part is
// its own work. Off: one test of a static per part.
// HEADCHI_COMPUTE_PUSH (boot, default 0 = as before): 1 = DispatchNativeCompute reads the
// program's cached image handle lists in place instead of copying both vectors for every Ocarina
// dispatch; 2 = copies as before, and compares the copy with the lists in place
// (HeadchiComputePush, must be 0).

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/nx2_profile.h"

namespace Headchii::ComputeParts {

enum class Part : u32 {
    InlineWrite, ///< 0x107: AccelerateInlineToMemory of the QMD's 256 bytes
    Signal,      ///< a launching 0xae/0xaf/0xb0 signal whole: scheduler, QMD reads, releases, dispatches
    Dispatch,    ///< inside Signal: DispatchNativeCompute whole
    Rasterizer,  ///< inside Dispatch: rasterizer->DispatchCompute (the rest of Dispatch: QMD decode, OoT hooks)
    PostHead,    ///< inside Rasterizer, posted dispatches only: OneFollowerPostDispatch's checks up to FlushCaching
    PostFlush,   ///< its FlushCaching
    PostLookup,  ///< its pipeline lookup
    PostValues,  ///< its checks, MakeHandleValues, the view, image ranges
    PostFill,    ///< its buffer cache lock and FillRingDispatch
    PostPush,    ///< its EXP10 records, PushOp and counts (and a lent tail, rare)
    SyncPoint,   ///< RasterizerVulkan::SignalSyncPoint whole (the puller's increment, 0x11b36f0)
    SyncTick,    ///< inside SyncPoint: OneFollowerDeferredTick + OneFollowerCountFence
    Report6c3,   ///< KeplerCompute::ProcessNativeReportSemaphore whole (0x6c3)
    Gather,      ///< RasterizerVulkan::InvalidateGPUCache whole (0x11afbc0)
    GatherTake,  ///< inside Gather: gpu.InvalidateGPUCache
    Count
};

inline constexpr std::array<const char*, static_cast<size_t>(Part::Count)> PartNames{
    "0x107 inline write", "signal", "  dispatch (in signal)", "    rasterizer (in dispatch)",
    "      post head", "      post flush caching", "      post lookup", "      post values",
    "      post fill", "      post push", "sync point", "  tick+count (in sync point)",
    "0x6c3 report", "gather", "  take (in gather)"};

[[nodiscard]] inline bool On() {
    static const bool on = [] {
        const char* const value = std::getenv("HEADCHI_COMPUTE_PARTS");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}

[[nodiscard]] inline int PushMode() {
    static const int mode = [] {
        const char* const value = std::getenv("HEADCHI_COMPUTE_PUSH");
        if (value == nullptr || value[0] < '0' || value[0] > '2') {
            return 0;
        }
        return value[0] - '0';
    }();
    return mode;
}

struct State {
    std::array<std::atomic<u64>, static_cast<size_t>(Part::Count)> ticks{};
    std::array<std::atomic<u64>, static_cast<size_t>(Part::Count)> calls{};
    std::atomic<u64> push_checks{};
    std::atomic<u64> push_differs{};
    std::atomic<u64> push_differs_total{};
    std::atomic<u64> push_in_place{};
    std::atomic<u64> since_ticks{};
    std::atomic<s64> since_ns{};
    std::atomic<bool> reporting{};
};

inline State& GetState() {
    static State state;
    return state;
}

inline s64 WallNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// Every 10 s, by whichever thread adds a signal then (one at a time).
inline void MaybeReport(State& s) {
    const s64 now_ns = WallNs();
    const u64 now_ticks = VideoCommon::Nx2Profile::Ticks();
    s64 since = s.since_ns.load(std::memory_order_relaxed);
    if (since == 0) {
        if (s.since_ns.compare_exchange_strong(since, now_ns, std::memory_order_relaxed)) {
            s.since_ticks.store(now_ticks, std::memory_order_relaxed);
        }
        return;
    }
    if (now_ns - since < 10'000'000'000LL || s.reporting.exchange(true, std::memory_order_acquire)) {
        return;
    }
    const u64 since_ticks = s.since_ticks.load(std::memory_order_relaxed);
    const double window = static_cast<double>(now_ns - since) / 1e9;
    const double ns_per_tick = static_cast<double>(now_ns - since) /
                               static_cast<double>((std::max)(now_ticks - since_ticks, u64{1}));
    std::string text;
    for (size_t i = 0; i < static_cast<size_t>(Part::Count); ++i) {
        const u64 calls = s.calls[i].exchange(0, std::memory_order_relaxed);
        const u64 ticks = s.ticks[i].exchange(0, std::memory_order_relaxed);
        if (calls == 0) {
            continue;
        }
        const double ms = static_cast<double>(ticks) * ns_per_tick / 1e6;
        text += fmt::format("; {} {:.0f}/s {:.1f} ms/s {:.2f} us", PartNames[i],
                            static_cast<double>(calls) / window, ms / window,
                            ms * 1000.0 / static_cast<double>(calls));
    }
    const u64 checks = s.push_checks.exchange(0, std::memory_order_relaxed);
    const u64 differs = s.push_differs.exchange(0, std::memory_order_relaxed);
    const u64 in_place = s.push_in_place.exchange(0, std::memory_order_relaxed);
    LOG_INFO(HW_GPU,
             "Compute parts (HEADCHI_COMPUTE_PARTS=1) {:.0f} s{}; HEADCHI_COMPUTE_PUSH={}: handle "
             "lists read in place {:.0f}/s, checked {:.0f}/s, HeadchiComputePush {} (must be 0; "
             "{} since boot)",
             window, text, PushMode(), static_cast<double>(in_place) / window,
             static_cast<double>(checks) / window, differs,
             s.push_differs_total.load(std::memory_order_relaxed));
    s.since_ns.store(now_ns, std::memory_order_relaxed);
    s.since_ticks.store(now_ticks, std::memory_order_relaxed);
    s.reporting.store(false, std::memory_order_release);
}

inline void Add(Part part, u64 ticks) {
    State& s = GetState();
    const size_t i = static_cast<size_t>(part);
    s.ticks[i].fetch_add(ticks, std::memory_order_relaxed);
    const u64 calls = s.calls[i].fetch_add(1, std::memory_order_relaxed);
    if (part == Part::Signal && (calls & 255) == 0) {
        MaybeReport(s);
    }
}

/// A time stamp when the timer is on, else 0.
[[nodiscard]] inline u64 Stamp() {
    return On() ? VideoCommon::Nx2Profile::Ticks() : 0;
}

class Scope {
public:
    explicit Scope(Part part_) : part{part_}, start{Stamp()} {}
    ~Scope() {
        if (start != 0) {
            Add(part, VideoCommon::Nx2Profile::Ticks() - start);
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Part part;
    u64 start;
};

/// OneFollowerPostDispatch's posted path, from its stamps (all 0 when the timer is off).
inline void AddPost(u64 start, u64 head, u64 flushed, u64 looked_up, u64 valued, u64 filled) {
    if (start == 0) {
        return;
    }
    const u64 end = VideoCommon::Nx2Profile::Ticks();
    Add(Part::PostHead, head - start);
    Add(Part::PostFlush, flushed - head);
    Add(Part::PostLookup, looked_up - flushed);
    Add(Part::PostValues, valued - looked_up);
    Add(Part::PostFill, filled - valued);
    Add(Part::PostPush, end - filled);
}

/// HEADCHI_COMPUTE_PUSH=1: one dispatch read the lists in place.
inline void NoteInPlace() {
    State& s = GetState();
    if ((s.push_in_place.fetch_add(1, std::memory_order_relaxed) & 255) == 0) {
        MaybeReport(s);
    }
}

/// HEADCHI_COMPUTE_PUSH=2: one comparison of the copy with the lists in place.
inline void NoteCheck(bool same) {
    State& s = GetState();
    const u64 checks = s.push_checks.fetch_add(1, std::memory_order_relaxed);
    if (!same) {
        s.push_differs.fetch_add(1, std::memory_order_relaxed);
        s.push_differs_total.fetch_add(1, std::memory_order_relaxed);
    }
    if ((checks & 255) == 0) {
        MaybeReport(s);
    }
}

} // namespace Headchii::ComputeParts
