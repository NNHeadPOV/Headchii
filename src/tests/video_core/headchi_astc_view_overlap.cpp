// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <functional>
#include <future>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/thread_worker.h"
#include "video_core/renderer_vulkan/astc_view_overlap.h"

namespace {

namespace Views = Vulkan::AstcViews;
using namespace std::chrono_literals;

TEST_CASE("ASTC mip views require an explicit opt in and a whole 2D chain", "[video_core]") {
    REQUIRE_FALSE(Views::Parse(nullptr));
    for (const char* text : {"", "0", "01", "1 ", "2", "true", "-1"}) {
        REQUIRE_FALSE(Views::Parse(text));
    }
    REQUIRE(Views::Parse("1"));
    REQUIRE(Views::Eligible(true, 1, 10, 1, 0, false));
    REQUIRE_FALSE(Views::Eligible(false, 1, 10, 1, 0, false));
    REQUIRE_FALSE(Views::Eligible(true, 2, 10, 1, 0, false));
    REQUIRE_FALSE(Views::Eligible(true, 1, 1, 1, 0, false));
    REQUIRE_FALSE(Views::Eligible(true, 1, 10, 4, 0, false));
    REQUIRE_FALSE(Views::Eligible(true, 1, 10, 1, 2, false));
    REQUIRE_FALSE(Views::Eligible(true, 1, 10, 1, 0, true));
}

TEST_CASE("An idle worker can finish all levels before the read returns", "[video_core]") {
    Views::Counts counts{.deferred = 10};
    std::array<u32, 10> made{};
    std::promise<void> finished;
    auto ready = finished.get_future();
    bool completed = false;
    Common::ThreadWorker pool{1, "AstcViewTest"};
    Views::DuringRead(
        10, [&](u32 level) { ++made.at(level); },
        [&] { completed = ready.wait_for(3s) == std::future_status::ready; },
        [&](Common::UniqueFunction<void> work) {
            return pool.TryQueueWork([task = std::move(work), &finished] {
                task();
                finished.set_value();
            });
        },
        &counts);
    REQUIRE(completed);
    for (const auto calls : made) {
        REQUIRE(calls == 1);
    }
    REQUIRE(counts.accepted == 1);
    REQUIRE(counts.worker == 10);
    REQUIRE(counts.local == 0);
    REQUIRE(counts.OffRender() == 10);
    REQUIRE(counts.Avoided() == 0);
    REQUIRE(counts.overlap_ns <= counts.worker_ns);
}

TEST_CASE("A queued callback cannot use an image after its read", "[video_core]") {
    std::function<void()> late;
    std::vector<u32> made;
    Views::Counts counts{.deferred = 3};
    Views::DuringRead(
        3, [&](u32 level) { made.push_back(level); }, [] {},
        [&](auto work) {
            late = std::move(work);
            return true;
        },
        &counts);
    const std::vector<u32> expected{0, 1, 2};
    REQUIRE(made == expected);
    late();
    REQUIRE(made == expected);
    REQUIRE(counts.worker == 0);
    REQUIRE(counts.local == 3);
    REQUIRE(counts.accepted == 1);
    REQUIRE(counts.OffRender() == 0);
}

TEST_CASE("A busy pool or allocation failure leaves the same work on the owner", "[video_core]") {
    for (const bool fail : {false, true}) {
        Views::Counts counts{};
        std::vector<int> order;
        Views::DuringRead(
            3, [&](u32 level) { order.push_back(static_cast<int>(level)); },
            [&] { order.push_back(-1); },
            [fail](auto) {
                if (fail) {
                    throw std::bad_alloc{};
                }
                return false;
            },
            &counts);
        const std::vector<int> expected{-1, 0, 1, 2};
        REQUIRE(order == expected);
        REQUIRE(counts.local == 3);
        REQUIRE(counts.accepted == 0);
        REQUIRE(counts.worker == 0);
    }
}

TEST_CASE("A running helper finishes before the owner uses its prefix", "[video_core]") {
    Views::Batch batch;
    std::promise<void> working;
    auto entered = working.get_future();
    bool saw_stop{};
    auto task = std::async(std::launch::async, [&] {
        batch.Run(5, [&](u32 i) {
            if (i == 0) {
                working.set_value();
                const auto limit = Views::Clock::now() + 3s;
                while (batch.phase.load() == Views::Batch::Phase::Running &&
                       Views::Clock::now() < limit) {
                    std::this_thread::yield();
                }
                saw_stop = batch.phase.load() == Views::Batch::Phase::Stop;
            }
        }, false);
    });
    REQUIRE(entered.wait_for(3s) == std::future_status::ready);
    batch.Finish();
    REQUIRE(saw_stop);
    REQUIRE(batch.made == 1);
    REQUIRE_FALSE(batch.error);
    task.get();
}

TEST_CASE("A failed read cancels an unstarted batch even without counters", "[video_core]") {
    std::function<void()> late;
    u32 calls{};
    const auto upload = [&] {
        Views::DuringRead(
            3, [&](u32) { ++calls; }, [] { throw std::runtime_error("read"); },
            [&](auto task) {
                late = std::move(task);
                return true;
            },
            nullptr);
    };
    REQUIRE_THROWS_AS(upload(), std::runtime_error);
    late();
    REQUIRE(calls == 0);
}

TEST_CASE("View creation failures propagate to the owner without retrying a level", "[video_core]") {
    for (const bool helper : {false, true}) {
        u32 calls{};
        u32 reads{};
        const auto upload = [&] {
            Views::DuringRead(
                4, [&](u32 i) {
                    ++calls;
                    if (i == 1) {
                        throw std::runtime_error("view");
                    }
                },
                [&] { ++reads; },
                [helper](auto work) {
                    if (helper) {
                        work();
                    }
                    return helper;
                },
                nullptr);
        };
        REQUIRE_THROWS_AS(upload(), std::runtime_error);
        REQUIRE(calls == 2);
        REQUIRE(reads == 1);
    }
}

TEST_CASE("A later upload reverses deferral and unused views are counted only once", "[video_core]") {
    Views::Counts frame{.deferred = 10};
    const auto first = std::exchange(frame, Views::Counts{});
    REQUIRE(first.Active());
    REQUIRE_FALSE(frame.Active());
    REQUIRE(first.Avoided() == 10);
    frame.worker = 4;
    frame.local = 2;
    frame.batches = 1;
    frame.unused = 4;
    REQUIRE(frame.Avoided() == -6);
    REQUIRE(frame.OffRender() == -2);
    REQUIRE(first.Avoided() + frame.Avoided() == 4);
    REQUIRE(first.OffRender() + frame.OffRender() == 8);
}

} // namespace
