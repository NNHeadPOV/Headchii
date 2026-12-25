// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_BIND_SIM=1 (boot, default 0 = off): what a second thread for the buffer work would save,
// with the waits it brings.
//
// The plan it prices: GPUBack works a draw out and hands it over; a new thread ("Bind") does the
// rest of the buffer work (vertex and index buffers, the stages' buffers, the packet), some draws
// behind. Whenever GPUBack needs the buffer cache itself in between (a fence, a wait for idle, a
// lent call, a dispatch, ...) it first waits until Bind has nothing left. How long those waits are
// depends on how far behind Bind is at that moment, so counting them is not enough.
//
// This computes it while the game runs. Nothing is moved, no thread is started, and the picture
// and the order of everything stay as they are. GPUBack's clock is read where the moved part of a
// draw starts and ends and where GPUBack needs the buffer cache; from these, two made-up clocks
// follow what GPUBack and Bind would show. Several sets of assumptions ("lanes") run side by side.
//
// What it cannot know is an assumption, and named in the line: how much slower the work is on
// another core, what a hand-over costs, and how often GPUBack writes over what a waiting draw
// still reads (HEADCHI_FILL_CORE counted that). Such a write is charged the longest wait it can
// have for its draw. Waits of the front, the game and the render thread for Bind are NOT in it;
// "lag" says how far behind Bind would be when a draw is handed over.
//
// HEADCHI_BIND_SIM=2: the same line, and a second one for a build in which GPUBack hardly ever
// waits (Never, below). There the writes over what a waiting draw still reads are not assumed: the
// ranges each draw and dispatch reads are kept, and GPUBack's writes are tested against them.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

#include "common/common_types.h"
#include "common/headchi_fill_core.h"
#include "common/headchi_late_bind.h"
#include "common/logging.h"

namespace Headchii::BindSim {

/// Draws and dispatches Bind may be behind. The fifth waits for the first.
inline constexpr size_t Depth = 4;
/// Writes over what a waiting draw reads, per 1000 units: the largest of the five fight windows of
/// HEADCHI_FILL_CORE's launch of 24 December (54 to 70, at four units).
inline constexpr u32 OverPerThousand = 70;
inline constexpr u64 ReportNs = 10'000'000'000;

/// Where GPUBack needs the buffer cache outside the fill of a draw.
enum class Site : u32 {
    Fence,        ///< a posted fence: commits downloads, syncs reports, lets the game go on
    Idle,         ///< a posted wait for idle
    Release,      ///< a semaphore the game sees at once
    Report,       ///< a report that asks whether its page is a buffer's, and needs the answer
    Ask,          ///< did the card write here, or is a guest read's download still to land
    Lend,         ///< a call the render thread runs while GPUBack waits
    Dispatch,     ///< a posted compute dispatch
    Invalidation, ///< write notes outside a draw
    Cache,        ///< any other bracket of the buffer cache
    Count,
};
inline constexpr size_t Sites = static_cast<size_t>(Site::Count);
inline constexpr std::array<const char*, Sites> SiteNames{
    "fence", "idle", "release", "report", "ask", "lend", "dispatch", "inval", "cache"};

/// Whether Bind can do it in its place, so that GPUBack need not wait: never what gives GPUBack an
/// answer.
enum class Policy : u32 {
    StopAlways, ///< GPUBack waits at every site and does dispatches itself: the simplest build
    Travel,     ///< fences, waits for idle, releases and dispatches are handed over like draws
};

[[nodiscard]] inline constexpr bool Travels(Policy policy, Site site) noexcept {
    return policy == Policy::Travel && (site == Site::Fence || site == Site::Idle ||
                                        site == Site::Release || site == Site::Dispatch);
}

struct Assumption {
    Policy policy;
    u32 slower;  ///< Bind's time for the moved work, in thousandths of GPUBack's
    u32 hand_ns; ///< GPUBack's price of one hand-over
};
/// 1243: measured (HEADCHI_FILL_CORE, 24 December). The hand-over is not measured: 500 ns is the
/// record, the copy of the constants and what the rest of GPUBack's work gets slower, all three
/// estimates.
inline constexpr std::array<Assumption, 8> Assumptions{{
    {Policy::StopAlways, 1243, 500},
    {Policy::StopAlways, 1243, 200},
    {Policy::StopAlways, 1243, 800},
    {Policy::StopAlways, 1000, 500},
    {Policy::StopAlways, 1500, 500},
    {Policy::Travel, 1243, 500},
    {Policy::Travel, 1243, 800},
    {Policy::Travel, 1500, 500},
}};

/// All times in ticks of the time stamp counter.
struct LaneTotals {
    u64 units{};  ///< draws (and dispatches) handed over
    u64 moved{};  ///< GPUBack's time for what was moved
    u64 hands{};  ///< hand-overs, also of what is no unit (a fence that travels)
    u64 hand{};   ///< their price
    u64 busy{};   ///< Bind's work
    u64 lag{};    ///< how far behind Bind is right after a hand-over, summed over the units
    u64 full{};   ///< waits because Depth units were waiting already
    u64 full_t{};
    u64 over{};   ///< waits for a write over what a waiting draw reads
    u64 over_t{};
    std::array<u64, Sites> stops{}; ///< waits longer than nothing, by site
    std::array<u64, Sites> stops_t{};

