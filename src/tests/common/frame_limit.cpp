// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/frame_budget.h"
#include "common/frame_limit.h"
#include "common/thread.h"

using namespace Common::FrameBudget;

namespace {

struct Waits {
    double front{}, back{}, render{}, game{}, worker{}, gpu{}, other{};
};

/// A stage in ms of a frame of `frame` ms.
constexpr StageLoad Load(double frame, double work, Waits waits = {}) {
    return {.present = true,
            .work = work / frame,
            .wait = {waits.front / frame, waits.back / frame, waits.render / frame,
                     waits.game / frame, waits.worker / frame, waits.gpu / frame,
                     waits.other / frame}};
}

StageLoad& At(Loads& loads, Stage stage) {
    return loads[static_cast<size_t>(stage)];
}

/// A made-up 10 ms frame: `front`, `back`, ... in the order of Stage.
constexpr Loads Frame(StageLoad front, StageLoad back, StageLoad render, StageLoad game, StageLoad worker,
            StageLoad gpu) {
    return {front, back, render, game, worker, gpu};
}

constexpr StageLoad Ten(double work, Waits waits = {}) {
    return Load(10.0, work, waits);
}

} // Anonymous namespace

TEST_CASE("Frame limit: the caller gives only overlapping waits to the callee",
          "[common][frame_limit]") {
    // 52.618 to 54.608 s in the fight. The trace has totals, not paired intervals.
    // Model 3.49 ms of the 4.24 ms park inside a card wait (ticks here are microseconds).
    constexpr double frame = 16.86;
    constexpr auto back = LimitDetail::Forward(Stage::Render, 4240, {0, 100}, {0, 3590});
    static_assert(back.gpu == 3490 && back.render == 0);
    constexpr auto front = LimitDetail::Forward(Stage::Back, 9020, {100, 200}, {850, 3690});
    static_assert(front.gpu == 3490 && front.render == 750);
    constexpr double work = LimitDetail::Work(13.13 / frame, 1.53 / frame, 5.28 / frame);
    static_assert(work * frame > 11.57 && work * frame < 11.59);
    constexpr auto dip = Decide(Frame(
        Load(frame, 7.68, {.back = (9020 - front.render - front.gpu) / 1000.0,
                           .render = front.render / 1000.0, .game = 0.11, .gpu = front.gpu / 1000.0}),
        Load(frame, work * frame, {.front = 0.91, .render = (4240 - back.gpu) / 1000.0,
                                   .gpu = back.gpu / 1000.0, .other = 0.13}),
        Load(frame, 6.12, {.back = 7.22, .gpu = 3.49}), Load(frame, 6.17, {.gpu = 0.66}),
        Load(frame, 5.81, {.render = 9.38}), Load(frame, 15.00)));
    static_assert(dip.first == Stage::Gpu && dip.second == Stage::Other);
    CHECK(dip.first == Stage::Gpu);

    // A wait outside the park does not move any time. Counter skew cannot create extra time.
    constexpr auto separate = LimitDetail::Forward(Stage::Render, 800, {0, 4000}, {0, 4000});
    static_assert(separate.gpu == 0);
    constexpr auto clipped = LimitDetail::Forward(Stage::Back, 800, {}, {500, 700});
    static_assert(clipped.render == 100 && clipped.gpu == 700);
    constexpr auto cpu = Decide(Frame(
        Ten(5, {.back = 4.8}), Ten(9.1, {.render = 0.8}), Ten(4, {.back = 4.7, .gpu = 1.2}),
        Ten(5), Ten(5, {.render = 4.8}), Ten(7.5)));
    static_assert(cpu.first == Stage::Back && cpu.second == Stage::Other);
    constexpr auto render = Decide(Frame(
        Ten(5, {.back = 0.6, .render = 4.2}), Ten(5.5, {.render = 4.2}),
        Ten(9.5, {.back = 0.3}), Ten(5), Ten(5, {.render = 4.8}), Ten(5)));
    static_assert(render.first == Stage::Render && render.second == Stage::Other);
    CHECK(cpu.first == Stage::Back);

    // Both the back and the card are busy. Part of the park is render work.
    constexpr auto mixed = Decide(Frame(
        Ten(5, {.back = 4.3, .render = 0.3, .gpu = 0.2}),
        Ten(8.8, {.front = 0.2, .render = 0.6, .gpu = 0.2}),
        Ten(5, {.back = 3.8, .gpu = 1.0}), Ten(5), Ten(5, {.render = 4.8}), Ten(9.2)));
    static_assert(mixed.first == Stage::Back && mixed.second == Stage::Gpu);
    CHECK(mixed.second == Stage::Gpu);
}

