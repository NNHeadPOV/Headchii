// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_BACK_LINES: GPUBack hands its packets to the render thread without fighting it for
// cache lines.
//
// Both threads write their own fields for every packet, but many of those fields sat on the same
// 64-byte lines. Every write then had to fetch the line from the other core, and GPUBack's locked
// stores (the default of a std::atomic assignment) waited for that fetch. With the switch:
//   lines   GPUBack's fields, the render thread's fields and the fields neither writes any more
//           live on lines of their own (MemStage, the packet ring, OneFollowerDraw),
//   stores  flags and counts no thread waits on are plain stores; the packet is published by the
//           one release store the taker reads,
//   kept    GPUBack keeps the last count it read of what the render thread gave back. That count
//           only grows, so room against the kept one is room now; it reads again when short,
//   owner   a thread that never claimed the entry arena knows that without reading its owner.
// The wake handshakes keep their full fences, and no wait changes.
//
// 0: the old places, stores and reads. 1 (default): the above. 2: the new places and stores; the
// old reads are made and used, and every answer the kept ones would have given differently is
// counted (must be 0).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

#include "common/common_types.h"
#include "common/logging.h"

namespace Headchii::BackLines {

inline constexpr int Off = 0;
inline constexpr int On = 1;
inline constexpr int Check = 2;

namespace Detail {
/// Mode() + 1; 0 until the first use. Alone on its line: both threads ask for every packet.
struct alignas(64) ModeWord {
    std::atomic<int> value{0};
};
inline ModeWord g_mode;
} // namespace Detail

/// Boot switch HEADCHI_BACK_LINES. Any other value than 1 and 2 is off.
[[nodiscard]] inline int Mode() noexcept {
    int word = Detail::g_mode.value.load(std::memory_order_relaxed);
    if (word == 0) [[unlikely]] {
        const char* const value = std::getenv("HEADCHI_BACK_LINES");
        const int parsed = value != nullptr ? std::atoi(value) : Off;
        word = (parsed == On || parsed == Check ? parsed : Off) + 1;
        Detail::g_mode.value.store(word, std::memory_order_relaxed);
    }
    return word - 1;
}

/// For the tests. The lines are chosen when an object is made.
inline void SetMode(int mode) noexcept {
    Detail::g_mode.value.store(mode + 1, std::memory_order_relaxed);
}

/// Since start. Plain counts, written by the thread that asks.
struct alignas(64) Stats {
    std::atomic<u64> room_reads{}; ///< kept count too old: the real one was read
    std::atomic<u64> room_wrong{};             ///< Check: kept said room, the real one did not
    std::atomic<u64> owner_wrong{};            ///< Check: "never claimed", yet the owner
};
inline Stats g_stats;

/// A flag or count that no thread waits on: a plain store with the switch, else the old one.
template <typename T>
inline void Store(std::atomic<T>& target, T value) noexcept {
    if (Mode() != Off) {
        target.store(value, std::memory_order_release);
    } else {
        target.store(value, std::memory_order_seq_cst);
    }
}

/// The writer's kept copy of a count that only its reader raises. A copy is never above the real
/// count, so what fits against it fits.
class KeptCount {
public:
    /// `fits(count)`: must hold for every larger count once it holds for one. `load`: the count.
    template <typename Fits, typename Load>
    [[nodiscard]] bool Test(Fits&& fits, Load&& load) noexcept {
        const int mode = Mode();
        if (mode == Off) {
            return fits(load());
        }
        const bool kept_fits = fits(kept.load(std::memory_order_relaxed));
        if (kept_fits && mode == On) {
            return true;
        }
        const u64 now = load();
        kept.store(now, std::memory_order_relaxed);
        g_stats.room_reads.store(g_stats.room_reads.load(std::memory_order_relaxed) + 1,
                                 std::memory_order_relaxed);
        const bool real = fits(now);
        if (kept_fits && !real) [[unlikely]] {
            g_stats.room_wrong.fetch_add(1, std::memory_order_relaxed);
        }
        return real;
    }

    void Reset() noexcept {
        kept.store(0, std::memory_order_relaxed);
    }

private:
    std::atomic<u64> kept{0};
};

/// One a thread. Its address names the thread as an owner; `may_own` is false only while no owner
/// word can hold that name. Written by whoever acts under the name (one thread at a time).
struct ThreadMark {
    std::atomic<bool> may_own{false};
};

[[nodiscard]] inline std::uintptr_t NameOf(const ThreadMark& mark) noexcept {
    return reinterpret_cast<std::uintptr_t>(&mark);
}
inline void NoteMayOwn(std::uintptr_t name, bool may_own) noexcept {
    reinterpret_cast<ThreadMark*>(name)->may_own.store(may_own, std::memory_order_relaxed);
}

/// Whether `owner` holds `name`, asked by the thread that acts under it.
[[nodiscard]] inline bool Owns(const std::atomic<std::uintptr_t>& owner,
                               std::uintptr_t name) noexcept {
    const int mode = Mode();
    if (mode == Off) {
        return owner.load(std::memory_order_relaxed) == name;
    }
    const bool may_own =
        reinterpret_cast<const ThreadMark*>(name)->may_own.load(std::memory_order_relaxed);
    if (!may_own && mode == On) {
        return false;
    }
    const bool owns = owner.load(std::memory_order_relaxed) == name;
    if (owns && !may_own) [[unlikely]] {
        g_stats.owner_wrong.fetch_add(1, std::memory_order_relaxed);
    }
    return owns;
}

/// The totals, at most every 10 s. GPUBack, once a packet.
inline void Report() {
    if (Mode() == Off) {
        return;
    }
    static u32 calls = 0;
    static std::chrono::steady_clock::time_point last{};
    if ((++calls & 0xFFF) != 0) [[likely]] {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds{10}) {
        return;
    }
    last = now;
    LOG_INFO(HW_GPU,
             "Back lines (HEADCHI_BACK_LINES={}), since start: {} packets, given-back counts read "
             "{} times; differences (must be 0): room {}, owner {}",
             Mode(), calls, g_stats.room_reads.load(std::memory_order_relaxed),
             g_stats.room_wrong.load(std::memory_order_relaxed),
             g_stats.owner_wrong.load(std::memory_order_relaxed));
}

} // namespace Headchii::BackLines