    [[nodiscard]] u64 Waited() const noexcept {
        u64 sum = full_t + over_t;
        for (const u64 ticks : stops_t) {
            sum += ticks;
        }
        return sum;
    }
    /// What GPUBack's time would be shorter by; below 0: longer.
    [[nodiscard]] s64 Saved() const noexcept {
        return static_cast<s64>(moved) - static_cast<s64>(hand) - static_cast<s64>(Waited());
    }
};

struct Totals {
    u64 frames{};
    u64 draws{};
    u64 dispatches{};
    u64 unfilled{}; ///< fills that made no packet: lent, nothing moved
    u64 draw_t{};   ///< the moved part of the draws
    u64 dispatch_t{};
    u64 waited_t{}; ///< waits for the render thread inside a moved part: left with GPUBack
    u64 own_t{};    ///< this counter's own time, taken out of everything
    std::array<u64, Sites> touches{};
    u64 free_reports{}; ///< reports that ask but do not need the answer
    u64 inside{};       ///< uses of the cache inside a draw, a named site or a moved part: no stop
    u64 nested{};       ///< must be 0: a lent call inside a moved part (Bind could not make it)
    u64 bad{};          ///< must be 0: clock readings out of order, or an end without a start
    std::array<LaneTotals, Assumptions.size()> lanes{};
};

/// One set of assumptions: how far GPUBack's made-up clock is ahead of the real one, and when Bind
/// is done.
class Lane {
public:
    /// A unit whose moved part took `ticks` ended at `now`. `hand`: the price in ticks.
    void Unit(const Assumption& with, s64 now, u64 ticks, u64 hand, LaneTotals& out) noexcept {
        ahead += static_cast<s64>(ticks) - static_cast<s64>(hand);
        ++out.units;
        out.moved += ticks;
        ++out.hands;
        out.hand += hand;
        s64& slot = done[next];
        next = (next + 1) % Depth;
        if (const u64 wait = Wait(now, slot); wait != 0) {
            ++out.full;
            out.full_t += wait;
        }
        const u64 work = ticks * with.slower / 1000;
        const s64 here = now - ahead;
        free_at = (std::max)(free_at, here) + static_cast<s64>(work);
        slot = free_at;
        out.busy += work;
        out.lag += static_cast<u64>(free_at - here);
        over += OverPerThousand;
        if (over >= 1000) {
            over -= 1000;
            ++out.over;
            out.over_t += Wait(now, free_at);
        }
    }

    /// GPUBack hands over something without buffer work worth timing.
    void Hand(u64 hand, LaneTotals& out) noexcept {
        ahead -= static_cast<s64>(hand);
        ++out.hands;
        out.hand += hand;
    }

    /// GPUBack needs the buffer cache for itself: it waits until Bind has nothing left.
    void Stop(s64 now, Site site, LaneTotals& out) noexcept {
        if (const u64 wait = Wait(now, free_at); wait != 0) {
            ++out.stops[static_cast<size_t>(site)];
            out.stops_t[static_cast<size_t>(site)] += wait;
        }
    }

private:
    /// GPUBack waits until `until` on its made-up clock.
    [[nodiscard]] u64 Wait(s64 now, s64 until) noexcept {
        const s64 here = now - ahead;
        if (until <= here) {
            return 0;
        }
        ahead -= until - here;
        return static_cast<u64>(until - here);
    }

