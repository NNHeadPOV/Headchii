// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/lowend_sim.h"
#include "common/frame_budget.h"
#include "common/frame_counts.h"
#include "common/headchi_own_waits.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <fmt/format.h>

#include "common/logging.h"

#ifdef _WIN32
#include <windows.h>
#if defined(_M_X64) || defined(__x86_64__)
#include <intrin.h>
#define FRITCHII_BUDGET_CYCLES 1
#endif
#elif defined(__linux__)
#include <pthread.h>
#include <time.h>
#define FRITCHII_BUDGET_CLOCKID 1
#endif
#if !defined(_WIN32) && defined(__x86_64__)
#include <x86intrin.h>
#endif

namespace Common::FrameBudget {
namespace {

constexpr size_t MaxThreads = 32;

/// The clock of the waits: the cheapest one that all threads share.
u64 Ticks() {
#if defined(_M_X64) || defined(__x86_64__)
    return __rdtsc();
#else
    return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

enum class WaitState : u8 { None, Spinning, Asleep };

/// A thread's waits. Written by that thread only; Take reads them under `sequence` (odd while the
/// thread writes), so the marks cost it no locked instruction.
struct alignas(64) WaitSlot {
    std::atomic<u32> sequence{};
    std::atomic<WaitState> state{};
    std::atomic<Stage> target{};
    std::atomic<u64> since{}; ///< start of the current state
    std::atomic<u64> began{}; ///< start of the wait, across sleep and wake
    std::atomic<WaitSlot*> follow{};
    std::atomic<u64> render_before{};
    std::atomic<u64> gpu_before{};
    std::atomic<u64> spun{};  ///< ticks spent Spinning, all targets
    std::array<std::atomic<u64>, WaitTargets> waited{}; ///< ticks Spinning or Asleep, by target
};

std::array<WaitSlot, MaxThreads> g_slots;
thread_local WaitSlot* t_slot = nullptr;
thread_local Stage t_stage = Stage::Other;
std::atomic<WaitSlot*> g_back{};
std::atomic<WaitSlot*> g_render{};
StableLimit g_limit;

// Registration, renaming and release are serialized by g_mutex. Slots have static lifetime.
void ForgetStage(const WaitSlot* slot) {
    if (g_back.load(std::memory_order_relaxed) == slot) {
        g_back.store(nullptr, std::memory_order_release);
    }
    if (g_render.load(std::memory_order_relaxed) == slot) {
        g_render.store(nullptr, std::memory_order_release);
    }
}

void SetStage(Stage stage, std::string_view name) {
    t_stage = stage;
    if (name == "GPUBack") {
        g_back.store(t_slot, std::memory_order_release);
    } else if (stage == Stage::Render) {
        g_render.store(t_slot, std::memory_order_release);
    }
}

using LimitDetail::Index;
using LimitDetail::Path;

// Only follow the forward edges. Render's idle wait for Back must never lead back to Render.
WaitSlot* Follow(Stage target) {
    if (target == Stage::Render && (t_stage == Stage::Back || t_stage == Stage::Front)) {
        return g_render.load(std::memory_order_acquire);
    }
    if (target == Stage::Back && t_stage == Stage::Front) {
        return g_back.load(std::memory_order_acquire);
    }
    return nullptr;
}

Path Baseline(const WaitSlot& slot) {
    return {slot.render_before.load(std::memory_order_relaxed),
            slot.gpu_before.load(std::memory_order_relaxed)};
}

// Read just the two counters needed by the caller, including the open interval. At most
// Front -> Back -> Render. On a concurrent write keep the immediate target, never spin.
bool ReadPath(const WaitSlot& slot, Stage stage, u64 now, Path& path) {
    const auto& owner = stage == Stage::Render ? g_render : g_back;
    if (owner.load(std::memory_order_acquire) != &slot) {
        return false;
    }
    const u32 seq = slot.sequence.load(std::memory_order_acquire);
    if ((seq & 1) != 0) {
        return false;
    }
    path.gpu = slot.waited[Index(Stage::Gpu)].load(std::memory_order_relaxed);
    path.render = slot.waited[Index(Stage::Render)].load(std::memory_order_relaxed);
    if (slot.state.load(std::memory_order_relaxed) != WaitState::None) {
        const Stage target = slot.target.load(std::memory_order_relaxed);
        const u64 began = slot.began.load(std::memory_order_relaxed);
        const u64 elapsed = now > began ? now - began : 0;
        if (target == Stage::Gpu) {
            path.gpu += elapsed;
        } else if (stage == Stage::Back && target == Stage::Render) {
            Path card{};
            if (const auto* render = slot.follow.load(std::memory_order_relaxed)) {
                if (!ReadPath(*render, Stage::Render, now, card)) {
                    return false;
                }
                card = LimitDetail::Forward(target, elapsed, Baseline(slot), card);
            }
            path.gpu += card.gpu;
            path.render += elapsed - card.gpu;
        }
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    return slot.sequence.load(std::memory_order_relaxed) == seq;
}

template <typename Credit>
bool BookWait(const WaitSlot& slot, u64 now, Credit credit) {
    const Stage target = slot.target.load(std::memory_order_relaxed);
    const u64 began = slot.began.load(std::memory_order_relaxed);
    const u64 elapsed = now > began ? now - began : 0;
    Path after{};
    const auto* next = slot.follow.load(std::memory_order_relaxed);
    if (!next) {
        credit(Index(target), elapsed);
        return true;
    }
    if (!ReadPath(*next, target, now, after)) {
        credit(Index(target), elapsed);
        return false;
    }
    const Path via = LimitDetail::Forward(target, elapsed, Baseline(slot), after);
    if (via.gpu) {
        credit(Index(Stage::Gpu), via.gpu);
    }
    if (via.render) {
        credit(Index(Stage::Render), via.render);
    }
    credit(Index(target), elapsed - via.gpu - via.render);
    return true;
}


void Add(std::atomic<u64>& counter, u64 ticks) {
    counter.store(counter.load(std::memory_order_relaxed) + ticks, std::memory_order_relaxed);
}

/// The owner's: books the time since the last change and goes to `next`.
void Change(WaitSlot& slot, WaitState next) {
    const u64 since = slot.since.load(std::memory_order_relaxed);
    const WaitState state = slot.state.load(std::memory_order_relaxed);
    const u32 sequence = slot.sequence.load(std::memory_order_relaxed);
    slot.sequence.store(sequence + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    const u64 now = Ticks();
    const u64 passed = now > since ? now - since : 0;
    if (state == WaitState::None) {
        const Stage target = slot.target.load(std::memory_order_relaxed);
        auto* next_slot = Follow(target);
        Path before{};
        if (next_slot && ReadPath(*next_slot, target, now, before)) {
            slot.render_before.store(before.render, std::memory_order_relaxed);
            slot.gpu_before.store(before.gpu, std::memory_order_relaxed);
        } else {
            next_slot = nullptr;
        }
        slot.follow.store(next_slot, std::memory_order_relaxed);
        slot.began.store(now, std::memory_order_relaxed);
    } else if (next == WaitState::None) {
        BookWait(slot, now, [&](size_t i, u64 ticks) { Add(slot.waited[i], ticks); });
    }
    if (state == WaitState::Spinning) {
        Add(slot.spun, passed);
    }
    slot.since.store(now, std::memory_order_relaxed);
    slot.state.store(next, std::memory_order_relaxed);
    slot.sequence.store(sequence + 2, std::memory_order_release);
}

/// What one look at a thread gives, including a projection of an open wait.
struct Reading {
    u64 cpu{};   ///< the thread's CPU time (cycles or ns, see ReadThread)
    u64 clock{}; ///< the wall clock in the same unit, read right after it
    u64 ticks{}; ///< Ticks() for the two below
    u64 spun{};
    std::array<u64, WaitTargets> waited{};
};

/// The thread's waits up to now, the one it is in included; false if it kept writing.
bool ReadWaits(const WaitSlot& slot, Reading& reading) {
    for (int attempt = 0; attempt < 64; ++attempt) {
        const u32 sequence = slot.sequence.load(std::memory_order_acquire);
        if ((sequence & 1) != 0) {
            std::this_thread::yield();
            continue;
        }
        const WaitState state = slot.state.load(std::memory_order_relaxed);
        const u64 since = slot.since.load(std::memory_order_relaxed);
        reading.spun = slot.spun.load(std::memory_order_relaxed);
        for (size_t i = 0; i < WaitTargets; ++i) {
            reading.waited[i] = slot.waited[i].load(std::memory_order_relaxed);
        }
        reading.ticks = Ticks();
        if (state != WaitState::None) {
            const auto credit = [&](size_t i, u64 ticks) { reading.waited[i] += ticks; };
            if (!BookWait(slot, reading.ticks, credit)) {
                continue;
            }
            if (state == WaitState::Spinning && reading.ticks > since) {
                reading.spun += reading.ticks - since;
            }
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.sequence.load(std::memory_order_relaxed) == sequence) {
            return true;
        }
    }
    return false;
}

/// A thread's seconds since the last log line.
struct Totals {
    double cpu{};
    double spun{};
    double work{};
    std::array<double, WaitTargets> waited{};
};

struct Entry {
    bool used{};
    bool fresh{}; ///< registered since the last Take: its first reading is only a baseline
    Stage stage{};
    Reading last{};
    Totals totals{};
    Reading split{};    ///< at SplitFrame's newest reading
    u64 split_number{}; ///< the number of that call, 0 = none
#ifdef _WIN32
    HANDLE handle{};
#elif defined(FRITCHII_BUDGET_CLOCKID)
    clockid_t clock{};
#endif
};

std::mutex g_mutex;
std::array<Entry, MaxThreads> g_threads;

struct Window {
    bool started{};
    std::chrono::steady_clock::time_point wall{};
    u64 gpu_ns{};
    u64 process_ns{};
    u64 frames{};
    u64 frame_ns{}; ///< when the newest frame ended
};
Window g_window;
#ifdef FRITCHII_BUDGET_CYCLES
/// Thread cycle counts follow the TSC on x64 Windows; if a share comes out well over 1 several
/// windows in a row they don't on this machine, and the thread times are used instead (15.6 ms
/// steps). One such window is a hiccup between two readings, not a broken clock.
bool g_cycles_bad{};
int g_high_windows{};
constexpr int HighWindowsLimit = 3;
#endif

/// The frames of the game (NoteFrame): how many, and when the newest ended.
std::atomic<u64> g_frames{};
std::atomic<u64> g_frame_ns{};

/// What the next log line reports.
struct Report {
    double seconds{};
    double frame_seconds{}; ///< of the windows that had frames
    double frames{};
    double gpu_seconds{};
    double gpu_wall{}; ///< seconds of the windows with a GPU time
    u32 windows{};
    std::array<u32, WaitTargets> first{};
    std::array<u32, WaitTargets> second{};
};
Report g_report;
constexpr std::array<const char*, WaitTargets> StageNames{"Front",  "Back", "Render", "Game",
                                                          "Worker", "GPU",  "other"};

bool StageOf(std::string_view name, Stage& stage) {
    if (name == "GPU") {
        stage = Stage::Front;
    } else if (name == "GPUBack" || name == "GPUBackE2") {
        stage = Stage::Back;
    } else if (name == "GPURender") {
        stage = Stage::Render;
    } else if (name == "VulkanWorker") {
        stage = Stage::Worker;
    } else if (name.starts_with("CPUCore") || name == "CPUThread") {
        stage = Stage::Game;
    } else {
        return false;
    }
    return true;
}

#ifdef _WIN32
u64 FileTimeValue(const FILETIME& time) {
    return (u64{time.dwHighDateTime} << 32) | time.dwLowDateTime;
}
#endif

/// The thread's CPU time in the unit of ThreadClock, false once it has exited.
bool ReadThread(const Entry& entry, u64& value) {
#ifdef _WIN32
    if (WaitForSingleObject(entry.handle, 0) == WAIT_OBJECT_0) {
        return false;
    }
#ifdef FRITCHII_BUDGET_CYCLES
    if (!g_cycles_bad) {
        ULONG64 cycles{};
        if (!QueryThreadCycleTime(entry.handle, &cycles)) {
            return false;
        }
        value = cycles;
        return true;
    }
#endif
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetThreadTimes(entry.handle, &created, &exited, &kernel, &user)) {
        return false;
    }
    value = (FileTimeValue(kernel) + FileTimeValue(user)) * 100;
    return true;
#elif defined(FRITCHII_BUDGET_CLOCKID)
    timespec time{};
    if (clock_gettime(entry.clock, &time) != 0) {
        return false;
    }
    value = static_cast<u64>(time.tv_sec) * 1'000'000'000ULL + static_cast<u64>(time.tv_nsec);
    return true;
#else
    static_cast<void>(entry);
    static_cast<void>(value);
    return false;
#endif
}

/// The wall clock in ReadThread's unit.
u64 ThreadClock() {
#ifdef FRITCHII_BUDGET_CYCLES
    if (!g_cycles_bad) {
        return Ticks();
    }
#endif
    return NowNs();
}

void Release(Entry& entry) {
#ifdef _WIN32
    CloseHandle(entry.handle);
    entry.handle = nullptr;
#endif
    ForgetStage(&g_slots[static_cast<size_t>(&entry - g_threads.data())]);
    entry.used = false;
}

u64 ProcessCpuNs() {
#ifdef _WIN32
    FILETIME created{}, exited{}, kernel{}, user{};
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        return (FileTimeValue(kernel) + FileTimeValue(user)) * 100;
    }
    return 0;
#elif defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
    timespec time{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &time) == 0) {
        return static_cast<u64>(time.tv_sec) * 1'000'000'000ULL + static_cast<u64>(time.tv_nsec);
    }
    return 0;
#else
    return 0;
#endif
}

void StartWindow(Window& window) {
    window.started = true;
    window.wall = std::chrono::steady_clock::now();
    window.gpu_ns = Detail::g_gpu_busy_ns.load(std::memory_order_relaxed);
    window.process_ns = ProcessCpuNs();
    do {
        window.frames = g_frames.load(std::memory_order_acquire);
        window.frame_ns = g_frame_ns.load(std::memory_order_acquire);
    } while (g_frames.load(std::memory_order_relaxed) != window.frames);
}

/// The mean frame time from the last frame before the previous window's end to the last one
/// before this window's end: whole frames, so a short window has no rounding error.
double MeanFrameMs(const Window& last, const Window& now, u64 wall_start_ns) {
    const u64 frames = now.frames - last.frames;
    // The previous frame has to be recent: the rows may have been hidden in between.
    if (frames == 0 || last.frame_ns == 0 || last.frame_ns + 1'000'000'000 < wall_start_ns ||
        now.frame_ns <= last.frame_ns) {
        return 0;
    }
    return static_cast<double>(now.frame_ns - last.frame_ns) / 1e6 / static_cast<double>(frames);
}

/// "Front 1.45, GPU 0.27": the targets a thread waited for.
std::string WaitText(const Totals& totals, double per_frame) {
    std::string text;
    for (size_t i = 0; i < WaitTargets; ++i) {
        if (const double ms = totals.waited[i] * per_frame; ms >= 0.005) {
            fmt::format_to(std::back_inserter(text), "{}{} {:.2f}", text.empty() ? "" : ", ",
                           StageNames[i], ms);
        }
    }
    return text.empty() ? "nobody" : text;
}

std::string TallyText(const std::array<u32, WaitTargets>& tally, const char* other) {
    std::string text;
    for (size_t i = 0; i < WaitTargets; ++i) {
        if (tally[i] != 0) {
            fmt::format_to(std::back_inserter(text), "{}{} {}", text.empty() ? "" : ", ",
                           i + 1 == WaitTargets ? other : StageNames[i], tally[i]);
        }
    }
    return text;
}

/// One line with the numbers behind the rows, and a new start. Called with g_mutex held.
void LogReport() {
    const Report& report = g_report;
    const double frame_ms =
        report.frames > 0 ? report.frame_seconds * 1000.0 / report.frames : 0.0;
    // Seconds to ms per frame; without frames, to ms per second.
    const double per_frame = (frame_ms > 0 ? frame_ms : 1000.0) / report.seconds;
    std::string threads;
    for (Entry& entry : g_threads) {
        if (!entry.used) {
            continue;
        }
        const Totals& totals = entry.totals;
        fmt::format_to(std::back_inserter(threads),
                       "; {} CPU {:.2f}, spinning {:.2f}, work {:.2f}, waits for {}",
                       StageNames[static_cast<size_t>(entry.stage)], totals.cpu * per_frame,
                       totals.spun * per_frame, totals.work * per_frame,
                       WaitText(totals, per_frame));
        entry.totals = {};
    }
    std::string gpu = "not measured";
    if (report.gpu_wall > 0) {
        const double share = report.gpu_seconds / report.gpu_wall;
        gpu = fmt::format("{:.2f} ({:.0f}%)", share * (frame_ms > 0 ? frame_ms : 1000.0),
                          share * 100.0);
    }
    LOG_INFO(Frontend,
             "Frame budget (overlay raw numbers) {:.1f} s, {:.0f} frames, {:.2f} ms each, all in "
             "ms per {}: GPU {}{}; held by (of {} windows, before the cap check): {}; close "
             "second: {}",
             report.seconds, report.frames, frame_ms, frame_ms > 0 ? "frame" : "second", gpu,
             threads, report.windows, TallyText(report.first, "sync"),
             TallyText(report.second, "none"));
    // HEADCHI_BUDGET_SECONDS: the work behind those numbers, from the same seconds.
    if (const u32 wish = FrameCounts::Seconds(); wish != 0) {
        LOG_INFO(Frontend, "Frame counts (HEADCHI_BUDGET_SECONDS={}) {:.1f} s, {:.0f} "
                           "frames, {}",
                 wish, report.seconds, report.frames,
                 FrameCounts::Text(FrameCounts::TakeCounts(), report.frames));
    }
    g_report = {};
}

} // Anonymous namespace

namespace Detail {

bool BeginWait(Stage target) {
    WaitSlot* const slot = t_slot;
    if (slot == nullptr || slot->state.load(std::memory_order_relaxed) != WaitState::None) {
        return false;
    }
    slot->target.store(target, std::memory_order_relaxed);
    Change(*slot, WaitState::Spinning);
    return true;
}

void EndWait() {
    Change(*t_slot, WaitState::None);
}

bool BeginSleep() {
    WaitSlot* const slot = t_slot;
    if (slot == nullptr || slot->state.load(std::memory_order_relaxed) != WaitState::Spinning) {
        return false;
    }
    Change(*slot, WaitState::Asleep);
    return true;
}

void EndSleep() {
    Change(*t_slot, WaitState::Spinning);
}

void NoteFrame() {
    g_frame_ns.store(NowNs(), std::memory_order_release);
    g_frames.fetch_add(1, std::memory_order_release);
}

} // namespace Detail

bool ReadOwnWaits(OwnWaits& out) noexcept {
    const WaitSlot* const slot = t_slot;
    if (slot == nullptr || slot->state.load(std::memory_order_relaxed) != WaitState::None) {
        return false;
    }
    out.ticks = Ticks();
    out.frames = g_frames.load(std::memory_order_relaxed);
    for (size_t i = 0; i < WaitTargets; ++i) {
        out.waited[i] = slot->waited[i].load(std::memory_order_relaxed);
    }
    return true;
}

void RegisterThread(const char* name) {
    Stage stage{};
    if (!StageOf(name, stage)) {
        return;
    }
    if (t_slot != nullptr) {
        // Named again: the same thread, the same clock and waits.
        std::scoped_lock lock{g_mutex};
        ForgetStage(t_slot);
        SetStage(stage, name);
        g_threads[static_cast<size_t>(t_slot - g_slots.data())].stage = stage;
        return;
    }
    Entry entry{.used = true, .fresh = true, .stage = stage};
#ifdef _WIN32
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                         &entry.handle, THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE,
                         0)) {
        return;
    }
