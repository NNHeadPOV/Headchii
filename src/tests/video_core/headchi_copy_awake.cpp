// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/headchi_copy_awake.h"

namespace {

using namespace Headchii;
using CopyAwake::Pool;

constexpr u64 KiB = 1024;
constexpr u64 MiB = 1024 * 1024;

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

/// Copies `size` bytes from `input`. The 32 bytes before and behind must stay as they were, and
/// every byte is done once.
bool Copies(Pool& pool, const std::vector<u8>& input, size_t from, size_t size,
            CopyAwake::Counts& counts) {
    std::vector<u8> output(size + 64, 0xCD);
    std::atomic<u64> bytes{};
    const auto work = [in = input.data() + from, to = output.data() + 32,
                       &bytes](u64 offset, u64 amount) noexcept {
        std::memcpy(to + offset, in + offset, amount);
        bytes.fetch_add(amount, std::memory_order_relaxed);
    };
    const auto untouched = [](u8 byte) { return byte == 0xCD; };
    return pool.Share(size, work, counts) && bytes.load() == size &&
           std::equal(output.begin() + 32, output.end() - 32, input.begin() + from) &&
           std::all_of(output.begin(), output.begin() + 32, untouched) &&
           std::all_of(output.end() - 32, output.end(), untouched);
}

} // namespace

TEST_CASE("CopyAwake: the switch", "[video_core]") {
    using CopyAwake::Parse;
    REQUIRE(Parse(nullptr) == CopyAwake::Off);
    REQUIRE(Parse("") == CopyAwake::Off);
    REQUIRE(Parse("0") == CopyAwake::Off);
    REQUIRE(Parse("-3") == CopyAwake::Off);
    REQUIRE(Parse("1") == CopyAwake::Count);
    REQUIRE(Parse("4") == 4);
    REQUIRE(Parse("400") == CopyAwake::MaxThreads);
}

TEST_CASE("CopyAwake: which uploads are divided, and how", "[video_core]") {
    using CopyAwake::Way;
    using CopyAwake::WayFor;
    STATIC_REQUIRE(WayFor(64 * MiB, 0, 0, true) == Way::Alone);
    // Off, or no helper to be had: as without it.
    for (const u32 awake : {0U, 1U}) {
        REQUIRE(WayFor(MiB - 1, 8, awake, true) == Way::Alone);
        REQUIRE(WayFor(MiB, 8, awake, true) == Way::Share);
    }
    REQUIRE(WayFor(64 * KiB - 1, 8, 4, true) == Way::Alone);
    REQUIRE(WayFor(64 * KiB, 8, 4, true) == Way::Awake);
    REQUIRE(WayFor(4 * MiB - 1, 8, 4, true) == Way::Awake);
    REQUIRE(WayFor(4 * MiB, 8, 4, true) == Way::Share);
    REQUIRE(WayFor(4 * MiB, 0, 4, true) == Way::Awake);
    // Few uploads: the helpers sleep on.
    REQUIRE(WayFor(64 * KiB, 8, 4, false) == Way::Alone);
    REQUIRE(WayFor(2 * MiB, 8, 4, false) == Way::Share);
}

