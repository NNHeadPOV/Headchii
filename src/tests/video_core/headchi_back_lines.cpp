// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/common_types.h"
#include "video_core/headchi_back_lines.h"

namespace {

using namespace Headchii::BackLines;

struct ModeScope {
    explicit ModeScope(int mode) : before{Mode()} {
        SetMode(mode);
        room_wrong = g_stats.room_wrong.load();
        owner_wrong = g_stats.owner_wrong.load();
    }
    ~ModeScope() {
        SetMode(before);
    }
    [[nodiscard]] bool Clean() const {
        return g_stats.room_wrong.load() == room_wrong && g_stats.owner_wrong.load() == owner_wrong;
    }
    int before;
    u64 room_wrong;
    u64 owner_wrong;
};

/// The hand-over in small, as GPUBack and the render thread do it: a byte ring published by one
/// release store, room given back by the taker, and the two wake handshakes with their fences.
struct Handover {
    static constexpr u64 Bytes = 1024;

    alignas(64) u64 write{};
    KeptCount kept_freed;
    alignas(64) std::atomic<u64> sent{};
    alignas(64) u64 read{};
    std::atomic<u64> freed{};
    alignas(64) std::atomic<u32> taker_wake{};
    std::atomic<bool> taker_sleeps{};
    alignas(64) std::atomic<u32> maker_wake{};
    std::atomic<bool> maker_waits{};
    std::unique_ptr<u64[]> ring = std::make_unique<u64[]>(Bytes / sizeof(u64));

    static void Wait(std::atomic<bool>& flag, std::atomic<u32>& word, auto&& ready) {
        for (u32 spins = 0; !ready(); ++spins) {
            if (spins < 64) {
                continue;
            }
            flag.store(true, std::memory_order_seq_cst);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const u32 seen = word.load(std::memory_order_seq_cst);
            if (!ready()) {
                word.wait(seen, std::memory_order_seq_cst);
            }
            flag.store(false, std::memory_order_relaxed);
        }
    }
    static void Wake(std::atomic<bool>& flag, std::atomic<u32>& word) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (flag.load(std::memory_order_seq_cst)) {
            word.fetch_add(1, std::memory_order_seq_cst);
            word.notify_one();
        }
    }

    void Push(u64 first, u64 words) {
        const u64 bytes = words * sizeof(u64);
        Wait(maker_waits, maker_wake, [&] {
            return kept_freed.Test([&](u64 count) { return write + bytes - count <= Bytes; },
                                   [&] { return freed.load(std::memory_order_acquire); });
        });
        for (u64 i = 0; i < words; ++i) {
            ring[(write / sizeof(u64) + i) % (Bytes / sizeof(u64))] = i == 0 ? words : first + i;
        }
        write += bytes;
        sent.store(write, std::memory_order_release);
        Wake(taker_sleeps, taker_wake);
    }
    /// The packet's words, checked against `first`; 0 on a wrong one.
    u64 Take(u64 first) {
        Wait(taker_sleeps, taker_wake,
             [&] { return sent.load(std::memory_order_acquire) != read; });
        const u64 at = read / sizeof(u64);
        const u64 words = ring[at % (Bytes / sizeof(u64))];
        for (u64 i = 1; i < words; ++i) {
            if (ring[(at + i) % (Bytes / sizeof(u64))] != first + i) {
                return 0;
            }
        }
        read += words * sizeof(u64);
        freed.store(read, std::memory_order_release);
        Wake(maker_waits, maker_wake);
        return words;
    }
};

u64 WordsOf(u64 packet) {
    return 1 + (packet * 0x9e3779b97f4a7c15ULL >> 58);
}

} // namespace

TEST_CASE("Back lines: two threads hand packets over without loss or a lost wake",
          "[video_core]") {
    const int mode = GENERATE(0, 1, 2);
    CAPTURE(mode);
    const ModeScope scope{mode};
    constexpr u64 Packets = 1'000'000;
    const auto ring = std::make_unique<Handover>();
    u64 wrong = 0;
    std::thread taker{[&] {
        for (u64 packet = 0; packet < Packets; ++packet) {
            wrong += ring->Take(packet << 8) != WordsOf(packet);
            if (packet % 50'000 == 0) {
                std::this_thread::yield();
            }
        }
    }};
    for (u64 packet = 0; packet < Packets; ++packet) {
        ring->Push(packet << 8, WordsOf(packet));
    }
    taker.join();
    REQUIRE(wrong == 0);
    REQUIRE(ring->read == ring->write);
    REQUIRE(scope.Clean());
}

TEST_CASE("Back lines: a kept count answers like the real one, later at most", "[video_core]") {
    const ModeScope scope{On};
    KeptCount kept;
    u64 real = 0;
    u64 loads = 0;
    const auto test = [&](u64 need) {
        return kept.Test([&](u64 count) { return count >= need; },
                         [&] {
                             ++loads;
                             return real;
                         });
    };
    REQUIRE(test(0));
    REQUIRE(loads == 0);
    REQUIRE_FALSE(test(1)); // asks the real one before it refuses
    REQUIRE(loads == 1);
    real = 5;
    REQUIRE(test(5));
    REQUIRE(loads == 2);
    REQUIRE(test(4));
    REQUIRE(loads == 2);
    kept.Reset();
    REQUIRE(test(4));
    REQUIRE(loads == 3);
}

TEST_CASE("Back lines: the check mode finds a count that shrank", "[video_core]") {
    const ModeScope scope{Check};
    KeptCount kept;
    u64 real = 5;
    const auto test = [&](u64 need) {
        return kept.Test([&](u64 count) { return count >= need; }, [&] { return real; });
    };
    REQUIRE(test(5));
    real = 1;
    REQUIRE_FALSE(test(5)); // the real answer is the one given
    REQUIRE_FALSE(scope.Clean());
}

TEST_CASE("Back lines: an owner is found, and only an owner", "[video_core]") {
    const int mode = GENERATE(0, 1, 2);
    CAPTURE(mode);
    const ModeScope scope{mode};
    alignas(64) std::atomic<std::uintptr_t> owner{0};
    std::atomic<u64> wrong{0};
    std::atomic<u64> claims{0};
    u64 guarded = 0; // written by the owner only
    const auto run = [&] {
        thread_local ThreadMark mark;
        const std::uintptr_t me = NameOf(mark);
        for (u64 i = 0; i < 500'000; ++i) {
            wrong += Owns(owner, me);
            std::uintptr_t expected = 0;
            if (!owner.compare_exchange_strong(expected, me, std::memory_order_acquire)) {
                continue;
            }
            NoteMayOwn(me, true);
            wrong += !Owns(owner, me);
            ++guarded;
            claims.fetch_add(1, std::memory_order_relaxed);
            owner.store(0, std::memory_order_release);
            NoteMayOwn(me, false);
        }
    };
    std::thread other{run};
    run();
    other.join();
    REQUIRE(wrong.load() == 0);
    REQUIRE(guarded == claims.load());
    REQUIRE(scope.Clean());
}

TEST_CASE("Back lines: a borrowed name is the same owner", "[video_core]") {
    // The thread that serves another acts under its name while that one waits.
    const ModeScope scope{Check};
    ThreadMark mark;
    std::atomic<std::uintptr_t> owner{0};
    std::thread server{[&] {
        owner.store(NameOf(mark), std::memory_order_relaxed);
        NoteMayOwn(NameOf(mark), true);
    }};
    server.join();
    REQUIRE(Owns(owner, NameOf(mark)));
    SetMode(On);
    REQUIRE(Owns(owner, NameOf(mark)));
    REQUIRE(scope.Clean());
}
