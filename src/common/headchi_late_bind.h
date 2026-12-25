// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_LATE_BIND (boot, default 0): what would happen if a draw's buffer work (find, upload,
// bind, describe, fill the packet) ran on a second thread some draws behind GPUBack. Nothing runs
// late here: this only counts, on today's order of work.
//
// GPUBack would keep the command stream, the registers and its own writes to game memory. The
// second thread would read game memory later than GPUBack does today, so every write GPUBack makes
// in between is a hazard. This keeps the reads of the last 16 units (a unit is one filled draw or
// dispatch packet) and tests every write against them:
//   value  stream uniform bytes: GPUBack could copy them into the hand-over, so a write over them
//          forces nothing. Counted: how often the copy is needed at all.
//   word   addresses and sizes: copied as well.
//   bound  the whole range of a synchronized buffer, read or not. Too large to copy.
//   read   the parts of those ranges whose bytes were really read: uploads and compared bank pages.
// A write over a range still in flight makes GPUBack wait for the second thread first (a "flush",
// which empties the window). Two rules are simulated, each for a second thread at most 1, 2, 4, 8
// or 16 units behind:
//   any bound range   what GPUBack must assume when it does not know the buffer cache's dirty
//                     state, which would be the second thread's. The safe design; a high number.
//   ranges read       if it knew. No design can have fewer flushes with ranges read late.
// A lent call empties the window as well and costs the same restart: counted beside the flushes. A
// posted operation would travel in order behind the units and empties nothing: only counted.
// Writes by other threads (a game core's trapped store, results written back) over a range in
// flight cannot be fixed by a flush on GPUBack: counted apart.
// Not seen: stores of the game's cores on pages that are not protected, and the handle words of a
// draw (HandleProgramWord; they would be copied).
//
// 1: count. 2: count and check: the bytes of every stream uniform read of up to 4 KiB are hashed at
// the read and again when its unit leaves the window of 16. Bytes that changed with no write noted
// have a writer these hooks do not see (or a game core stored on an unprotected page).
//
// Every write walks the window: frame times mean nothing while this is on.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "common/common_types.h"
#include "common/logging.h"

