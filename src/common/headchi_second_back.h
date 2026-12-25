// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_SECOND_BACK=1 (boot, default off, a measurement): what would it cost GPUBack to test each
// of its stores to game memory against the units a second Back thread has not finished?
//
// With such a thread the buffer cache works some units behind GPUBack (a unit is one draw or
// dispatch) and reads game memory late. Before GPUBack stores over memory a waiting unit still has
// to read, it must keep a copy of that page. So every store is tested first. This runs that test
// for real, with its tables, on GPUBack, and times one store in 61. There is NO second thread, NO
// page is read or copied, and nothing the emulator does depends on the result.
//
// The most a store can cost: the last 16 units always count as waiting. A real second thread is
// often further on, and a wait for it empties the list.
//
// Not in the time: the copy of a page (counted: `copies`), the entry of a unit in the tables (it
// belongs to the price of a hand-over), and the way to this hook. Where a store knows only its
// address on the card, the look-up of the game's address is timed apart (`find_*`).
//
// Must be 0 in the line: dropped.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include "common/common_types.h"
#include "common/headchi_fill_core.h"
#include "common/headchi_late_bind.h"
#include "common/logging.h"

namespace Headchii::SecondBack {

inline constexpr u64 Depth = 16; ///< units that count as waiting
inline constexpr u32 PageBits = 12;
inline constexpr u64 PageBytes = u64{1} << PageBits;
inline constexpr size_t Copies = 64; ///< pages that can be kept at a time
inline constexpr u32 MaxRanges = 256;
/// Constants up to these travel by value with the unit: a store over them needs nothing.
inline constexpr u32 ValueBytes = 4096;
inline constexpr u32 RecordBytes = 32 * 1024;
/// One store in this many is timed. A prime, so that no pattern of the game's falls in step.
inline constexpr u32 Every = 61;
/// A timed piece of this many ticks (10 us at 3.2 GHz) or more was most likely interrupted: apart.
inline constexpr u64 LongTicks = 32'000;
inline constexpr u64 ReportNs = 10'000'000'000;

/// The boot switch. Anything but "1" is off.
[[nodiscard]] inline bool Parse(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

/// Pieces of work that were timed. `clock`: as many empty readings, each right before its piece.
struct Timed {
    u64 count{};
    u64 ticks{};
    u64 clock{};
    u64 longs{}; ///< LongTicks or more: not in the three above
    u64 long_ticks{};

    void Add(u64 empty, u64 begin, u64 end) noexcept {
        if (end - empty >= LongTicks) [[unlikely]] {
            ++longs;
            long_ticks += end - begin;
            return;
        }
        ++count;
        ticks += end - begin;
        clock += begin - empty;
    }
};

struct Counts {
    u64 units{};
    u64 ranges{};  ///< read in place, over all units
    u64 dropped{}; ///< must be 0: ranges past MaxRanges
    u64 writes{};  ///< stores of GPUBack's
    u64 bytes{};
    u64 looked{};  ///< not ruled out by the first look at all units together
    u64 over{};    ///< over a range a waiting unit reads in place
    u64 need{};    ///< of them: a page had to be copied first
    u64 copies{};  ///< pages of PageBytes
    u64 kept{};    ///< pages an earlier copy serves
    u64 no_room{}; ///< pages without a free place: a real one waits for the second thread
    u64 finds{};   ///< stores whose address had to be looked up
    Timed test{};
    Timed find{};
};

/// One bit for each of 64 slices of 64 KiB: a cheap "surely not here".
[[nodiscard]] inline u64 SliceMask(u64 begin, u64 end) noexcept {
    const u64 first = begin >> 16;
    const u64 last = (end - 1) >> 16;
    if (last - first >= 63) {
        return ~u64{0};
    }
    u64 mask = 0;
    for (u64 slice = first; slice <= last; ++slice) {
        mask |= u64{1} << (slice & 63);
    }
    return mask;
}

/// GPUBack's alone.
class Table {
public:
    // ---- a unit: BeginUnit, then Bound and Constant for each range it reads, then EndUnit ----

    void BeginUnit() noexcept {
        slots[units % Depth].count = 0;
        reads = 0;
        by_value = 0;
    }
    /// A range the second thread reads where it lies.
    void Bound(u64 address, u64 size) noexcept {
        if (address == 0 || size == 0) {
            return; // nothing bound
        }
        Unit& unit = slots[units % Depth];
        if (unit.count == MaxRanges) {
            ++counts.dropped;
            return;
        }
        unit.ranges[unit.count++] = {address, address + size};
        reads |= SliceMask(address, address + size);
    }
    /// `bytes`: what the shader reads of the `bound` bytes the buffer has.
    void Constant(u64 address, u32 bytes, u32 bound) noexcept {
        if (address == 0 || bytes == 0) {
            return;
        }
        if (bytes <= ValueBytes && by_value + bytes <= RecordBytes) {
            by_value += bytes;
            return;
        }
        Bound(address, (std::max)(bytes, bound));
    }
    void EndUnit() noexcept {
        const u64 slot = units % Depth;
        counts.ranges += slots[slot].count;
        ++counts.units;
        masks[slot] = reads;
        any = 0;
        for (const u64 mask : masks) {
            any |= mask;
        }
        ++units;
    }

    // ---- a store ----

    void Write(u64 address, u64 size) noexcept {
        if (size == 0) {
            return;
        }
        ++counts.writes;
        counts.bytes += size;
        if (--until_test != 0) [[likely]] {
            Test(address, size);
            return;
        }
        until_test = Every;
        const u64 empty = FillCore::Ticks();
        const u64 begin = FillCore::Ticks();
        Test(address, size);
        counts.test.Add(empty, begin, FillCore::Ticks());
    }
    /// The look-up of a store's address in game memory.
    template <typename Find>
    [[nodiscard]] auto TimeFind(Find&& find) {
        ++counts.finds;
        if (--until_find != 0) [[likely]] {
            return find();
        }
        until_find = Every;
        const u64 empty = FillCore::Ticks();
        const u64 begin = FillCore::Ticks();
        auto found = find();
        counts.find.Add(empty, begin, FillCore::Ticks());
        return found;
    }

    /// The counts since the last call. The waiting units stay.
    [[nodiscard]] Counts Take() noexcept {
        return std::exchange(counts, {});
    }

private:
    struct Range {
        u64 begin;
        u64 end;
    };
    struct Unit {
        u32 count{};
        std::array<Range, MaxRanges> ranges;
    };
    struct Copy {
        u64 at{}; ///< units handed over when it was made; it serves those before
        u64 page{};
    };

    [[nodiscard]] u64 Oldest() const noexcept {
        return units - (std::min)(units, Depth);
    }

    void Test(u64 address, u64 size) noexcept {
        const u64 end = address + size;
        const u64 slices = SliceMask(address, end);
        if ((any & slices) == 0) {
            return;
        }
        ++counts.looked;
        if (Newest(address, end, slices) == units) [[likely]] {
            return;
        }
        ++counts.over;
        bool need = false;
        for (u64 page = address >> PageBits; page <= (end - 1) >> PageBits; ++page) {
            const u64 at = page << PageBits;
            const u64 hit =
                Newest((std::max)(address, at), (std::min)(end, at + PageBytes), slices);
            if (hit != units) {
                need |= Keep(page, hit);
            }
        }
        counts.need += need ? 1 : 0;
    }
    /// The newest waiting unit that reads [begin, end) in place; `units`: none.
    [[nodiscard]] u64 Newest(u64 begin, u64 end, u64 slices) const noexcept {
        const u64 oldest = Oldest();
        for (u64 number = units; number > oldest;) {
            const u64 slot = --number % Depth;
            if ((masks[slot] & slices) == 0) {
                continue;
            }
            const Unit& unit = slots[slot];
            for (u32 i = 0; i < unit.count; ++i) {
                if (unit.ranges[i].begin < end && begin < unit.ranges[i].end) {
                    return number;
                }
            }
        }
        return units;
    }
    /// `page` has to stay as it is for unit `hit`. True: no earlier copy serves it.
    [[nodiscard]] bool Keep(u64 page, u64 hit) noexcept {
        const u64 finished = Oldest();
        Copy* place = nullptr;
        for (Copy& copy : copies) {
            if (copy.at > hit && copy.page == page) {
                ++counts.kept;
                return false;
            }
            if (place == nullptr && copy.at <= finished) {
                place = &copy; // every unit it was for is finished
            }
        }
        if (place == nullptr) {
            ++counts.no_room;
            return true;
        }
        *place = {units, page}; // a real one copies the page's bytes here
        ++counts.copies;
        return true;
    }

    u64 any{};                        ///< all of `masks`
    std::array<u64, Depth> masks{};   ///< SliceMask of all ranges of unit n, at n % Depth
    u64 units{};                      ///< handed over so far
    std::array<Copy, Copies> copies{};
    u64 reads{};                      ///< of the unit being entered
    u32 by_value{};
    u32 until_test{Every};
    u32 until_find{Every};
    Counts counts{};
    std::array<Unit, Depth> slots{};
};

/// One line of plain counters.
[[nodiscard]] inline std::string Describe(const Counts& c, u64 number, u64 ns, u64 ticks) {
    std::string out = "Store test v1:";
    const auto add = [&out](const char* name, u64 value) {
        char text[64];
        std::snprintf(text, sizeof(text), " %s=%llu", name, static_cast<unsigned long long>(value));
        out += text;
    };
    add("line", number);
    add("ns", ns);
    add("ticks", ticks);
    add("depth", Depth);
    add("every", Every);
    add("long_from", LongTicks);
    add("units", c.units);
    add("ranges", c.ranges);
    add("dropped", c.dropped);
    add("writes", c.writes);
    add("bytes", c.bytes);
    add("looked", c.looked);
    add("over", c.over);
    add("need", c.need);
    add("copies", c.copies);
    add("copy_bytes", c.copies * PageBytes);
    add("kept", c.kept);
    add("no_room", c.no_room);
    add("test_timed", c.test.count);
    add("test_t", c.test.ticks);
    add("test_clock_t", c.test.clock);
    add("test_long", c.test.longs);
    add("test_long_t", c.test.long_ticks);
    add("finds", c.finds);
    add("find_timed", c.find.count);
    add("find_t", c.find.ticks);
    add("find_clock_t", c.find.clock);
    add("find_long", c.find.longs);
    add("find_long_t", c.find.long_ticks);
    add("end", 1);
    return out;
}

/// GPUBack's, and only while it runs; null on every other thread.
inline constinit thread_local Table* t_table = nullptr;
inline std::unique_ptr<Table> g_table;
inline u64 g_lines{};
inline u64 g_since_ns{};
inline u64 g_since_ticks{};

// The hooks. Each is one load and a branch while the switch is off and on every other thread.

/// `note` names the ranges of the unit about to be filled (Bound, Constant).
template <typename Note>
void NoteUnit(Note&& note) {
    if (t_table != nullptr) [[unlikely]] {
        t_table->BeginUnit();
        note(*t_table);
        t_table->EndUnit();
    }
}
/// `find` looks up the address in game memory of a store that is about to be noted.
template <typename Find>
[[nodiscard]] auto FindForStore(Find&& find) {
    if (t_table != nullptr) [[unlikely]] {
        return t_table->TimeFind(find);
    }
    return find();
}

/// On GPUBack, before its first command. Borrows the write notes of HEADCHI_LATE_BIND, which has to
/// be off: they name every store of this thread, right after it. That is late for a real test, and
/// the same price.
inline void Start() {
    g_table = std::make_unique<Table>();
    t_table = g_table.get();
    g_lines = 0;
    g_since_ns = FillCore::NowNs();
    g_since_ticks = FillCore::Ticks();
    LateBind::StartFeed([](u64 address, u64 size) noexcept { t_table->Write(address, size); });
    LOG_INFO(HW_GPU, "Second back: HEADCHI_SECOND_BACK=1: tests every store of GPUBack's against "
                     "the last 16 units and times it; no second thread, no copies, nothing is "
                     "changed");
}
/// On the same thread. Does nothing when Start did not run.
inline void Stop() noexcept {
    if (t_table == nullptr) {
        return;
    }
    LateBind::StopFeed();
    t_table = nullptr;
    g_table.reset();
}
/// Once a batch of commands, between units.
inline void MaybeReport() {
    if (t_table == nullptr) [[likely]] {
        return;
    }
    const u64 now = FillCore::NowNs();
    if (now - g_since_ns < ReportNs) [[likely]] {
        return;
    }
    const u64 ticks = FillCore::Ticks();
    LOG_INFO(HW_GPU, "{}",
             Describe(t_table->Take(), ++g_lines, now - g_since_ns, ticks - g_since_ticks));
    g_since_ns = now;
    g_since_ticks = ticks;
}

} // namespace Headchii::SecondBack
