// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <boost/container/small_vector.hpp>
#include <cstdlib>
#include <mutex>
#include <string>
#include <tuple>
#include "common/cpu_features.h"
#include "common/cpu_features.h"

#ifdef _WIN32
#include "common/windows/timer_resolution.h"
#endif

#include "common/logging.h"
#include "common/nx2_hitch.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#if defined(ARCHITECTURE_x86_64)
#include <immintrin.h>
#include "common/x64/rdtsc.h"
#endif
#include "core/core_timing.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/k_sched_trace.h"
#include "core/hle/kernel/nx2_thread_stats.h"
#include "video_core/nx2_debug_control.h"

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

namespace Core::Timing {

namespace {

/// EDEN_NX2_EXP75 (live, us, 0 = off; fable52_answer_pipeline section 3): the timer thread spins
/// the last this-many us before a precise event (the kernel's hardware timer: guest sleeps and
/// timeouts) instead of waking on the OS timer's 0.5 ms tick.
s64 TimerSpinNs() {
    return s64{VideoCore::Nx2Debug::Experiment(75)} * 1000;
}

/// HEADCHI_TIMER_FIX=1 (boot switch, default off): closes the EXP75 missed-reschedule race
/// where wake_count was sampled after Advance() released basic_lock, allowing an earlier deadline
/// inserted in the gap to be ignored until the stale *next_time expires (up to EXP75 us late).
bool TimerFixEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("HEADCHI_TIMER_FIX");
        const bool on = value != nullptr && value[0] != '\0' && value[0] != '0';
        if (on) {
            LOG_INFO(Core_Timing, "HEADCHI_TIMER_FIX=1: snapshot schedule_seq/wake_count inside "
                                  "Advance() under basic_lock for EXP75 spins");
        }
        return on;
    }();
    return enabled;
}

// This marker belongs to a single HostTiming jthread. The thread's
// lifetime ends before Reset can replace it. Never inspect a live jthread.
struct SelfWakeState {
    const CoreTiming* owner{};
    const EventType* firing{};
    u64 mode{};
    u64 pending{}, checked{}, passes{}, mismatches{};
};
thread_local SelfWakeState self_wake;

int SelfWakeMode() {
    static const int mode = [] {
        const char* value = std::getenv("HEADCHI_TIMER_SELF_WAKE");
        return value && (value[0] == '1' || value[0] == '2') && value[1] == '\0'
                   ? value[0] - '0'
                   : 0;
    }();
    return mode;
}

bool IsSelfRearm(const CoreTiming* timing, const EventType* type) {
    if (self_wake.owner != timing || !type || self_wake.firing != type) {
        return false;
    }
    if (self_wake.mode == 2) {
        ++self_wake.pending;
    }
    return true;
}

// Only the HostTiming thread uses this switch. Keep TimerFix's ordinary
// spin for the final microsecond and whenever hardware waits are unavailable.
int TimerWaitMode() {
    static const int mode = [] {
        const char* value = std::getenv("HEADCHI_TIMER_WAITPKG");
        if (!value || (value[0] != '1' && value[0] != '2') || value[1] != '\0') {
            return 0;
        }
#if defined(ARCHITECTURE_x86_64)
        if (TimerFixEnabled() && Common::g_cpu_caps.waitpkg && Common::g_wall_clock.IsNative()) {
            LOG_INFO(Core_Timing, "HEADCHI_TIMER_WAITPKG={} (1 live, 2 shadow)", value[0]);
            return value[0] - '0';
        }
#endif
        LOG_INFO(Core_Timing, "HEADCHI_TIMER_WAITPKG inactive (TimerFix, WAITPKG and native TSC required)");
        return 0;
    }();
    return mode;
}

#if defined(ARCHITECTURE_x86_64)
#if defined(__clang__)
__attribute__((target("waitpkg")))
#endif
void WaitBeforeTimerSpin(int mode, s64 due, std::atomic<u32>& sequence, u32 expected_seq,
                         const std::atomic<u32>& wake, u32 expected_wake,
                         const std::atomic<bool>& paused, const std::stop_token& stop) {
    constexpr s64 tail = 1'000;
    constexpr s64 quantum = 4'000;
    while (true) {
        // Sample the TSC first so setup cost cannot extend the requested wait.
        const u64 start = Common::X64::FencedRDTSC();
        const s64 now = Common::g_wall_clock.GetTimeNS().count();
        if (now >= due || due - now <= tail) {
            return;
        }
        const s64 slice = (std::min)(quantum, due - now - tail);
        const u64 ticks = Common::g_wall_clock.NsToTicks(std::chrono::nanoseconds{slice});
        const u64 until = start + ticks;
        if (!ticks || until < start) {
            return;
        }
        if (mode == 2) {
            // Independent integer division, not WallClock's fractional multiply-high.
            // Truncating the fixed-point factor can lose one tick on an exact boundary.
            const u64 hz = Common::g_cpu_caps.tsc_frequency;
            const u64 by_division = static_cast<u64>(slice) * hz / 1'000'000'000;
            const bool bad = ticks > by_division || by_division - ticks > 1 ||
                             slice > 4'000 || due - now - slice < 1'000;
            static thread_local u64 checked{}, mismatches{}, planned_ns{};
            ++checked;
            mismatches += bad;
            planned_ns += static_cast<u64>(slice);
            if (checked == 1 || checked % 65536 == 0 || (bad && mismatches == 1)) {
                LOG_INFO(Core_Timing,
                         "HEADCHI_TIMER_WAITPKG checked={} planned_ns={} mismatches={}",
                         checked, planned_ns, mismatches);
            }
            return;
        }
        // All insertions publish sequence under basic_lock before Wake(). Monitor
        // that word directly, then close the publication-before-monitor gap.
        _umonitor(std::addressof(sequence));
        if (sequence.load(std::memory_order_acquire) != expected_seq ||
            wake.load(std::memory_order_acquire) != expected_wake ||
            paused.load(std::memory_order_acquire) || stop.stop_requested()) {
            return;
        }
        if (Common::X64::FencedRDTSC() < until) {
            _umwait(1, until);
        }
        // A wake-only notification may be on another cache line. Recheck
        // everything after at most one bounded requested interval.
        if (sequence.load(std::memory_order_acquire) != expected_seq ||
            wake.load(std::memory_order_acquire) != expected_wake ||
            paused.load(std::memory_order_acquire) || stop.stop_requested()) {
            return;
        }
    }
}
#endif