#elif defined(FRITCHII_BUDGET_CLOCKID)
    if (pthread_getcpuclockid(pthread_self(), &entry.clock) != 0) {
        return;
    }
#endif
    std::scoped_lock lock{g_mutex};
    for (size_t i = 0; i < g_threads.size(); ++i) {
        Entry& slot = g_threads[i];
        u64 ignored{};
        if (slot.used && !ReadThread(slot, ignored)) {
            // A thread of an earlier game session.
            Release(slot);
        }
        if (!slot.used) {
            slot = entry;
            // The slot's last thread has exited; its open wait, if any, ends here.
            g_slots[i].state.store(WaitState::None, std::memory_order_relaxed);
            t_slot = &g_slots[i];
            SetStage(stage, name);
            return;
        }
    }
#ifdef _WIN32
    CloseHandle(entry.handle);
#endif
}

void Reset() {
    std::scoped_lock lock{g_mutex};
    g_window.started = false;
    g_limit = {};
    g_report = {};
    static_cast<void>(FrameCounts::TakeCounts());
    for (Entry& entry : g_threads) {
        entry.totals = {};
    }
}

Sample Take() {
    std::scoped_lock lock{g_mutex};
    Sample sample;
    const u8 gpu_state = Detail::g_gpu_state.load(std::memory_order_relaxed);
    sample.gpu_unsupported = gpu_state == 2;

    Window now;
    StartWindow(now);
    const bool had_window = g_window.started;
    const Window last = g_window;
    g_window = now;

    const double wall_ns =
        std::chrono::duration<double, std::nano>(now.wall - last.wall).count();
    const bool window_ok = had_window && wall_ns > 1e8; // at least 0.1 s

    double max_share = 0;
    for (size_t i = 0; i < g_threads.size(); ++i) {
        Entry& entry = g_threads[i];
        if (!entry.used) {
            continue;
        }
        Reading reading;
        if (!ReadThread(entry, reading.cpu)) {
            Release(entry);
            continue;
        }
        // Each thread's own stamps: this thread can lose its core between two of them.
        reading.clock = ThreadClock();
        if (!ReadWaits(g_slots[i], reading)) {
            entry.fresh = true;
            continue;
        }
        const Reading before = std::exchange(entry.last, reading);
        if (std::exchange(entry.fresh, false) || !window_ok || reading.cpu < before.cpu ||
            reading.clock <= before.clock || reading.ticks <= before.ticks) {
            continue;
        }
        const double cpu = static_cast<double>(reading.cpu - before.cpu) /
                           static_cast<double>(reading.clock - before.clock);
        const double ticks = static_cast<double>(reading.ticks - before.ticks);
        // A lost downstream snapshot at close can move credit back to the direct target.
        const auto share_of = [&](u64 from, u64 to) {
            return to > from ? static_cast<double>(to - from) / ticks : 0.0;
        };
        const double spun = share_of(before.spun, reading.spun);
        max_share = (std::max)(max_share, cpu);

        StageLoad load{.present = true};
        double credited = 0;
        u64 total_before = 0;
        u64 total_now = 0;
        const double seconds = wall_ns / 1e9;
        entry.totals.cpu += cpu * seconds;
        entry.totals.spun += spun * seconds;
        for (size_t target = 0; target < WaitTargets; ++target) {
            load.wait[target] = share_of(before.waited[target], reading.waited[target]);
            credited += load.wait[target];
            total_before += before.waited[target];
            total_now += reading.waited[target];
        }
        // Even if a projected target changed, the total wait cannot change retroactively.
        const double waited = share_of(total_before, total_now);
        const double scale = credited > waited ? waited / credited : 1.0;
        for (size_t target = 0; target < WaitTargets; ++target) {
            load.wait[target] *= scale;
            entry.totals.waited[target] += load.wait[target] * seconds;
        }
        load.work = LimitDetail::Work(cpu, spun, waited);
        entry.totals.work += load.work * seconds;
        // The busiest thread stands for its stage.
        StageLoad& stage = sample.loads[static_cast<size_t>(entry.stage)];
        if (!stage.present || load.work > stage.work) {
            stage = load;
        }
    }
#ifdef FRITCHII_BUDGET_CYCLES
    if (window_ok && !g_cycles_bad) {
        g_high_windows = max_share > 1.05 ? g_high_windows + 1 : 0;
        if (g_high_windows >= HighWindowsLimit) {
            // Cycle counts don't follow the TSC here: thread times from the next window on.
            g_cycles_bad = true;
            for (Entry& entry : g_threads) {
                entry.fresh = true;
                entry.split_number = 0;
            }
            sample.loads = {};
        }
    }
#endif
    for (size_t i = 0; i < Groups; ++i) {
        sample.busy[i] = sample.loads[i].present ? sample.loads[i].work : -1;
    }

    if (!window_ok) {
        return sample;
    }
    sample.valid = true;
    sample.seconds = wall_ns / 1e9;
    const u64 wall_start_ns =
        static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             last.wall.time_since_epoch())
                             .count());
    sample.frame_ms = MeanFrameMs(last, now, wall_start_ns);
    if (gpu_state == 1 && now.gpu_ns >= last.gpu_ns) {
        sample.gpu = (std::min)(static_cast<double>(now.gpu_ns - last.gpu_ns) / wall_ns, 1.0);
        sample.loads[static_cast<size_t>(Stage::Gpu)] = {.present = true, .work = sample.gpu};
    }
    const unsigned cpus = Common::LowEndSim::LogicalProcessors();
    if (now.process_ns != 0 && now.process_ns >= last.process_ns && cpus != 0) {
        sample.cpu = (std::min)(
            static_cast<double>(now.process_ns - last.process_ns) / (wall_ns * cpus), 1.0);
    }
    sample.verdict = Decide(sample.loads);

    Report& report = g_report;
    report.seconds += sample.seconds;
    if (sample.frame_ms > 0) {
        const double frames = static_cast<double>(now.frames - last.frames);
        report.frames += frames;
        report.frame_seconds += frames * sample.frame_ms / 1000.0;
    }
    if (sample.gpu >= 0) {
        report.gpu_seconds += sample.gpu * sample.seconds;
        report.gpu_wall += sample.seconds;
    }
    ++report.windows;
    ++report.first[static_cast<size_t>(sample.verdict.first)];
    ++report.second[static_cast<size_t>(sample.verdict.second)];
    if (report.seconds >= FrameCounts::ReportAfter(FrameCounts::Seconds())) {
        LogReport();
    }
    g_limit.Apply(sample.verdict);
    return sample;
}

