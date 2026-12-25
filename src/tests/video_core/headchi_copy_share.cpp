// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <new>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/thread.h"
#include "common/thread_worker.h"
#include "common/unique_function.h"
#include "video_core/headchi_copy_share.h"

namespace {

using namespace Headchii;

std::vector<u8> Noise(size_t size) {
    std::vector<u8> bytes(size);
    u32 state = 0x12345678;
    for (u8& byte : bytes) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        byte = static_cast<u8>(state);
    }
    return bytes;
}

/// Copies `size` bytes in pieces. The 32 bytes before and behind must stay as they were, and every
/// byte is done once.
template <typename TryQueue>
CopyShare::Counts Compare(size_t size, u32 threads, TryQueue&& try_queue) {
    CAPTURE(size, threads);
    const std::vector<u8> input = Noise(size);
    std::vector<u8> output(size + 64, 0xCD);
    std::atomic<u64> bytes{};
    const auto work = [from = input.data(), to = output.data() + 32, &bytes](u64 offset,
                                                                             u64 amount) noexcept {
        std::memcpy(to + offset, from + offset, amount);
        bytes.fetch_add(amount, std::memory_order_relaxed);
    };
    CopyShare::Counts counts{};
    REQUIRE(CopyShare::Share(size, threads, work, counts, try_queue));
    REQUIRE(bytes.load() == size);
    REQUIRE(std::equal(input.begin(), input.end(), output.begin() + 32));
    const auto untouched = [](u8 byte) { return byte == 0xCD; };
    REQUIRE(std::all_of(output.begin(), output.begin() + 32, untouched));
    REQUIRE(std::all_of(output.end() - 32, output.end(), untouched));
    REQUIRE(counts.cut == 1);
    REQUIRE(counts.helped <= counts.asked);
    REQUIRE((counts.shared == 1) == (counts.helped != 0));
    REQUIRE((counts.helper_bytes != 0) == (counts.helped != 0));
    REQUIRE(counts.helper_bytes <= size);
    return counts;
}

CopyShare::Counts Compare(size_t size, u32 threads, Common::ThreadWorker& pool) {
    return Compare(size, threads, [&pool](Common::UniqueFunction<void> task) {
        return pool.TryQueueWork(std::move(task));
    });
}

constexpr size_t MiB = 1024 * 1024;

} // namespace

TEST_CASE("CopyShare: the switch", "[video_core]") {
    REQUIRE(CopyShare::ParseThreads(nullptr) == 0);
    REQUIRE(CopyShare::ParseThreads("") == 0);
    REQUIRE(CopyShare::ParseThreads("0") == 0);
    REQUIRE(CopyShare::ParseThreads("1") == 0);
    REQUIRE(CopyShare::ParseThreads("-4") == 0);
    REQUIRE(CopyShare::ParseThreads("4") == 4);
    REQUIRE(CopyShare::ParseThreads("400") == CopyShare::MaxThreads);
}

TEST_CASE("CopyShare: threads by processor", "[video_core]") {
    using CopyShare::ThreadsFor;
    STATIC_REQUIRE(ThreadsFor(8, 32) == 8);
    STATIC_REQUIRE(ThreadsFor(8, 24) == 6);
    STATIC_REQUIRE(ThreadsFor(8, 16) == 4);
    STATIC_REQUIRE(ThreadsFor(8, 12) == 3);
    STATIC_REQUIRE(ThreadsFor(8, 8) == 2);
    // Too few to share with, or not known.
    for (const u32 processors : {0U, 1U, 4U, 6U, 7U}) {
        REQUIRE(ThreadsFor(8, processors) == 0);
    }
    // Never more than asked for, and off stays off.
    REQUIRE(ThreadsFor(4, 32) == 4);
    REQUIRE(ThreadsFor(0, 32) == 0);
    // One of the texture workers (a quarter of the threads, at least 2) is always left.
    for (u32 processors = 1; processors <= 256; ++processors) {
        const u32 threads = ThreadsFor(8, processors);
        REQUIRE((threads == 0 || threads - 1 < (std::max)(processors / 4, 2U)));
    }
}