void SpinPause() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

/// FRITCHII_HOSTTIMING_SPIN_BUDGET (live, percent of the timer thread's time, 0 = no limit, as
/// before): EXP75's spins are paid from a budget that grows by this share of the time that passes,
/// holding at most SpinBurstNs. With less left than EXP75's window, the thread spins only what the
/// budget holds and sleeps on the OS timer before that. Guest sleeps of a few hundred us back to
/// back (OoT's present poll sleeps 250 us at a time while it waits for a frame) otherwise keep a
/// whole core spinning: 2.3 s of CPU in a 2.5 s Castle Town load freeze. Idea from
/// zortos293/Lichii #1733 (a fifth of the thread's time, 2 ms of burst).
int SpinBudgetPercent() {
    return VideoCore::Nx2Debug::SwitchValue(VideoCore::Nx2Debug::g_hosttiming_spin_budget,
                                            "FRITCHII_HOSTTIMING_SPIN_BUDGET");
}
constexpr s64 SpinBurstNs = 2'000'000;

/// FRITCHII_HOSTTIMING_PRIORITY (live, default 0 = highest, as before): 1 = the timer thread runs
/// time critical, the priority of the guest cores and the GPU threads. At highest it is one step
/// below them and below DWM and audio threads: in market windows where other processes took 2.5+
/// CPUs, 400-900 timer callbacks every 10 s ran 1 ms or more late (guest sleeps, timeouts and the
/// syncpoint polls the game's GPU waits are answered by) and single callbacks took 4-9 ms of wall
/// time, most likely the thread off the CPU. Only the thread's OS priority changes.
/// FRITCHII_HOSTTIMING_OFF_GPU (live, default 0; helper DE). Where the timer thread spins.
/// 0 (as before): BackgroundWorkCpuMask at the first spin after any GPU thread pinned, never
/// again; the GPU threads pin one after another at boot, so a spin between the front's pin and
/// the back's left HostTiming allowed onto the back's core (b37 census: HostTiming 295-496 ms/s
/// allowed on 0x30, the busiest thread that could share E's core). 1: every processor but the
/// physical cores of the pinned GPU threads (front, back, R; both hardware threads), placed
/// again whenever another GPU thread pins; refused on small CPUs (Common::HostTimingOffGpuMask).
/// Back to 0 restores the placement 0 made. Each placement is logged with where the thread is.
void PlaceTimerSpin() {
    static bool placed = false;          // mode 0's own placement
    static u64 placed_mask = 0;          // what mode 0 set (0: none yet)
    static int applied_mode = 0;         // the mode the thread's mask follows
    static u32 applied_generation = ~0U; // mode 1: the pinned set it was placed for
    const int mode = VideoCore::Nx2Debug::SwitchValue(VideoCore::Nx2Debug::g_hosttiming_off_gpu,
                                                      "FRITCHII_HOSTTIMING_OFF_GPU") != 0
                         ? 1
                         : 0;
    const auto log_place = [](const char* why, u64 mask, u64 gpu) {
        const int processor = Common::CurrentProcessorNumber();
        LOG_INFO(Core_Timing,
                 "HostTiming placed ({}): mask {:#x}, GPU threads' cores {:#x}, running on "
                 "processor {}",
                 why, mask, gpu, processor);
    };
    if (mode == 0) {
        if (applied_mode != 0) {
            // Back from 1: the placement mode 0 had (or every processor if it had none).
            if (!Common::SetCurrentThreadCpuMask(placed_mask)) {
                return;
            }
            applied_mode = 0;
            log_place("FRITCHII_HOSTTIMING_OFF_GPU=0", placed_mask, 0);
        }
        if (!placed) {
            // Off the GPU threads' cores, once they are pinned.
            if (const u64 mask = Common::BackgroundWorkCpuMask(); mask != 0) {
                if (!Common::SetCurrentThreadCpuMask(mask)) {
                    return;
                }
                placed = true;
                placed_mask = mask;
                log_place("first spin after a GPU pin", mask, 0);
            }
        }
        return;
    }
    const u32 generation = Common::PinGeneration();
    if (applied_mode == 1 && generation == applied_generation) [[likely]] {
        return;
    }
    u64 gpu_cores = 0;
    const u64 mask = Common::HostTimingOffGpuMask(gpu_cores);
    applied_generation = generation;
    if (mask == 0) {
        // Nothing pinned yet (looked at again at the next pin) or refused on this CPU.
        applied_mode = 1;
        return;
    }
    if (!Common::SetCurrentThreadCpuMask(mask)) {
        return;
    }
    applied_mode = 1;
    log_place("FRITCHII_HOSTTIMING_OFF_GPU=1", mask, gpu_cores);
}

