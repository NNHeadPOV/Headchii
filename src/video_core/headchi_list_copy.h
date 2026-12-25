// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_LIST_COPY: the second copy of the queued command lists, made cheaper.
//
// The submit copies every entry's words on the game's thread. When a semaphore acquire that held
// the channel is released, the front copies the words of all lists still queued again
// (DmaPusher::Step, Push): the game may have written them after the submit and before the release.
// That copy is needed, and so is its moment. Copying at the parse instead would be too late (the
// game may be refilling the memory for a later frame), and at a release nothing tells whether
// another acquire further on will hold the channel and make this copy useless. So the same words
// are copied at the same point, in the same order. What changes is how:
//   pages     each 4 KiB GPU page is translated once per refresh, not once per entry;
//   together  the lines of the next entries are asked for before the first of them is copied.
//             The words were last written on another core: one entry after the other, each waits
//             for its own line;
//   joined    entries that lie one after the other in memory are one copy (their place in the
//             list's words is one after the other anyway);
//   inline    copies of up to 64 bytes are a few moves, not a call.
// A page without a host pointer (unmapped, sparse without memory, outside the address space) sends
// the whole entry through ReadBlockUnsafe, as before.
//
// 0 (default): the old path. 1: the above.
// 2: the old path runs first and its words are used, read when they are read today. Then the new
//    copy goes into a buffer beside it and every byte is compared. The game may write between the
//    two reads: entries that differ are read again both ways, and if the two agree then, the entry
//    counts as "changed meanwhile", not as different.
// 3: the old path, counted and timed (to compare its time with 1 in the same build).
// One line in the log every 10 s while on, or every HEADCHI_PROFILE_WINDOW_MS.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>

#include <fmt/format.h>

#include "common/common_types.h"

namespace Headchii::ListCopy {

inline constexpr int Off = 0;
inline constexpr int On = 1;
inline constexpr int Check = 2;
inline constexpr int CountOld = 3;

/// Exactly "1", "2" and "3" are settings, anything else is off.
[[nodiscard]] constexpr int ParseMode(std::string_view value) noexcept {
    return value == "1" ? On : value == "2" ? Check : value == "3" ? CountOld : Off;
}

namespace Detail {
/// Mode() + 1; 0 until the first use.
inline std::atomic<int> g_mode_word{0};
} // namespace Detail

/// Boot switch HEADCHI_LIST_COPY.
[[nodiscard]] inline int Mode() noexcept {
    int word = Detail::g_mode_word.load(std::memory_order_relaxed);
    if (word == 0) [[unlikely]] {
        const char* const value = std::getenv("HEADCHI_LIST_COPY");
        word = (value != nullptr ? ParseMode(value) : Off) + 1;
        Detail::g_mode_word.store(word, std::memory_order_relaxed);
    }
    return word - 1;
}

inline constexpr u64 PageSize = 0x1000;
inline constexpr size_t LineSize = 64;

/// Since the last line in the log.
struct Stats {
    u64 refreshes{};
    u64 entries{};
    u64 again{}; ///< of them, copied by an earlier refresh too and not run in between
    u64 bytes{};
    u64 nanoseconds{};     ///< in the copy that is used (modes 1 and 3)
    u64 copies{};          ///< mode 1, 2: copies made after joining
    u64 pages{};           ///< mode 1, 2: pages translated
    u64 old_way{};         ///< mode 1, 2: entries sent through ReadBlockUnsafe
    u64 compared{};        ///< mode 2: entries compared
    u64 changed{};         ///< mode 2: differed once, agreed when read again
    u64 differ{};          ///< mode 2: differed twice. Must be 0
};

/// One entry: where its words are and where they go.
struct Entry {
    u64 address{};
    u8* dest{};
    size_t bytes{};
};

/// Host pointers of the GPU pages one refresh has met. Not kept from one refresh to the next.
class Pages {
public:
    /// The host memory of `address`, or null. `translate` gives the host pointer of a page's start.
    template <typename Translate>
    [[nodiscard]] const u8* Find(u64 address, Translate&& translate, u64& translated) {
        const u64 page = address & ~(PageSize - 1);
        Slot& slot = slots[static_cast<size_t>(address / PageSize) & (slots.size() - 1)];
        if (slot.host == nullptr || slot.page != page) {
            ++translated;
            slot.host = translate(page);
            slot.page = page;
            if (slot.host == nullptr) {
                return nullptr;
            }
        }
        return slot.host + (address - page);
    }

private:
    struct Slot {
        u64 page{};
        const u8* host{}; ///< null: empty
    };
    std::array<Slot, 8> slots{};
};

/// memcpy; 4 to 64 bytes without a call.
inline void CopyWords(u8* dest, const u8* source, size_t bytes) noexcept {
    // Both ends, overlapping in the middle: every byte is written, none outside the range.
    const auto ends = [&]<size_t N>(std::integral_constant<size_t, N>) {
        std::array<u8, N> first;
        std::array<u8, N> last;
        std::memcpy(first.data(), source, N);
        std::memcpy(last.data(), source + bytes - N, N);
        std::memcpy(dest, first.data(), N);
        std::memcpy(dest + bytes - N, last.data(), N);
    };
    if (bytes < 4 || bytes > 64) {
        std::memcpy(dest, source, bytes);
    } else if (bytes <= 8) {
        ends(std::integral_constant<size_t, 4>{});
    } else if (bytes <= 16) {
        ends(std::integral_constant<size_t, 8>{});
    } else if (bytes <= 32) {
        ends(std::integral_constant<size_t, 16>{});
    } else {
        ends(std::integral_constant<size_t, 32>{});
    }
}

/// Copies waiting for their lines.
class Batch {
public:
    void Add(u8* dest, const u8* source, size_t bytes, Stats& s) {
        // Lines after these few follow in order: the processor fetches them ahead on its own.
        const size_t ahead = (std::min)(bytes, 4 * LineSize);
        for (size_t at = 0; at < ahead; at += LineSize) {
            __builtin_prefetch(source + at);
        }
        __builtin_prefetch(source + ahead - 1);
        waiting += bytes;
        if (count != 0) {
            Copy& last = copies[count - 1];
            if (last.source + last.bytes == source && last.dest + last.bytes == dest) {
                last.bytes += bytes;
                if (waiting >= MaxBytes) {
                    Flush(s);
                }
                return;
            }
        }
        copies[count++] = {dest, source, bytes};
        if (count == copies.size() || waiting >= MaxBytes) {
            Flush(s);
        }
    }