TEST_CASE("CopyAwake: only many bytes close together wake the helpers", "[video_core]") {
    CopyAwake::Burst burst;
    u64 now = 5'000'000'000;
    // 64 KiB every 2 ms: never.
    for (int i = 0; i < 100; ++i) {
        REQUIRE_FALSE(burst.Note(64 * KiB, now += 2 * CopyAwake::GapNs));
    }
    // 128 KiB every 50 us: from the fourth on.
    now += 2 * CopyAwake::GapNs;
    for (int i = 1; i <= 6; ++i) {
        REQUIRE(burst.Note(128 * KiB, now += 50'000) == (i >= 4));
    }
    REQUIRE_FALSE(burst.Note(128 * KiB, now += CopyAwake::GapNs + 1));
    // One large one alone.
    REQUIRE(burst.Note(MiB, now += 2 * CopyAwake::GapNs));
}

TEST_CASE("CopyAwake: every byte once, odd sizes", "[video_core]") {
    const std::vector<u8> input = Noise(9 * MiB);
    for (const u32 helpers : {1U, 3U}) {
        Pool pool{helpers};
        CopyAwake::Counts counts{};
        u64 total = 0;
        for (const u64 size : {u64{1}, 32 * KiB, 64 * KiB, 64 * KiB + 1, 113 * KiB + 7, MiB - 1,
                               8 * MiB + 12345}) {
            for (int time = 0; time < 20; ++time) {
                CAPTURE(size, helpers, time);
                REQUIRE(Copies(pool, input, static_cast<size_t>(time), size, counts));
                total += size;
            }
        }
        REQUIRE(counts.helper_bytes <= total);
        REQUIRE(counts.sleeps <= counts.waits);
    }
}

TEST_CASE("CopyAwake: jobs right behind each other never mix", "[video_core]") {
    // A helper that read the claim of one job late must not take a piece of the next with it.
    Pool pool{3};
    CopyAwake::Counts counts{};
    constexpr size_t Pieces = 3;
    bool good = true;
    for (u32 job = 0; job < 100'000 && good; ++job) {
        std::atomic<u32> pieces[Pieces]{};
        const auto work = [&pieces](u64 offset, u64 size) noexcept {
            pieces[offset / CopyAwake::PieceBytes].fetch_add(static_cast<u32>(size),
                                                             std::memory_order_relaxed);
        };
        const u64 bytes = 2 * CopyAwake::PieceBytes + 1 + job % 1000;
        good = pool.Share(bytes, work, counts) && pieces[0] == CopyAwake::PieceBytes &&
               pieces[1] == CopyAwake::PieceBytes && pieces[2] == 1 + job % 1000;
    }
    REQUIRE(good);
}

TEST_CASE("CopyAwake: sleeping helpers are woken and take part", "[video_core]") {
    // The caller keeps its first piece until a helper has one, 10 s at most: a lost wake fails.
    using Clock = std::chrono::steady_clock;
    Pool pool{1};
    CopyAwake::Counts counts{};
    const std::thread::id caller = std::this_thread::get_id();
    for (int time = 0; time < 20; ++time) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5}); // well past SpinNs
        std::atomic<bool> helped{};
        const auto work = [&helped, caller](u64, u64) noexcept {
            if (std::this_thread::get_id() != caller) {
                helped.store(true);
                return;
            }
            const auto end = Clock::now() + std::chrono::seconds{10};
            while (!helped.load() && Clock::now() < end) {
                std::this_thread::yield();
            }
        };
        REQUIRE(pool.Share(2 * CopyAwake::PieceBytes, work, counts));
        REQUIRE(helped.load());
    }
    REQUIRE(counts.wakes >= 1);
    REQUIRE(counts.helper_bytes >= 20 * CopyAwake::PieceBytes);
}

TEST_CASE("CopyAwake: the caller waits for a piece a helper is at", "[video_core]") {
    Pool pool{1};
    CopyAwake::Counts counts{};
    const std::thread::id caller = std::this_thread::get_id();
    std::atomic<bool> begun{};
    std::atomic<bool> ended{};
    const auto work = [&begun, &ended, caller](u64, u64) noexcept {
        if (std::this_thread::get_id() != caller) {
            begun.store(true);
            // Far longer than the caller needs to get from its own piece to the wait.
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
            ended.store(true);
            return;
        }
        // No nap here: a nap of 1 ms can last as long as the helper's piece, and then there is
        // rightly nothing left to wait for.
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (!begun.load() && std::chrono::steady_clock::now() < end) {
            std::this_thread::yield();
        }
    };
    REQUIRE(pool.Share(2 * CopyAwake::PieceBytes, work, counts));
    REQUIRE(begun.load());
    REQUIRE(ended.load());
    REQUIRE(counts.waits == 1);
    REQUIRE(counts.sleeps == 1);
    REQUIRE(counts.longest_wait_ns == counts.wait_ns);
}