int TimerPriorityMode() {
    return VideoCore::Nx2Debug::SwitchValue(VideoCore::Nx2Debug::g_hosttiming_priority,
                                            "FRITCHII_HOSTTIMING_PRIORITY");
}

/// On the timer thread: applies FRITCHII_HOSTTIMING_PRIORITY when it changed. Off: one relaxed
/// load and a compare per pass.
void ApplyTimerPriority() {
    static thread_local int applied = 0; // The thread starts at highest (Initialize)
    const int wanted = TimerPriorityMode();
    if (wanted == applied) [[likely]] {
        return;
    }
    Common::SetCurrentThreadPriority(wanted == 1 ? Common::ThreadPriority::Critical
                                                 : Common::ThreadPriority::VeryHigh);
    LOG_INFO(Core_Timing, "HostTiming priority (FRITCHII_HOSTTIMING_PRIORITY={}): {}", wanted,
             wanted == 1 ? "time critical" : "highest");
    applied = wanted;
}

/// What the timer thread did, logged every 10 s from it ("HostTiming in 10 s"). The spins and the
/// callbacks of 1 ms or more also go to the hitch line, so a hitch where HostTiming is busy says
/// which of the two it was. Thread local: Advance also runs on the CPU thread in single core mode.
struct TimerStats {
    s64 window_start{};
    u64 waits{};          ///< OS waits (the high resolution timer or the event)
    u64 spins{};          ///< EXP75 spins
    s64 spin_ns{};        ///< time in them
    s64 longest_spin{};   ///< the longest one
    u64 budget_cuts{};    ///< spins the budget shortened or turned into an OS wait
    u64 events{};         ///< callbacks run
    s64 callback_ns{};    ///< time in them
    s64 longest_callback{};
    std::string longest_callback_name;
    u64 slow_callbacks{}; ///< callbacks of 1 ms or more
    u64 most_in_pass{};   ///< the most callbacks one Advance ran (a catch-up after a delay)
    u64 late_1ms{};       ///< callbacks that ran 1 ms or more after their time
    s64 worst_late{};
    std::string worst_late_name;
    u64 timer_fix_would_have_missed{}; ///< HEADCHI_TIMER_FIX: earlier events the stock scheduler would miss
    u64 timer_fix_rechecks{};          ///< HEADCHI_TIMER_FIX: pre-spin queue-change rechecks
};
thread_local TimerStats t_timer_stats;

void NoteCallback(const EventType& type, s64 began, s64 ended, s64 late) {
    TimerStats& s = t_timer_stats;
    const s64 took = ended - began;
    ++s.events;
    s.callback_ns += took;
    if (took > s.longest_callback) {
        s.longest_callback = took;
        s.longest_callback_name = type.name;
    }
    if (took >= 1'000'000) {
        ++s.slow_callbacks;
        Common::Nx2Hitch::Add(Common::Nx2Hitch::Cause::SlowTimerEvent, static_cast<u64>(took));
    }
    if (late >= 1'000'000) {
        ++s.late_1ms;
        if (late > s.worst_late) {
            s.worst_late = late;
            s.worst_late_name = type.name;
        }
    }
}

void NoteSpin(s64 ns) {
    TimerStats& s = t_timer_stats;
    ++s.spins;
    s.spin_ns += ns;
    s.longest_spin = (std::max)(s.longest_spin, ns);
    Common::Nx2Hitch::Add(Common::Nx2Hitch::Cause::TimerSpin, static_cast<u64>((std::max)(ns, s64{0})));
}

void MaybeLogTimerStats(s64 now) {
    TimerStats& s = t_timer_stats;
    if (s.window_start == 0) {
        s.window_start = now;
        return;
    }
    if (now - s.window_start < 10'000'000'000) {
        return;
    }
    const double seconds = static_cast<double>(now - s.window_start) / 1e9;
    LOG_INFO(Core_Timing,
             "HostTiming in {:.0f} s: spun {:.1f} ms/s before guest timers ({} spins, longest {} us; "
             "EXP75={} us, FRITCHII_HOSTTIMING_SPIN_BUDGET={}%: {} cut by it); {} OS waits; {} "
             "events, callbacks {:.1f} ms/s, longest {} us ({}), {} of 1 ms or more; most in one "
             "pass {}; {} ran 1 ms or more late (worst {:.1f} ms, {}); "
             "FRITCHII_HOSTTIMING_PRIORITY={}",
             seconds, static_cast<double>(s.spin_ns) / 1e6 / seconds, s.spins,
             s.longest_spin / 1000, TimerSpinNs() / 1000, SpinBudgetPercent(), s.budget_cuts,
             s.waits, s.events, static_cast<double>(s.callback_ns) / 1e6 / seconds,
             s.longest_callback / 1000,
             s.longest_callback_name.empty() ? "none" : s.longest_callback_name.c_str(),
             s.slow_callbacks, s.most_in_pass, s.late_1ms, static_cast<double>(s.worst_late) / 1e6,
             s.worst_late_name.empty() ? "none" : s.worst_late_name.c_str(),
             TimerPriorityMode());
    Common::NoteHostTimingWindow(seconds, s.late_1ms);
    if (TimerFixEnabled()) {
        LOG_INFO(Core_Timing,
                 "HEADCHI_TIMER_FIX in {:.0f} s: {} earlier wakes caught that EXP75 would have "
                 "missed ({} pre-spin rechecks)",
                 seconds, s.timer_fix_would_have_missed, s.timer_fix_rechecks);
    }
    s = TimerStats{};
    s.window_start = now;
}

} // Anonymous namespace