TEST_CASE("CopyShare: a wait for a worker in the middle of a piece is counted", "[video_core]") {
    // The worker keeps its piece until the caller stands at the join, and LongWaitNs from then on:
    // the wait cannot be missed, however the system runs the two.
    using Clock = std::chrono::steady_clock;
    Common::ThreadWorker pool{1, "CopyShare"};
    std::atomic<bool> held{};
    std::atomic<bool> joined{};
    const std::thread::id caller = std::this_thread::get_id();
    const auto work = [&held, &joined, caller](u64, u64) noexcept {
        std::atomic<bool>& other = std::this_thread::get_id() != caller ? joined : held;
        if (&other == &joined) {
            held.store(true);
        }
        // At most 10 s, so that a fault fails the test instead of hanging it.
        const auto end = Clock::now() + std::chrono::seconds{10};
        while (!other.load() && Clock::now() < end) {
            std::this_thread::yield();
        }
        if (&other == &joined) {
            const auto from = Clock::now();
            while (Clock::now() - from < std::chrono::nanoseconds{CopyShare::LongWaitNs}) {
            }
        }
    };
    CopyShare::Counts counts{};
    REQUIRE(CopyShare::Share(
        MiB, 2, work, counts,
        [&pool](Common::UniqueFunction<void> task) { return pool.TryQueueWork(std::move(task)); },
        [&joined] { joined.store(true); }));
    REQUIRE(held.load());
    REQUIRE(joined.load());
    REQUIRE(counts.helped == 1);
    REQUIRE(counts.waits == 1);
    REQUIRE(counts.long_waits == 1);
    REQUIRE(counts.longest_wait_ns >= CopyShare::LongWaitNs);
    REQUIRE(counts.wait_ns == counts.longest_wait_ns);
}

TEST_CASE("CopyShare: a refused priority is told and nothing is put back", "[video_core]") {
    static int calls;
    calls = 0;
    const int own = Common::CurrentThreadPriorityLevel();
    {
        const CopyShare::PriorityLoan loan{own + 1, [](int) {
                                               ++calls;
                                               return false;
                                           }};
        REQUIRE(loan.Refused());
        REQUIRE(calls == 1);
    }
    REQUIRE(calls == 1);
    // Not higher than its own: nothing asked for, nothing refused.
    {
        const CopyShare::PriorityLoan loan{own, [](int) {
                                               ++calls;
                                               return false;
                                           }};
        REQUIRE(!loan.Refused());
    }
    REQUIRE(calls == 1);
    {
        const CopyShare::PriorityLoan loan{own + 1, [](int) {
                                               ++calls;
                                               return true;
                                           }};
        REQUIRE(!loan.Refused());
    }
    REQUIRE(calls == 3); // raised and put back
}