    s64 ahead{};   ///< the made-up clock shows the real one less this
    s64 free_at{}; ///< when Bind is done with everything, on the made-up clock
    std::array<s64, Depth> done{}; ///< the same after each of the last Depth units
    size_t next{};
    u32 over{};
};

/// HEADCHI_BIND_SIM=2: the same made-up clocks for a build in which GPUBack hardly ever waits.
///
/// Draws, dispatches, fences, waits for idle, releases and write notes are handed over in order,
/// and GPUBack answers "did the card write here" from a list of its own. It waits for a lent call,
/// a report that needs its answer, any other use of the buffer cache and a full queue. What is left
/// is GPUBack's own writes to game memory: Bind reads a unit's memory later than today, so a write
/// over it must not get there first.
///   value  a constant range of up to CopyBytes, as long as the unit's sum stays under RecordBytes:
///          copied at the hand-over, so a write over it forces nothing (only counted)
///   bank   any other constant range: too large to copy for every draw, read where it lies
///   bound  vertex, index, indirect and storage ranges: read where they lie
/// A write over a bank or bound range of a unit Bind is not done with is either saved (GPUBack
/// copies the 4 KiB page before it writes; paid once a page) or waited for, until Bind is done with
/// that unit. A write longer than SaveBytes is always waited for. The whole range counts, read or
/// not: GPUBack would not know which part Bind still uploads. That can only make it look dearer.
namespace Never {

inline constexpr size_t MaxDepth = 16;
inline constexpr size_t Slots = MaxDepth + 1; ///< the units that may be waiting and the open one
inline constexpr u32 CopyBytes = 4096;
inline constexpr u32 RecordBytes = 32 * 1024;
inline constexpr u32 SaveBytes = 4096;
inline constexpr u32 PageBits = 12;
/// A draw has 32 streams, 3 index and indirect ranges, 5 x 16 storage and 5 x 18 uniform buffers.
inline constexpr u32 MaxRanges = 256;

enum class Kind : u8 { Value, Bank, Bound, Count };
inline constexpr size_t Kinds = static_cast<size_t>(Kind::Count);

struct Assumption {
    u32 slower; ///< as above
    u32 depth;  ///< units Bind may be behind
    u32 draw_ns;
    u32 dispatch_ns;
    u32 note_ns; ///< a fence, wait for idle, release or write note handed over
    u32 save_ns; ///< a page copied before a write; 0: GPUBack waits instead
    bool ask_stops;
};
/// Draw and dispatch: measured by HEADCHI_BIND_RECORD on 24 December (277 to 333 and 219 to 243
/// ns, 32 to 42 ns more a draw for reports still to land). Estimates: 100 ns more where the
/// registers the cache reads are handed over too, 50 to 150 ns a note or a saved page.
inline constexpr std::array<Assumption, 7> Assumptions{{
    {1243, 16, 309, 219, 50, 50, false},   // least
    {1243, 16, 375, 243, 150, 150, false}, // most, without the registers
    {1243, 16, 475, 343, 150, 150, false}, // most: this one decides
    {1243, 16, 475, 343, 150, 0, false},   // nothing is saved: every overwrite is waited for
    {1243, 4, 475, 343, 150, 150, false},  // a short queue
    {1500, 16, 475, 343, 150, 150, false}, // a slower second thread
    {1243, 16, 475, 343, 150, 150, true},  // questions stop as they do in the lanes above
}};

/// What a site does here. A dispatch pays as a unit.
[[nodiscard]] inline constexpr bool IsNote(Site site) noexcept {
    return site == Site::Fence || site == Site::Idle || site == Site::Release ||
           site == Site::Invalidation;
}
[[nodiscard]] inline constexpr bool Stops(const Assumption& with, Site site) noexcept {
    return site == Site::Lend || site == Site::Report || site == Site::Cache ||
           (site == Site::Ask && with.ask_stops);
}

/// All times in ticks.
struct LaneTotals {
    u64 hand{}; ///< the price of the units
    u64 notes{};
    u64 note_t{};
    u64 busy{};
    u64 lag{};
    u64 full{};
    u64 full_t{};
    u64 over{};  ///< writes over a bank or bound range of a unit still waiting in this lane
    u64 saves{}; ///< pages copied for them
    u64 save_t{};
    u64 waits{}; ///< those of `over` that were waited for
    u64 wait_t{};
    std::array<u64, Sites> stops{};
    std::array<u64, Sites> stops_t{};
};

struct Totals {
    u64 draws{};
    u64 dispatches{};
    u64 moved{};   ///< GPUBack's time for the moved parts, the same in every lane
    u64 unfed{};   ///< must be 0: units whose ranges are not known
    u64 dropped{}; ///< must be 0: ranges past MaxRanges
    u64 large{};   ///< units with more than RecordBytes of constants
    std::array<u64, Kinds> ranges{};
    std::array<u64, Kinds> bytes{};
    u64 writes{};     ///< GPUBack's own writes outside a moved part
    u64 inside{};     ///< inside one: they move with it
    u64 looked{};     ///< writes with a unit still waiting in some lane
    u64 long_over{};  ///< writes of `over` longer than SaveBytes
    u64 over_value{}; ///< writes over constants already copied: they force nothing
    /// Writes over a unit still waiting in some lane, by the newest one hit: [draw, dispatch]
    /// [bank, bound].
    std::array<std::array<u64, 2>, 2> over{};
    std::array<LaneTotals, Assumptions.size()> lanes{};
};

class Lane {
public:
    void Unit(const Assumption& with, s64 now, u64 ticks, u64 hand, u64 number,
              LaneTotals& out) noexcept {
        ahead += static_cast<s64>(ticks) - static_cast<s64>(hand);
        out.hand += hand;
        s64& slot = done[number % with.depth];
        if (const u64 wait = Wait(now, slot); wait != 0) {
            ++out.full;
            out.full_t += wait;
        }
        const u64 work = ticks * with.slower / 1000;
        const s64 here = now - ahead;
        free_at = (std::max)(free_at, here) + static_cast<s64>(work);
        slot = free_at;
        out.busy += work;
        out.lag += static_cast<u64>(free_at - here);
    }
    void Note(u64 price, LaneTotals& out) noexcept {
        ahead -= static_cast<s64>(price);
        ++out.notes;
        out.note_t += price;
    }
    void Stop(s64 now, Site site, LaneTotals& out) noexcept {
        if (const u64 wait = Wait(now, free_at); wait != 0) {
            ++out.stops[static_cast<size_t>(site)];
            out.stops_t[static_cast<size_t>(site)] += wait;
        }
    }
    /// The oldest of the `units` units so far that Bind is not done with; `units`: none.
    [[nodiscard]] u64 FirstWaiting(const Assumption& with, s64 now, u64 units) const noexcept {
        const s64 here = now - ahead;
        u64 first = units;
        while (first > 0 && units - first < with.depth && done[(first - 1) % with.depth] > here) {
            --first;
        }
        return first;
    }
    /// GPUBack is about to write [address, end), which unit `hit` still has to read.
    void Over(const Assumption& with, s64 now, u64 units, u64 hit, u64 address, u64 end, u64 price,
              LaneTotals& out) noexcept {
        ++out.over;
        if (price == 0 || end - address > SaveBytes) {
            ++out.waits;
            out.wait_t += Wait(now, done[hit % with.depth]);
            return;
        }
        for (u64 page = address >> PageBits; page <= (end - 1) >> PageBits; ++page) {
            // A copy is good for every unit handed over before it was made.
            if (std::ranges::any_of(saved, [&](const Copy& copy) {
                    return copy.page == page && copy.units > hit;
                })) {
                continue;
            }
            saved[next_saved] = {page, units};
            next_saved = (next_saved + 1) % saved.size();
            ahead -= static_cast<s64>(price);
            ++out.saves;
            out.save_t += price;
        }
    }

private:
    struct Copy {
        u64 page;
        u64 units; ///< how many had been handed over; 0: none was made
    };
    [[nodiscard]] u64 Wait(s64 now, s64 until) noexcept {
        const s64 here = now - ahead;
        if (until <= here) {
            return 0;
        }
        ahead -= until - here;
        return static_cast<u64>(until - here);
    }