namespace Headchii::LateBind {

inline constexpr int Off = 0;
inline constexpr int Count = 1;
inline constexpr int Check = 2;
/// Never from the environment: HEADCHI_BIND_SIM=2 borrows the write hooks. Nothing else here runs.
inline constexpr int Fed = 3;

namespace Detail {
inline std::atomic<int> g_mode_word{0}; ///< Mode() + 1; 0 until the first use
} // namespace Detail

/// Boot switch HEADCHI_LATE_BIND. Any other value than 1 and 2 is off.
[[nodiscard]] inline int Mode() noexcept {
    int word = Detail::g_mode_word.load(std::memory_order_relaxed);
    if (word == 0) [[unlikely]] {
        const char* const value = std::getenv("HEADCHI_LATE_BIND");
        const int parsed = value != nullptr ? std::atoi(value) : Off;
        word = (parsed == Count || parsed == Check ? parsed : Off) + 1;
        Detail::g_mode_word.store(word, std::memory_order_relaxed);
    }
    return word - 1;
}

/// Writes are wanted.
[[nodiscard]] inline bool On() noexcept {
    return Mode() != Off;
}

/// Reads and units are wanted as well: this file's own counter runs.
[[nodiscard]] inline bool Counting() noexcept {
    const int mode = Mode();
    return mode == Count || mode == Check;
}

using Feed = void (*)(u64 address, u64 size) noexcept;
/// Mode Fed: who gets this thread's writes. Set on GPUBack only.
inline constinit thread_local Feed t_feed = nullptr;

/// Only while the switch is off. From here on this thread's writes go to `feed`.
inline void StartFeed(Feed feed) noexcept {
    t_feed = feed;
    Detail::g_mode_word.store(Fed + 1, std::memory_order_relaxed);
}
inline void StopFeed() noexcept {
    Detail::g_mode_word.store(Off + 1, std::memory_order_relaxed);
    t_feed = nullptr;
}

/// How a read could reach a second thread.
enum class Class : u8 {
    Value, ///< stream uniform bytes: GPUBack could copy them at its place
    Word,  ///< one or two words (addresses, sizes): copied as well
    Bound, ///< a synchronized range, whether its bytes were read or not
    Read,  ///< bytes read in place: an upload, a compared bank page
    Count,
};
inline constexpr size_t Classes = static_cast<size_t>(Class::Count);

/// Reads `size` bytes of game memory at device address `address` (Check mode).
using Reader = void (*)(void* context, u64 address, u8* out, u32 size);

inline constexpr u32 MaxWindow = 16;
inline constexpr u32 Slots = MaxWindow + 1; ///< the units of the largest window and the open one
inline constexpr std::array<u32, 5> Windows{1, 2, 4, 8, 16};
inline constexpr size_t LargestWindow = Windows.size() - 1;
inline constexpr u32 MaxReads = 1024;  ///< a unit; more are dropped and counted
inline constexpr u32 HashBytes = 4096; ///< Check: longer reads are not hashed

/// Which reads a write must not pass.
enum Rule : size_t {
    AnyBound, ///< Class::Bound and Class::Read
    OnlyRead, ///< Class::Read
    Rules,
};

struct Totals {
    using ByWindow = std::array<u64, Windows.size()>;
    u64 draws{};
    u64 dispatches{};
    std::array<u64, Classes> reads{};
    std::array<u64, Classes> read_bytes{};
    u64 reads_dropped{};
    u64 own_writes{};
    u64 foreign_writes{};
    /// Flushes by rule and window: a write of GPUBack's over a range in flight, by whose range the
    /// newest one hit is.
    std::array<ByWindow, Rules> flush_draw{};
    std::array<ByWindow, Rules> flush_dispatch{};
    u64 lent{};         ///< lent calls (GPUBack parks: the window empties)
    u64 lent_restart{}; ///< those with a unit filled since the last one: a restart each
    u64 posted{};       ///< posted operations that may write game memory
    /// GPUBack's writes over values and words still in flight (window 16): the copy was needed.
    /// Counted once a read.
    u64 value_overwritten{};
    u64 word_overwritten{};
    /// Other threads' writes over reads in flight (window 16), by class.
    std::array<u64, Classes> foreign_hits{};
    // Check.
    u64 hashed{};
    u64 changed_noted{};  ///< bytes changed, a write over them was noted
    u64 changed_unseen{}; ///< bytes changed, no write noted
    u64 changed_unseen_session{};
};

/// Read, EndUnit, Drop, Lent and Posted: GPUBack only. Write: any thread.
class Window {
public:
    /// GPUBack, while it fills a unit, read [address, address + size). `reader` with `context`
    /// reads the bytes again (Check mode, values; null: not hashed).
    void Read(Class cls, u64 address, u64 size, void* context = nullptr,
              Reader reader = nullptr) noexcept {
        if (size == 0) {
            return;
        }
        ReadRange read{address, address + size, 0, context, reader, cls, false, false};
        if (check && reader != nullptr && cls == Class::Value && size <= HashBytes) {
            read.hash = Hash(read); // outside the lock: the reader is not ours
            read.hashed = true;
        }
        const Lock lock{*this};
        ++totals.reads[static_cast<size_t>(cls)];
        totals.read_bytes[static_cast<size_t>(cls)] += size;
        Unit& unit = units[open % Slots];
        if (unit.count == MaxReads) {
            ++totals.reads_dropped;
            return;
        }
        totals.hashed += read.hashed ? 1 : 0;
        unit.reads[unit.count++] = read;
    }

    /// The open unit was not pushed (it is lent: the render thread reads for itself).
    void Drop() noexcept {
        const Lock lock{*this};
        units[open % Slots].count = 0;
    }

