// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

#include "common/common_types.h"
#include "common/logging.h"
#include "common/thread.h"
#include "common/thread_worker.h"
#include "video_core/renderer_vulkan/async_draw_policy.h"

namespace Vulkan {

class EmissionBudget {
public:
    class Reservation {
    public:
        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;

        ~Reservation() {
            if (pending) {
                pending->fetch_sub(1, std::memory_order_relaxed);
            }
        }

    private:
        friend class EmissionBudget;
        Reservation() = default;
        std::shared_ptr<std::atomic<size_t>> pending;
    };

    explicit EmissionBudget(size_t capacity_) : capacity{capacity_} {}

    std::unique_ptr<Reservation> TryAcquire(bool enabled, bool native) {
        size_t count = pending->load(std::memory_order_relaxed);
        if (!DefersShaderEmission(enabled, native, count, capacity)) {
            return nullptr;
        }
        auto reservation = std::unique_ptr<Reservation>{new Reservation};
        while (DefersShaderEmission(enabled, native, count, capacity)) {
            if (pending->compare_exchange_weak(count, count + 1, std::memory_order_relaxed)) {
                reservation->pending = pending;
                return reservation;
            }
        }
        return nullptr;
    }

    size_t Pending() const {
        return pending->load(std::memory_order_relaxed);
    }

private:
    const size_t capacity;
    std::shared_ptr<std::atomic<size_t>> pending = std::make_shared<std::atomic<size_t>>(0);
};

/// HEADCHI_HELD_BUILD (boot, default 0 = as before), from Fritchii #62: what a draw does while the
/// Vulkan worker holds it for a pipeline that is not built yet. Every later draw waits behind it.
/// +1: Wait(false), a build left to the pipeline workers, also claims the build when nobody has
///     started it. Wait(true) does so in every mode. A build another thread has claimed is waited
///     for, as before.
/// +2: while a draw waits, a thread below normal priority that makes the build (a pipeline worker)
///     is raised to normal. It goes back to its own priority once the build is done.
/// Only draws do this, not a pipeline's destruction. The draw waits either way, and a build that
/// fails can still leave it out.
inline std::atomic<int> g_held_build_mode{-1}; ///< -1: not read yet. The tests set it
/// Since the last log line of this game (PipelineCache::ReportAsyncDiscard; its destructor drops
/// the rest). Builds taken over by +1, those that then fail or are given up included.
inline std::atomic<u64> g_held_builds_claimed{};
inline std::atomic<u64> g_held_builds_raised{}; ///< Threads raised by +2

inline int HeldBuildMode() {
    int mode = g_held_build_mode.load(std::memory_order_relaxed);
    if (mode < 0) {
        // Read at the first build, after nx2_switches.txt was applied.
        const char* const value = std::getenv("HEADCHI_HELD_BUILD");
        mode = value != nullptr ? std::atoi(value) & 3 : 0;
        g_held_build_mode.store(mode, std::memory_order_relaxed);
    }
    return mode;
}

class PipelineBuild {
public:
    /// Builds that may be given up: once `cancelled` is set, a build made under a CancelScope of
    /// this source and not started yet finishes as failed without running (on whichever thread
    /// claims it: its worker, or the destructor). Used for pipelines nothing waits
    /// for, the occlusion flag variants, at the pipeline cache's teardown: their queued driver
    /// compiles held the exit before the caches were saved.
    struct CancelSource {
        std::atomic_bool cancelled{};
        std::atomic<u64> queued{};  ///< Made on a worker and not claimed yet
        std::atomic<u64> skipped{}; ///< Given up unbuilt after `cancelled`
    };

    /// While alive, the builds this thread makes belong to `source` (null: none). Nests.
    class CancelScope {
    public:
        explicit CancelScope(std::shared_ptr<CancelSource> source)
            : previous{std::exchange(t_cancel_source, std::move(source))} {}
        ~CancelScope() {
            t_cancel_source = std::move(previous);
        }
        CancelScope(const CancelScope&) = delete;
        CancelScope& operator=(const CancelScope&) = delete;

    private:
        std::shared_ptr<CancelSource> previous;
    };

    /// Whether this thread is inside a build that a waiting draw took over (HEADCHI_HELD_BUILD +1):
    /// the logs then don't count it as a worker's.
    static bool IsTakenOver() {
        return t_taken_over;
    }

private:
    static inline thread_local std::shared_ptr<CancelSource> t_cancel_source;
    static inline thread_local bool t_taken_over{};

    struct State {
        explicit State(std::function<void()> task_, std::shared_ptr<CancelSource> cancel_)
            : task{std::move(task_)}, cancel{std::move(cancel_)} {}