    s64 ahead{};
    s64 free_at{};
    std::array<s64, MaxDepth> done{}; ///< of unit n at n % depth
    std::array<Copy, 16> saved{};
    size_t next_saved{};
};

/// GPUBack only. `now`: the clock without the counter's own time.
class Lanes {
public:
    explicit Lanes(u64 ticks_per_us_) noexcept : ticks_per_us{ticks_per_us_} {}

    /// The unit about to be filled: its ranges follow.
    void BeginUnit() noexcept {
        Close(); // whatever an unfinished one left
        fed = true;
    }
    void Bound(u64 address, u64 size) noexcept {
        Add(Kind::Bound, address, size);
    }
    /// `bytes`: what the shader reads of the `bound` bytes the buffer has.
    void Constant(u64 address, u32 bytes, u32 bound) noexcept {
        if (address == 0 || bytes == 0) {
            return;
        }
        constants += bytes;
        if (bytes <= CopyBytes && copied + bytes <= RecordBytes) {
            copied += bytes;
            Add(Kind::Value, address, bytes);
        } else {
            Add(Kind::Bank, address, (std::max)(bytes, bound));
        }
    }
    /// It was not filled here: the render thread does it all.
    void DropUnit() noexcept {
        Close();
    }
    void EndUnit(bool dispatch, s64 now, u64 ticks) noexcept {
        Unit& unit = Open();
        if (!fed) {
            unit.count = 0;
            ++totals.unfed;
        }
        unit.dispatch = dispatch;
        for (u32 i = 0; i < unit.count; ++i) {
            const Range& range = unit.ranges[i];
            ++totals.ranges[static_cast<size_t>(range.kind)];
            totals.bytes[static_cast<size_t>(range.kind)] += range.end - range.begin;
        }
        totals.large += constants > RecordBytes ? 1 : 0;
        ++(dispatch ? totals.dispatches : totals.draws);
        totals.moved += ticks;
        for (size_t i = 0; i < lanes.size(); ++i) {
            const Assumption& with = Assumptions[i];
            lanes[i].Unit(with, now, ticks, Ticks(dispatch ? with.dispatch_ns : with.draw_ns),
                          units, totals.lanes[i]);
        }
        ++units;
        Close();
    }

    void Touch(Site site, s64 now) noexcept {
        for (size_t i = 0; i < lanes.size(); ++i) {
            const Assumption& with = Assumptions[i];
            if (IsNote(site)) {
                lanes[i].Note(Ticks(with.note_ns), totals.lanes[i]);
            } else if (Stops(with, site)) {
                lanes[i].Stop(now, site, totals.lanes[i]);
            }
        }
    }

    /// GPUBack wrote [address, address + size) between two units.
    void Write(u64 address, u64 size, s64 now) noexcept {
        if (size == 0) {
            return;
        }
        ++totals.writes;
        std::array<u64, Assumptions.size()> first;
        u64 oldest = units;
        for (size_t i = 0; i < lanes.size(); ++i) {
            first[i] = lanes[i].FirstWaiting(Assumptions[i], now, units);
            oldest = (std::min)(oldest, first[i]);
        }
        if (oldest == units) {
            return;
        }
        ++totals.looked;
        const u64 end = address + size;
        u64 hit = units; // the newest unit with a range that is read where it lies
        size_t kind = 0;
        bool value = false;
        for (u64 number = units; hit == units && number > oldest;) {
            const Unit& unit = slots[--number % Slots];
            for (u32 i = 0; i < unit.count; ++i) {
                const Range& range = unit.ranges[i];
                if (address >= range.end || range.begin >= end) {
                    continue;
                }
                if (range.kind == Kind::Value) {
                    value = true;
                    continue;
                }
                hit = number;
                kind = range.kind == Kind::Bound ? 1 : 0;
            }
        }
        totals.over_value += value ? 1 : 0;
        if (hit == units) {
            return;
        }
        ++totals.over[slots[hit % Slots].dispatch ? 1 : 0][kind];
        totals.long_over += size > SaveBytes ? 1 : 0;
        for (size_t i = 0; i < lanes.size(); ++i) {
            if (hit >= first[i]) {
                lanes[i].Over(Assumptions[i], now, units, hit, address, end,
                              Ticks(Assumptions[i].save_ns), totals.lanes[i]);
            }
        }
    }
    void NoteInside() noexcept {
        ++totals.inside;
    }

