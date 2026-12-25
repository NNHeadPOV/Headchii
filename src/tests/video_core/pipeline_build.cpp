// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/pipeline_build.h"

namespace Vulkan {
struct PipelineBuildTestAccess {
    /// Whether a draw waits for the unfinished build.
    static bool WaitedFor(const PipelineBuild& build) {
        std::scoped_lock lock{build.state->mutex};
        return build.state->waited_for;
    }

    /// Tells whether the destructor waits for the unfinished build. Holds only the shared state,
    /// so it may be called while another thread destroys `build`.
    static auto CleanupWaits(const PipelineBuild& build) {
        return [state = build.state] {
            std::scoped_lock lock{state->mutex};
            return state->cleanup_waits;
        };
    }
};
} // namespace Vulkan

namespace {
using Vulkan::EmissionBudget;
using Vulkan::PipelineBuild;

bool Pending(std::future<void>& result) {
    return result.wait_for(std::chrono::seconds{0}) != std::future_status::ready;
}

/// HEADCHI_HELD_BUILD for one test, then off again (not the environment's value).
struct HeldMode {
    explicit HeldMode(int mode) {
        Vulkan::g_held_build_mode = mode;
    }
    ~HeldMode() {
        Vulkan::g_held_build_mode = 0;
    }
};

/// Whether `reached` became true within 10 s.
template <typename Func>
bool Within10s(Func&& reached) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (!reached()) {
        if (std::chrono::steady_clock::now() >= end) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return true;
}
} // namespace

TEST_CASE("Production pipeline build holds a draw without blocking its producer",
          "[video_core][async_draw][pipeline_build]") {
    Common::ThreadWorker workers{1, "PipelineTest"};
    EmissionBudget budget{1};
    std::promise<void> release, entered;
    auto gate = release.get_future().share();
    int output = 0;
    PipelineBuild build{&workers, [reservation = std::shared_ptr{budget.TryAcquire(true, true)},
                                   gate, &entered, &output] {
                            entered.set_value();
                            gate.wait();
                            output = 42;
                        }};
    entered.get_future().wait();
    const bool building = !build.IsBuilt();
    const bool saturated = !budget.TryAcquire(true, true);
    auto draw = std::async(std::launch::async, [&] { build.Wait(); });
    const bool held = Pending(draw);
    int producer_progress = 0;
    ++producer_progress;
    release.set_value();
    draw.get();
    REQUIRE(building);
    REQUIRE(saturated);
    REQUIRE(held);
    REQUIRE(producer_progress == 1);
    REQUIRE(output == 42);
    REQUIRE(build.IsBuilt());
    REQUIRE_FALSE(build.Failed());
    REQUIRE(budget.Pending() == 0);
    REQUIRE(budget.TryAcquire(true, true));
}

TEST_CASE("Out of order pipeline completions preserve scheduler draw order",
          "[video_core][async_draw][pipeline_build]") {
    Common::ThreadWorker workers{2, "PipelineTest"};
    std::promise<void> release_first, release_second;
    auto first_gate = release_first.get_future().share();
    auto second_gate = release_second.get_future().share();
    PipelineBuild first{&workers, [first_gate] { first_gate.wait(); }};
    PipelineBuild second{&workers, [second_gate] { second_gate.wait(); }};
    std::vector<int> draws;
    auto scheduler = std::async(std::launch::async, [&] {
        first.Wait();
        draws.push_back(1);
        second.Wait();
        draws.push_back(2);
    });
    release_second.set_value();
    second.Wait();
    const bool first_pending = !first.IsBuilt();
    const bool scheduler_held = Pending(scheduler);
    release_first.set_value();
    scheduler.get();
    REQUIRE(first_pending);
    REQUIRE(scheduler_held);
    REQUIRE(draws == std::vector<int>{1, 2});
}