constexpr s64 MAX_SLICE_LENGTH = 10000;

constexpr u32 CPU_CLOCK_BASE_MHZ = 1020;
constexpr u32 CPU_CLOCK_BOOST_MHZ = 1734;
constexpr u32 CPU_CLOCK_OVERCLOCK_MHZ = 2040;

constexpr u32 CpuClockTargetMhz(Settings::CpuClock clock) {
    switch (clock) {
    case Settings::CpuClock::Boost:
        return CPU_CLOCK_BOOST_MHZ;
    case Settings::CpuClock::Overclock:
        return CPU_CLOCK_OVERCLOCK_MHZ;
    default:
        return CPU_CLOCK_BASE_MHZ;
    }
}

std::atomic<u64> g_inline_cntpct_factor{};
static_assert(sizeof(std::atomic<u64>) == sizeof(u64) && std::atomic<u64>::is_always_lock_free);

bool InlineCntpctEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("FRITCHII_JIT_INLINE_CNTPCT");
        if (value == nullptr || value[0] == '\0' || value[0] == '0') {
            return false;
        }
#if defined(ARCHITECTURE_x86_64)
        if (!Common::g_wall_clock.IsNative()) {
            LOG_INFO(Core_Timing, "FRITCHII_JIT_INLINE_CNTPCT: off, the wall clock is not the TSC "
                                  "(counter reads stay host calls)");
            return false;
        }
        LOG_INFO(Core_Timing, "FRITCHII_JIT_INLINE_CNTPCT: guest counter reads computed in the "
                              "JIT (host call while the CPU clock is not Normal, core speed sync "
                              "or guest thread stats are on)");
        return true;
#else
        return false;
#endif
    }();
    return enabled;
}

void RefreshInlineCntpct() {
    u64 factor = 0;
#if defined(ARCHITECTURE_x86_64)
    if (InlineCntpctEnabled() &&
        CpuClockTargetMhz(Settings::values.cpu_clock.GetValue()) == CPU_CLOCK_BASE_MHZ &&
        !Settings::values.sync_core_speed.GetValue() && !Kernel::Nx2ThreadStats::g_enabled) {
        factor = Common::g_wall_clock.cntpct_rdtsc_factor.load(std::memory_order_relaxed);
    }
#endif
    g_inline_cntpct_factor.store(factor, std::memory_order_relaxed);
}

std::shared_ptr<EventType> CreateEvent(std::string name, TimedCallback&& callback) {
    return std::make_shared<EventType>(std::move(callback), std::move(name));
}

struct CoreTiming::Event {
    s64 time;
    u64 fifo_order;
    std::weak_ptr<EventType> type;
    s64 reschedule_time;
    heap_t::handle_type handle{};

    // Sort by time, unless the times are the same, in which case sort by
    // the order added to the queue
    friend bool operator>(const Event& left, const Event& right) {
        return std::tie(left.time, left.fifo_order) > std::tie(right.time, right.fifo_order);
    }

    friend bool operator<(const Event& left, const Event& right) {
        return std::tie(left.time, left.fifo_order) < std::tie(right.time, right.fifo_order);
    }
};

CoreTiming::CoreTiming() = default;
CoreTiming::~CoreTiming() {
    Reset();
#ifdef _WIN32
    Common::Windows::CloseWaitHandle(wake_handle);
#endif
}

void CoreTiming::Wake() {
    wake_count.fetch_add(1, std::memory_order_release);
    event.Set();
#ifdef _WIN32
    Common::Windows::SignalWakeEvent(wake_handle);
#endif
}