#ifdef _WIN32
TEST_CASE("CopyShare: a worker has the caller's priority for its pieces only", "[video_core]") {
    const int before = Common::CurrentThreadPriorityLevel();
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    const int caller_level = Common::CurrentThreadPriorityLevel();
    Common::ThreadWorker pool{1, "CopyShare"};
    std::atomic<int> while_working{-100};
    std::atomic<int> after{-100};
    const std::thread::id caller = std::this_thread::get_id();
    const auto work = [&while_working, caller](u64, u64) noexcept {
        if (std::this_thread::get_id() != caller) {
            while_working.store(Common::CurrentThreadPriorityLevel());
        } else {
            for (int i = 0; i < 2'000 && while_working.load() == -100; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
        }
    };
    CopyShare::Counts counts{};
    const bool shared =
        CopyShare::Share(MiB, 2, work, counts, [&pool](Common::UniqueFunction<void> task) {
            return pool.TryQueueWork(std::move(task));
        });
    pool.QueueWork([&after] { after.store(Common::CurrentThreadPriorityLevel()); });
    pool.WaitForRequests();
    Common::SetCurrentThreadPriorityLevel(before);
    REQUIRE(shared);
    REQUIRE(counts.not_raised == 0);
    REQUIRE(caller_level > 0);
    REQUIRE(while_working.load() == caller_level);
    REQUIRE(after.load() == 0);
}
#endif

TEST_CASE("CopyShare: every byte once, odd sizes", "[video_core]") {
    Common::ThreadWorker pool{7, "CopyShare"};
    for (const size_t size : {MiB, MiB + 1, 2 * MiB - 1, 5 * MiB + 12345, 33 * MiB + 4096}) {
        for (const u32 threads : {2U, 3U, 8U}) {
            for (int time = 0; time < 8; ++time) {
                Compare(size, threads, pool);
            }
        }
    }
}

TEST_CASE("CopyShare: small uploads and the switch off run nothing", "[video_core]") {
    CopyShare::Counts counts{};
    std::atomic<u32> runs{};
    const auto work = [&runs](u64, u64) noexcept { runs.fetch_add(1); };
    const auto no_queue = [&runs](Common::UniqueFunction<void>) {
        runs.fetch_add(1);
        return false;
    };
    REQUIRE_FALSE(CopyShare::Share(MiB - 1, 8, work, counts, no_queue));
    REQUIRE_FALSE(CopyShare::Share(0, 8, work, counts, no_queue));
    REQUIRE_FALSE(CopyShare::Share(64 * MiB, 0, work, counts, no_queue));
    REQUIRE_FALSE(CopyShare::Share(64 * MiB, 1, work, counts, no_queue));
    REQUIRE(runs.load() == 0);
    REQUIRE(counts.cut == 0);
}

TEST_CASE("CopyShare: as many workers as the size is worth", "[video_core]") {
    const auto asked = [](size_t size, u32 threads) {
        std::vector<Common::UniqueFunction<void>> kept;
        return Compare(size, threads,
                       [&kept](Common::UniqueFunction<void> task) {
                           kept.push_back(std::move(task));
                           return true;
                       })
            .asked;
    };
    REQUIRE(asked(MiB, 8) == 1);
    REQUIRE(asked(2 * MiB, 8) == 3);
    REQUIRE(asked(2 * MiB, 2) == 1);
    REQUIRE(asked(64 * MiB, 8) == 7);
    REQUIRE(asked(64 * MiB, 400) == CopyShare::MaxThreads - 1);
}

TEST_CASE("CopyShare: finishes alone behind busy workers", "[video_core]") {
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future();
    Common::ThreadWorker pool{1, "CopyShare"};
    pool.QueueWork([&] {
        entered.set_value();
        // Not for ever: a copy that waits for this worker must fail the test, not hang it.
        gate.wait_for(std::chrono::seconds{10});
    });
    entered.get_future().wait();
    const auto begin = std::chrono::steady_clock::now();
    const CopyShare::Counts counts = Compare(8 * MiB, 8, pool);
    const auto waited = std::chrono::steady_clock::now() - begin;
    release.set_value();
    pool.WaitForRequests();
    REQUIRE(waited < std::chrono::seconds{10});
    REQUIRE(counts.none_free == 1);
    REQUIRE(counts.failed == 0);
    REQUIRE(counts.asked == 0);
}

TEST_CASE("CopyShare: a worker that starts too late touches nothing", "[video_core]") {
    std::vector<Common::UniqueFunction<void>> late;
    const CopyShare::Counts counts =
        Compare(8 * MiB, 4, [&late](Common::UniqueFunction<void> task) {
            late.push_back(std::move(task));
            return true;
        });
    REQUIRE(counts.asked == 3);
    REQUIRE(counts.helped == 0);
    REQUIRE(counts.shared == 0);
    // Both buffers are gone by now.
    for (const auto& task : late) {
        task();
    }
}

TEST_CASE("CopyShare: no memory to ask another worker", "[video_core]") {
    for (const u32 before : {0U, 1U, 3U}) {
        // Each worker holds its piece until the refusal, so it is still at it when the caller,
        // had it left by the exception, would have freed the buffers.
        Common::ThreadWorker pool{4, "CopyShare"};
        std::promise<void> refused;
        const std::shared_future<void> gate = refused.get_future().share();
        u32 taken = 0;
        const CopyShare::Counts counts =
            Compare(16 * MiB, 8, [&](Common::UniqueFunction<void> task) -> bool {
                if (taken == before) {
                    refused.set_value();
                    throw std::bad_alloc{};
                }
                ++taken;
                pool.QueueWork([gate, work = std::move(task)] {
                    gate.wait();
                    work();
                });
                return true;
            });
        REQUIRE(counts.asked == before);
        REQUIRE(counts.failed == 1);
        REQUIRE(counts.none_free == 0);
        pool.WaitForRequests();
    }
}

TEST_CASE("CopyShare: the counters of the log line", "[video_core]") {
    CopyShare::Counts counts{};
    counts.Note(4 * MiB, 900);
    counts.Note(2 * MiB, 1000);
    counts.Note(64 * MiB, 10);
    REQUIRE(counts.uploads == 3);
    REQUIRE(counts.bytes == 70 * MiB);
    REQUIRE(counts.ns == 1910);
    REQUIRE(counts.longest_ns == 1000);
    REQUIRE(counts.longest_bytes == 2 * MiB);
}