        /// `takeover`: a draw makes it instead of a worker (HEADCHI_HELD_BUILD +1).
        void Run(bool takeover = false) noexcept {
            if (claimed.exchange(true)) {
                return;
            }
            if (takeover) {
                g_held_builds_claimed.fetch_add(1, std::memory_order_relaxed);
            }
            const bool may_raise = (HeldBuildMode() & 2) != 0;
            const int own_level = may_raise ? Common::CurrentThreadPriorityLevel() : 0;
            if (may_raise) {
                std::scoped_lock lock{mutex};
                runner = Common::CurrentThreadNumber();
                if (waited_for) {
                    Raise();
                }
            }
            if (cancel && queued) {
                cancel->queued.fetch_sub(1, std::memory_order_relaxed);
            }
            const bool outer_taken_over = std::exchange(t_taken_over, takeover);
            if (cancel && cancel->cancelled.load(std::memory_order_acquire)) {
                failed = true; // never built: the owner only destroys it now
                cancel->skipped.fetch_add(1, std::memory_order_relaxed);
            } else {
                try {
                    task();
                } catch (const std::exception& exception) {
                    failed = true;
                    LOG_ERROR(Render_Vulkan, "Graphics pipeline worker failed: {}",
                              exception.what());
                } catch (...) {
                    failed = true;
                    LOG_ERROR(Render_Vulkan,
                              "Graphics pipeline worker failed with an unknown exception");
                }
            }
            task = {};
            t_taken_over = outer_taken_over;
            bool lower;
            {
                std::scoped_lock lock{mutex};
                runner = 0; // not raised by anybody from here on
                lower = raised;
                complete.store(true, std::memory_order_release);
                condition.notify_all();
            }
            if (lower) {
                Common::SetCurrentThreadPriorityLevel(own_level);
            }
        }

        /// Caller holds `mutex`: the running build's thread to normal priority, once.
        void Raise() noexcept {
            if (!raised && runner != 0 && Common::RaiseThreadToNormal(runner)) {
                raised = true;
                g_held_builds_raised.fetch_add(1, std::memory_order_relaxed);
            }
        }

        std::function<void()> task;
        std::shared_ptr<CancelSource> cancel;
        bool queued{}; ///< Counted in cancel->queued (set before it is queued)
        bool failed{};
        u32 runner{};         ///< HEADCHI_HELD_BUILD +2, under `mutex`: the thread that builds
        bool raised{};        ///< The same: `runner` was raised for a draw
        bool waited_for{};    ///< Under `mutex`: a draw found the build unfinished and waits
        bool cleanup_waits{}; ///< Under `mutex`: the destructor did (read by the tests only)
        std::atomic_bool claimed{};
        std::atomic_bool complete{};
        std::mutex mutex;
        std::condition_variable condition;
    };

public:
    PipelineBuild(Common::ThreadWorker* workers, std::function<void()> task)
        : state{std::make_shared<State>(std::move(task), t_cancel_source)} {
        if (workers) {
            if (state->cancel) {
                state->queued = true;
                state->cancel->queued.fetch_add(1, std::memory_order_relaxed);
            }
            workers->QueueWork([state = state] { state->Run(); });
        } else {
            state->Run();
        }
    }

    ~PipelineBuild() {
        WaitImpl(true, false);
    }

    bool IsBuilt() const {
        return state->complete.load(std::memory_order_acquire);
    }

    bool Failed() const {
        return IsBuilt() && state->failed;
    }

    /// For a draw that is held until the build is done.
    void Wait(bool may_build = false) const {
        WaitImpl(may_build, true);
    }

    /// Waits at most `timeout` for the build, never running it on this thread (one build can
    /// take seconds). True once built.
    bool WaitFor(std::chrono::nanoseconds timeout) const {
        const auto shared = state;
        std::unique_lock lock{shared->mutex};
        return shared->condition.wait_for(
            lock, timeout, [&] { return shared->complete.load(std::memory_order_acquire); });
    }

    PipelineBuild(const PipelineBuild&) = delete;
    PipelineBuild& operator=(const PipelineBuild&) = delete;

private:
    friend struct PipelineBuildTestAccess;

    /// `draw`: a draw waits (HEADCHI_HELD_BUILD applies), not the destructor.
    void WaitImpl(bool may_build, bool draw) const {
        const auto shared = state;
        const int mode = draw ? HeldBuildMode() : 0;
        if (may_build) {
            shared->Run();
        } else if ((mode & 1) != 0) {
            shared->Run(true);
        }
        std::unique_lock lock{shared->mutex};
        if (!shared->complete.load(std::memory_order_relaxed)) {
            (draw ? shared->waited_for : shared->cleanup_waits) = true;
            if ((mode & 2) != 0) {
                shared->Raise(); // a build that starts later raises itself (Run)
            }
        }
        shared->condition.wait(lock,
                               [&] { return shared->complete.load(std::memory_order_acquire); });
    }

    std::shared_ptr<State> state;
};

} // namespace Vulkan
