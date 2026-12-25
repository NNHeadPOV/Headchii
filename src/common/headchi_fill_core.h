// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_FILL_CORE=1 (boot, default 0 = off): what a draw's buffer work costs on another core.
//
// The question behind it: would GPUBack get faster if a second thread did the buffer work of every
// draw (find, upload, bind, describe, write the packet), some draws behind? That is worth building
// only if the work is not much slower there: the engine's registers, the caches' tables and the
// packets' lines then travel between two cores.
//
// This measures it without changing the order of anything. In turns of about 0.1 s GPUBack either
// fills as always, or hands each fill to a helper thread and waits until it is done. Both turns
// time the same call with the same clock, in five parts, so that the price of a smaller cut can be
// read as well, and GPUBack's own time from the end of one fill to the start of the next. Nothing
// overlaps, so the picture cannot change; the frame rate falls and means nothing.
//
// Every third turn times nothing: the counter of HEADCHI_LATE_BIND runs then, and only then: how
// often GPUBack writes what a draw some places back still reads.
//
// It also counts how many filled draws in a row are alike, for the other idea (one fill for a whole
// batch): the same pipeline; also entered with clean vertex and index buffer flags; also no packet
// to the render thread in between. These are filters, no proof that two draws could be merged.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <thread>
#include <utility>

#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#elif defined(__x86_64__)
#include <x86intrin.h>
#endif

#include "common/common_types.h"
#include "common/logging.h"

namespace Common {
/// The physical core of logical processor `processor` as a mask of group 0, if it is one of the
/// fastest kind; 0 for a slower core and where nothing is known (thread.cpp).
[[nodiscard]] u64 PerformanceCoreMaskFor(int processor);
} // namespace Common

