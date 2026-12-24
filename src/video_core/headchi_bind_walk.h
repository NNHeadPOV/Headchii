// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_BIND_WALK: a compute storage bind without its three walks over the whole window.
//
// A native compute pointer has no size, so its binding reaches up to 16 MiB. Every bind walked that
// window three times, mostly to learn that nothing had changed:
//   marks  the tracker's "ever synchronized" page bits, 64 pages at a time (they never clear),
//   scan   the tracker's CPU and Untracked words, 64 pages at a time,
//   run    the GPU page table, 64 or 128 KiB at a time, when the pointer itself is new.
// Each is answered here from what an earlier walk already proved:
//   marks  FullWords: one bit for every 64 pages whose bits were all set by an earlier mark,
//   scan   WordManager::clean_words, one bit a word (kept by every change to those words),
//   run    RunMemo: the mapped runs earlier walks found, for any pointer inside them.
// 0: the old walks. 1 (default): the answers above. 2: the old walks run and are used; what 1
// would have answered is compared with them and every difference is counted (must be 0).

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <memory>

#include "common/common_types.h"
#include "common/logging.h"

namespace Headchii::BindWalk {

inline constexpr int Off = 0;
inline constexpr int On = 1;
inline constexpr int Check = 2;

namespace Detail {
/// Mode() + 1; 0 until the first use.
inline std::atomic<int> g_mode_word{0};
} // namespace Detail

/// Boot switch HEADCHI_BIND_WALK. Any other value than 1 and 2 is off.
[[nodiscard]] inline int Mode() noexcept {
    int word = Detail::g_mode_word.load(std::memory_order_relaxed);
    if (word == 0) [[unlikely]] {
        const char* const value = std::getenv("HEADCHI_BIND_WALK");
        const int parsed = value != nullptr ? std::atoi(value) : Off;
        word = (parsed == On || parsed == Check ? parsed : Off) + 1;
        Detail::g_mode_word.store(word, std::memory_order_relaxed);
    }
    return word - 1;
}

/// For the tests.
inline void SetMode(int mode) noexcept {
    Detail::g_mode_word.store(mode + 1, std::memory_order_relaxed);
}

/// Since start. Counted with a plain load and store: two threads counting at once may lose a
/// count, never a difference (Differ).
struct Stats {
    std::atomic<u64> marks{};         ///< marks of 256 KiB and more
    std::atomic<u64> marks_known{};   ///< whose whole words were all known to be set
    std::atomic<u64> marks_wrong{};   ///< Check: a page of them was not set
    std::atomic<u64> scans{};         ///< tracker managers scanned
    std::atomic<u64> scans_clean{};   ///< answered by clean_words
    std::atomic<u64> scans_wrong{};   ///< Check: the scan found a page all the same
    std::atomic<u64> runs{};          ///< range questions the exact-pointer cache could not answer
    std::atomic<u64> runs_known{};    ///< answered without any page table walk
    std::atomic<u64> runs_wrong{};    ///< Check: the walk gave another length
};
inline Stats g_stats;

inline void Bump(std::atomic<u64>& counter) noexcept {
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}
inline void Differ(std::atomic<u64>& counter) noexcept {
    counter.fetch_add(1, std::memory_order_relaxed);
}

/// The totals, at most every 10 s. Call it from one thread at a time.
inline void Report() {
    static u32 calls = 0;
    static std::chrono::steady_clock::time_point last{};
    if ((++calls & 0xFFF) != 0) [[likely]] {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds{10}) {
        return;
    }
    last = now;
    const auto get = [](const std::atomic<u64>& counter) {
        return counter.load(std::memory_order_relaxed);
    };
    LOG_INFO(HW_GPU,
             "Bind walk (HEADCHI_BIND_WALK={}), since start: page marks {} ({} known), tracker "
             "scans {} ({} clean), mapped runs {} ({} known); differences (must be 0): marks {}, "
             "scans {}, runs {}",
             Mode(), get(g_stats.marks), get(g_stats.marks_known), get(g_stats.scans),
             get(g_stats.scans_clean), get(g_stats.runs), get(g_stats.runs_known),
             get(g_stats.marks_wrong), get(g_stats.scans_wrong), get(g_stats.runs_wrong));
}

/// Which words (64 pages, 256 KiB) of a never-clearing page filter have every bit set. A word is
/// noted after a mark that covered it whole, so a noted word needs no mark ever again.
class FullWords {
public:
    static constexpr u64 PageBits = 12;
    static constexpr u64 PagesPerWord = 64;
    static constexpr u64 WordBytes = PagesPerWord << PageBits;
    static constexpr u64 Limit = u64{1} << 36; ///< PageFilter's device space

    FullWords() : bits{std::make_unique<std::atomic<u64>[]>(NumBitWords)} {}