    /// Makes the waiting copies, in the order they were added.
    void Flush(Stats& s) {
        for (size_t i = 0; i < count; ++i) {
            CopyWords(copies[i].dest, copies[i].source, copies[i].bytes);
        }
        s.copies += count;
        count = 0;
        waiting = 0;
    }

private:
    struct Copy {
        u8* dest;
        const u8* source;
        size_t bytes;
    };
    static constexpr size_t MaxBytes = 4096;
    std::array<Copy, 32> copies;
    size_t count{};
    size_t waiting{};
};

/// Copies entry(0) .. entry(count - 1), in order. All copies are made when it returns.
/// Returns their bytes. translate(page): the page's host pointer or null.
/// old_way(entry): ReadBlockUnsafe.
template <typename GetEntry, typename Translate, typename OldWay>
size_t CopyEntries(size_t count, Pages& pages, Stats& s, GetEntry&& entry, Translate&& translate,
                 OldWay&& old_way) {
    Batch batch;
    size_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        const Entry e = entry(i);
        total += e.bytes;
        for (size_t done = 0; done < e.bytes;) {
            const u64 address = e.address + done;
            const size_t bytes = (std::min)(
                e.bytes - done, static_cast<size_t>(PageSize - (address & (PageSize - 1))));
            const u8* const source = pages.Find(address, translate, s.pages);
            if (source == nullptr) [[unlikely]] {
                // Copies of this entry's earlier pages go first; the old way writes all of it.
                batch.Flush(s);
                old_way(e);
                ++s.old_way;
                break;
            }
            batch.Add(e.dest + done, source, bytes, s);
            done += bytes;
        }
    }
    batch.Flush(s);
    return total;
}

/// The line for `s`. What a mode does not do is left out, never printed as 0.
[[nodiscard]] inline std::string Line(int mode, double seconds, const Stats& s, u64 since_boot) {
    const auto rate = [seconds](u64 value) { return static_cast<double>(value) / seconds; };
    std::string text = fmt::format(
        "List copy (HEADCHI_LIST_COPY={}), last {:.2f} s: {:.0f} refreshes/s, {:.0f} entries/s "
        "({:.0f}/s copied before by an earlier refresh and not run since), {:.0f} KiB/s",
        mode, seconds, rate(s.refreshes), rate(s.entries), rate(s.again), rate(s.bytes) / 1024.0);
    if (mode == On || mode == CountOld) {
        text += fmt::format("; {:.2f} ms/s, {:.0f} ns an entry",
                            rate(s.nanoseconds) / 1.0e6,
                            s.entries != 0 ? static_cast<double>(s.nanoseconds) /
                                                 static_cast<double>(s.entries)
                                           : 0.0);
    }
    if (mode == On || mode == Check) {
        text += fmt::format("; new copy: {:.0f} copies/s, {:.0f} pages translated/s, {:.0f} "
                            "entries/s the old way",
                            rate(s.copies), rate(s.pages), rate(s.old_way));
    }
    if (mode == Check) {
        if (s.compared == 0) {
            text += "; NOT CHECKED (no entry compared)";
        } else {
            text += fmt::format("; {} entries compared, {} changed meanwhile, {} differ (must be "
                                "0), {} differ since boot",
                                s.compared, s.changed, s.differ, since_boot);
        }
    }
    return text;
}

} // namespace Headchii::ListCopy