    /// The counts since the last Take; the clocks go on.
    [[nodiscard]] Totals Take() noexcept {
        const Totals out = totals;
        totals = {};
        return out;
    }

private:
    struct Range {
        u64 begin;
        u64 end;
        Kind kind;
    };
    struct Unit {
        std::array<Range, MaxRanges> ranges;
        u32 count;
        bool dispatch;
    };

    [[nodiscard]] Unit& Open() noexcept {
        return slots[units % Slots];
    }
    void Close() noexcept {
        Open().count = 0;
        fed = false;
        copied = 0;
        constants = 0;
    }
    void Add(Kind kind, u64 address, u64 size) noexcept {
        if (address == 0 || size == 0) {
            return; // nothing bound
        }
        Unit& unit = Open();
        if (unit.count == MaxRanges) {
            ++totals.dropped;
            return;
        }
        unit.ranges[unit.count++] = {address, address + size, kind};
    }
    [[nodiscard]] u64 Ticks(u32 ns) const noexcept {
        return u64{ns} * ticks_per_us / 1000;
    }

    Totals totals{};
    std::array<Lane, Assumptions.size()> lanes{};
    std::array<Unit, Slots> slots{};
    u64 units{}; ///< handed over so far; the open one's number
    u64 ticks_per_us;
    u64 constants{}; ///< of the open unit, bytes
    u64 copied{};
    bool fed{};
};

/// Follows the "Bind sim v2" line of the same time, whose counts of sites belong to it.
[[nodiscard]] inline std::string Describe(const Totals& t, u64 number, u64 ns, u64 ticks) {
    std::string out = "Bind never v1:";
    const auto add = [&out](const char* before, const char* name, u64 value) {
        char text[96];
        std::snprintf(text, sizeof(text), " %s%s=%llu", before, name,
                      static_cast<unsigned long long>(value));
        out += text;
    };
    add("", "line", number);
    add("", "ns", ns);
    add("", "ticks", ticks);
    add("", "copy_bytes", CopyBytes);
    add("", "record_bytes", RecordBytes);
    add("", "save_bytes", SaveBytes);
    add("", "draws", t.draws);
    add("", "dispatches", t.dispatches);
    add("", "moved_t", t.moved);
    add("", "unfed", t.unfed);
    add("", "dropped", t.dropped);
    add("", "large", t.large);
    static constexpr std::array<const char*, Kinds> names{"value", "bank", "bound"};
    for (size_t kind = 0; kind < Kinds; ++kind) {
        add("ranges.", names[kind], t.ranges[kind]);
        add("bytes.", names[kind], t.bytes[kind]);
    }
    add("", "writes", t.writes);
    add("", "inside", t.inside);
    add("", "looked", t.looked);
    add("", "long_over", t.long_over);
    add("over.", "value", t.over_value);
    add("over.", "draw_bank", t.over[0][0]);
    add("over.", "draw_bound", t.over[0][1]);
    add("over.", "dispatch_bank", t.over[1][0]);
    add("over.", "dispatch_bound", t.over[1][1]);
    for (size_t i = 0; i < t.lanes.size(); ++i) {
        const Assumption& with = Assumptions[i];
        const LaneTotals& lane = t.lanes[i];
        char before[16];
        std::snprintf(before, sizeof(before), "N%u.", static_cast<unsigned>(i));
        add(before, "slower", with.slower);
        add(before, "depth", with.depth);
        add(before, "draw_ns", with.draw_ns);
        add(before, "dispatch_ns", with.dispatch_ns);
        add(before, "note_ns", with.note_ns);
        add(before, "save_ns", with.save_ns);
        add(before, "ask_stops", with.ask_stops ? 1 : 0);
        add(before, "hand_t", lane.hand);
        add(before, "notes", lane.notes);
        add(before, "note_t", lane.note_t);
        add(before, "busy_t", lane.busy);
        add(before, "lag_t", lane.lag);
        add(before, "full", lane.full);
        add(before, "full_t", lane.full_t);
        add(before, "over", lane.over);
        add(before, "saves", lane.saves);
        add(before, "save_t", lane.save_t);
        add(before, "waits", lane.waits);
        add(before, "wait_t", lane.wait_t);
        for (const Site site : {Site::Report, Site::Ask, Site::Lend, Site::Cache}) {
            const size_t at = static_cast<size_t>(site);
            char name[32];
            std::snprintf(name, sizeof(name), "%s_t", SiteNames[at]);
            add(before, SiteNames[at], lane.stops[at]);
            add(before, name, lane.stops_t[at]);
        }
    }
    return out;
}

} // namespace Never

/// GPUBack only. Every `now` is a reading of the time stamp counter.
class Meter {
public:
    void Start(u64 ticks_per_us_, bool with_never = false) {
        *this = {};
        ticks_per_us = ticks_per_us_;
        if (with_never) {
            never = std::make_unique<Never::Lanes>(ticks_per_us_);
        }
    }
    /// HEADCHI_BIND_SIM=2, else null.
    [[nodiscard]] Never::Lanes* NeverLanes() const noexcept {
        return never.get();
    }
    /// GPUBack wrote game memory. Only with NeverLanes().
    void NoteWrite(u64 address, u64 size, u64 now) noexcept {
        if (moving) {
            never->NoteInside();
        } else {
            never->Write(address, size, Net(now));
        }
    }