TEST_CASE("Frame limit: a single window cannot flip either label", "[common][frame_limit]") {
    constexpr auto stable = [] {
        StableLimit filter;
        const auto update = [&](Stage first, Stage second = Stage::Other) {
            Verdict v{first, second};
            filter.Apply(v);
            return std::array{v.first, v.second};
        };
        const std::array back{Stage::Back, Stage::Other};
        const std::array gpu{Stage::Gpu, Stage::Other};
        const std::array mixed{Stage::Gpu, Stage::Back};
        return update(Stage::Back) == back && update(Stage::Gpu) == back &&
               update(Stage::Back) == back && update(Stage::Gpu) == back &&
               update(Stage::Gpu) == gpu && update(Stage::Gpu, Stage::Back) == gpu &&
               update(Stage::Gpu, Stage::Back) == mixed && update(Stage::Back) == mixed &&
               update(Stage::Back, Stage::Gpu) == back;
    };
    static_assert(stable());
    CHECK(stable());
}

TEST_CASE("Frame limit: recorded frames the back holds", "[common][frame_limit]") {
    // The fountain, 10.33 ms: work and waits per thread as the sampling profile found them. The
    // threads' CPU time alone read 9.1 (front), 9.5 (back) and 9.9 ms (render).
    constexpr double Town = 10.33;
    constexpr Verdict town = Decide(Frame(
        Load(Town, 6.67, {.back = 3.64, .game = 0.39}),
        Load(Town, 7.63, {.front = 0.79, .render = 1.81, .other = 0.11}),
        Load(Town, 6.55, {.back = 3.49, .gpu = 0.27}), Load(Town, 5.95),
        Load(Town, 5.82, {.render = 3.38}), Load(Town, 7.6)));
    static_assert(town.first == Stage::Back && town.second == Stage::Other);
    CHECK(town.first == Stage::Back);
    CHECK(town.second == Stage::Other);

    // A fight, 10.96 ms. Whether the card is close there is not settled, so no check of it.
    constexpr double Fight = 10.96;
    const Verdict fight = Decide(Frame(
        Load(Fight, 5.60, {.back = 3.33, .game = 2.01}),
        Load(Fight, 8.35, {.front = 0.81, .render = 1.67, .other = 0.12}),
        Load(Fight, 5.45, {.back = 4.56, .gpu = 0.96}), Load(Fight, 7.8),
        Load(Fight, 5.36, {.render = 4.77}), Load(Fight, 9.4)));
    CHECK(fight.first == Stage::Back);
}

TEST_CASE("Frame limit: each stage can be the limit", "[common][frame_limit]") {
    const auto only = [](const Loads& loads, Stage stage) {
        const Verdict verdict = Decide(loads);
        return verdict.first == stage && verdict.second == Stage::Other;
    };
    CHECK(only(Frame(Ten(9.6, {.back = 0.2}), Ten(5, {.front = 4.6}), Ten(4, {.back = 5.8}),
                     Ten(5), Ten(4, {.render = 5.8}), Ten(5)),
               Stage::Front));
    CHECK(only(Frame(Ten(5, {.back = 4.8}), Ten(5.5, {.render = 4.2}), Ten(9.5, {.back = 0.3}),
                     Ten(5), Ten(5, {.render = 4.8}), Ten(5)),
               Stage::Render));
    CHECK(only(Frame(Ten(4, {.game = 5.8}), Ten(5, {.front = 4.8}), Ten(4, {.back = 5.8}),
                     Ten(9.7), Ten(4, {.render = 5.8}), Ten(5)),
               Stage::Game));
    CHECK(only(Frame(Ten(5, {.back = 4.8}), Ten(5, {.render = 4.8}), Ten(5, {.worker = 4.7}),
                     Ten(5), Ten(9.7, {.render = 0.2}), Ten(5)),
               Stage::Worker));
    // The card, waited for in a marked wait, and in a wait inside the driver nobody marked.
    CHECK(only(Frame(Ten(5, {.back = 4.5}), Ten(6, {.render = 3.5}), Ten(5, {.gpu = 4.5}), Ten(5),
                     Ten(5, {.render = 1}), Ten(9.9)),
               Stage::Gpu));
    CHECK(only(Frame(Ten(5, {.back = 4.5}), Ten(6, {.render = 3.5}), Ten(5, {.worker = 4.5}),
                     Ten(5), Ten(5, {.render = 1}), Ten(9.9)),
               Stage::Gpu));
}