    /// The unit GPUBack filled is complete (its packet is pushed).
    void EndUnit(bool dispatch) noexcept {
        // The slot the next unit takes holds the unit that leaves the largest window now. Only
        // `written` changes on another thread, so its bytes are hashed before the lock.
        Unit& oldest = units[(open + 1) % Slots];
        std::array<bool, MaxReads> changed{};
        if (check) {
            for (u32 i = 0; i < oldest.count; ++i) {
                const ReadRange& read = oldest.reads[i];
                changed[i] = read.hashed && Hash(read) != read.hash;
            }
        }
        const Lock lock{*this};
        for (u32 i = 0; i < oldest.count; ++i) {
            if (!changed[i]) {
                continue;
            }
            if (oldest.reads[i].written) {
                ++totals.changed_noted;
            } else {
                ++totals.changed_unseen;
                ++totals.changed_unseen_session;
            }
        }
        oldest.count = 0;
        oldest.dispatch = false;
        ++(dispatch ? totals.dispatches : totals.draws);
        units[open % Slots].dispatch = dispatch;
        ++open;
    }

    /// Game memory [address, address + size) was written (device address), after the bytes
    /// landed. `own`: by GPUBack itself, in its order of work.
    void Write(u64 address, u64 size, bool own) noexcept {
        if (size == 0) {
            return;
        }
        constexpr u64 None = ~u64{0};
        const Lock lock{*this};
        ++(own ? totals.own_writes : totals.foreign_writes);
        const u64 end = address + size;
        const u64 in_flight = flushed[AnyBound][LargestWindow];
        // The newest unit hit, by rule: [0] a draw's, [1] a dispatch's.
        std::array<std::array<u64, 2>, Rules> newest;
        newest.fill({None, None});
        // Complete units only: the open one reads after this write on both threads.
        const u64 first = open > MaxWindow ? open - MaxWindow : 0;
        for (u64 number = open; number-- > first;) {
            Unit& unit = units[number % Slots];
            for (u32 i = 0; i < unit.count; ++i) {
                ReadRange& read = unit.reads[i];
                if (address >= read.end || read.begin >= end) {
                    continue;
                }
                const bool seen = read.written;
                read.written = true;
                if (!own) {
                    if (number >= in_flight) {
                        ++totals.foreign_hits[static_cast<size_t>(read.cls)];
                    }
                    continue;
                }
                if (read.cls == Class::Value || read.cls == Class::Word) {
                    if (!seen && number >= in_flight) {
                        ++(read.cls == Class::Value ? totals.value_overwritten
                                                    : totals.word_overwritten);
                    }
                    continue;
                }
                const size_t kind = unit.dispatch ? 1 : 0;
                // The loop goes from the newest unit down: the first hit is the newest.
                if (newest[AnyBound][kind] == None) {
                    newest[AnyBound][kind] = number;
                }
                if (read.cls == Class::Read && newest[OnlyRead][kind] == None) {
                    newest[OnlyRead][kind] = number;
                }
            }
        }
        if (!own) {
            return;
        }
        for (size_t rule = 0; rule < Rules; ++rule) {
            for (size_t w = 0; w < Windows.size(); ++w) {
                // In flight for this window: complete, not flushed, at most Windows[w] behind.
                const u64 oldest = open > Windows[w] ? open - Windows[w] : 0;
                const u64 from = (std::max)(oldest, flushed[rule][w]);
                const auto hit = [from](u64 number) { return number != None && number >= from; };
                const bool draw = hit(newest[rule][0]);
                if (!draw && !hit(newest[rule][1])) {
                    continue;
                }
                ++(draw ? totals.flush_draw : totals.flush_dispatch)[rule][w];
                flushed[rule][w] = open;
            }
        }
    }

    /// GPUBack parks until the render thread ran a call. `unit`: the call is a draw or a dispatch,
    /// whose own reads on GPUBack so far belong to no unit.
    void Lent(bool unit) noexcept {
        const Lock lock{*this};
        ++totals.lent;
        if (last_lent != open) {
            ++totals.lent_restart;
            last_lent = open;
        }
        for (auto& windows : flushed) {
            windows.fill(open);
        }
        if (unit) {
            units[open % Slots].count = 0;
        }
    }