void CoreTiming::Initialize(std::function<void()>&& on_thread_init_) {
    Reset();
    on_thread_init = std::move(on_thread_init_);
    event_fifo_id = 0;
    cpu_ticks = 0;
    if (is_multicore) {
#ifdef _WIN32
        if (wake_handle == nullptr) {
            wake_handle = Common::Windows::CreateWakeEvent();
        }
#endif
        timer_thread = std::jthread([this](std::stop_token stop_token) {
            Common::SetCurrentThreadName("HostTiming");
            Common::SetCurrentThreadPriority(Common::ThreadPriority::VeryHigh);
            Common::SetCurrentThreadToPerformanceCores();
            on_thread_init();
#ifdef _WIN32
            // EDEN_HIRES_CLOCK=0 keeps the plain timed wait.
            const char* const hires_switch = std::getenv("EDEN_HIRES_CLOCK");
            void* const hires_timer = (hires_switch != nullptr && hires_switch[0] == '0')
                                          ? nullptr
                                          : Common::Windows::CreateHighResolutionTimer();
            SCOPE_EXIT {
                Common::Windows::CloseWaitHandle(hires_timer);
            };
#endif
            if (const int mode = SelfWakeMode(); mode && TimerFixEnabled()) {
                self_wake.owner = this;
                self_wake.mode = static_cast<u64>(mode);
            } else if (mode) {
                LOG_INFO(Core_Timing, "HEADCHI_TIMER_SELF_WAKE inactive without HEADCHI_TIMER_FIX");
            }
#if defined(ARCHITECTURE_x86_64)
            const int timer_wait_mode = TimerWaitMode();
#endif
            has_started = true;

            // FRITCHII_HOSTTIMING_SPIN_BUDGET: what is left to spin, and when it last grew.
            s64 spin_budget_ns = SpinBurstNs;
            s64 spin_budget_at = 0;

            // base frequency in MHz: 1ns (10^-9) = 1GHz (10^9)
            while (!stop_token.stop_requested()) {
                while (!paused && !stop_token.stop_requested()) {
                    paused_set = false;
                    ApplyTimerPriority();
                    if (auto const next_time = Advance(); next_time) {
                        const s64 now_ns = GetGlobalTimeNs().count();
                        MaybeLogTimerStats(now_ns);
                        // There are more events left in the queue, wait until the next event.
                        auto wait_time = *next_time - now_ns;
                        // EXP75: a precise event due within the spin window: spin to the next
                        // event (never later than that precise one), else wake on the OS timer
                        // that far ahead of it. A Wake (an earlier event scheduled) ends the spin.
                        if (const s64 spin_window = TimerSpinNs();
                            spin_window > 0 && wait_time > 0 &&
                            next_precise_ns != (std::numeric_limits<s64>::max)()) {
                            const s64 precise_in = next_precise_ns - now_ns;
                            s64 spin_ns = spin_window;
                            if (const int budget = SpinBudgetPercent(); budget > 0) {
                                if (spin_budget_at != 0) {
                                    spin_budget_ns = (std::min)(
                                        SpinBurstNs,
                                        spin_budget_ns + (now_ns - spin_budget_at) * budget / 100);
                                }
                                spin_budget_at = now_ns;
                                spin_ns = std::clamp<s64>(spin_budget_ns, 0, spin_window);
                                if (precise_in <= spin_window && precise_in > spin_ns) {
                                    ++t_timer_stats.budget_cuts;
                                }
                            } else {
                                spin_budget_ns = SpinBurstNs;
                                spin_budget_at = 0;
                            }
                            if (precise_in <= spin_ns) {
                                PlaceTimerSpin();
                                if (TimerFixEnabled()) {
                                    const u32 seen_now = wake_count.load(std::memory_order_acquire);
                                    const u32 seq_now =
                                        schedule_seq.load(std::memory_order_acquire);
                                    if (seq_now != advance_schedule_seq ||
                                        seen_now != advance_wake_count) {
                                        if (earliest_after_advance_ns.load(
                                                std::memory_order_acquire) < *next_time &&
                                            seen_now != advance_wake_count) {
                                            ++t_timer_stats.timer_fix_would_have_missed;
                                        }
                                        ++t_timer_stats.timer_fix_rechecks;
                                        continue;
                                    }
#if defined(ARCHITECTURE_x86_64)
                                    if (timer_wait_mode && wait_time > 1'000) {
                                        WaitBeforeTimerSpin(timer_wait_mode, *next_time, schedule_seq,
                                                            advance_schedule_seq, wake_count,
                                                            advance_wake_count, paused, stop_token);
                                    }
#endif
                                    Kernel::SchedTrace::TimerEdge("sched spin begin");
                                    s64 spun_until = now_ns;
                                    while ((spun_until = GetGlobalTimeNs().count()) < *next_time &&
                                           schedule_seq.load(std::memory_order_acquire) ==
                                               advance_schedule_seq &&
                                           wake_count.load(std::memory_order_acquire) ==
                                               advance_wake_count &&
                                           !paused && !stop_token.stop_requested()) {
                                        SpinPause();
                                    }
                                    Kernel::SchedTrace::TimerEdge("sched spin end");
                                    NoteSpin(spun_until - now_ns);
                                    spin_budget_ns -= spun_until - now_ns;
                                    continue;
                                }
                                const u32 seen = wake_count.load(std::memory_order_acquire);
                                Kernel::SchedTrace::TimerEdge("sched spin begin");
                                s64 spun_until = now_ns;
                                while ((spun_until = GetGlobalTimeNs().count()) < *next_time &&
                                       wake_count.load(std::memory_order_acquire) == seen &&
                                       !paused && !stop_token.stop_requested()) {
                                    SpinPause();
                                }
                                Kernel::SchedTrace::TimerEdge("sched spin end");
                                NoteSpin(spun_until - now_ns);
                                spin_budget_ns -= spun_until - now_ns;
                                continue;
                            }
                            wait_time = (std::min)(wait_time, precise_in - spin_ns);
                        }
                        if (wait_time > 0) {
                            ++t_timer_stats.waits;
#ifdef _WIN32
                            // A high resolution timer keeps the guest's events (vsync among them)
                            // on time even where Windows doesn't honour our timer resolution
                            // request (Windows 11: players gained ~30% fps from making it global).
                            if (!Common::Windows::WaitHighResolution(
                                    hires_timer, wake_handle, std::chrono::nanoseconds(wait_time)))
#endif
                                event.WaitFor(std::chrono::nanoseconds(wait_time));
                        }
                    } else {
                        // Queue is empty, wait until another event is scheduled and signals us to
                        // continue.
                        wait_set = true;
                        event.Wait();
                    }
                    wait_set = false;
                }
                paused_set = true;
                pause_event.Wait();
            }
        });
    }
}

void CoreTiming::ClearPendingEvents() {
    std::scoped_lock lock{advance_lock, basic_lock};
    event_queue.clear();
    if (TimerFixEnabled()) {
        schedule_seq.fetch_add(1, std::memory_order_release);
    }
    Wake();
}

void CoreTiming::Pause(bool is_paused) {
    paused = is_paused;
    pause_event.Set();

    if (!is_paused) {
        pause_end_time = GetGlobalTimeNs().count();
    }
}