TEST_CASE("Pipeline worker exceptions release captures and notify every draw waiter",
          "[video_core][async_draw][pipeline_build]") {
    for (const bool standard_exception : {false, true}) {
        Common::ThreadWorker workers{1, "PipelineTest"};
        EmissionBudget budget{1};
        std::promise<void> release, entered;
        auto gate = release.get_future().share();
        PipelineBuild build{&workers, [reservation = std::shared_ptr{budget.TryAcquire(true, true)},
                                       gate, &entered, standard_exception] {
                                entered.set_value();
                                gate.wait();
                                if (standard_exception) {
                                    throw std::runtime_error("emission failed");
                                }
                                throw 42;
                            }};
        entered.get_future().wait();
        auto first = std::async(std::launch::async, [&] { build.Wait(); });
        auto second = std::async(std::launch::async, [&] { build.Wait(); });
        release.set_value();
        first.get();
        second.get();
        REQUIRE(build.IsBuilt());
        REQUIRE(build.Failed());
        REQUIRE(budget.Pending() == 0);
        REQUIRE(budget.TryAcquire(true, true));
    }
}

TEST_CASE("Eviction after an inline build leaves a safe queued callback",
          "[video_core][async_draw][pipeline_build]") {
    Common::ThreadWorker workers{1, "PipelineTest"};
    std::promise<void> release, entered;
    auto gate = release.get_future().share();
    workers.QueueWork([gate, &entered] {
        entered.set_value();
        gate.wait();
    });
    entered.get_future().wait();
    int builds = 0;
    auto build = std::make_unique<PipelineBuild>(&workers, [&] { ++builds; });
    build->Wait(true);
    const bool evictable = build->IsBuilt();
    build.reset();
    release.set_value();
    workers.WaitForRequests();
    REQUIRE(evictable);
    REQUIRE(builds == 1);
}

TEST_CASE("Pipeline destruction drains queued work before owner resources disappear",
          "[video_core][async_draw][pipeline_build]") {
    Common::ThreadWorker workers{1, "PipelineTest"};
    EmissionBudget budget{1};
    std::promise<void> release, entered;
    auto gate = release.get_future().share();
    workers.QueueWork([gate, &entered] {
        entered.set_value();
        gate.wait();
    });
    entered.get_future().wait();
    auto resource = std::make_unique<int>(0);
    auto build = std::make_unique<PipelineBuild>(
        &workers, [reservation = std::shared_ptr{budget.TryAcquire(true, true)},
                   output = resource.get()] { *output = 42; });
    build.reset();
    const int result = *resource;
    resource.reset();
    release.set_value();
    workers.WaitForRequests();
    REQUIRE(result == 42);
    REQUIRE(budget.Pending() == 0);
}

TEST_CASE("Pipeline destruction waits for a running callback and its cleanup",
          "[video_core][async_draw][pipeline_build]") {
    Common::ThreadWorker workers{1, "PipelineTest"};
    EmissionBudget budget{1};
    std::promise<void> release, entered;
    auto gate = release.get_future().share();
    auto resource = std::make_unique<int>(0);
    auto build = std::make_unique<PipelineBuild>(
        &workers, [reservation = std::shared_ptr{budget.TryAcquire(true, true)}, gate, &entered,
                   output = resource.get()] {
            entered.set_value();
            gate.wait();
            *output = 42;
        });
    entered.get_future().wait();
    auto destroy = std::async(std::launch::async, [&] { build.reset(); });
    const bool destruction_held = Pending(destroy);
    release.set_value();
    destroy.get();
    REQUIRE(destruction_held);
    REQUIRE(*resource == 42);
    REQUIRE(budget.Pending() == 0);
}