TEST_CASE("Frame limit: two close stages are both named", "[common][frame_limit]") {
    // Made-up frames. The back leads, and the card is 92% busy with the render thread waiting.
    const Verdict card = Decide(Frame(
        Ten(5, {.back = 4.8}), Ten(8.8, {.front = 0.2, .render = 0.8}),
        Ten(5, {.back = 3.8, .gpu = 1.0}), Ten(5), Ten(5, {.render = 4.8}), Ten(9.2)));
    CHECK(card.first == Stage::Back);
    CHECK(card.second == Stage::Gpu);

    // Front and back take turns waiting for each other: either order.
    const Verdict turns = Decide(Frame(Ten(8.8, {.back = 1.0}), Ten(8.8, {.front = 1.0}),
                                       Ten(4, {.back = 5.8}), Ten(5), Ten(4, {.render = 5.8}),
                                       Ten(5)));
    CHECK(((turns.first == Stage::Front && turns.second == Stage::Back) ||
           (turns.first == Stage::Back && turns.second == Stage::Front)));
}

TEST_CASE("Frame limit: nobody works", "[common][frame_limit]") {
    const Verdict idle = Decide(Frame(Ten(0.5, {.game = 9.3}), Ten(0.5, {.front = 9.4}),
                                      Ten(0.4, {.back = 9.5}), Ten(1), Ten(0.3, {.render = 9.6}),
                                      Ten(1)));
    CHECK(idle.first == Stage::Other);
    CHECK(idle.second == Stage::Other);
}

TEST_CASE("Frame limit: any stage may be missing", "[common][frame_limit]") {
    CHECK(Decide(Loads{}).first == Stage::Other);

    Loads one{};
    At(one, Stage::Front) = {.present = true, .work = 0.96};
    CHECK(Decide(one).first == Stage::Front);

    // No render thread: what the worker waits for comes from the back.
    Loads no_render = Frame(Ten(5, {.back = 4.8}), Ten(9.5, {.front = 0.3}), {}, Ten(5),
                            Ten(5, {.render = 4.8}), Ten(5));
    CHECK(Decide(no_render).first == Stage::Back);

    // No back either: from the front.
    Loads no_back = Frame(Ten(9.4, {.game = 0.4}), {}, {}, Ten(5), Ten(5, {.render = 4.8}), Ten(5));
    CHECK(Decide(no_back).first == Stage::Front);

    // The card can't be timed.
    Loads no_card = Frame(Ten(5, {.back = 4.8}), Ten(9.5, {.front = 0.3}),
                          Ten(5, {.back = 4.0, .gpu = 0.8}), Ten(5), Ten(5, {.render = 4.8}), {});
    CHECK(Decide(no_card).first == Stage::Back);
}

TEST_CASE("Frame limit: capped only at a cap in effect", "[common][frame_limit]") {
    const Loads easy = Frame(Ten(5), Ten(6), Ten(5), Ten(5), Ten(4), Ten(5));
    const double sixty = CapMs({.pace_ns = 16'666'667});
    CHECK(AtCap(16.67, sixty, easy));
    CHECK(AtCap(16.9, sixty, easy));
    // 88 fps with the speed limit on: a rate above the cap means it does not hold.
    CHECK_FALSE(AtCap(11.36, sixty, easy));
    CHECK_FALSE(AtCap(20.0, sixty, easy));
    // At the cap's rate, but because a stage is full.
    CHECK_FALSE(AtCap(16.67, sixty, Frame(Ten(5), Ten(9.9), Ten(5), Ten(5), Ten(4), Ten(5))));

    // "Unlimited" high refresh, vsync off: no cap, the speed limit's 60 does not come back.
    CHECK(CapMs({.unpaced = true, .fallback_ms = 16.67, .display_ns = 10'000'000}) == 0.0);
    CHECK_FALSE(AtCap(16.67, 0.0, easy));
    // The same with FIFO: the display's 100 Hz caps.
    CHECK(CapMs({.unpaced = true, .display_ns = 10'000'000, .fifo = true}) == 10.0);
    // FIFO on a slower display than the pacing.
    CHECK(CapMs({.pace_ns = 16'000'000, .display_ns = 20'000'000, .fifo = true}) == 20.0);
    // A game without pacing under the speed limit; no speed limit at all.
    CHECK(CapMs({.fallback_ms = 16.5}) == 16.5);
    CHECK(CapMs({}) == 0.0);
}