void CoreTiming::SyncPause(bool is_paused) {
    if (is_paused == paused && paused_set == paused) {
        return;
    }

    Pause(is_paused);
    if (timer_thread.joinable()) {
        if (!is_paused) {
            pause_event.Set();
        }
        Wake();
        while (paused_set != is_paused)
            ;
    }

    if (!is_paused) {
        pause_end_time = GetGlobalTimeNs().count();
    }
}

bool CoreTiming::IsRunning() const {
    return !paused_set;
}

bool CoreTiming::HasPendingEvents() const {
    std::scoped_lock lock{basic_lock};
    return !(wait_set && event_queue.empty());
}

void CoreTiming::ScheduleEvent(std::chrono::nanoseconds ns_into_future,
                               const std::shared_ptr<EventType>& event_type, bool absolute_time) {
    {
        std::scoped_lock scope{basic_lock};
        const auto next_time{absolute_time ? ns_into_future : GetGlobalTimeNs() + ns_into_future};

        auto h{event_queue.emplace(Event{next_time.count(), event_fifo_id++, event_type, 0})};
        (*h).handle = h;
        if (TimerFixEnabled()) {
            const s64 t = next_time.count();
            if (t < earliest_after_advance_ns.load(std::memory_order_relaxed)) {
                earliest_after_advance_ns.store(t, std::memory_order_relaxed);
            }
            schedule_seq.fetch_add(1, std::memory_order_release);
        }
    }

    if (self_wake.owner != this || !IsSelfRearm(this, event_type.get())) {
        Wake();
    }
}

void CoreTiming::ScheduleLoopingEvent(std::chrono::nanoseconds start_time,
                                      std::chrono::nanoseconds resched_time,
                                      const std::shared_ptr<EventType>& event_type,
                                      bool absolute_time) {
    {
        std::scoped_lock scope{basic_lock};
        const auto next_time{absolute_time ? start_time : GetGlobalTimeNs() + start_time};

        auto h{event_queue.emplace(
            Event{next_time.count(), event_fifo_id++, event_type, resched_time.count()})};
        (*h).handle = h;
        if (TimerFixEnabled()) {
            const s64 t = next_time.count();
            if (t < earliest_after_advance_ns.load(std::memory_order_relaxed)) {
                earliest_after_advance_ns.store(t, std::memory_order_relaxed);
            }
            schedule_seq.fetch_add(1, std::memory_order_release);
        }
    }

    Wake();
}

// Fuse only an empty cancellation with its following absolute insertion.
// An existing timer must retain the ordinary cancel/unlock/schedule boundary.
bool CoreTiming::TryArmHardwareTimer(const std::shared_ptr<EventType>& timer, s64 deadline,
                                    bool check) {
    bool armed = false;
    bool bad = false;
    {
        std::scoped_lock<std::mutex> lock{basic_lock};
        const bool pending = std::any_of(event_queue.begin(), event_queue.end(),
                                         [&](const Event& e) {
                                             return !e.type.owner_before(timer) &&
                                                    !timer.owner_before(e.type);
                                         });
        const bool audit_fix = check && TimerFixEnabled();
        const u32 old_seq = audit_fix ? schedule_seq.load(std::memory_order_relaxed) : 0;
        const s64 old_min = audit_fix ? earliest_after_advance_ns.load(std::memory_order_relaxed) : 0;
        const auto count = event_queue.size();
        const auto sequence = timer->sequence_number;
        const auto fifo = event_fifo_id;
        auto expected = std::pair{deadline, fifo};
        if (check) {
            // Original NoWait pointer match plus an independent linear minimum.
            bool found = false;
            for (const Event& e : event_queue) {
                found |= e.type.lock().get() == timer.get();
                expected = (std::min)(expected, std::pair{e.time, e.fifo_order});
            }
            bad = found != pending;
        }
        if (!pending && !bad) {
            ++timer->sequence_number;
            auto h = event_queue.emplace(Event{deadline, event_fifo_id++, timer, 0});
            (*h).handle = h;
            if (TimerFixEnabled()) {
                if (deadline < earliest_after_advance_ns.load(std::memory_order_relaxed)) {
                    earliest_after_advance_ns.store(deadline, std::memory_order_relaxed);
                }
                schedule_seq.fetch_add(1, std::memory_order_release);
            }
            armed = true;
            if (check) {
                const auto& top = event_queue.top();
                bad = event_queue.size() != count + 1 || timer->sequence_number != sequence + 1 ||
                      event_fifo_id != fifo + 1 || (*h).time != deadline ||
                      (*h).fifo_order != fifo || (*h).type.lock().get() != timer.get() ||
                      (*h).reschedule_time != 0 || (*h).handle != h ||
                      std::pair{top.time, top.fifo_order} != expected;
                if (audit_fix) {
                    bad |= schedule_seq.load(std::memory_order_relaxed) != old_seq + 1 ||
                           earliest_after_advance_ns.load(std::memory_order_relaxed) !=
                               (std::min)(deadline, old_min);
                }
            }
        }
    }
    if (armed && !IsSelfRearm(this, timer.get())) {
        Wake();
    }
    if (check) {
        static thread_local u64 checked{}, fused{}, mismatches{};
        ++checked;
        fused += armed;
        mismatches += bad;
        if (checked == 1 || checked % 16384 == 0 || (bad && mismatches == 1)) {
            LOG_INFO(Core_Timing, "HEADCHI_TIMER_ARM checked={} fused={} mismatches={}",
                     checked, fused, mismatches);
        }
    }
    return armed;
}