TEST_CASE("HEADCHI_HELD_BUILD +1: a held draw makes the build no worker has started",
          "[video_core][async_draw][pipeline_build]") {
    for (const int mode : {0, 1, 2, 3}) {
        const HeldMode held{mode};
        const bool takes_over = (mode & 1) != 0;
        Common::ThreadWorker workers{1, "PipelineTest"};
        std::promise<void> release, entered;
        auto gate = release.get_future().share();
        workers.QueueWork([gate, &entered] {
            entered.set_value();
            gate.wait();
        });
        entered.get_future().wait();
        std::atomic<int> builds{};
        std::thread::id builder;
        bool taken_over{}, still_taken_over{};
        PipelineBuild build{&workers, [&] {
                                builder = std::this_thread::get_id();
                                taken_over = PipelineBuild::IsTakenOver();
                                ++builds;
                            }};
        const u64 claimed = Vulkan::g_held_builds_claimed;
        std::thread::id waiter;
        auto draw = std::async(std::launch::async, [&] {
            waiter = std::this_thread::get_id();
            build.Wait();
            still_taken_over = PipelineBuild::IsTakenOver();
        });
        // The only worker is busy until `release`: with +1 the draw does not need it, without it
        // the draw has to be seen waiting before the worker is let go.
        const bool waited =
            !takes_over &&
            Within10s([&] { return Vulkan::PipelineBuildTestAccess::WaitedFor(build); });
        const bool finished = draw.wait_for(std::chrono::seconds{takes_over ? 30 : 0}) ==
                              std::future_status::ready;
        release.set_value();
        draw.get();
        workers.WaitForRequests();
        REQUIRE(waited == !takes_over);
        REQUIRE(finished == takes_over);
        REQUIRE(taken_over == takes_over);
        REQUIRE_FALSE(still_taken_over);
        REQUIRE(builds == 1);
        REQUIRE((builder == waiter) == takes_over);
        REQUIRE(Vulkan::g_held_builds_claimed - claimed == (takes_over ? 1u : 0u));
    }
}

TEST_CASE("HEADCHI_HELD_BUILD=1: a build taken over that fails is counted and reported as failed",
          "[video_core][async_draw][pipeline_build]") {
    const HeldMode held{1};
    Common::ThreadWorker workers{1, "PipelineTest"};
    std::promise<void> release, entered;
    auto gate = release.get_future().share();
    workers.QueueWork([gate, &entered] {
        entered.set_value();
        gate.wait();
    });
    entered.get_future().wait();
    const u64 claimed = Vulkan::g_held_builds_claimed;
    PipelineBuild build{&workers, [] { throw std::runtime_error("build failed"); }};
    const bool failed_before = build.Failed();
    auto draw = std::async(std::launch::async, [&] { build.Wait(); });
    const bool finished = draw.wait_for(std::chrono::seconds{30}) == std::future_status::ready;
    release.set_value();
    draw.get();
    workers.WaitForRequests();
    REQUIRE_FALSE(failed_before);
    REQUIRE(finished);
    REQUIRE(build.Failed());
    REQUIRE(Vulkan::g_held_builds_claimed - claimed == 1);
}

#ifdef _WIN32
TEST_CASE("HEADCHI_HELD_BUILD=2: a build a draw waits for runs at normal priority until it is done",
          "[video_core][async_draw][pipeline_build]") {
    // Waited for while it runs, and before it starts.
    for (const bool started : {true, false}) {
        const HeldMode held{2};
        Common::ThreadWorker workers{1, "PipelineTest"};
        std::promise<void> release, blocked, entered;
        auto gate = release.get_future().share();
        std::atomic<int> before{1}, initial{1}, during{-1}, after{1};
        workers.QueueWork([gate, &blocked, &before] {
            Common::SetCurrentThreadIdlePriority();
            before = Common::CurrentThreadPriorityLevel();
            blocked.set_value();
            gate.wait();
        });
        blocked.get_future().wait();
        const u64 raised = Vulkan::g_held_builds_raised;
        PipelineBuild build{&workers, [&] {
                                initial = Common::CurrentThreadPriorityLevel();
                                entered.set_value();
                                // Until the waiting draw raised this thread, 10 s at most.
                                const auto end = std::chrono::steady_clock::now() +
                                                 std::chrono::seconds{10};
                                while (std::chrono::steady_clock::now() < end) {
                                    during = Common::CurrentThreadPriorityLevel();
                                    if (during == 0) {
                                        break;
                                    }
                                    std::this_thread::sleep_for(std::chrono::milliseconds{1});
                                }
                            }};
        if (started) {
            release.set_value();
            entered.get_future().wait();
        }
        auto draw = std::async(std::launch::async, [&] { build.Wait(); });
        bool registered = started;
        if (!started) {
            // The worker is let go only once the draw waits: the build must start raised.
            registered =
                Within10s([&] { return Vulkan::PipelineBuildTestAccess::WaitedFor(build); });
            release.set_value();
        }
        draw.get();
        workers.QueueWork([&after] { after = Common::CurrentThreadPriorityLevel(); });
        workers.WaitForRequests();
        REQUIRE(before < 0);
        REQUIRE(registered);
        REQUIRE(initial.load() == (started ? before.load() : 0));
        REQUIRE(during == 0);
        REQUIRE(after == before);
        REQUIRE(Vulkan::g_held_builds_raised - raised == 1);
    }
}