    /// This counter ran for `ticks` since the last `now`: no work of GPUBack's.
    void NoteOwn(u64 ticks) noexcept {
        own += ticks;
        totals.own_t += ticks;
    }
    void NoteFrame() noexcept {
        ++totals.frames;
    }
    void NoteFreeReport() noexcept {
        ++totals.free_reports;
    }

    /// GPUBack routes a draw, from the write notes before it to its packet: what it asks the
    /// buffer cache in there belongs to the draw. A lent call in there is still a stop.
    void EnterDraw() noexcept {
        ++known;
    }
    void LeaveDraw() noexcept {
        --known;
        moving = false;
    }
    /// A site named by itself: the brackets in it are not counted again.
    void EnterSite(Site site, u64 now) noexcept {
        Touch(site, now);
        ++known;
    }
    void LeaveSite() noexcept {
        --known;
    }

    void BeginMove(u64 now) noexcept {
        totals.bad += moving ? 1 : 0;
        moving = true;
        move_start = Net(now);
        move_waited = 0;
    }
    void EndMove(bool dispatch, bool filled, u64 now) noexcept {
        if (!filled) {
            moving = false; // refused before or in the moved part: the render thread does it all
            ++totals.unfilled;
            if (never) {
                never->DropUnit();
            }
            return;
        }
        const s64 end = Net(now);
        if (!moving || end - move_start < move_waited) {
            moving = false;
            ++totals.bad;
            if (never) {
                never->DropUnit();
            }
            return;
        }
        moving = false;
        const u64 ticks = static_cast<u64>(end - move_start - move_waited);
        ++(dispatch ? totals.dispatches : totals.draws);
        (dispatch ? totals.dispatch_t : totals.draw_t) += ticks;
        totals.waited_t += static_cast<u64>(move_waited);
        for (size_t i = 0; i < lanes.size(); ++i) {
            const Assumption& with = Assumptions[i];
            if (dispatch && !Travels(with.policy, Site::Dispatch)) {
                continue; // GPUBack stopped before it and did it itself
            }
            lanes[i].Unit(with, end, ticks, HandTicks(with), totals.lanes[i]);
        }
        if (never) {
            never->EndUnit(dispatch, end, ticks);
        }
    }
    /// GPUBack waited for the render thread.
    void NoteWait(u64 ticks) noexcept {
        if (moving) {
            move_waited += static_cast<s64>(ticks);
        }
    }

    /// Whether this use is no stop of its own; counted here, so that none goes missing unseen.
    [[nodiscard]] bool Belongs(Site site) noexcept {
        if (site == Site::Lend ? !moving : !moving && known == 0) {
            return false;
        }
        ++(site == Site::Lend ? totals.nested : totals.inside);
        return true;
    }
    void Touch(Site site, u64 now) noexcept {
        if (Belongs(site)) {
            return;
        }
        ++totals.touches[static_cast<size_t>(site)];
        const s64 at = Net(now);
        for (size_t i = 0; i < lanes.size(); ++i) {
            const Assumption& with = Assumptions[i];
            if (!Travels(with.policy, site)) {
                lanes[i].Stop(at, site, totals.lanes[i]);
            } else if (site != Site::Dispatch) { // a dispatch pays as a unit
                lanes[i].Hand(HandTicks(with), totals.lanes[i]);
            }
        }
        if (never) {
            never->Touch(site, at);
        }
    }

    [[nodiscard]] bool Moving() const noexcept {
        return moving;
    }
    /// The counts since the last Take; the clocks go on.
    [[nodiscard]] Totals Take() noexcept {
        const Totals out = totals;
        totals = {};
        return out;
    }

private:
    [[nodiscard]] s64 Net(u64 now) const noexcept {
        return static_cast<s64>(now - own);
    }
    [[nodiscard]] u64 HandTicks(const Assumption& with) const noexcept {
        return u64{with.hand_ns} * ticks_per_us / 1000;
    }