// Lichii #3166 and #3239 (Zortos, therealshulgin). Keep the original
// NoWait unlock, scheduling and Wake boundaries. Do not change Event layout.
void CoreTiming::UnscheduleHardwareTimer(const std::shared_ptr<EventType>& timer) {
    static const int mode = [] {
        const char* value = std::getenv("HEADCHI_HARDWARE_CANCEL");
        return value && (value[0] == '1' || value[0] == '2') && value[1] == '\0'
                   ? value[0] - '0'
                   : 0;
    }();
    if (!mode) {
        UnscheduleEvent(timer, UnscheduleEventType::NoWait);
        return;
    }

    bool bad = false;
    size_t removed = 0;
    {
        std::scoped_lock<std::mutex> lk{basic_lock};
        // No new shared owners for unrelated events. Only KHardwareTimer holds
        // this make_shared event, with no aliasing constructor or raw re-wrap.
        boost::container::small_vector<heap_t::handle_type, 2> matches;
        for (const auto& e : event_queue) {
            if (!e.type.owner_before(timer) && !timer.owner_before(e.type) &&
                e.type.lock().get() == timer.get()) {
                matches.push_back(e.handle);
            }
        }
        if (mode == 2) {
            // Original pointer matcher, including expired entries. Compare node
            // identities before erasing, and use the baseline list on a mismatch.
            std::vector<heap_t::handle_type> expected;
            for (const auto& e : event_queue) {
                if (e.type.lock().get() == timer.get()) {
                    expected.push_back(e.handle);
                }
            }
            bad = !std::equal(matches.begin(), matches.end(), expected.begin(), expected.end());
            if (bad) {
                matches.assign(expected.begin(), expected.end());
            }
        }
        // Erasing during traversal would invalidate heap iterators.
        removed = matches.size();
        for (const auto& h : matches) {
            event_queue.erase(h);
        }
        ++timer->sequence_number;
    }
    if (mode == 2) {
        static thread_local u64 checked{}, empty{}, multiple{}, mismatches{};
        ++checked;
        empty += removed == 0;
        multiple += removed > 1;
        mismatches += bad;
        if (checked == 1 || checked % 16384 == 0 || (bad && mismatches == 1)) {
            LOG_INFO(Core_Timing, "HEADCHI_HARDWARE_CANCEL checked={} empty={} multiple={} mismatches={}",
                     checked, empty, multiple, mismatches);
        }
    }
}

void CoreTiming::UnscheduleEvent(const std::shared_ptr<EventType>& event_type,
                                 UnscheduleEventType type) {
    {
        std::scoped_lock lk{basic_lock};

        std::vector<heap_t::handle_type> to_remove;
        for (auto itr = event_queue.begin(); itr != event_queue.end(); itr++) {
            const Event& e = *itr;
            if (e.type.lock().get() == event_type.get()) {
                to_remove.push_back(itr->handle);
            }
        }

        for (auto& h : to_remove) {
            event_queue.erase(h);
        }

        event_type->sequence_number++;
    }

    // Force any in-progress events to finish
    if (type == UnscheduleEventType::Wait) {
        std::scoped_lock lk{advance_lock};
    }
}

static u64 GetNextTickCount(u64 next_ticks) {
    if (Settings::values.use_custom_cpu_ticks.GetValue()) {
        return Settings::values.cpu_ticks.GetValue();
    }
    return next_ticks;
}

void CoreTiming::AddTicks(u64 ticks_to_add) {
    const u64 ticks = GetNextTickCount(ticks_to_add);
    cpu_ticks += ticks;
    downcount -= static_cast<s64>(ticks);
}

void CoreTiming::Idle() {
    AddTicks(1000U);
}

void CoreTiming::ResetTicks() {
    downcount = MAX_SLICE_LENGTH;
}

u64 CoreTiming::GetClockTicks() const {
    u64 fres = is_multicore ? Common::g_wall_clock.GetCNTPCT() : Common::g_wall_clock.CPUTickToGuestCNTPCT(cpu_ticks);
    if (const u32 target = CpuClockTargetMhz(Settings::values.cpu_clock.GetValue());
        target != CPU_CLOCK_BASE_MHZ) {
        fres = fres * target / CPU_CLOCK_BASE_MHZ;
    }
    if (::Settings::values.sync_core_speed.GetValue()) {
        auto const ticks = f64(fres);
        auto const speed_limit = f64(Settings::SpeedLimit()) * 0.01;
        return u64(ticks / speed_limit);
    }
    return fres;
}

u64 CoreTiming::GetGPUTicks() const {
    return is_multicore
        ? Common::g_wall_clock.GetGPUTick()
        : Common::WallClock::CPUTickToGPUTick(cpu_ticks);
}