std::string SplitFrame(bool text) {
    // The present thread's alone: this call's number and where the frame began.
    static u64 number = 1;
    static u64 begin_ns = 0;
    static u64 begin_gpu_ns = 0;
    ++number;
    if (!Wanted()) {
        return text ? "not split, the waits are counted only while the performance overlay shows"
                    : std::string{};
    }
    std::unique_lock lock{g_mutex, std::try_to_lock};
    if (!lock.owns_lock()) {
        return text ? "not split, the overlay was reading the threads" : std::string{};
    }
    const u64 now_ns = NowNs();
    const u64 gpu_ns = Detail::g_gpu_busy_ns.load(std::memory_order_relaxed);
    const double frame_ms = static_cast<double>(now_ns - std::exchange(begin_ns, now_ns)) / 1e6;
    const double gpu_ms =
        static_cast<double>(gpu_ns - std::exchange(begin_gpu_ns, gpu_ns)) / 1e6;

    std::string threads;
    int core = 0;
    for (size_t i = 0; i < g_threads.size(); ++i) {
        Entry& entry = g_threads[i];
        if (!entry.used) {
            continue;
        }
        const bool game = entry.stage == Stage::Game;
        core += game ? 1 : 0;
        Reading now;
        if (!ReadThread(entry, now.cpu)) {
            continue; // it has exited; Take lets it go
        }
        now.clock = ThreadClock();
        if (!ReadWaits(g_slots[i], now)) {
            continue;
        }
        const Reading before = std::exchange(entry.split, now);
        // Only with a reading at the previous present: the numbers are this frame's alone.
        if (std::exchange(entry.split_number, number) + 1 != number || !text ||
            now.cpu < before.cpu || now.clock <= before.clock || now.ticks <= before.ticks) {
            continue;
        }
        const double ms_per_tick = frame_ms / static_cast<double>(now.ticks - before.ticks);
        const auto ms_of = [&](u64 from, u64 to) {
            return to > from ? static_cast<double>(to - from) * ms_per_tick : 0.0;
        };
        Totals waits;
        double credited = 0;
        u64 total_before = 0;
        u64 total_now = 0;
        for (size_t target = 0; target < WaitTargets; ++target) {
            waits.waited[target] = ms_of(before.waited[target], now.waited[target]);
            credited += waits.waited[target];
            total_before += before.waited[target];
            total_now += now.waited[target];
        }
        // As in Take: the total is exact, a wait still open can move between targets.
        const double waited = (std::min)(ms_of(total_before, total_now), frame_ms);
        if (credited > waited) {
            for (double& ms : waits.waited) {
                ms *= waited / credited;
            }
        }
        const double cpu_ms = static_cast<double>(now.cpu - before.cpu) /
                              static_cast<double>(now.clock - before.clock) * frame_ms;
        fmt::format_to(std::back_inserter(threads),
                       "; {}{} not waiting {:.2f} (CPU without spinning {:.2f}), waits for {}",
                       StageNames[static_cast<size_t>(entry.stage)],
                       game ? fmt::format(" {}", core) : "", frame_ms - waited,
                       (std::max)(cpu_ms - ms_of(before.spun, now.spun), 0.0),
                       WaitText(waits, 1.0));
    }
    if (!text) {
        return {};
    }
    if (threads.empty()) {
        return "not split, no reading at the frame's start";
    }
    return fmt::format("{:.2f} ms; card busy {:.2f} (submissions seen finished in it){}", frame_ms,
                       gpu_ms, threads);
}

} // namespace Common::FrameBudget
