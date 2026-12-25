// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_RING_READY: the lines of the next packets are GPUBack's before it writes them.
//
// GPUBack writes every draw into ring B (4 MiB), which the render thread reads. A lap later each
// line has to be fetched back for writing. The copy into the ring does not wait for that, but the
// next locked instruction does: the buffer cache's unlock, once a draw. With the switch the lines
// of the next packets are asked for right after a push, while GPUBack works on the next draw.
//
// A request changes no byte and no order: it is a hint to the processor. So there is no old and
// new result to compare. What can be wrong is an address outside the ring, and what can be useless
// is a request for lines the next packet does not use. 2 counts both.
//
// 0 (default): nothing. 1: ask. 2: ask and count (outside must be 0).
// HEADCHI_RING_READY_TIME=1 (test, beside any value above): 1 push in 64 is timed with a full fence
// before and after the copy into ring B. "before" is what older stores cost (uniform bytes on
// their way to the card among them), "copy" is what the ring's lines cost, the only part that
// this switch can take away.

#include <atomic>
#include <chrono>
#include <cstdlib>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

#include "common/common_types.h"
#include "common/logging.h"

namespace Headchii::RingReady {

inline constexpr int Off = 0;
inline constexpr int On = 1;
inline constexpr int Check = 2;

inline constexpr u64 LineBytes = 64;
/// How far ahead of the write position lines are asked for: about two packets (a draw is usually
/// 10 to 12 lines).
inline constexpr u64 AheadBytes = 1536;

namespace Detail {
struct alignas(64) Words {
    std::atomic<int> mode{0}; ///< Mode() + 1; 0 until the first use
    std::atomic<int> time{0}; ///< Timing() + 1
};
inline Words g_words;

[[nodiscard]] inline int Read(std::atomic<int>& word, const char* name, int highest) noexcept {
    int value = word.load(std::memory_order_relaxed);
    if (value == 0) [[unlikely]] {
        const char* const text = std::getenv(name);
        const int parsed = text != nullptr ? std::atoi(text) : 0;
        value = (parsed >= 0 && parsed <= highest ? parsed : 0) + 1;
        word.store(value, std::memory_order_relaxed);
    }
    return value - 1;
}
} // namespace Detail

/// Boot switch HEADCHI_RING_READY. Any other value than 1 and 2 is off.
[[nodiscard]] inline int Mode() noexcept {
    return Detail::Read(Detail::g_words.mode, "HEADCHI_RING_READY", Check);
}
/// Boot switch HEADCHI_RING_READY_TIME.
[[nodiscard]] inline bool Timing() noexcept {
    return Detail::Read(Detail::g_words.time, "HEADCHI_RING_READY_TIME", 1) != 0;
}
/// For the tests.
inline void SetMode(int mode) noexcept {
    Detail::g_words.mode.store(mode + 1, std::memory_order_relaxed);
}

/// Asks for a line to write it. __builtin_prefetch(p, 1) is a read request in a build for older
/// processors, hence the instruction itself (a no-op where it is not known, on every 64-bit
/// processor Windows 10 runs on).
inline void AskForWrite(const void* address) noexcept {
#if (defined(__clang__) || defined(__GNUC__)) && (defined(__x86_64__) || defined(_M_X64))
    __asm__ volatile("prefetchw %0" : : "m"(*static_cast<const char*>(address)));
#elif defined(_MSC_VER) && defined(_M_X64)
    _m_prefetchw(static_cast<const volatile void*>(address));
#elif defined(__clang__) || defined(__GNUC__)
    __builtin_prefetch(address, 1, 3);
#else
    static_cast<void>(address);
#endif
}

struct Counts {
    u64 pushes{};
    u64 asked{};   ///< lines asked for
    u64 written{}; ///< lines the packets wrote
    u64 covered{}; ///< of them, asked for before
    u64 outside{}; ///< asked for outside the ring (must be 0)
};

/// One ring's requests. Only the thread that pushes into the ring uses it. Positions are the
/// ring's own: bytes since start, never wrapped, so a packet at the ring's end needs no care.
class Window {
public:
    /// After a push: `begin` and `end` are the packet's positions, `ask(offset)` asks for the line
    /// at an offset in the ring.
    template <typename Ask>
    void Pushed(u64 begin, u64 end, u64 ahead, u64 ring_bytes, int mode, Ask&& ask) noexcept {
        // A ring that started over: what was asked for is far ahead of it.
        if (asked_to > begin + ahead + ring_bytes / 2 || asked_from > begin) [[unlikely]] {
            asked_from = asked_to = 0;
        }
        if (mode == Check) [[unlikely]] {
            Count(begin, end);
        }
        const u64 target = Up(end + ahead);
        u64 at = Down(end);
        if (asked_to > at) {
            at = asked_to;
        } else {
            asked_from = at;
        }
        for (; at < target; at += LineBytes) {
            const u64 offset = at % ring_bytes;
            if (mode == Check) [[unlikely]] {
                ++counts.asked;
                if (offset >= ring_bytes || offset + LineBytes > ring_bytes) {
                    ++counts.outside;
                    continue;
                }
            }
            ask(offset);
        }
        asked_to = at;
    }