    /// GPUBack posted an operation that may write game memory. It would queue behind the units.
    void Posted() noexcept {
        const Lock lock{*this};
        ++totals.posted;
    }

    /// A new session: nothing of the last one is in flight (its readers are gone).
    void Reset(bool check_mode) noexcept {
        const Lock lock{*this};
        for (Unit& unit : units) {
            unit.count = 0;
            unit.dispatch = false;
        }
        for (auto& windows : flushed) {
            windows.fill(open);
        }
        last_lent = open;
        check = check_mode;
    }

    /// The totals since the last call, and clears them (the session's count of unseen changes
    /// stays).
    [[nodiscard]] Totals Take() noexcept {
        const Lock lock{*this};
        const Totals taken = totals;
        totals = {};
        totals.changed_unseen_session = taken.changed_unseen_session;
        return taken;
    }

private:
    struct ReadRange {
        u64 begin;
        u64 end;
        u64 hash;
        void* context;
        Reader reader;
        Class cls;
        bool hashed;
        bool written; ///< a noted write landed on it since the read
    };
    struct Unit {
        std::array<ReadRange, MaxReads> reads;
        u32 count{};
        bool dispatch{};
    };
    struct Lock {
        explicit Lock(Window& window_) noexcept : window{window_} {
            while (window.busy.test_and_set(std::memory_order_acquire)) {
            }
        }
        ~Lock() {
            window.busy.clear(std::memory_order_release);
        }
        Lock(const Lock&) = delete;
        Lock& operator=(const Lock&) = delete;
        Window& window;
    };

    [[nodiscard]] static u64 Hash(const ReadRange& read) noexcept {
        std::array<u8, HashBytes> bytes{}; // a page that is gone may leave them unwritten
        const u32 size = static_cast<u32>(read.end - read.begin);
        read.reader(read.context, read.begin, bytes.data(), size);
        u64 hash = 0xcbf29ce484222325ULL; // FNV-1a
        for (u32 i = 0; i < size; ++i) {
            hash = (hash ^ bytes[i]) * 0x100000001b3ULL;
        }
        return hash;
    }