TEST_CASE("HEADCHI_HELD_BUILD=2: a build nobody waits for keeps its priority",
          "[video_core][async_draw][pipeline_build]") {
    const HeldMode held{2};
    Common::ThreadWorker workers{1, "PipelineTest"};
    std::atomic<int> before{1}, during{1};
    workers.QueueWork([&before] {
        Common::SetCurrentThreadIdlePriority();
        before = Common::CurrentThreadPriorityLevel();
    });
    const u64 raised = Vulkan::g_held_builds_raised;
    PipelineBuild build{&workers, [&during] { during = Common::CurrentThreadPriorityLevel(); }};
    workers.WaitForRequests();
    REQUIRE(before < 0);
    REQUIRE(during == before);
    REQUIRE(Vulkan::g_held_builds_raised == raised);
}

TEST_CASE("HEADCHI_HELD_BUILD=3: destroying a pipeline neither raises its build nor counts it",
          "[video_core][async_draw][pipeline_build]") {
    // Destroyed while a worker builds it, and before one starts it.
    for (const bool started : {true, false}) {
        const HeldMode held{3};
        Common::ThreadWorker workers{1, "PipelineTest"};
        std::promise<void> release, ready;
        auto gate = release.get_future().share();
        std::atomic<int> before{1}, during{1};
        workers.QueueWork([gate, &ready, &before, started] {
            Common::SetCurrentThreadIdlePriority();
            before = Common::CurrentThreadPriorityLevel();
            if (!started) {
                ready.set_value();
                gate.wait();
            }
        });
        const u64 claimed = Vulkan::g_held_builds_claimed;
        const u64 raised = Vulkan::g_held_builds_raised;
        auto build = std::make_unique<PipelineBuild>(&workers, [&, gate] {
            if (started) {
                ready.set_value();
                // Bounded: should the thread below not start, the destructor waits for this build
                // before `release` goes.
                if (gate.wait_for(std::chrono::seconds{30}) != std::future_status::ready) {
                    return; // `during` keeps its first value and fails the test
                }
            }
            during = Common::CurrentThreadPriorityLevel();
        });
        ready.get_future().wait();
        const auto cleanup_waits = Vulkan::PipelineBuildTestAccess::CleanupWaits(*build);
        auto destroy = std::async(std::launch::async, [&] { build.reset(); });
        // Started: the worker is let go only once the destructor waits for it. Not started: the
        // destructor makes the build itself, with the worker still busy.
        const bool waited = started && Within10s(cleanup_waits);
        const bool finished = destroy.wait_for(std::chrono::seconds{started ? 0 : 30}) ==
                              std::future_status::ready;
        release.set_value();
        destroy.get();
        workers.WaitForRequests();
        REQUIRE(before < 0);
        REQUIRE(waited == started);
        REQUIRE(finished == !started);
        REQUIRE(during.load() == (started ? before.load() : 0));
        REQUIRE(Vulkan::g_held_builds_claimed.load() == claimed);
        REQUIRE(Vulkan::g_held_builds_raised.load() == raised);
    }
}
#endif

TEST_CASE("Emission reservations enforce the production fallback and survive budget teardown",
          "[video_core][async_draw][pipeline_build]") {
    auto budget = std::make_unique<EmissionBudget>(2);
    REQUIRE_FALSE(budget->TryAcquire(false, true));
    REQUIRE_FALSE(budget->TryAcquire(true, false));
    auto first = budget->TryAcquire(true, true);
    auto second = budget->TryAcquire(true, true);
    REQUIRE(first);
    REQUIRE(second);
    REQUIRE_FALSE(budget->TryAcquire(true, true));
    first.reset();
    REQUIRE(budget->TryAcquire(true, true));
    REQUIRE(budget->Pending() == 1);
    budget.reset();
    second.reset();
}