    /// The words [address, address + size) covers whole.
    struct Words {
        u64 begin;
        u64 end;
    };
    [[nodiscard]] static constexpr Words Whole(u64 address, u64 size) noexcept {
        if (size < WordBytes || address >= Limit || size > Limit - address) {
            return {0, 0};
        }
        const u64 first_page = address >> PageBits;
        const u64 end_page = ((address + size - 1) >> PageBits) + 1;
        return {(first_page + PagesPerWord - 1) / PagesPerWord, end_page / PagesPerWord};
    }

    /// Whether every one of them is noted (false for none).
    [[nodiscard]] bool Known(Words words) const noexcept {
        if (words.begin >= words.end) {
            return false;
        }
        bool known = true;
        ForEach(words, [&](u64 index, u64 mask) {
            // Acquire: whoever noted the words had set their page bits before (Note).
            known &= (bits[index].load(std::memory_order_acquire) & mask) == mask;
        });
        return known;
    }

    /// After the page filter's mark of the range.
    void Note(Words words) noexcept {
        if (words.begin >= words.end) {
            return;
        }
        ForEach(words, [&](u64 index, u64 mask) {
            if ((bits[index].load(std::memory_order_relaxed) & mask) != mask) {
                bits[index].fetch_or(mask, std::memory_order_release);
            }
        });
    }

    /// Leaves the filter as mark(address, size) does. Returns whether the whole words were known:
    /// then only the partly covered words at both ends are marked.
    template <typename MarkFunc>
    bool Mark(u64 address, u64 size, MarkFunc&& mark) {
        const Words words = Whole(address, size);
        if (!Known(words)) {
            mark(address, size);
            Note(words);
            return false;
        }
        const u64 whole_begin = words.begin * WordBytes;
        const u64 whole_end = words.end * WordBytes;
        if (address < whole_begin) {
            mark(address, whole_begin - address);
        }
        if (address + size > whole_end) {
            mark(whole_end, address + size - whole_end);
        }
        return true;
    }

private:
    static constexpr u64 NumBitWords = Limit / WordBytes / 64; // 32 KiB of bits

    template <typename Func>
    static void ForEach(Words words, Func&& func) {
        for (u64 word = words.begin; word < words.end;) {
            const u64 bit = word % 64;
            const u64 count = (std::min<u64>)(64 - bit, words.end - word);
            const u64 mask = (count == 64 ? ~u64{0} : (u64{1} << count) - 1) << bit;
            func(word / 64, mask);
            word += count;
        }
    }

    std::unique_ptr<std::atomic<u64>[]> bits;
};

/// The device-contiguous runs of a GPU address space that earlier walks found. `walk(address,
/// size)` is the page table walk: how far, at most `size`, the mapping goes on from `address` to
/// one device range. Where it stops depends only on the addresses, not on where it started, so an
/// answer inside a known run is the run's end, and a longer question only walks on from there.
/// One thread's; a run counts only at the map serial it was found at.
class RunMemo {
public:
    /// `stable()`: after a walk, whether no page table change ran since `serial` was read (else
    /// the answer is given, as the walk alone would, but not kept).
    template <typename WalkFunc, typename StableFunc>
    size_t Answer(size_t owner, u64 serial, u64 address, size_t size, WalkFunc&& walk,
                  StableFunc&& stable) {
        if (size == 0) {
            return walk(address, size);
        }
        for (Run& run : runs) {
            if (run.owner != owner || run.serial != serial || address >= run.end) {
                continue;
            }
            if (address < run.begin) {
                // Shortly before the run: does the mapping lead into it?
                const u64 gap = run.begin - address;
                if (gap >= size) {
                    continue;
                }
                const size_t reached = walk(address, static_cast<size_t>(gap + 1));
                if (reached <= gap) {
                    if (reached != 0 && stable()) {
                        Keep({owner, serial, address, address + reached, true});
                    }
                    return reached;
                }
                if (!stable()) {
                    return walk(address, size);
                }
                run.begin = address;
            }
            const u64 known = run.end - address;
            if (size <= known || run.closed) {
                return static_cast<size_t>((std::min<u64>)(size, known));
            }
            // On from the run's last page, so that the walk compares across the run's end.
            const u64 from = (std::max)(run.begin, (run.end - 1) & ~u64{0xFFF});
            const size_t wanted = static_cast<size_t>(address + size - from);
            const size_t reached = walk(from, wanted);
            if (!stable() || from + reached < run.end) {
                return walk(address, size);
            }
            run.end = from + reached;
            run.closed = reached < wanted;
            return static_cast<size_t>(run.end - address);
        }
        const size_t reached = walk(address, size);
        if (reached != 0 && stable()) {
            Keep({owner, serial, address, address + reached, reached < size});
        }
        return reached;
    }

private:
    struct Run {
        size_t owner; ///< 0: empty
        u64 serial;
        u64 begin;
        u64 end;
        bool closed; ///< the mapping stops at `end` (else the walk was not asked further)
    };

    void Keep(const Run& run) noexcept {
        runs[next] = run;
        next = (next + 1) % runs.size();
    }

    std::array<Run, 16> runs{};
    size_t next{};
};

} // namespace Headchii::BindWalk