    Totals totals{};
    std::array<Lane, Assumptions.size()> lanes{};
    u64 ticks_per_us{1000};
    u64 own{};
    u32 known{};
    bool moving{};
    s64 move_start{};
    s64 move_waited{};
    std::unique_ptr<Never::Lanes> never;
};

/// One line of plain counters: tools read it, nothing is rounded.
/// `number`: 1 for the first line of a session, then one more each time.
[[nodiscard]] inline std::string Describe(const Totals& t, u64 number, u64 ns, u64 ticks,
                                          int plan) {
    std::string out = "Bind sim v2:";
    const auto add = [&out](const char* before, const char* name, u64 value) {
        char text[96];
        std::snprintf(text, sizeof(text), " %s%s=%llu", before, name,
                      static_cast<unsigned long long>(value));
        out += text;
    };
    add("", "line", number);
    add("", "ns", ns);
    add("", "ticks", ticks);
    add("", "plan", static_cast<u64>(plan));
    add("", "depth", Depth);
    add("", "over_per_1000", OverPerThousand);
    add("", "frames", t.frames);
    add("", "draws", t.draws);
    add("", "dispatches", t.dispatches);
    add("", "unfilled", t.unfilled);
    add("", "draw_t", t.draw_t);
    add("", "dispatch_t", t.dispatch_t);
    add("", "waited_t", t.waited_t);
    add("", "own_t", t.own_t);
    add("", "free_reports", t.free_reports);
    add("", "inside", t.inside);
    add("", "nested", t.nested);
    add("", "bad", t.bad);
    for (size_t site = 0; site < Sites; ++site) {
        add("at.", SiteNames[site], t.touches[site]);
    }
    for (size_t i = 0; i < t.lanes.size(); ++i) {
        const Assumption& with = Assumptions[i];
        const LaneTotals& lane = t.lanes[i];
        char before[16];
        std::snprintf(before, sizeof(before), "L%u.", static_cast<unsigned>(i));
        add(before, "travel", with.policy == Policy::Travel ? 1 : 0);
        add(before, "slower", with.slower);
        add(before, "hand_ns", with.hand_ns);
        add(before, "units", lane.units);
        add(before, "moved_t", lane.moved);
        add(before, "hands", lane.hands);
        add(before, "hand_t", lane.hand);
        add(before, "busy_t", lane.busy);
        add(before, "lag_t", lane.lag);
        add(before, "full", lane.full);
        add(before, "full_t", lane.full_t);
        add(before, "over", lane.over);
        add(before, "over_t", lane.over_t);
        for (size_t site = 0; site < Sites; ++site) {
            char name[32];
            std::snprintf(name, sizeof(name), "%s_t", SiteNames[site]);
            add(before, SiteNames[site], lane.stops[site]);
            add(before, name, lane.stops_t[site]);
        }
    }
    return out;
}

/// The boot switch: 1, or 2 with the lanes of Never as well. Anything else is 0, off.
[[nodiscard]] inline int Wanted() noexcept {
    const char* const value = std::getenv("HEADCHI_BIND_SIM");
    if (value == nullptr || value[0] == '\0' || value[1] != '\0') {
        return 0;
    }
    return value[0] == '1' ? 1 : value[0] == '2' ? 2 : 0;
}

/// Set on GPUBack only, only while it counts: off, every hook is one load and a branch.
inline constinit thread_local bool t_on = false;
/// Heap only while it runs, and GPUBack's alone.
inline Meter* g_meter{};
inline int g_plan{};
inline u64 g_lines{};
inline u64 g_since_ns{};
inline u64 g_since_ticks{};

/// Gives the clock to `hook` and takes the hook's own time out of what follows.
template <typename Hook>
void Run(Hook&& hook) noexcept {
    const u64 now = FillCore::Ticks();
    hook(*g_meter, now);
    g_meter->NoteOwn(FillCore::Ticks() - now);
}

inline void Touch(Site site) noexcept {
    if (t_on) [[unlikely]] {
        if (!g_meter->Belongs(site)) { // the clock is read for a stop only
            Run([site](Meter& meter, u64 now) { meter.Touch(site, now); });
        }
    }
}
/// HEADCHI_BIND_SIM=2, on GPUBack: `note` names the ranges of the unit about to be filled
/// (BeginUnit, Bound, Constant). Its time is the counter's own.
template <typename Note>
void NoteUnit(Note&& note) noexcept {
    if (t_on && g_meter->NeverLanes() != nullptr) [[unlikely]] {
        Run([&note](Meter& meter, u64) {
            meter.NeverLanes()->BeginUnit();
            note(*meter.NeverLanes());
        });
    }
}
/// What LateBind's write hooks call on GPUBack while HEADCHI_BIND_SIM=2 counts.
inline void NoteWrite(u64 address, u64 size) noexcept {
    Run([=](Meter& meter, u64 now) { meter.NoteWrite(address, size, now); });
}
inline void BeginMove() noexcept {
    if (t_on) [[unlikely]] {
        Run([](Meter& meter, u64 now) { meter.BeginMove(now); });
    }
}
inline void EndMove(bool dispatch, bool filled) noexcept {
    if (t_on) [[unlikely]] {
        Run([=](Meter& meter, u64 now) { meter.EndMove(dispatch, filled, now); });
    }
}
inline void NoteFreeReport() noexcept {
    if (t_on) [[unlikely]] {
        Run([](Meter& meter, u64) { meter.NoteFreeReport(); });
    }
}
inline void NoteFrame() noexcept {
    if (t_on) [[unlikely]] {
        g_meter->NoteFrame();
    }
}

class DrawScope {
public:
    DrawScope() noexcept : on{t_on} {
        if (on) [[unlikely]] {
            g_meter->EnterDraw();
        }
    }
    ~DrawScope() {
        if (on) [[unlikely]] {
            g_meter->LeaveDraw();
        }
    }
    DrawScope(const DrawScope&) = delete;
    DrawScope& operator=(const DrawScope&) = delete;

private:
    const bool on;
};

class SiteScope {
public:
    explicit SiteScope(Site site) noexcept : on{t_on} {
        if (on) [[unlikely]] {
            Run([site](Meter& meter, u64 now) { meter.EnterSite(site, now); });
        }
    }
    ~SiteScope() {
        if (on) [[unlikely]] {
            g_meter->LeaveSite();
        }
    }
    SiteScope(const SiteScope&) = delete;
    SiteScope& operator=(const SiteScope&) = delete;

private:
    const bool on;
};

/// A wait of GPUBack's for the render thread.
class WaitScope {
public:
    WaitScope() noexcept : begin{t_on ? FillCore::Ticks() : 0} {}
    ~WaitScope() {
        if (begin != 0) [[unlikely]] {
            g_meter->NoteWait(FillCore::Ticks() - begin);
        }
    }
    WaitScope(const WaitScope&) = delete;
    WaitScope& operator=(const WaitScope&) = delete;

private:
    const u64 begin;
};

/// Both clocks at one moment.
struct Instant {
    u64 ns;
    u64 ticks;
};
/// Again when the thread lost its processor in between (100 times at most).
[[nodiscard]] inline Instant ReadBoth() noexcept {
    for (u32 tries = 0;; ++tries) {
        const u64 before = FillCore::NowNs();
        const u64 ticks = FillCore::Ticks();
        if (FillCore::NowNs() - before < 2'000 || tries == 100) {
            return {before, ticks};
        }
    }
}

/// On GPUBack, before its first command. `plan`: HEADCHI_BIND_PLAN. The moved part starts at a
/// draw's vertex and index buffers. The storage buffers are worked out before that either way; the
/// vertex, index and indirect addresses are too with 1, but inside the moved part with 0. The plan
/// this prices leaves all of it to GPUBack: only 1 measures that. `never`: HEADCHI_BIND_SIM=2,
/// which needs HEADCHI_BIND_PLAN=1 and HEADCHI_LATE_BIND off.
inline void Start(int plan, bool never = false) {
    // The counter's rate, over 5 ms of this thread's start.
    const Instant begin = ReadBoth();
    Instant end = begin;
    while (end.ns - begin.ns < 5'000'000) {
        FillCore::Pause();
        end = ReadBoth();
    }
    const u64 per_us = (end.ticks - begin.ticks) * 1000 / (end.ns - begin.ns);
    g_meter = new Meter;
    g_meter->Start(per_us, never);
    g_plan = plan;
    g_lines = 0;
    g_since_ns = FillCore::NowNs();
    g_since_ticks = FillCore::Ticks();
    t_on = true;
    LOG_INFO(HW_GPU,
             "Bind sim: HEADCHI_BIND_SIM=1, HEADCHI_BIND_PLAN={}, {} ticks a microsecond: counts "
             "what a second thread for the buffer work would save; nothing is moved",
             plan, per_us);
    if (never) {
        LateBind::StartFeed(&NoteWrite);
        LOG_INFO(HW_GPU, "Bind never: HEADCHI_BIND_SIM=2: also counts it for a build in which "
                         "GPUBack waits for lent calls and answers only; nothing is moved");
    }
}

/// On the same thread. Does nothing when Start did not run.
inline void Stop() noexcept {
    if (!t_on) {
        return;
    }
    t_on = false;
    if (g_meter->NeverLanes() != nullptr) {
        LateBind::StopFeed();
    }
    delete g_meter;
    g_meter = nullptr;
}

/// Once a batch of commands, between draws.
inline void MaybeReport() {
    if (!t_on) [[likely]] {
        return;
    }
    const u64 now = FillCore::NowNs();
    if (now - g_since_ns < ReportNs) [[likely]] {
        return;
    }
    const u64 ticks = FillCore::Ticks();
    LOG_INFO(HW_GPU, "{}",
             Describe(g_meter->Take(), ++g_lines, now - g_since_ns, ticks - g_since_ticks,
                      g_plan));
    if (Never::Lanes* const never = g_meter->NeverLanes(); never != nullptr) {
        LOG_INFO(HW_GPU, "{}",
                 Never::Describe(never->Take(), g_lines, now - g_since_ns, ticks - g_since_ticks));
    }
    g_meter->NoteOwn(FillCore::Ticks() - ticks);
    g_since_ns = now;
    g_since_ticks = ticks;
}

} // namespace Headchii::BindSim