    std::atomic_flag busy{};
    std::array<Unit, Slots> units{};
    u64 open{};                                                 ///< number of the unit being filled
    std::array<std::array<u64, Windows.size()>, Rules> flushed{}; ///< units below it are done
    u64 last_lent{}; ///< `open` at the last lent call
    Totals totals{};
    bool check{};
};

inline Window g_window;

/// This thread filled a unit: its writes are GPUBack's own.
inline thread_local bool t_back = false;

/// One line of the totals, per 1000 units where that helps. `seconds`: the time they cover.
[[nodiscard]] inline std::string Describe(const Totals& t, double seconds, int mode) {
    const double units = static_cast<double>((std::max<u64>)(t.draws + t.dispatches, 1));
    const auto per_unit = [units](u64 value) { return static_cast<double>(value) / units; };
    const auto per_k = [&per_unit](u64 value) { return per_unit(value) * 1000.0; };
    const auto number = [](u64 value) { return static_cast<unsigned long long>(value); };
    std::string line;
    const auto add = [&line](const char* format, auto... values) {
        char text[512];
        std::snprintf(text, sizeof(text), format, values...);
        line += text;
    };
    add("Late bind (HEADCHI_LATE_BIND=%d) %.1f s: %llu draws, %llu dispatches filled; ", mode,
        seconds, number(t.draws), number(t.dispatches));
    add("a unit reads %.2f values (%.0f bytes), %.2f words, %.2f bound ranges (%.0f bytes), of "
        "them %.2f parts really read (%.0f bytes); dropped %llu (must be 0); ",
        per_unit(t.reads[0]), per_unit(t.read_bytes[0]), per_unit(t.reads[1]), per_unit(t.reads[2]),
        per_unit(t.read_bytes[2]), per_unit(t.reads[3]), per_unit(t.read_bytes[3]),
        number(t.reads_dropped));
    add("per 1000 units: writes by GPUBack %.0f, by other threads %.0f, lent calls %.0f (%.0f "
        "after a unit: a restart each), posted operations that may write %.0f; ",
        per_k(t.own_writes), per_k(t.foreign_writes), per_k(t.lent), per_k(t.lent_restart),
        per_k(t.posted));
    static constexpr std::array<const char*, Rules> names{"any bound range", "only ranges read"};
    for (size_t rule = 0; rule < Rules; ++rule) {
        const auto& draw = t.flush_draw[rule];
        const auto& dispatch = t.flush_dispatch[rule];
        add("flushes per 1000 units, window 1/2/4/8/16, %s: by a draw's %.0f/%.0f/%.0f/%.0f/%.0f, "
            "by a dispatch's %.0f/%.0f/%.0f/%.0f/%.0f; ",
            names[rule], per_k(draw[0]), per_k(draw[1]), per_k(draw[2]), per_k(draw[3]),
            per_k(draw[4]), per_k(dispatch[0]), per_k(dispatch[1]), per_k(dispatch[2]),
            per_k(dispatch[3]), per_k(dispatch[4]));
    }
    add("written again in flight per 1000 units: values %.0f, words %.0f; other threads' writes "
        "over reads in flight: values %llu, words %llu, bound %llu, read %llu; ",
        per_k(t.value_overwritten), per_k(t.word_overwritten), number(t.foreign_hits[0]),
        number(t.foreign_hits[1]), number(t.foreign_hits[2]), number(t.foreign_hits[3]));
    if (mode == Check) {
        add("check: %llu hashed, %llu changed with a write noted, %llu with none (%llu this "
            "session; a writer without a hook or a game core on an unprotected page)",
            number(t.hashed), number(t.changed_noted), number(t.changed_unseen),
            number(t.changed_unseen_session));
    } else {
        line += "not checked (2 checks)";
    }
    return line;
}

/// GPUBack, after a unit: the line every 10 s.
inline void MaybeReport() {
    static u32 calls = 0;
    static std::chrono::steady_clock::time_point last{};
    if ((++calls & 0x3FF) != 0) [[likely]] {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (last == std::chrono::steady_clock::time_point{}) {
        last = now;
        (void)g_window.Take();
        return;
    }
    if (now - last < std::chrono::seconds{10}) {
        return;
    }
    const double seconds = std::chrono::duration<double>(now - last).count();
    last = now;
    LOG_INFO(HW_GPU, "{}", Describe(g_window.Take(), seconds, Mode()));
}

// The hooks. Each is one load and a branch while the switch is off.

inline void Read(Class cls, u64 address, u64 size, void* context = nullptr,
                 Reader reader = nullptr) noexcept {
    if (Counting()) [[unlikely]] {
        t_back = true;
        g_window.Read(cls, address, size, context, reader);
    }
}
/// `filled` false: the unit was not pushed, its reads are forgotten.
inline void EndUnit(bool dispatch, bool filled) {
    if (Counting()) [[unlikely]] {
        t_back = true;
        if (!filled) {
            g_window.Drop();
            return;
        }
        g_window.EndUnit(dispatch);
        MaybeReport();
    }
}
/// After a write to game memory landed, on any thread.
inline void Write(u64 address, u64 size) noexcept {
    if (const int mode = Mode(); mode != Off) [[unlikely]] {
        if (mode != Fed) {
            g_window.Write(address, size, t_back);
        } else if (t_feed != nullptr) {
            t_feed(address, size);
        }
    }
}
inline void Lent(bool unit) noexcept {
    if (Counting()) [[unlikely]] {
        g_window.Lent(unit);
    }
}
inline void Posted() noexcept {
    if (Counting()) [[unlikely]] {
        g_window.Posted();
    }
}
inline void Reset() noexcept {
    if (Counting()) [[unlikely]] {
        g_window.Reset(Mode() == Check);
    }
}

} // namespace Headchii::LateBind
