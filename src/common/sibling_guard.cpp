// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include "common/cpu_features.h"
#include "common/logging.h"
#include "common/sibling_guard.h"

#if defined(_WIN32) && defined(ARCHITECTURE_x86_64)
#include <windows.h>
#include <immintrin.h>
#include <intrin.h>
#include "common/error.h"
#define HEADCHI_SIBLING_GUARD_SUPPORTED 1
#endif

namespace Common::SiblingGuard {

namespace {

#ifdef HEADCHI_SIBLING_GUARD_SUPPORTED
/// One TPAUSE's deadline. Short, so an OS limit on the wait (IA32_UMWAIT_CONTROL) or a wake by
/// an interrupt costs little; long enough that the wake-ups stay rare next to the GPU thread's work.
constexpr auto WaitSlice = std::chrono::microseconds{100};
/// How often the guard steps aside (Sleep(0)) for a ready thread of equal priority.
constexpr auto StepAsidePeriod = std::chrono::milliseconds{1};
/// Time away from the waits above this counts as pushed off (or, in Sleep(0), stepped aside).
constexpr auto AwaySlack = std::chrono::microseconds{50};
/// Each guard's line.
constexpr auto LogPeriod = std::chrono::seconds{10};

struct Guard {
    u32 processor{};
    const char* role{};
    std::jthread thread;
};

struct State {
    std::mutex mutex; ///< guards, and the guards' waits for `running`
    std::condition_variable_any changed;
    std::atomic<bool> running{};
    std::vector<std::unique_ptr<Guard>> guards; ///< Under mutex
};

State& Get() {
    // Never destroyed: a guard still blocked at exit ends with the process.
    static State* const state = new State;
    return *state;
}

u64 Ticks(std::chrono::nanoseconds time) {
    return Common::g_wall_clock.NsToTicks(time);
}

/// The calling thread's CPU time (kernel + user) in 100 ns units, as Windows counts it.
u64 ThreadCpu() {
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
        return 0;
    }
    const auto value = [](const FILETIME& time) {
        return (static_cast<u64>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    return value(kernel) + value(user);
}

void NameThread() {
    using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    if (const auto set = reinterpret_cast<SetThreadDescriptionFn>(reinterpret_cast<void*>(
            GetProcAddress(GetModuleHandleW(L"KernelBase.dll"), "SetThreadDescription")));
        set != nullptr) {
        set(GetCurrentThread(), L"SiblingGuard");
    }
}

#ifdef __clang__
__attribute__((target("waitpkg")))
#endif
void GuardLoop(std::stop_token stop, u32 processor, const char* role) {
    GROUP_AFFINITY affinity{};
    affinity.Mask = static_cast<KAFFINITY>(KAFFINITY{1} << processor);
    affinity.Group = 0;
    if (!SetThreadGroupAffinity(GetCurrentThread(), &affinity, nullptr)) {
        LOG_WARNING(Common, "Sibling guard: could not pin to logical processor {} ({} core): {}",
                    processor, role, GetLastErrorMsg());
        return;
    }
    // Normal programs (and the priority boosts Windows gives them, up to 15) cannot take the
    // processor from a time-critical thread; our own time-critical threads get it every
    // StepAsidePeriod below.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    NameThread();

    State& state = Get();
    const u64 slice = Ticks(WaitSlice);
    const u64 step_period = Ticks(StepAsidePeriod);
    const u64 slack = Ticks(AwaySlack);
    const u64 log_period = Ticks(LogPeriod);
    const double ticks_per_ms = static_cast<double>(Ticks(std::chrono::milliseconds{1}));

    struct Counters {
        u64 waited{};        ///< ticks in TPAUSE up to each deadline
        u64 waits{};
        u64 os_limit{};      ///< TPAUSEs the OS limit ended (CF set)
        u64 pushed{};        ///< times away from the waits longer than AwaySlack
        u64 pushed_ticks{};
        u64 stepped{};       ///< Sleep(0) calls that ran another thread (longer than AwaySlack)
        u64 stepped_ticks{};
        u64 paused_ticks{};  ///< blocked while the game was paused or not started
    };
    Counters counters{};
    u64 window_start = __rdtsc();
    u64 window_cpu = ThreadCpu();
    u64 previous_end = window_start;
    u64 last_step = window_start;

    while (!stop.stop_requested()) {
        if (!state.running.load(std::memory_order_acquire)) {
            const u64 blocked = __rdtsc();
            {
                std::unique_lock lock{state.mutex};
                state.changed.wait(lock, stop, [&state] {
                    return state.running.load(std::memory_order_acquire);
                });
            }
            const u64 resumed = __rdtsc();
            counters.paused_ticks += resumed - blocked;
            previous_end = last_step = resumed;
            continue;
        }
        const u64 begin = __rdtsc();
        const u64 deadline = begin + slice;
        // Control bit 0 clear: C0.2 (the slower wake, the sibling keeps more of the core). The
        // CPU uses C0.1 instead if the OS forbids C0.2 (IA32_UMWAIT_CONTROL bit 0).
        const bool by_os_limit = _tpause(0, deadline) != 0;
        const u64 end = __rdtsc();
        ++counters.waits;
        counters.os_limit += by_os_limit ? 1 : 0;
        counters.waited += (end < deadline ? end : deadline) - begin;
        // Away: before this wait (preempted between two waits) and past its deadline (an
        // interrupt, a DPC or a preemption during it).
        const u64 away = (begin - previous_end) + (end > deadline ? end - deadline : 0);
        if (away > slack) {
            ++counters.pushed;
            counters.pushed_ticks += away;
        }
        previous_end = end;
        if (end - last_step >= step_period) {
            ::Sleep(0);
            const u64 after = __rdtsc();
            if (after - end > slack) {
                ++counters.stepped;
                counters.stepped_ticks += after - end;
            }
            previous_end = last_step = after;
        }
        if (previous_end - window_start - counters.paused_ticks >= log_period) {
            const u64 cpu = ThreadCpu();
            const double window_ms = static_cast<double>(previous_end - window_start) / ticks_per_ms;
            const double paused_ms = static_cast<double>(counters.paused_ticks) / ticks_per_ms;
            const double running_s = (std::max)(window_ms - paused_ms, 1.0) / 1000.0;
            LOG_INFO(Common,
                     "Sibling guard, logical processor {} ({} core): in TPAUSE {:.0f} ms/s, "
                     "thread CPU {:.0f} ms/s, {:.0f} waits/s, ended by the OS limit {:.0f}/s; "
                     "pushed off {} times ({:.1f} ms), stepped aside {} times ({:.1f} ms) in "
                     "{:.1f} s running, {:.1f} s paused",
                     processor, role, static_cast<double>(counters.waited) / ticks_per_ms / running_s,
                     static_cast<double>(cpu - window_cpu) / 1e4 / running_s,
                     static_cast<double>(counters.waits) / running_s,
                     static_cast<double>(counters.os_limit) / running_s, counters.pushed,
                     static_cast<double>(counters.pushed_ticks) / ticks_per_ms, counters.stepped,
                     static_cast<double>(counters.stepped_ticks) / ticks_per_ms, running_s,
                     paused_ms / 1000.0);
            counters = {};
            window_cpu = cpu;
            window_start = previous_end = __rdtsc();
        }
    }
}
#endif

} // Anonymous namespace

int Mode() {
    static const int mode = [] {
        const char* const text = std::getenv("HEADCHI_SIBLING_GUARD");
        const int requested = text == nullptr ? 0 : std::atoi(text);
        if (requested <= 0) {
            return 0;
        }
        if (requested > 1) {
            LOG_INFO(Common, "HEADCHI_SIBLING_GUARD={}: off, the values are 0 and 1", requested);
            return 0;
        }
#ifdef HEADCHI_SIBLING_GUARD_SUPPORTED
        const bool waitpkg = Common::g_cpu_caps.waitpkg;
        const bool tsc = Common::g_wall_clock.IsNative();
        if (waitpkg && tsc) {
            return requested;
        }
        LOG_INFO(Common,
                 "HEADCHI_SIBLING_GUARD={}: off, needs WAITPKG (this CPU: {}) and the TSC clock "
                 "({})",
                 requested, waitpkg ? "yes" : "no", tsc ? "yes" : "no");
        return 0;
#else
        LOG_INFO(Common, "HEADCHI_SIBLING_GUARD={}: off, Windows x86-64 only", requested);
        return 0;
#endif
    }();
    return mode;
}

void Start(u32 processor, const char* role) {
#ifdef HEADCHI_SIBLING_GUARD_SUPPORTED
    if (Mode() == 0 || processor >= 64) {
        return;
    }
    State& state = Get();
    std::scoped_lock lock{state.mutex};
    for (const auto& guard : state.guards) {
        if (guard->processor == processor) {
            return;
        }
    }
    auto guard = std::make_unique<Guard>();
    guard->processor = processor;
    guard->role = role;
    guard->thread = std::jthread([processor, role](std::stop_token stop) {
        GuardLoop(std::move(stop), processor, role);
    });
    state.guards.push_back(std::move(guard));
#else
    static_cast<void>(processor);
    static_cast<void>(role);
#endif
}

void SetRunning(bool running) {
#ifdef HEADCHI_SIBLING_GUARD_SUPPORTED
    if (Mode() == 0) {
        return;
    }
    State& state = Get();
    {
        std::scoped_lock lock{state.mutex};
        state.running.store(running, std::memory_order_release);
    }
    state.changed.notify_all();
#else
    static_cast<void>(running);
#endif
}

void StopAll() {
#ifdef HEADCHI_SIBLING_GUARD_SUPPORTED
    if (Mode() == 0) {
        return;
    }
    State& state = Get();
    std::vector<std::unique_ptr<Guard>> stopping;
    {
        std::scoped_lock lock{state.mutex};
        state.running.store(false, std::memory_order_release);
        stopping.swap(state.guards);
    }
    for (auto& guard : stopping) {
        guard->thread.request_stop(); // wakes a guard blocked in `changed` too
    }
    state.changed.notify_all();
    stopping.clear(); // joins: a running guard ends within one wait slice
#endif
}

} // namespace Common::SiblingGuard