std::optional<s64> CoreTiming::Advance() {
    std::scoped_lock lock{advance_lock, basic_lock};
    global_timer = GetGlobalTimeNs().count();
    u64 run_in_pass = 0;
    SCOPE_EXIT {
        t_timer_stats.most_in_pass = (std::max)(t_timer_stats.most_in_pass, run_in_pass);
    };

    while (!event_queue.empty() && event_queue.top().time <= global_timer) {
        const Event& evt = event_queue.top();

        if (const auto event_type{evt.type.lock()}) {
            const auto evt_time = evt.time;
            const auto evt_sequence_num = event_type->sequence_number;
            ++run_in_pass;

            if (evt.reschedule_time == 0) {
                event_queue.pop();

                basic_lock.unlock();

                const s64 began = GetGlobalTimeNs().count();
                if (self_wake.owner == this && event_type->precise) {
                    // Advance still holds advance_lock, and recomputes both
                    // deadlines after the callback before this thread can wait.
                    self_wake.firing = event_type.get();
                    const auto reset_firing = SCOPE_GUARD {
                        self_wake.firing = nullptr;
                    };
                    event_type->callback(evt_time, std::chrono::nanoseconds{began - evt_time});
                } else {
                    event_type->callback(evt_time, std::chrono::nanoseconds{began - evt_time});
                }
                NoteCallback(*event_type, began, GetGlobalTimeNs().count(), began - evt_time);

                basic_lock.lock();
            } else {
                basic_lock.unlock();

                // Time spent paused is not lateness: a callback that makes up for being late (the
                // sysmix pump) would otherwise wait out the pause again after it.
                const s64 now_ns{GetGlobalTimeNs().count()};
                const s64 late_ns{now_ns - evt_time};
                const std::chrono::nanoseconds late_since_pause{
                    evt_time < pause_end_time ? (std::min)(late_ns, now_ns - pause_end_time)
                                              : late_ns};
                const auto new_schedule_time{event_type->callback(evt_time, late_since_pause)};
                NoteCallback(*event_type, now_ns, GetGlobalTimeNs().count(),
                             late_since_pause.count());

                basic_lock.lock();

                if (evt_sequence_num != event_type->sequence_number) {
                    // Heap handle is invalidated after external modification.
                    continue;
                }

                const auto next_schedule_time{new_schedule_time.has_value()
                                                  ? new_schedule_time.value().count()
                                                  : evt.reschedule_time};

                // If this event was scheduled into a pause, its time now is going to be way
                // behind. Re-set this event to continue from the end of the pause.
                auto next_time{evt.time + next_schedule_time};
                if (evt.time < pause_end_time) {
                    next_time = pause_end_time + next_schedule_time;
                }

                event_queue.update(evt.handle, Event{next_time, event_fifo_id++, evt.type,
                                                     next_schedule_time, evt.handle});
            }
        } else {
            event_queue.pop();
        }

        global_timer = GetGlobalTimeNs().count();
    }

    // The earliest precise event (the heap orders by time only; a few dozen events at most).
    next_precise_ns = (std::numeric_limits<s64>::max)();
    const bool spin_enabled = TimerSpinNs() > 0;
    if (spin_enabled) {
        for (const Event& queued : event_queue) {
            if (queued.time < next_precise_ns) {
                if (const auto type = queued.type.lock(); type && type->precise) {
                    next_precise_ns = queued.time;
                }
            }
        }
    }

    if (TimerFixEnabled()) {
        advance_schedule_seq = schedule_seq.load(std::memory_order_relaxed);
        advance_wake_count = wake_count.load(std::memory_order_acquire);
        earliest_after_advance_ns.store((std::numeric_limits<s64>::max)(),
                                        std::memory_order_release);
    }

    if (self_wake.owner == this && self_wake.pending != 0) {
        // Independent queue walk under basic_lock after all callbacks, including
        // cancellations and intervening producers. Do not require the rearmed
        // node to survive: another callback may already have consumed it.
        const auto minimum = std::min_element(event_queue.begin(), event_queue.end());
        s64 precise = (std::numeric_limits<s64>::max)();
        if (spin_enabled) {
            for (const auto& e : event_queue) {
                const auto type = e.type.lock();
                if (type && type->precise) {
                    precise = (std::min)(precise, e.time);
                }
            }
        }
        const bool bad = self_wake.firing != nullptr || wait_set.load(std::memory_order_relaxed) ||
                         (minimum == event_queue.end() ? !event_queue.empty()
                                                       : &*minimum != &event_queue.top()) ||
                         next_precise_ns != precise;
        ++self_wake.passes;
        self_wake.checked += self_wake.pending;
        self_wake.pending = 0;
        self_wake.mismatches += bad;
        if (self_wake.passes == 1 || self_wake.passes % 16384 == 0 ||
            (bad && self_wake.mismatches == 1)) {
            LOG_INFO(Core_Timing,
                     "HEADCHI_TIMER_SELF_WAKE checked={} passes={} mismatches={}",
                     self_wake.checked, self_wake.passes, self_wake.mismatches);
        }
    }

    if (!event_queue.empty()) {
        return event_queue.top().time;
    } else {
        return std::nullopt;
    }
}

void CoreTiming::Reset() {
    paused = true;
    // Request the stop before waking the thread: woken first, it could take the wake-up, see no
    // stop request yet, and go back to waiting on pause_event for good (the join below then hung
    // the frontend at boot).
    if (timer_thread.joinable()) {
        timer_thread.request_stop();
    }
    pause_event.Set();
    Wake();
    if (timer_thread.joinable()) {
        timer_thread.join();
    }
    has_started = false;
}

/// @brief Returns current time in nanoseconds.
std::chrono::nanoseconds CoreTiming::GetGlobalTimeNs() const noexcept {
    return is_multicore
        ? Common::g_wall_clock.GetTimeNS()
        : std::chrono::nanoseconds{Common::WallClock::CPUTickToNS(cpu_ticks)};
}

/// @brief Returns current time in microseconds.
std::chrono::microseconds CoreTiming::GetGlobalTimeUs() const noexcept {
    return is_multicore
        ? Common::g_wall_clock.GetTimeUS()
        : std::chrono::microseconds{Common::WallClock::CPUTickToUS(cpu_ticks)};
}

#ifdef _WIN32
void CoreTiming::SetTimerResolutionNs(std::chrono::nanoseconds ns) {
    timer_resolution_ns = ns.count();
}
#endif

} // namespace Core::Timing
