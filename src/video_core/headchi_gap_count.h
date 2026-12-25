// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <span>
#include <string>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/headchi_own_waits.h"
#include "common/logging.h"
#include "common/nx2_hitch.h"

/// HEADCHI_GAP_COUNT=1 (boot, default 0; a measurement, it changes no work): why the GPU back
/// thread stands still. Three lines every 10 s:
///  - its waits for the front, split by what the front did during each of them;
///  - its waits for the render thread by caller, split into the time until the render thread began
///    the call (it was still playing older packets), the call, and until the back went on;
///  - both sums beside the overlay's own "waits for Front / Render", and whether they agree.
/// Off: one test of a thread-local or a relaxed load in each place, all of them on a path that is
/// about to wait. Not with FRITCHII_ESPLIT or HEADCHI_FILL_CORE, where a second thread may hand
/// calls over as well.
namespace Headchii::GapCount {

[[nodiscard]] inline bool Parse(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

[[nodiscard]] inline bool Wanted() noexcept {
    return Parse(std::getenv("HEADCHI_GAP_COUNT"));
}

/// What the front does. A number of FixedStates or more is a wait for the back or the render
/// thread, at DrainSite `state - FixedStates`.
enum State : u32 {
    Parsing,         ///< a command list, or anything not named here
    Resuming,        ///< it asks the suspended channels, and parses what they still held
    Semaphore,       ///< channels wait for the game or the card, everything sent was played
    SemaphoreBack,   ///< the same, but the back still had work when this wait began
    SemaphoreRender, ///< the same, but only the render thread still had work then
    Empty,           ///< the game has sent nothing, everything it sent was played
    EmptyBack,       ///< as SemaphoreBack
    EmptyRender,     ///< as SemaphoreRender
    FixedStates,
};
inline constexpr size_t MaxSites = 40;
inline constexpr size_t States = FixedStates + MaxSites;
inline constexpr std::array<const char*, FixedStates> state_names{
    "parsing",
    "resuming channels",
    "at a semaphore",
    "at a semaphore with Back at work",
    "at a semaphore with Render behind",
    "without commands",
    "without commands with Back at work",
    "without commands with Render behind"};
using StateTimes = std::array<u64, States>;

/// The front has nothing to parse: `state` (Semaphore or Empty) by who still had work. The overlay
/// calls both "Back" (played != published); here the back's own position tells them apart.
[[nodiscard]] constexpr u32 IdleState(u32 state, u64 published, u64 back, u64 played) noexcept {
    return played == published ? state : back < published ? state + 1 : state + 2;
}

/// The front's time by state since its start. One writer; a sequence count keeps the back's copy
/// whole. The caller gives the time, so the tests need no clock.
class FrontClock {
public:
    /// The front thread. Returns the state before.
    u32 Enter(u32 next, u64 now) noexcept {
        const u32 old = state.load(std::memory_order_relaxed);
        const u64 began = since.load(std::memory_order_relaxed);
        const u32 count = sequence.load(std::memory_order_relaxed);
        sequence.store(count + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        if (began != 0 && now > began) {
            total[old].store(total[old].load(std::memory_order_relaxed) + (now - began),
                             std::memory_order_relaxed);
        }
        state.store(next < States ? next : Parsing, std::memory_order_relaxed);
        since.store(now, std::memory_order_relaxed);
        sequence.store(count + 2, std::memory_order_release);
        return old;
    }

    /// Any thread: the totals as of `now`. False when the front kept writing.
    [[nodiscard]] bool At(u64 now, StateTimes& times) const noexcept {
        for (int attempt = 0; attempt < 64; ++attempt) {
            const u32 before = sequence.load(std::memory_order_acquire);
            for (size_t i = 0; i < States; ++i) {
                times[i] = total[i].load(std::memory_order_relaxed);
            }
            const u32 current = state.load(std::memory_order_relaxed);
            const u64 began = since.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if ((before & 1) == 0 && sequence.load(std::memory_order_relaxed) == before) {
                if (began != 0 && now > began) {
                    times[current] += now - began;
                }
                return began != 0;
            }
        }
        return false;
    }

private:
    alignas(128) std::atomic<u32> sequence{};
    std::atomic<u32> state{};
    std::atomic<u64> since{};
    std::array<std::atomic<u64>, States> total{};
};

/// One wait for the render thread, cut in three that add up to it.
struct Parts {
    u64 queued{}; ///< until the render thread began the call
    u64 call{};   ///< the call
    u64 back{};   ///< from its end until the back went on
};

/// `ran` and `done`: when the render thread began and ended the call. A call it began before the
/// back stood still has no queued part.
[[nodiscard]] constexpr Parts Split(u64 begin, u64 ran, u64 done, u64 end) noexcept {
    ran = (std::min)((std::max)(ran, begin), end);
    done = (std::min)((std::max)(done, ran), end);
    return {ran - begin, done - ran, end - done};
}

struct Row {
    const char* site{};
    const char* op{};
    u64 count{};
    Parts parts{};
    /// The most the frame could win if this caller did not wait. The back's work up to its next
    /// wait for the render thread is all that can move forward, never more than the wait itself.
    u64 room{};
    /// The same where the back ran out of the front's work next (its work up to that wait): only
    /// won if the front is not the one that is late.
    u64 room_dry{};

    [[nodiscard]] constexpr u64 Total() const noexcept {
        return parts.queued + parts.call + parts.back;
    }
};

/// The overlay's numbers for the back over the same stretch, in ns. `known` false: overlay off.
struct Overlay {
    bool known{};
    u64 frames{};
    u64 front{};
    u64 render{};
    u64 card{}; ///< waits for the render thread while that waited for the card count here
};

/// A sum of ours against the overlay's, ms a frame: within 3 %, or 0.03 ms when that is more.
[[nodiscard]] constexpr bool Agrees(double ours, double low, double high) noexcept {
    const double margin = (std::max)(0.03, high * 0.03);
    return ours >= low - margin && ours <= high + margin;
}

/// The back's sums for one stretch. Only the back thread touches it.
class Ledger {
public:
    static constexpr size_t Rows = 48;

    void NoteFront(u64 begin, u64 end, bool split, const StateTimes& before,
                   const StateTimes& after, bool asleep) noexcept {
        const u64 took = end > begin ? end - begin : 0;
        ++front_waits;
        front_ns += took;
        asleep_ns += asleep ? took : 0;
        u64 found = 0;
        if (split) {
            for (size_t i = 0; i < States; ++i) {
                const u64 part = after[i] > before[i] ? after[i] - before[i] : 0;
                by_state[i] += part;
                found += part;
            }
        }
        unsplit_ns += took > found ? took - found : 0;
        if (pending != nullptr) {
            pending->room_dry +=
                (std::min)(pending_ns, begin > pending_end ? begin - pending_end : 0);
            pending = nullptr;
        }
    }

    void NoteRender(const char* site, const char* op, u64 begin, u64 end,
                    const Parts& parts) noexcept {
        if (pending != nullptr) {
            pending->room += (std::min)(pending_ns, begin > pending_end ? begin - pending_end : 0);
        }
        Row& row = Find(site, op);
        ++row.count;
        row.parts.queued += parts.queued;
        row.parts.call += parts.call;
        row.parts.back += parts.back;
        pending = &row;
        pending_ns = end - begin;
        pending_end = end;
    }

    [[nodiscard]] u64 FrontNs() const noexcept {
        return front_ns;
    }
    [[nodiscard]] u64 StateNs(size_t state) const noexcept {
        return by_state[state];
    }
    [[nodiscard]] u64 UnsplitNs() const noexcept {
        return unsplit_ns;
    }
    [[nodiscard]] u64 RenderNs() const noexcept {
        u64 sum = 0;
        for (const Row& row : rows) {
            sum += row.Total();
        }
        return sum;
    }
    [[nodiscard]] const std::array<Row, Rows + 1>& AllRows() const noexcept {
        return rows;
    }

    /// The three lines. `site_names`: the front's wait places (DrainSite).
    [[nodiscard]] std::array<std::string, 3> Text(const Overlay& overlay, u64 elapsed_ns,
                                                  std::span<const char* const> site_names) const {
        // Without frames (overlay off): ms a second.
        const double unit = overlay.known && overlay.frames != 0
                                ? static_cast<double>(overlay.frames)
                                : static_cast<double>(elapsed_ns) / 1e9;
        const auto ms = [unit](u64 ns) { return static_cast<double>(ns) / 1e6 / unit; };
        const auto each = [unit](u64 count) { return static_cast<double>(count) / unit; };
        const char* const per = overlay.known && overlay.frames != 0 ? "frame" : "second";
        std::array<std::string, 3> text;

        text[0] = fmt::format("Gap count, Back waits for Front, ms a {} ({} frames of {:.3f} ms): "
                              "{:.3f} in {:.1f} waits, {:.3f} asleep; Front",
                              per, overlay.frames, ms(elapsed_ns), ms(front_ns), each(front_waits),
                              ms(asleep_ns));
        for (size_t i = 0; i < States; ++i) {
            if (i < FixedStates) {
                text[0] += fmt::format("{} {} {:.3f}", i == 0 ? "" : ",", state_names[i],
                                       ms(by_state[i]));
            } else if (by_state[i] != 0) {
                const size_t site = i - FixedStates;
                text[0] += fmt::format(", waiting itself ({}) {:.3f}",
                                       site < site_names.size() ? site_names[site] : "?",
                                       ms(by_state[i]));
            }
        }
        text[0] += fmt::format(", not split {:.3f}", ms(unsplit_ns));

        std::array<Row, Rows + 1> sorted = rows;
        std::ranges::sort(sorted,
                          [](const Row& a, const Row& b) { return a.Total() > b.Total(); });
        Row sum{};
        std::string callers;
        for (const Row& row : sorted) {
            if (row.count == 0) {
                continue;
            }
            sum.count += row.count;
            sum.parts.queued += row.parts.queued;
            sum.parts.call += row.parts.call;
            sum.parts.back += row.parts.back;
            callers += fmt::format("; {} ({}) {:.2f} waits {:.3f} = {:.3f} + {:.3f} + {:.3f}, room "
                                   "{:.3f} + {:.3f}",
                                   row.site != nullptr ? row.site : "no name",
                                   row.op != nullptr ? row.op : "-", each(row.count),
                                   ms(row.Total()), ms(row.parts.queued), ms(row.parts.call),
                                   ms(row.parts.back), ms(row.room), ms(row.room_dry));
        }
        text[1] = fmt::format("Gap count, Back waits for Render, ms a {} (until Render began the "
                              "call + the call + until Back went on; room: the most it could "
                              "win, + where Back ran dry next): {:.3f} in {:.1f} waits = "
                              "{:.3f} + {:.3f} + {:.3f}{}",
                              per, ms(sum.Total()), each(sum.count), ms(sum.parts.queued),
                              ms(sum.parts.call), ms(sum.parts.back), callers);

        if (!overlay.known) {
            text[2] = "Gap count check: the overlay is off, not compared";
            return text;
        }
        const double front = ms(front_ns);
        const double render = ms(sum.Total());
        const double low = ms(overlay.render);
        const double high = ms(overlay.render + overlay.card);
        const bool front_ok = Agrees(front, ms(overlay.front), ms(overlay.front));
        const bool render_ok = Agrees(render, low, high);
        text[2] = fmt::format("Gap count check (margin 3 % or 0.03 ms): Front {:.3f}, overlay "
                              "{:.3f}, {}; Render {:.3f}, overlay {:.3f} to {:.3f} with the card's "
                              "share, {}",
                              front, ms(overlay.front), front_ok ? "agrees" : "DIFFERS", render,
                              low, high, render_ok ? "agrees" : "DIFFERS");
        return text;
    }

    /// Starts over. The rows keep their names, so a wait still open for its room stays right.
    void Clear() noexcept {
        for (Row& row : rows) {
            row.count = row.room = row.room_dry = 0;
            row.parts = {};
        }
        by_state = {};
        front_ns = front_waits = asleep_ns = unsplit_ns = 0;
    }

private:
    Row& Find(const char* site, const char* op) noexcept {
        for (size_t i = 0; i < Rows; ++i) {
            Row& row = rows[i];
            if (row.op == nullptr) {
                row.site = site;
                row.op = op;
            }
            if (row.site == site && row.op == op) {
                return row;
            }
        }
        rows[Rows].site = "other callers";
        return rows[Rows];
    }

    std::array<Row, Rows + 1> rows{};
    StateTimes by_state{};
    u64 front_ns{};
    u64 front_waits{};
    u64 asleep_ns{};
    u64 unsplit_ns{};
    Row* pending{}; ///< the last wait for the render thread, until the back waits again
    u64 pending_ns{};
    u64 pending_end{};
};

inline std::atomic<bool> g_on{}; ///< for the render thread
inline constinit thread_local bool t_front{};
inline constinit thread_local bool t_back{};
inline FrontClock g_front;
/// When the render thread began and ended the last handed call. No later call can overwrite them
/// before the back has read them: only the back hands calls over (OneFollower::ShouldLend,
/// t_engine), and it stands still from its push until RenderWait read them. A second thread that
/// may hand calls over exists only with FRITCHII_ESPLIT or HEADCHI_FILL_CORE: StartBack refuses.
alignas(128) inline std::atomic<u64> g_ran_ns{};
inline std::atomic<u64> g_done_ns{};

/// The back's ledger and its stretch. Only the back thread touches it.
struct Book {
    static constexpr u64 WindowNs = 10'000'000'000;

    Ledger ledger;
    std::span<const char* const> site_names;
    u64 window_ns{};
    bool overlay_known{};
    Common::FrameBudget::OwnWaits last{};

    void MaybeLog(u64 now) {
        if (now - window_ns < WindowNs) [[likely]] {
            return;
        }
        Common::FrameBudget::OwnWaits waits{};
        if (!Common::FrameBudget::ReadOwnWaits(waits)) {
            return; // inside another marked wait: at the next one
        }
        if (window_ns != 0) {
            using Common::FrameBudget::Stage;
            const double ns = waits.ticks > last.ticks
                                  ? static_cast<double>(now - window_ns) /
                                        static_cast<double>(waits.ticks - last.ticks)
                                  : 0.0;
            const auto since = [&](Stage stage) {
                const size_t i = static_cast<size_t>(stage);
                return static_cast<u64>(static_cast<double>(waits.waited[i] - last.waited[i]) * ns);
            };
            const Overlay overlay{.known = waits.frames > last.frames,
                                  .frames = waits.frames - last.frames,
                                  .front = since(Stage::Front),
                                  .render = since(Stage::Render),
                                  .card = since(Stage::Gpu)};
            for (const std::string& line : ledger.Text(overlay, now - window_ns, site_names)) {
                LOG_INFO(HW_GPU, "{}", line);
            }
        }
        ledger.Clear();
        last = waits;
        window_ns = now;
    }
};
inline Book g_book;

/// The front thread, at its start.
inline void StartFront() {
    if (Wanted()) {
        g_front.Enter(Parsing, Common::Nx2Hitch::NowNs());
        t_front = true;
    }
}

/// The back thread, at its start. `alone`: no second thread hands calls over.
inline void StartBack(bool alone, std::span<const char* const> site_names) {
    if (!Wanted()) {
        return;
    }
    if (!alone) {
        LOG_ERROR(HW_GPU, "Gap count: HEADCHI_GAP_COUNT=1 needs FRITCHII_ONEF=1 without "
                          "FRITCHII_ESPLIT and HEADCHI_FILL_CORE; off");
        return;
    }
    g_book = {};
    g_book.site_names = site_names;
    t_back = true;
    g_on.store(true, std::memory_order_relaxed);
    LOG_INFO(HW_GPU, "Gap count on (HEADCHI_GAP_COUNT=1)");
}

/// The front is in `state` for this scope.
class FrontScope {
public:
    explicit FrontScope(u32 state) noexcept {
        if (t_front) [[unlikely]] {
            active = true;
            before = g_front.Enter(state, Common::Nx2Hitch::NowNs());
        }
    }
    ~FrontScope() {
        if (active) [[unlikely]] {
            g_front.Enter(before, Common::Nx2Hitch::NowNs());
        }
    }
    FrontScope(const FrontScope&) = delete;
    FrontScope& operator=(const FrontScope&) = delete;

private:
    bool active{};
    u32 before{};
};

/// One wait of the back for the front. Made just before the overlay's scope, ended just after it.
class FrontWait {
public:
    explicit FrontWait(bool asleep_) noexcept : asleep{asleep_} {
        if (t_back) [[unlikely]] {
            begin = Common::Nx2Hitch::NowNs();
            split = g_front.At(begin, before);
        }
    }
    ~FrontWait() {
        End();
    }
    void End() {
        if (begin == 0) [[likely]] {
            return;
        }
        const u64 now = Common::Nx2Hitch::NowNs();
        StateTimes after;
        const bool whole = g_front.At(now, after) && split;
        g_book.ledger.NoteFront(begin, now, whole, before, after, asleep);
        begin = 0;
        g_book.MaybeLog(now);
    }
    FrontWait(const FrontWait&) = delete;
    FrontWait& operator=(const FrontWait&) = delete;

private:
    bool asleep;
    bool split{};
    u64 begin{};
    StateTimes before; ///< written only when counting
};

/// One wait of the back for the render thread. Declared before the overlay's scope.
class RenderWait {
public:
    RenderWait() = default;
    /// `handed`: the wait for a call the render thread runs, not for ring room or a drain.
    void Begin(const char* site_, const char* op_, bool handed_) noexcept {
        site = site_;
        op = op_;
        handed = handed_;
        begin = Common::Nx2Hitch::NowNs();
    }
    ~RenderWait() {
        if (begin == 0) [[likely]] {
            return;
        }
        const u64 now = Common::Nx2Hitch::NowNs();
        // Written before the packet was marked as played, and the back waited for that mark.
        const u64 ran = handed ? g_ran_ns.load(std::memory_order_relaxed) : now;
        const u64 done = handed ? g_done_ns.load(std::memory_order_relaxed) : now;
        g_book.ledger.NoteRender(site, op, begin, now, Split(begin, ran, done, now));
        g_book.MaybeLog(now);
    }
    RenderWait(const RenderWait&) = delete;
    RenderWait& operator=(const RenderWait&) = delete;

private:
    const char* site{};
    const char* op{};
    bool handed{};
    u64 begin{};
};

/// The render thread, right before and right after it runs a handed call.
inline void NoteCallBegin() noexcept {
    if (g_on.load(std::memory_order_relaxed)) [[unlikely]] {
        g_ran_ns.store(Common::Nx2Hitch::NowNs(), std::memory_order_relaxed);
    }
}
inline void NoteCallEnd() noexcept {
    if (g_on.load(std::memory_order_relaxed)) [[unlikely]] {
        g_done_ns.store(Common::Nx2Hitch::NowNs(), std::memory_order_relaxed);
    }
}

} // namespace Headchii::GapCount