TEST_CASE("Frame budget: spinning in a marked wait is not work", "[common][frame_limit]") {
    using namespace std::chrono_literals;
    std::atomic<int> ready{0};
    std::atomic<bool> stop{false};
    SetWanted(true);
    // The whole time in one wait that is still open when Take looks.
    std::thread spinner{[&] {
        Common::SetCurrentThreadName("GPUBack");
        const WaitScope wait{Stage::Front};
        ready.fetch_add(1);
        while (!stop.load(std::memory_order_relaxed)) {
        }
    }};
    std::thread sleeper{[&] {
        Common::SetCurrentThreadName("GPURender");
        const WaitScope wait{Stage::Gpu};
        const SleepScope asleep;
        ready.fetch_add(1);
        while (!stop.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(20ms);
        }
    }};
    while (ready.load() != 2) {
        std::this_thread::yield();
    }
    Reset();
    CHECK_FALSE(Take().valid);
    std::this_thread::sleep_for(300ms);
    const Sample sample = Take();
    stop.store(true);
    spinner.join();
    sleeper.join();
    SetWanted(false);
    Reset();

    REQUIRE(sample.valid);
    const StageLoad& back = sample.loads[static_cast<size_t>(Stage::Back)];
    const StageLoad& render = sample.loads[static_cast<size_t>(Stage::Render)];
#if defined(_WIN32) || defined(__linux__)
    REQUIRE(back.present);
    REQUIRE(render.present);
    CHECK(back.work < 0.1);
    CHECK(back.wait[static_cast<size_t>(Stage::Front)] > 0.9);
    CHECK(render.work < 0.1);
    CHECK(render.wait[static_cast<size_t>(Stage::Gpu)] > 0.9);
    CHECK(sample.busy[static_cast<size_t>(Stage::Front)] == -1);
    CHECK(sample.busy[static_cast<size_t>(Stage::Worker)] == -1);
#endif
}

TEST_CASE("Frame budget: an open wait reaches the card through both callers",
          "[common][frame_limit]") {
    using namespace std::chrono_literals;
    SetWanted(true);
    std::atomic<int> ready{};
    std::atomic<bool> stop{};
    const auto wait = [&](int order, const char* name, Stage target) {
        while (ready.load() != order) {
            std::this_thread::yield();
        }
        Common::SetCurrentThreadName(name);
        const WaitScope scope{target};
        const SleepScope sleeping;
        ++ready;
        while (!stop.load()) {
            std::this_thread::sleep_for(10ms);
        }
    };
    std::thread render{wait, 0, "GPURender", Stage::Gpu};
    std::thread back{wait, 1, "GPUBack", Stage::Render};
    std::thread front{wait, 2, "GPU", Stage::Back};
    while (ready.load() != 3) {
        std::this_thread::yield();
    }
    Reset();
    static_cast<void>(Take());
    std::this_thread::sleep_for(200ms);
    const Sample sample = Take();
    stop.store(true);
    front.join();
    back.join();
    render.join();
    SetWanted(false);
    Reset();

#if defined(_WIN32) || defined(__linux__)
    REQUIRE(sample.valid);
    for (const Stage stage : {Stage::Front, Stage::Back, Stage::Render}) {
        const auto& load = sample.loads[static_cast<size_t>(stage)];
        REQUIRE(load.present);
        CHECK(load.work < 0.05);
        CHECK(load.wait[static_cast<size_t>(Stage::Gpu)] > 0.95);
        CHECK(load.wait[static_cast<size_t>(Stage::Back)] < 0.05);
        CHECK(load.wait[static_cast<size_t>(Stage::Render)] < 0.05);
    }
#endif
}

TEST_CASE("Frame budget: the Vulkan worker's row is its work", "[common][frame_limit]") {
    using namespace std::chrono_literals;
    // A thread that keeps its core busy, first with work, then with a marked wait.
    for (const bool waiting : {false, true}) {
        std::atomic<bool> ready{false};
        std::atomic<bool> stop{false};
        SetWanted(true);
        std::thread worker{[&] {
            Common::SetCurrentThreadName("VulkanWorker");
            const WaitScope wait{Stage::Render, waiting};
            ready.store(true);
            while (!stop.load(std::memory_order_relaxed)) {
            }
        }};
        while (!ready.load()) {
            std::this_thread::yield();
        }
        Reset();
        CHECK_FALSE(Take().valid);
        std::this_thread::sleep_for(300ms);
        const Sample sample = Take();
        stop.store(true);
        worker.join();
        SetWanted(false);
        Reset();

        REQUIRE(sample.valid);
#if defined(_WIN32) || defined(__linux__)
        const StageLoad& load = sample.loads[static_cast<size_t>(Stage::Worker)];
        const double row = sample.busy[static_cast<size_t>(Stage::Worker)];
        REQUIRE(load.present);
        CHECK(row == load.work);
        if (waiting) {
            CHECK(row < 0.1);
        } else {
            CHECK(row > 0.2);
        }
        CHECK(sample.busy[static_cast<size_t>(Stage::Game)] == -1);
#endif
    }
}