namespace Headchii::FillCore {

// In ticks of the time stamp counter (3.2 GHz on a 14900K: about 94 ms and 100 us).
inline constexpr u64 TurnTicks = 300'000'000;
inline constexpr u64 LongTicks = 320'000;
/// Fills left out after each change of turns: the caches are the other core's then.
inline constexpr u32 WarmFills = 256;
inline constexpr u64 ReportNs = 10'000'000'000;
/// Pauses of the waiting helper before it sleeps (GPUBack without draws, or its own turn).
inline constexpr u32 SpinLimit = 20'000;

inline void Pause() noexcept {
#if defined(_MSC_VER) && defined(_M_X64)
    _mm_pause();
#elif defined(__x86_64__)
    __builtin_ia32_pause();
#else
    std::this_thread::yield();
#endif
}

[[nodiscard]] inline u64 NowNs() noexcept {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

/// Ordered: what comes before is done, what comes after has not begun.
[[nodiscard]] inline u64 Ticks() noexcept {
#if (defined(_MSC_VER) && defined(_M_X64)) || defined(__x86_64__)
    std::atomic_signal_fence(std::memory_order_seq_cst);
    _mm_lfence();
    const u64 ticks = __rdtsc();
    _mm_lfence();
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return ticks;
#else
    return NowNs();
#endif
}

/// The boot switch. Anything but "1" is off.
[[nodiscard]] inline bool Wanted() noexcept {
    const char* const value = std::getenv("HEADCHI_FILL_CORE");
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

/// The helper thread. One caller at a time, which waits for each piece of work: the caller's
/// writes are seen by the work and the work's by the caller.
class Helper {
public:
    Helper() = default;
    ~Helper() {
        Stop();
    }
    Helper(const Helper&) = delete;
    Helper& operator=(const Helper&) = delete;

    /// `enter` runs first on the new thread; returns once it ran.
    void Start(void (*enter)(void*), void* argument) {
        Stop();
        stop = false;
        posted.store(0, std::memory_order_relaxed);
        done.store(0, std::memory_order_relaxed);
        work = enter;
        work_argument = argument;
        thread = std::thread{[this] { Loop(); }};
        Post();
    }

    /// Runs `function(argument)` on the helper and waits. What it throws is thrown here.
    void Run(void (*function)(void*), void* argument) {
        work = function;
        work_argument = argument;
        Post();
    }

    void Stop() {
        if (!thread.joinable()) {
            return;
        }
        stop = true;
        posted.fetch_add(1, std::memory_order_seq_cst);
        posted.notify_one();
        thread.join();
    }

private:
    void Post() {
        const u64 number = posted.load(std::memory_order_relaxed) + 1;
        posted.store(number, std::memory_order_seq_cst);
        // The helper sets `sleeping` before it looks at `posted` a last time (both seq_cst): one
        // of the two sees the other.
        if (sleeping.load(std::memory_order_seq_cst)) [[unlikely]] {
            posted.notify_one();
        }
        while (done.load(std::memory_order_acquire) != number) {
            Pause();
        }
        if (error) [[unlikely]] {
            std::rethrow_exception(std::exchange(error, nullptr));
        }
    }

    void Loop() {
        for (u64 seen = 0;; ++seen) {
            for (u32 spins = 0; posted.load(std::memory_order_acquire) == seen; ++spins) {
                if (spins < SpinLimit) {
                    Pause();
                    continue;
                }
                sleeping.store(true, std::memory_order_seq_cst);
                posted.wait(seen, std::memory_order_seq_cst);
                sleeping.store(false, std::memory_order_relaxed);
            }
            if (stop) {
                return;
            }
            try {
                work(work_argument);
            } catch (...) {
                error = std::current_exception();
            }
            done.store(seen + 1, std::memory_order_release);
        }
    }

    // The caller's line, the helper's line. The plain fields change hands with the two counts.
    alignas(64) std::atomic<u64> posted{0};
    void (*work)(void*){};
    void* work_argument{};
    bool stop{};
    alignas(64) std::atomic<u64> done{0};
    std::atomic<bool> sleeping{false};
    std::exception_ptr error;
    alignas(64) std::thread thread;
};

/// The parts of a fill, in its order: what the draw is (facts, repack layout, handle values); the
/// uniform and storage state; vertex and index buffers; the stages' buffers; the packet.
inline constexpr size_t Parts = 5;

/// at[0]: the call; at[i]: the start of part i; at[Parts]: its return. 0: not passed.
struct Marks {
    std::array<u64, Parts + 1> at{};
};

/// Set on the thread that runs a timed fill, only while it does.
inline thread_local Marks* t_marks = nullptr;

inline void Mark(size_t part) noexcept {
    if (t_marks != nullptr) [[unlikely]] {
        t_marks->at[part] = Ticks();
    }
}

/// The same on both cores: nothing but the call is between the two outer marks.
template <typename Fill>
bool Timed(Marks& marks, Fill& fill) {
    struct Reset {
        ~Reset() {
            t_marks = nullptr;
        }
    } const reset{};
    t_marks = &marks;
    marks.at[0] = Ticks();
    const bool filled = fill();
    marks.at[Parts] = Ticks();
    return filled;
}

/// Whose turn it is: timed fills on GPUBack, on the helper, or the late bind counter's.
enum Side : u32 { OnBack = 0, OnHelper = 1, Counting = 2 };

/// Draws by the length of the run they were in: 1, 2, 3-4, 5-8, 9 and more.
struct Runs {
    static constexpr size_t Buckets = 5;
    std::array<u64, Buckets> draws{};
    u64 runs{};

    void Add(u64 length) noexcept {
        const size_t bucket = length <= 2 ? length - 1 : length <= 4 ? 2 : length <= 8 ? 3 : 4;
        draws[bucket] += length;
        ++runs;
    }
};

struct Totals {
    struct Part {
        u64 fills{};
        u64 fill_ticks{};
        std::array<u64, Parts> part_ticks{};
        // Fills over LongTicks and fills that waited for the render thread, apart.
        u64 tail{};
        u64 tail_ticks{};
        std::array<u64, Parts> tail_parts{};
        u64 trip_ticks{}; ///< GPUBack's wait beyond the fill (OnHelper)
        // GPUBack from a fill's end to the next fill's start, without its waits for the render
        // thread; and the buffer work of the dispatches in there.
        u64 rests{};
        u64 rest_ticks{};
        u64 dispatch_ticks{};
        // The same where GPUBack also ran out of work, or over LongTicks, apart.
        u64 off{};
        u64 off_ticks{};
        u64 off_dispatch_ticks{};
        u64 wait_ticks{}; ///< the waits taken out of both
    };
    std::array<Part, 2> parts{};
    u64 warm{};    ///< fills after a change of turns
    u64 refused{}; ///< fills that made no packet (the draw is lent)
    u64 held{};    ///< GPUBack held the buffer cache's lock already: filled there, on both turns
    u64 lent{};    ///< draws the render thread did as a whole
    u64 bad{};     ///< samples whose clock readings are missing or out of order
    u64 local_checks{}; ///< GPUBack's core, in its own turns
    u64 local_other{};
    u64 core_checks{}; ///< both cores, in the helper's turns
    u64 core_shared{}; ///< both threads on one physical core
    u64 core_other{};  ///< one of them on a slower or an unknown core
    // The late bind counter's turns; a turn counts as a whole or not at all.
    struct Late {
        u64 turns{};
        u64 draws{};
        u64 dispatches{};
        u64 dropped{}; ///< reads it had no room for: writes over them were not seen
        u64 flushes{}; ///< writes over what one of the last four units reads
        u64 lends{};   ///< lent calls after a unit
    } late{};
    u64 late_lost{};            ///< turns whose draws are not all in the counter
    std::array<Runs, 3> runs{}; ///< same pipeline; + clean flags at entry; + no packet in between
};

/// GPUBack only (the helper, while GPUBack waits for it).
class Meter {
public:
    /// A draw that was filled. `buffers_set`, `sent` (the number of the last packet to the render
    /// thread): from before the fill.
    void NoteDraw(const void* pipeline, bool buffers_set, u64 sent) noexcept {
        const bool same = pipeline == last_pipeline;
        const std::array<bool, 3> alike{same, same && !buffers_set,
                                        same && !buffers_set && sent == last_sent + 1};
        for (size_t i = 0; i < alike.size(); ++i) {
            if (alike[i] && length[i] != 0) {
                ++length[i];
                continue;
            }
            if (length[i] != 0) {
                totals.runs[i].Add(length[i]);
            }
            length[i] = 1;
        }
        last_pipeline = pipeline;
        last_sent = sent;
    }

    /// A draw that was not filled, or one of an unknown pipeline.
    void BreakRuns() noexcept {
        for (size_t i = 0; i < length.size(); ++i) {
            if (length[i] != 0) {
                totals.runs[i].Add(length[i]);
                length[i] = 0;
            }
        }
        last_pipeline = nullptr;
    }

    /// GPUBack ran out of work: the time until the next fill is not all its own.
    void NoteIdle() noexcept {
        idle = true;
    }
    /// GPUBack waited `ticks` for the render thread, between fills or inside one.
    void NoteWait(u64 ticks) noexcept {
        waited += ticks;
    }
    void NoteLentDraw() noexcept {
        ++totals.lent;
        BreakRuns();
    }
    /// The buffer work of a dispatch, between two draws.
    void BeginDispatch(u64 now) noexcept {
        dispatch_start = now;
        dispatch_waited = waited;
    }
    void EndDispatch(u64 now) noexcept {
        rest_dispatch += now - dispatch_start - (waited - dispatch_waited);
    }

    [[nodiscard]] Side Now() const noexcept {
        return side;
    }

    /// Where the fill that starts at `now` runs.
    [[nodiscard]] Side Begin(u64 now) noexcept {
        if (last_end != 0) { // only after a timed fill
            const u64 gap = now - last_end;
            Totals::Part& part = totals.parts[side];
            if (now < last_end || gap < waited || gap - waited < rest_dispatch) {
                ++totals.bad;
            } else if (idle || gap - waited > LongTicks) {
                ++part.off;
                part.off_ticks += gap - waited;
                part.off_dispatch_ticks += rest_dispatch;
                part.wait_ticks += waited;
            } else {
                ++part.rests;
                part.rest_ticks += gap - waited;
                part.dispatch_ticks += rest_dispatch;
                part.wait_ticks += waited;
            }
        }
        idle = false;
        waited = 0;
        rest_dispatch = 0;
        last_end = 0;
        if (turn_start == 0) {
            turn_start = now;
        } else if (now - turn_start >= TurnTicks) {
            turn_start = now;
            side = side == OnBack ? OnHelper : side == OnHelper ? Counting : OnBack;
            warm_left = WarmFills;
        }
        return side;
    }

    /// A fill in the counter's turn is over.
    void EndCounted(bool filled) noexcept {
        turn_draws += filled ? 1 : 0;
        waited = 0;
    }
    /// The counter's turn is over: what it counted in it.
    void EndTurn(const Totals::Late& turn) noexcept {
        if (std::exchange(turn_draws, 0) != turn.draws) {
            ++totals.late_lost; // its own report took a part of them
            return;
        }
        ++totals.late.turns;
        totals.late.draws += turn.draws;
        totals.late.dispatches += turn.dispatches;
        totals.late.dropped += turn.dropped;
        totals.late.flushes += turn.flushes;
        totals.late.lends += turn.lends;
    }

    /// The timed fill that Begin placed is over: GPUBack's clock around it, the marks in it.
    void End(u64 begin, u64 end, Marks marks, bool filled, bool was_held) noexcept {
        const bool waited_inside = std::exchange(waited, 0) != 0;
        if (!filled) {
            ++totals.refused; // lent: the render thread's time follows, no rest
            return;
        }
        if (was_held) {
            ++totals.held;
            return;
        }
        if (warm_left != 0) {
            --warm_left;
            ++totals.warm;
            return;
        }
        if (marks.at[0] == 0) {
            ++totals.bad;
            return;
        }
        for (size_t i = 1; i <= Parts; ++i) {
            if (marks.at[i] < marks.at[i - 1]) {
                ++totals.bad; // also a mark that was not passed (0)
                return;
            }
        }
        const u64 fill = marks.at[Parts] - marks.at[0];
        if (end < begin || end - begin < fill) {
            ++totals.bad;
            return;
        }
        last_end = end;
        Totals::Part& part = totals.parts[side];
        if (fill > LongTicks || waited_inside) {
            ++part.tail;
            part.tail_ticks += fill;
            for (size_t i = 0; i < Parts; ++i) {
                part.tail_parts[i] += marks.at[i + 1] - marks.at[i];
            }
            return;
        }
        ++part.fills;
        part.fill_ticks += fill;
        part.trip_ticks += (end - begin) - fill;
        for (size_t i = 0; i < Parts; ++i) {
            part.part_ticks[i] += marks.at[i + 1] - marks.at[i];
        }
    }

    /// Every 256th timed fill: whether to look at the cores.
    [[nodiscard]] bool CoreCheckDue() noexcept {
        return warm_left == 0 && (++core_clock & 255) == 0;
    }
    /// Common::PerformanceCoreMaskFor of the processors: GPUBack's in its own turn, or both.
    void NoteLocalCore(u64 back) noexcept {
        ++totals.local_checks;
        totals.local_other += back == 0 ? 1 : 0;
    }
    void NoteCores(u64 back, u64 helper) noexcept {
        ++totals.core_checks;
        if (back == 0 || helper == 0) {
            ++totals.core_other;
        } else if (back == helper) {
            ++totals.core_shared;
        }
    }

    /// The totals since the last Take; the open runs end here. The turn goes on.
    [[nodiscard]] Totals Take() noexcept {
        BreakRuns();
        last_end = 0;
        const Totals out = totals;
        totals = {};
        return out;
    }

private:
    Totals totals{};
    Side side{OnBack};
    bool idle{};
    u32 warm_left{WarmFills};
    u32 core_clock{};
    u64 turn_start{};
    u64 last_end{};
    u64 waited{};
    u64 rest_dispatch{};
    u64 dispatch_start{};
    u64 dispatch_waited{};
    u64 turn_draws{};
    const void* last_pipeline{};
    u64 last_sent{};
    std::array<u64, 3> length{};
};

/// One line of plain counters, all times in ticks: tools read it, nothing is rounded.
[[nodiscard]] inline std::string Describe(const Totals& t, u64 ns, u64 ticks) {
    std::string out = "Fill core v3:";
    const auto add = [&out](const char* side, const char* name, u64 value) {
        char text[64];
        std::snprintf(text, sizeof(text), " %s%s=%llu", side, name,
                      static_cast<unsigned long long>(value));
        out += text;
    };
    add("", "ns", ns);
    add("", "ticks", ticks);
    for (const u32 side : {OnBack, OnHelper}) {
        const char* const on = side == OnBack ? "b." : "h.";
        const Totals::Part& part = t.parts[side];
        add(on, "fills", part.fills);
        add(on, "fill_t", part.fill_ticks);
        static constexpr std::array<const char*, Parts> Names{"setup_t", "state_t", "geometry_t",
                                                              "stages_t", "packet_t"};
        for (size_t i = 0; i < Parts; ++i) {
            add(on, Names[i], part.part_ticks[i]);
        }
        add(on, "tail", part.tail);
        add(on, "tail_t", part.tail_ticks);
        for (size_t i = 0; i < Parts; ++i) {
            add(side == OnBack ? "b.tail_" : "h.tail_", Names[i], part.tail_parts[i]);
        }
        add(on, "trip_t", part.trip_ticks);
        add(on, "rests", part.rests);
        add(on, "rest_t", part.rest_ticks);
        add(on, "dispatch_t", part.dispatch_ticks);
        add(on, "off", part.off);
        add(on, "off_t", part.off_ticks);
        add(on, "off_dispatch_t", part.off_dispatch_ticks);
        add(on, "wait_t", part.wait_ticks);
    }
    add("", "warm", t.warm);
    add("", "refused", t.refused);
    add("", "held", t.held);
    add("", "lent", t.lent);
    add("", "bad", t.bad);
    add("", "local", t.local_checks);
    add("", "local_other", t.local_other);
    add("", "cores", t.core_checks);
    add("", "shared", t.core_shared);
    add("", "other", t.core_other);
    add("late.", "turns", t.late.turns);
    add("late.", "lost", t.late_lost);
    add("late.", "draws", t.late.draws);
    add("late.", "dispatches", t.late.dispatches);
    add("late.", "dropped", t.late.dropped);
    add("late.", "flushes", t.late.flushes);
    add("late.", "lends", t.late.lends);
    static constexpr std::array<const char*, 3> RunNames{"same", "clean", "next"};
    for (size_t i = 0; i < t.runs.size(); ++i) {
        for (size_t bucket = 0; bucket < Runs::Buckets; ++bucket) {
            static constexpr std::array<const char*, Runs::Buckets> Lengths{"1", "2", "4", "8",
                                                                            "9"};
            add(RunNames[i], Lengths[bucket], t.runs[i].draws[bucket]);
        }
        add(RunNames[i], "_runs", t.runs[i].runs);
    }
    return out;
}

/// Whether the helper is there. Written only by a session that has the switch on; the rest is
/// GPUBack's alone, and stays untouched while it is off.
inline std::atomic<bool> g_running{false};
inline Helper* g_helper{}; ///< a pointer: nothing to destroy at the program's end
inline Meter g_meter;
inline u64 g_since_ns{};
inline u64 g_since_ticks{};

[[nodiscard]] inline bool Running() noexcept {
    return g_running.load(std::memory_order_relaxed);
}

/// Only after Start, also after one that threw.
inline void Stop() {
    g_running.store(false, std::memory_order_relaxed);
    delete std::exchange(g_helper, nullptr); // joins
}

inline void Start(void (*enter)(void*), void* argument) {
    g_helper = new Helper;
    g_helper->Start(enter, argument);
    g_meter = {};
    g_since_ns = NowNs();
    g_since_ticks = Ticks();
    g_running.store(true, std::memory_order_relaxed);
    LOG_INFO(HW_GPU, "Fill core: HEADCHI_FILL_CORE=1, turns of 0.1 s: the fills on GPUBack; on a "
                     "helper thread while GPUBack waits; the late bind counter. Frame times mean "
                     "nothing.");
}

/// Once a batch of commands. Not in the counter's turn: a line holds whole turns of it.
inline void MaybeReport() {
    if (!Running()) [[likely]] {
        return;
    }
    const u64 now = NowNs();
    if (now - g_since_ns < ReportNs || g_meter.Now() == Counting) [[likely]] {
        return;
    }
    const u64 ticks = Ticks();
    LOG_INFO(HW_GPU, "{}", Describe(g_meter.Take(), now - g_since_ns, ticks - g_since_ticks));
    g_since_ns = now;
    g_since_ticks = ticks;
}

} // namespace Headchii::FillCore