    Counts counts{};

private:
    [[nodiscard]] static constexpr u64 Down(u64 position) noexcept {
        return position & ~(LineBytes - 1);
    }
    [[nodiscard]] static constexpr u64 Up(u64 position) noexcept {
        return Down(position + LineBytes - 1);
    }
    void Count(u64 begin, u64 end) noexcept {
        ++counts.pushes;
        for (u64 at = Down(begin); at < end; at += LineBytes) {
            ++counts.written;
            counts.covered += at >= asked_from && at < asked_to ? 1 : 0;
        }
    }

    u64 asked_from{}; ///< start of the unbroken stretch asked for
    u64 asked_to{};   ///< its end
};

/// Ring B's (there is one memory stage; a new one starts at position 0, which Pushed notices).
alignas(64) inline Window g_window;

[[nodiscard]] inline u64 Ticks() noexcept {
#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#else
    return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

/// HEADCHI_RING_READY_TIME: one push in 64, three stamps around the copy.
class Timer {
public:
    void Begin() noexcept {
        timed = (++calls & 63) == 0;
        if (timed) {
            const u64 start = Ticks();
            std::atomic_thread_fence(std::memory_order_seq_cst);
            stamp = Ticks();
            before += stamp - start;
        }
    }
    void End() noexcept {
        if (timed) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            copy += Ticks() - stamp;
            ++samples;
            timed = false;
        }
    }
    u64 before{};
    u64 copy{};
    u64 samples{};

private:
    u64 calls{};
    u64 stamp{};
    bool timed{};
};
inline Timer g_timer;

/// The lines, at most every 10 s. GPUBack, once a draw.
inline void Report() {
    const int mode = Mode();
    if (mode != Check && !Timing()) [[likely]] {
        return;
    }
    static u32 calls = 0;
    static std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    static u64 last_ticks = Ticks();
    if ((++calls & 0xFFF) != 0) [[likely]] {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds{10}) {
        return;
    }
    const double ns = std::chrono::duration<double, std::nano>(now - last).count();
    const u64 ticks = Ticks();
    const double ns_a_tick = ns / static_cast<double>(ticks - last_ticks);
    last = now;
    last_ticks = ticks;
    if (mode == Check) {
        const Counts& n = g_window.counts;
        LOG_INFO(HW_GPU,
                 "Ring ready (HEADCHI_RING_READY=2), since start: {} draws, lines asked for {}, "
                 "written {}, asked for before written {}; outside the ring (must be 0) {}",
                 n.pushes, n.asked, n.written, n.covered, n.outside);
    }
    if (Timing() && g_timer.samples != 0) {
        const double samples = static_cast<double>(g_timer.samples);
        LOG_INFO(HW_GPU,
                 "Ring ready time (HEADCHI_RING_READY={}), 10 s, {} draws timed: older stores "
                 "{:.1f} ns, the copy into ring B {:.1f} ns a draw",
                 mode, g_timer.samples, static_cast<double>(g_timer.before) * ns_a_tick / samples,
                 static_cast<double>(g_timer.copy) * ns_a_tick / samples);
        g_timer.before = g_timer.copy = g_timer.samples = 0;
    }
}

} // namespace Headchii::RingReady
