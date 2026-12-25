// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_DELAY_BACK_NS (boot, default 0 = off): slows GPUBack down, and only GPUBack, to measure
// how many milliseconds the frame grows per millisecond added there.
//
// Every draw and every dispatch GPUBack fills and pushes itself owes n nanoseconds. The debt is
// paid in busy waits of at least 2 microseconds, between the fill and the push, after the fill gave
// the buffer cache's lock back: many short waits spread over the frame, few enough that reading the
// clock costs little. A lent draw or dispatch owes nothing.
//
// Why not FRITCHII_DELAY_DISPATCH_US or FRITCHII_DELAY_DRAW_US: they wait at the top of
// DispatchCompute and Draw. With the render thread on, GPUBack passes there, and GPURender passes
// there again when it plays the packet: one wait on each thread, in one sum. Here the caller says
// which thread it is. Another thread never waits and is counted; the line must show 0.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#endif

#include "common/common_types.h"
#include "common/logging.h"

namespace Headchii::BackDelay {

inline constexpr u64 MinWaitNs = 2'000;
inline constexpr u64 ReportNs = 5'000'000'000;
inline constexpr u32 MaxNs = 5'000;

/// A whole number from 1 to MaxNs. Anything else is off.
[[nodiscard]] inline u32 Parse(const char* value) noexcept {
    if (value == nullptr || *value == '\0') {
        return 0;
    }
    u32 ns = 0;
    for (; *value != '\0'; ++value) {
        if (*value < '0' || *value > '9') {
            return 0;
        }
        ns = ns * 10 + static_cast<u32>(*value - '0');
        if (ns > MaxNs) {
            return 0;
        }
    }
    return ns;
}

namespace Detail {
inline std::atomic<u32> g_word{0}; ///< Ns() + 1; 0 until the first use

inline void Pause() noexcept {
#if defined(_MSC_VER) && defined(_M_X64)
    _mm_pause();
#elif defined(__x86_64__)
    __builtin_ia32_pause();
#else
    std::this_thread::yield();
#endif
}
} // namespace Detail

[[nodiscard]] inline u32 Ns() noexcept {
    u32 word = Detail::g_word.load(std::memory_order_relaxed);
    if (word == 0) [[unlikely]] {
        word = Parse(std::getenv("HEADCHI_DELAY_BACK_NS")) + 1;
        Detail::g_word.store(word, std::memory_order_relaxed);
    }
    return word - 1;
}

struct Totals {
    u64 draws{};
    u64 dispatches{};
    u64 asked_ns{};  ///< the debt paid
    u64 waited_ns{}; ///< the time the waits really took
    u64 waits{};
    u64 longest_ns{};
};

/// The debt and its waits. One thread only (GPUBack); `now` returns nanoseconds.
class Meter {
public:
    /// True when it waited: Last() is the time then.
    template <typename Now>
    bool Unit(bool dispatch, u32 ns, Now&& now) {
        ++(dispatch ? totals.dispatches : totals.draws);
        owed += ns;
        if (owed < MinWaitNs) {
            return false;
        }
        const u64 begin = now();
        u64 at = begin;
        while (at - begin < owed) {
            Detail::Pause();
            at = now();
        }
        totals.asked_ns += owed;
        totals.waited_ns += at - begin;
        totals.longest_ns = (std::max)(totals.longest_ns, at - begin);
        ++totals.waits;
        owed = 0;
        last = at;
        return true;
    }
    [[nodiscard]] u64 Last() const noexcept {
        return last;
    }
    [[nodiscard]] u64 Owed() const noexcept {
        return owed;
    }
    /// The totals since the last Take.
    [[nodiscard]] Totals Take() noexcept {
        const Totals out = totals;
        totals = {};
        return out;
    }

private:
    Totals totals{};
    u64 owed{};
    u64 last{};
};

[[nodiscard]] inline std::string Describe(const Totals& t, u32 ns, double seconds, u64 elsewhere) {
    const auto rate = [seconds](u64 value) { return static_cast<double>(value) / seconds; };
    char text[384];
    std::snprintf(text, sizeof(text),
                  "Back delay (HEADCHI_DELAY_BACK_NS=%u) %.1f s: draws %.0f/s, dispatches %.0f/s, "
                  "asked %.3f ms/s, waited %.3f ms/s on GPUBack in %.0f waits/s, longest %.1f us; "
                  "calls on another thread %llu (none waited, must be 0)",
                  ns, seconds, rate(t.draws), rate(t.dispatches), rate(t.asked_ns) / 1e6,
                  rate(t.waited_ns) / 1e6, rate(t.waits), static_cast<double>(t.longest_ns) / 1e3,
                  static_cast<unsigned long long>(elsewhere));
    return text;
}

inline Meter g_meter;                   ///< GPUBack only
inline u64 g_since{};                   ///< GPUBack only: the last line
inline std::atomic<u64> g_elsewhere{0}; ///< calls on other threads, since the start

/// After GPUBack filled a draw or a dispatch and before it pushes it. `on_back` is
/// OneFollower::OnEngineThread(). Off: one load and a branch.
inline void Unit(bool dispatch, bool on_back) {
    const u32 ns = Ns();
    if (ns == 0) [[likely]] {
        return;
    }
    if (!on_back) [[unlikely]] {
        g_elsewhere.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto now = [] {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
    };
    if (!g_meter.Unit(dispatch, ns, now)) {
        return;
    }
    const u64 at = g_meter.Last();
    if (g_since == 0) [[unlikely]] {
        g_since = at;
        (void)g_meter.Take();
        return;
    }
    if (at - g_since < ReportNs) [[likely]] {
        return;
    }
    const double seconds = static_cast<double>(at - g_since) / 1e9;
    g_since = at;
    LOG_INFO(HW_GPU, "{}",
             Describe(g_meter.Take(), ns, seconds, g_elsewhere.load(std::memory_order_relaxed)));
}

} // namespace Headchii::BackDelay
