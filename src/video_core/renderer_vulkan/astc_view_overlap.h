// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <memory>
#include <utility>

#include "common/common_types.h"

namespace Vulkan::AstcViews {

[[nodiscard]] inline bool Parse(const char* value) noexcept {
    return value && value[0] == '1' && value[1] == '\0';
}

[[nodiscard]] inline bool Enabled() noexcept {
    static const bool enabled = Parse(std::getenv("HEADCHI_ASTC_VIEW_OVERLAP"));
    return enabled;
}

[[nodiscard]] inline bool Stats() noexcept {
    static const bool enabled = Parse(std::getenv("HEADCHI_ASTC_VIEW_STATS"));
    return enabled;
}

// Applied only inside the accelerated ASTC decode path, before any views exist.
// Keep the old path for layered, trimmed, sparse and multisampled images.
[[nodiscard]] constexpr bool Eligible(bool plain_2d, s32 layers, s32 levels, u32 samples,
                                      u32 skip, bool sparse) noexcept {
    return plain_2d && layers == 1 && levels > 1 && samples == 1 && skip == 0 && !sparse;
}

// One cache tick. Only the owner writes these fields, including after joining a helper.
// A later upload can spend more views than this frame deferred, hence signed deltas.
struct Counts {
    u64 eager{};
    u64 deferred{};
    u64 worker{};
    u64 local{};
    u64 unused{}; // confirmed at cache deletion, not an additional saving
    u64 requested{};
    u64 batches{};
    u64 accepted{};
    u64 failed{};
    u64 eager_ns{};
    u64 queue_ns{};
    u64 worker_ns{};
    u64 overlap_ns{};
    u64 join_ns{};
    u64 local_ns{};

    [[nodiscard]] s64 Avoided() const noexcept {
        return static_cast<s64>(deferred) - static_cast<s64>(worker + local);
    }
    [[nodiscard]] s64 OffRender() const noexcept {
        return Avoided() + static_cast<s64>(worker);
    }
    [[nodiscard]] bool Active() const noexcept {
        return eager || deferred || batches || unused || requested || failed;
    }
};

using Clock = std::chrono::steady_clock;

[[nodiscard]] inline u64 Elapsed(Clock::time_point begin, Clock::time_point end) noexcept {
    return end > begin
               ? static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin)
                                      .count())
               : 0;
}

// Only one thread ever creates views of this image at a time. A queued callback
// that lost the race with the read must touch neither the device nor the output.
struct Batch {
    enum class Phase { Queued, Running, Stop, Done };
    std::atomic<Phase> phase{Phase::Queued};
    u32 made{};
    std::exception_ptr error;
    Clock::time_point begin{};
    Clock::time_point end{};

    template <class Make>
    void Run(u32 levels, const Make& make, bool timed) noexcept {
        Phase expected = Phase::Queued;
        if (!phase.compare_exchange_strong(expected, Phase::Running)) {
            return;
        }
        if (timed) {
            begin = Clock::now();
        }
        try {
            while (made < levels && phase.load() == Phase::Running) {
                make(made);
                ++made;
            }
        } catch (...) {
            error = std::current_exception();
        }
        if (timed) {
            end = Clock::now();
        }
        phase.store(Phase::Done, std::memory_order_release);
        phase.notify_one();
    }

    // Cancel a late start or wait for the one call in progress. The exchange
    // acquires a previously finished batch, the wait acquires a running one.
    void Finish() noexcept {
        if (phase.exchange(Phase::Stop, std::memory_order_acq_rel) == Phase::Running) {
            phase.wait(Phase::Stop, std::memory_order_acquire);
        }
    }
};

// read stays on the owner. make captures just the device, original image handle
// and a span of unsubmitted output. No cache lock is required by the helper.
template <class Make, class Read, class TryQueue>
void DuringRead(u32 levels, Make make, const Read& read, TryQueue&& try_queue, Counts* counts) {
    const auto start = counts ? Clock::now() : Clock::time_point{};
    std::shared_ptr<Batch> batch;
    try {
        batch = std::make_shared<Batch>();
        if (!try_queue([batch, levels, make, timed = counts != nullptr] {
                batch->Run(levels, make, timed);
            })) {
            batch.reset();
        }
    } catch (...) {
        // No task was accepted. Allocation and worker startup are optional.
        batch.reset();
    }
    const auto begin = counts ? Clock::now() : Clock::time_point{};
    try {
        read();
    } catch (...) {
        if (batch) {
            batch->Finish();
        }
        throw;
    }
    const auto end = counts ? Clock::now() : Clock::time_point{};
    if (batch) {
        batch->Finish();
        if (batch->error) {
            std::rethrow_exception(batch->error);
        }
    }
    const u32 helped = batch ? batch->made : 0;
    const auto joined = counts ? Clock::now() : Clock::time_point{};
    for (u32 i = helped; i < levels; ++i) {
        make(i);
    }
    if (counts) {
        ++counts->batches;
        counts->queue_ns += Elapsed(start, begin);
        counts->worker += helped;
        counts->local += levels - helped;
        counts->local_ns += Elapsed(joined, Clock::now());
        if (batch) {
            ++counts->accepted;
            counts->join_ns += Elapsed(end, joined);
            counts->worker_ns += Elapsed(batch->begin, batch->end);
            counts->overlap_ns += Elapsed((std::max)(begin, batch->begin),
                                          (std::min)(end, batch->end));
        }
    }
}

} // namespace Vulkan::AstcViews