TEST_CASE("CopyAwake: no helpers, nothing to do, or a second caller run nothing", "[video_core]") {
    CopyAwake::Counts counts{};
    std::atomic<u32> runs{};
    const auto work = [&runs](u64, u64) noexcept { runs.fetch_add(1); };
    Pool none{0};
    REQUIRE_FALSE(none.Share(MiB, work, counts));
    Pool pool{1};
    REQUIRE_FALSE(pool.Share(0, work, counts));
    REQUIRE(runs.load() == 0);
    bool second = true;
    CopyAwake::Counts other{};
    const std::thread::id caller = std::this_thread::get_id();
    const auto outer = [&](u64, u64) noexcept {
        if (std::this_thread::get_id() == caller) {
            second = pool.Share(MiB, work, other);
        }
    };
    // Should the helper once take all 32 pieces, the caller asks nothing: again then.
    for (int time = 0; time < 100 && second; ++time) {
        REQUIRE(pool.Share(MiB, outer, counts));
    }
    REQUIRE_FALSE(second);
    REQUIRE(runs.load() == 0);
}

TEST_CASE("CopyAwake: ends while its helpers sleep and while they look", "[video_core]") {
    for (int time = 0; time < 50; ++time) {
        auto pool = std::make_unique<Pool>(3);
        if (time % 2 == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        pool.reset();
    }
    SUCCEED();
}

TEST_CASE("CopyAwake: the counters of the log line", "[video_core]") {
    using CopyAwake::Counts;
    STATIC_REQUIRE(Counts::SizeOf(1) == 0);
    STATIC_REQUIRE(Counts::SizeOf(64 * KiB - 1) == 0);
    STATIC_REQUIRE(Counts::SizeOf(64 * KiB) == 1);
    STATIC_REQUIRE(Counts::SizeOf(256 * KiB) == 2);
    STATIC_REQUIRE(Counts::SizeOf(MiB) == 3);
    STATIC_REQUIRE(Counts::SizeOf(4 * MiB) == 4);
    STATIC_REQUIRE(Counts::SizeOf(1024 * MiB) == 4);
    Counts counts{};
    counts.Note(100, 10, false);
    counts.EndFrame();
    counts.Note(128 * KiB, 500, true);
    counts.Note(200, 20, false);
    counts.EndFrame();
    counts.Note(300, 30, false);
    counts.EndFrame();
    REQUIRE(counts.sizes[0].uploads == 3);
    REQUIRE(counts.sizes[1].shared == 1);
    REQUIRE(counts.worst.uploads == 2);
    REQUIRE(counts.worst.bytes == 128 * KiB + 200);
    REQUIRE(counts.worst.ns == 520);
    REQUIRE(counts.frame.uploads == 0);
}

/// Not run by itself: tests.exe "[copy-awake-speed]". 360 uploads of 113 KiB (the first turn's
/// longest frame, 40 MiB), 30 us apart, from memory the caches do not hold into ordinary memory.
/// The card's staging memory is write-combined: that is not in it.
TEST_CASE("CopyAwake: how fast", "[.][copy-awake-speed]") {
    constexpr size_t Upload = 113 * KiB;
    constexpr size_t Uploads = 360;
    const std::vector<u8> input = Noise(Upload * Uploads * 6);
    std::vector<u8> output(Upload * Uploads);
    size_t part = 0;
    for (int round = 0; round < 5; ++round) {
        for (const u32 threads : {1U, 2U, 3U, 4U}) {
            Pool pool{threads - 1};
            CopyAwake::Counts counts{};
            u64 took = 0;
            for (size_t i = 0; i < Uploads; ++i) {
                const u8* const from = input.data() + (part * Uploads + i) * Upload;
                u8* const to = output.data() + i * Upload;
                const auto work = [from, to](u64 offset, u64 size) noexcept {
                    std::memcpy(to + offset, from + offset, size);
                };
                const u64 begin = CopyAwake::NowNs();
                if (!pool.Share(Upload, work, counts)) {
                    work(0, Upload);
                }
                const u64 end = CopyAwake::NowNs();
                took += end - begin;
                while (CopyAwake::NowNs() - end < 30'000) {
                }
            }
            part = (part + 1) % 6;
            std::printf("round %d, %u threads: %.2f ms, helpers read %.0f%%, woken %llu times\n",
                        round, threads, static_cast<double>(took) / 1e6,
                        100.0 * static_cast<double>(counts.helper_bytes) / (Upload * Uploads),
                        static_cast<unsigned long long>(counts.wakes));
        }
    }
}
