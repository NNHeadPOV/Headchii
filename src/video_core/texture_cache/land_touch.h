// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#include <intrin.h>
#endif

#include "common/common_types.h"
#include "common/memory_detect.h"
#include "common/thread.h"

/// HEADCHI_LAND_TOUCH (boot, default 0 = off): the pages an old image will be written back to are
/// touched on helper threads ("LandTouch") from the moment its write-back is queued, so the
/// store at a later frame end does not take a page fault on each of them.
///
/// Why: the game's memory is one section with two kinds of views. The game uses its own views;
/// every store of the GPU side goes through the backing view (DeviceMemory::GetPointerFromRaw).
/// A page of the backing view is mapped by the first access through that view, one fault a page,
/// and the zero-page passes take it out again while it holds zeros. The touch is an atomic OR with
/// zero through the backing view: it maps the page for writing and changes no byte, also when a
/// thread of the game writes the same byte at that moment. The store itself, its moment and its
/// order are the same as without the switch.
///
/// Memory: a region that only the GPU uses (nx2:gpu 214) gets memory in blocks of 4 MiB when guest
/// memory in it is first written, and for a render target that first write is this store. So when
/// its first write-back is queued there are no pages to touch yet. With 1, 2 and 4 nx2:gpu gives
/// the picture's blocks their memory at that moment, the same blocks the store would give it a
/// frame later. Only for a picture of one level and one layer, whose store writes every byte of
/// its range, and only from the blocks nx2:gpu keeps ready (FRITCHII_SPARSE_RESERVE, 12 instead of
/// 4 with these values): this never waits for the kernel. What is not ready stays for the store.
///
///   1 = the game's pages
///   2 = as 1, and checked: every touched page is summed before and after its touch, and at the
///       store the pages touched ahead are asked for in the working set (Windows)
///   3 = the download buffer's pages only (read, not written): to tell the two causes apart
///   4 = 1 and 3
///   5 = nothing is touched and no memory is given; the pages that have memory when a picture is
///       queued, and those present before each large store, are counted (Windows)
/// Every value but 0 logs a line for each of the first 100 large write-backs and one every 600
/// frames.
namespace VideoCommon::LandTouch {

inline constexpr size_t PageBytes = 4096;
/// As LandParallel: smaller ones take well under a millisecond.
inline constexpr size_t MinBytes = 2 * 1024 * 1024;
/// Pages touched ahead and not yet written or given up: at most this much at a time.
inline constexpr u64 MaxAheadBytes = 64 * 1024 * 1024;
/// No touch ahead with less free RAM than this (Windows; elsewhere the amount is not known).
inline constexpr u64 MinFreeRam = u64{1} << 30;
/// Pages between two looks at the stop flag.
inline constexpr u32 Batch = 16;
/// Helper threads, and the pieces a picture's pages are cut into. A page nobody used yet cost 1.3 us
/// on one thread (3,885 of them in a store of 6.42 ms that takes 1.2 without, 25 December 2026):
/// 10 ms for a pair of 2560x1440 pictures, as long as the frame that is left before their store.
inline constexpr size_t Helpers = 4;
/// Blocks nx2:gpu keeps ready while pages are touched: a 2560x1440 picture lies in up to 5, and two
/// of them are queued together.
inline constexpr size_t ReserveBlocks = 12;

[[nodiscard]] inline int ParseMode(const char* value) noexcept {
    const long mode = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return mode >= 1 && mode <= 5 ? static_cast<int>(mode) : 0;
}

[[nodiscard]] inline int Mode() noexcept {
    static const int mode = ParseMode(std::getenv("HEADCHI_LAND_TOUCH"));
    return mode;
}

[[nodiscard]] constexpr bool TouchesGame(int mode) noexcept {
    return mode == 1 || mode == 2 || mode == 4;
}
[[nodiscard]] constexpr bool TouchesDownload(int mode) noexcept {
    return mode == 3 || mode == 4;
}
[[nodiscard]] constexpr bool AsksPresent(int mode) noexcept {
    return mode == 2 || mode == 5;
}

/// The blocks of a picture that had no memory when it was queued.
struct Backed {
    u32 given{}; ///< got it now
    u32 left{};  ///< none was ready: the store does it, as without the switch
};
/// Set by nx2:gpu: gives the blocks of [address, address + size) memory if they are part of a region
/// only the GPU uses and have none. Never waits for the kernel.
using BackAheadHandler = std::function<Backed(u64 address, u64 size)>;
inline std::mutex g_back_ahead_mutex;
inline BackAheadHandler g_back_ahead;

/// Returns once no call is in the handler that was there before.
inline void SetBackAhead(BackAheadHandler handler) {
    std::scoped_lock lock{g_back_ahead_mutex};
    g_back_ahead = std::move(handler);
}

[[nodiscard]] inline Backed BackAhead(u64 address, u64 size) {
    std::scoped_lock lock{g_back_ahead_mutex};
    return g_back_ahead ? g_back_ahead(address, size) : Backed{};
}

[[nodiscard]] inline s64 Now() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// Always 0. Read through `volatile` so no compiler knows it: an OR with a zero it knows is not a
/// store to it (LLVM turns it into a fence that never touches the address).
inline volatile u8 g_nothing = 0;

/// Maps the page of `byte` for writing and changes nothing.
inline void TouchForWrite(u8* byte) noexcept {
    const u8 nothing = g_nothing;
#ifdef _MSC_VER
    _InterlockedOr8(reinterpret_cast<char*>(byte), static_cast<char>(nothing));
#else
    __atomic_fetch_or(byte, nothing, __ATOMIC_RELAXED);
#endif
}

inline void TouchForRead(const u8* byte) noexcept {
    static_cast<void>(*static_cast<const volatile u8*>(byte));
}

/// Whole host pages that follow each other.
struct Run {
    u8* first;
    u32 pages;
};

[[nodiscard]] inline u32 PagesOf(std::span<const Run> runs) noexcept {
    u32 pages = 0;
    for (const Run& run : runs) {
        pages += run.pages;
    }
    return pages;
}

/// Pages of [address, address + size), with memory or without.
[[nodiscard]] constexpr u32 PagesIn(u64 address, size_t size) noexcept {
    return size == 0 ? 0
                     : static_cast<u32>((address + size - 1) / PageBytes - address / PageBytes + 1);
}

/// `runs` in order, cut into at most `parts` pieces of the same number of pages (the last: the rest).
[[nodiscard]] inline std::vector<std::vector<Run>> Split(std::span<const Run> runs, size_t parts) {
    std::vector<std::vector<Run>> pieces;
    const u32 each = static_cast<u32>((PagesOf(runs) + parts - 1) / parts);
    u32 room = 0;
    for (Run run : runs) {
        while (run.pages != 0) {
            if (room == 0) {
                pieces.emplace_back();
                room = each;
            }
            const u32 take = (std::min)(run.pages, room);
            pieces.back().push_back(Run{run.first, take});
            run.first += size_t{take} * PageBytes;
            run.pages -= take;
            room -= take;
        }
    }
    return pieces;
}

/// The host pages behind [address, address + size). `pointer(address)`: the host memory of an
/// address or null. Pages without memory are left out.
template <typename Pointer>
[[nodiscard]] std::vector<Run> FindRuns(u64 address, size_t size, Pointer&& pointer) {
    std::vector<Run> runs;
    if (size == 0) {
        return runs;
    }
    const u64 end = address + size;
    for (u64 at = address; at < end; at = (at / PageBytes + 1) * PageBytes) {
        u8* const host = pointer(at);
        if (host == nullptr) {
            continue;
        }
        u8* const page = host - reinterpret_cast<uintptr_t>(host) % PageBytes;
        if (!runs.empty() && runs.back().first + size_t{runs.back().pages} * PageBytes == page) {
            ++runs.back().pages;
        } else {
            runs.push_back(Run{page, 1});
        }
    }
    return runs;
}

/// One range's touches. Made on the owner's thread, worked on one helper.
class Job {
public:
    Job(std::vector<Run> runs_, bool write_, bool check_)
        : runs{std::move(runs_)}, pages{PagesOf(runs)}, write{write_}, check{check_} {}

    /// On the helper. Stops between two batches once Stop was called.
    void Work() noexcept {
        for (const Run& run : runs) {
            for (u32 begin = 0; begin < run.pages; begin += Batch) {
                // Either this sees the stop, or Stop sees `busy` and waits for the batch.
                busy.store(1, std::memory_order_seq_cst);
                if (stop.load(std::memory_order_seq_cst)) {
                    Leave();
                    return;
                }
                const u32 end = (std::min)(begin + Batch, run.pages);
                u32 differ = 0;
                for (u32 page = begin; page < end; ++page) {
                    u8* const at = run.first + size_t{page} * PageBytes;
                    if (!write) {
                        TouchForRead(at);
                    } else if (!check) {
                        TouchForWrite(at);
                    } else {
                        const u64 before = Sum(at);
                        TouchForWrite(at);
                        differ += Sum(at) != before ? 1 : 0;
                    }
                }
                changed.fetch_add(differ, std::memory_order_relaxed);
                if (touched.fetch_add(end - begin, std::memory_order_relaxed) + end - begin ==
                    pages) {
                    through_at.store(Now(), std::memory_order_relaxed);
                }
                Leave();
            }
        }
    }

    /// On the owner's thread, any number of times. After it returns nobody reads or writes the
    /// pages through this job. Returns the pages touched.
    u32 Stop() noexcept {
        stop.store(true, std::memory_order_seq_cst);
        for (u32 now = busy.load(std::memory_order_seq_cst); now != 0;
             now = busy.load(std::memory_order_seq_cst)) {
            busy.wait(now, std::memory_order_seq_cst);
        }
        return touched.load(std::memory_order_relaxed);
    }

    [[nodiscard]] u32 Touched() const noexcept {
        return touched.load(std::memory_order_relaxed);
    }
    /// Now() when the last page was touched; 0 if not all were.
    [[nodiscard]] s64 ThroughAt() const noexcept {
        return through_at.load(std::memory_order_relaxed);
    }
    /// HEADCHI_LAND_TOUCH=2: pages whose sum was another one after their touch.
    [[nodiscard]] u32 Changed() const noexcept {
        return changed.load(std::memory_order_relaxed);
    }

    const std::vector<Run> runs;
    const u32 pages;
    const bool write;
    const bool check;

private:
    void Leave() noexcept {
        busy.store(0, std::memory_order_seq_cst);
        busy.notify_all();
    }

    [[nodiscard]] static u64 Sum(const u8* page) noexcept {
        // Position counts: two bytes that change places give another sum.
        u64 sum = 0;
        for (size_t i = 0; i < PageBytes; i += sizeof(u64)) {
            u64 word;
            std::memcpy(&word, page + i, sizeof(word));
            sum = (sum << 1 | sum >> 63) ^ word;
        }
        return sum;
    }

    std::atomic<bool> stop{};
    std::atomic<u32> busy{};
    std::atomic<u32> touched{};
    std::atomic<u32> changed{};
    std::atomic<s64> through_at{};
};

/// The helper threads and their list. Started by the first jobs. The destructor stops every job and
/// joins the threads, so it must go before the memory the jobs point into.
class Toucher {
public:
    Toucher() = default;
    Toucher(const Toucher&) = delete;
    Toucher& operator=(const Toucher&) = delete;

    ~Toucher() {
        {
            std::scoped_lock lock{mutex};
            closing = true;
            for (const auto& job : jobs) {
                job->Stop();
            }
            jobs.clear();
            for (const auto& job : current) {
                if (job) {
                    job->Stop();
                }
            }
        }
        wake.notify_all();
        for (std::thread& thread : threads) {
            thread.join();
        }
    }

    /// May throw (no memory, no thread): then none of the jobs is kept and nobody works on them.
    void Add(std::span<const std::shared_ptr<Job>> added) {
        {
            std::scoped_lock lock{mutex};
            size_t kept = 0;
            try {
                for (const auto& job : added) {
                    jobs.push_back(job);
                    ++kept;
                }
                Start();
            } catch (...) {
                for (; kept != 0; --kept) {
                    jobs.pop_back();
                }
                throw;
            }
        }
        wake.notify_all();
    }

    /// For tests: returns once every job added so far was worked on or stopped.
    void WaitIdle() {
        std::unique_lock lock{mutex};
        idle.wait(lock, [this] {
            return jobs.empty() && std::ranges::none_of(current, [](const auto& job) {
                       return job != nullptr;
                   });
        });
    }

private:
    /// Needs the mutex. Fewer helpers than asked for are enough, none is an exception.
    void Start() {
        if (!threads.empty()) {
            return;
        }
        threads.reserve(Helpers);
        for (size_t helper = 0; helper < Helpers; ++helper) {
            try {
                threads.emplace_back([this, helper] { Loop(current[helper]); });
            } catch (const std::exception&) {
                if (threads.empty()) {
                    throw;
                }
                return;
            }
        }
    }

    void Loop(std::shared_ptr<Job>& mine) {
        Common::SetCurrentThreadName("LandTouch");
        std::unique_lock lock{mutex};
        for (;;) {
            wake.wait(lock, [this] { return closing || !jobs.empty(); });
            if (closing) {
                return;
            }
            mine = std::move(jobs.front());
            jobs.pop_front();
            lock.unlock();
            mine->Work();
            lock.lock();
            mine.reset();
            idle.notify_all();
        }
    }

    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable idle;
    std::deque<std::shared_ptr<Job>> jobs;
    std::array<std::shared_ptr<Job>, Helpers> current; ///< what each helper works on
    bool closing{};
    std::vector<std::thread> threads;
};

/// Since the last report, on the owner's thread.
struct Counts {
    u64 queued{};       ///< write-backs whose pages were handed to the helpers
    u64 queue_ns{};     ///< what finding their pages and handing them over took the owner
    u64 queued_pages{}; ///< the game's pages of them
    u64 over_cap{};     ///< not handed over: MaxAheadBytes were out already
    u64 low_ram{};      ///< not handed over: less than MinFreeRam free
    u64 failed{};       ///< not handed over: no memory or no thread
    u64 stores{};       ///< large write-backs stored
    u64 store_pages{};  ///< their pages in the game's memory
    u64 ahead_pages{};  ///< of store_pages: touched before the store began
    u64 late_stores{};  ///< of stores: handed over, but the helpers were not through
    u64 no_memory{};    ///< pages without memory when their write-back was queued
    u64 blocks_given{}; ///< blocks of 4 MiB that got memory then
    u64 blocks_left{};  ///< blocks left to the store: nx2:gpu had none ready
    u64 store_ns{};
    u64 store_faults{};         ///< page faults of the whole process while they were stored
    u64 dropped{};              ///< handed over, then the write-back was given up
    u64 dropped_pages{};        ///< pages touched for those
    u64 download_pages{};       ///< download buffer pages of the stores
    u64 download_ahead_pages{}; ///< of them: read before the store began
    u64 asked{};                ///< pages asked for in the working set before a store (=2, =5)
    u64 present{};              ///< of asked: present
    u64 not_known{};            ///< =2, =5: stores whose pages Windows gave no answer about
    u64 store_no_memory{};      ///< =2, =5: pages without memory right before their store
    u64 absent_after_touch{};   ///< =2: touched ahead, yet not present at the store
    u64 changed{};              ///< =2: pages with another sum after their touch (must be 0)
    u32 named{};                ///< stores named in the log this session (not reset)
};

/// What one queued write-back holds.
struct Entry {
    std::vector<std::shared_ptr<Job>> game; ///< its pages in the game's memory, in pieces
    std::shared_ptr<Job> download;
    u64 ahead_bytes{}; ///< counted against MaxAheadBytes
    bool stored{};
    s64 no_memory{-1}; ///< pages without memory when it was queued; -1: not looked at
    Backed backed{};   ///< the blocks of them
    s64 queued_at{};   ///< Now() then
    u64 queue_ns{};    ///< what all of this took the owner then
};

/// One store, between Before and After.
struct Store {
    bool active{};
    u32 covers{};  ///< the image's pages, with memory behind them or without
    u32 pages{};   ///< those handed to the helpers; if none were (=2, =5): those with memory now
    u32 ahead{};   ///< touched before the store
    bool handed{}; ///< the helpers had them
    s64 no_memory{-1};  ///< pages without memory right before the store; -1: not asked (=1, =3, =4)
    s64 through_ns{-1}; ///< from queueing until the last page was touched; -1: not all were
    s64 waited_ns{-1};  ///< from queueing until now; -1: nothing was done then
    u32 download_pages{};
    u32 download_ahead{};
    s64 present{-1}; ///< pages present before the store; -1: not asked or not known
    bool asked{};    ///< the question was put (=2, =5)
    u32 changed{};
    u64 faults{}; ///< Before: the process's count; After: those during the store
};

/// The owner's side: one per texture cache, on its thread only.
class Lander {
public:
    /// A write-back of `bytes` at `address` was queued; `download` is its download buffer.
    /// `back(address, bytes)`: BackAhead, asked only if pages have no memory. `free_ram()`: bytes of
    /// free RAM, 0 if not known. Never throws.
    template <typename Pointer, typename Back, typename FreeRam>
    void Queued(Entry& entry, int mode, u64 address, size_t bytes, std::span<const u8> download,
                Pointer&& pointer, Back&& back, FreeRam&& free_ram) noexcept {
        if (bytes < MinBytes || mode == 0) {
            return;
        }
        entry.queued_at = Now();
        Prepare(entry, mode, address, bytes, download, pointer, back, free_ram);
        entry.queue_ns = static_cast<u64>(Now() - entry.queued_at);
        counts.queue_ns += entry.queue_ns;
    }

private:
    template <typename Pointer, typename Back, typename FreeRam>
    void Prepare(Entry& entry, int mode, u64 address, size_t bytes, std::span<const u8> download,
                 Pointer&& pointer, Back&& back, FreeRam&& free_ram) noexcept {
        if (!TouchesGame(mode) && !TouchesDownload(mode)) {
            // =5: only whether there is memory yet.
            try {
                NoteNoMemory(entry, address, bytes, FindRuns(address, bytes, pointer));
            } catch (const std::exception&) {
                ++counts.failed;
            }
            return;
        }
        if (ahead_bytes + bytes > MaxAheadBytes) {
            ++counts.over_cap;
            return;
        }
        if (const u64 free = free_ram(); free != 0 && free < MinFreeRam) {
            ++counts.low_ram;
            return;
        }
        try {
            if (TouchesGame(mode)) {
                std::vector<Run> runs = FindRuns(address, bytes, pointer);
                NoteNoMemory(entry, address, bytes, runs);
                if (entry.no_memory != 0) {
                    entry.backed = back(address, u64{bytes});
                    counts.blocks_given += entry.backed.given;
                    counts.blocks_left += entry.backed.left;
                    if (entry.backed.given != 0) {
                        runs = FindRuns(address, bytes, pointer);
                    }
                }
                std::vector<std::shared_ptr<Job>> pieces;
                for (auto& piece : Split(runs, Helpers)) {
                    pieces.push_back(std::make_shared<Job>(std::move(piece), true, mode == 2));
                }
                if (!pieces.empty()) {
                    toucher.Add(pieces);
                    entry.game = std::move(pieces);
                }
            }
            if (TouchesDownload(mode) && !download.empty()) {
                // Whole pages inside the buffer's memory only.
                u8* const begin = const_cast<u8*>(download.data());
                u8* const first = begin - reinterpret_cast<uintptr_t>(begin) % PageBytes;
                const u32 pages = static_cast<u32>(
                    (static_cast<size_t>(begin - first) + download.size() + PageBytes - 1) /
                    PageBytes);
                auto job = std::make_shared<Job>(std::vector<Run>{Run{first, pages}}, false, false);
                toucher.Add({&job, 1});
                entry.download = std::move(job);
            }
        } catch (const std::exception&) {
            // Only a head start: the store does not depend on it.
            ++counts.failed;
        }
        if (!entry.game.empty() || entry.download) {
            entry.ahead_bytes = bytes;
            ahead_bytes += bytes;
            ++counts.queued;
            for (const auto& job : entry.game) {
                counts.queued_pages += job->pages;
            }
        }
    }

public:
    /// Right before the store of a queued write-back. Afterwards the helpers are out of its pages.
    template <typename Pointer>
    [[nodiscard]] Store BeforeStore(Entry& entry, int mode, u64 address, size_t bytes,
                                    Pointer&& pointer) noexcept {
        Store store{};
        const s64 now = Now();
        Stop(entry);
        entry.stored = true;
        if (mode == 0 || bytes < MinBytes) {
            return store;
        }
        store.active = true;
        store.covers = PagesIn(address, bytes);
        store.handed = !entry.game.empty();
        s64 through_at = 0;
        for (const auto& job : entry.game) {
            store.pages += job->pages;
            store.ahead += job->Touched();
            store.changed += job->Changed();
            through_at = (std::max)(through_at, job->ThroughAt());
        }
        if (entry.queued_at != 0) {
            store.waited_ns = now - entry.queued_at;
            if (store.handed && store.ahead == store.pages) {
                store.through_ns = through_at - entry.queued_at;
            }
        }
        if (entry.download) {
            store.download_pages = entry.download->pages;
            store.download_ahead = entry.download->Touched();
        }
        if (AsksPresent(mode)) {
            store.asked = true;
            try {
                const std::vector<Run> found = FindRuns(address, bytes, pointer);
                store.no_memory = s64{store.covers} - PagesOf(found);
                if (!store.handed) {
                    store.pages = PagesOf(found);
                    store.present = Present(found);
                } else {
                    s64 present = 0;
                    for (const auto& job : entry.game) {
                        const s64 pages = Present(job->runs);
                        if (pages < 0) {
                            present = -1;
                            break;
                        }
                        present += pages;
                    }
                    store.present = present;
                }
            } catch (const std::exception&) {
                store.present = -1;
            }
        }
        store.faults = Common::GetProcessPageFaults();
        return store;
    }

    /// Right after it. `ns`: what the store took.
    void AfterStore(Store& store, u64 ns) noexcept {
        if (!store.active) {
            return;
        }
        store.faults = Common::GetProcessPageFaults() - store.faults;
        ++counts.stores;
        counts.store_pages += store.pages;
        counts.ahead_pages += store.ahead;
        counts.late_stores += store.handed && store.ahead < store.pages ? 1 : 0;
        counts.store_ns += ns;
        counts.store_faults += store.faults;
        counts.download_pages += store.download_pages;
        counts.download_ahead_pages += store.download_ahead;
        counts.changed += store.changed;
        counts.store_no_memory += static_cast<u64>((std::max)(store.no_memory, s64{0}));
        store.asked = store.asked && store.pages != 0;
        counts.not_known += store.asked && store.present < 0 ? 1 : 0;
        if (store.present >= 0) {
            counts.asked += store.pages;
            counts.present += static_cast<u64>(store.present);
            if (store.handed && store.ahead == store.pages) {
                counts.absent_after_touch += store.pages - static_cast<u64>(store.present);
            }
        }
    }

    /// The write-back left the queue, stored or not. Before its download buffer is given back.
    void Left(Entry& entry) noexcept {
        Stop(entry);
        if (!entry.stored && (!entry.game.empty() || entry.download)) {
            ++counts.dropped;
            for (const auto& job : entry.game) {
                counts.dropped_pages += job->Touched();
                counts.changed += job->Changed();
            }
        }
        ahead_bytes -= (std::min)(ahead_bytes, entry.ahead_bytes);
        entry = {};
    }

    [[nodiscard]] u64 AheadBytes() const noexcept {
        return ahead_bytes;
    }
    /// For tests.
    void WaitIdle() {
        toucher.WaitIdle();
    }

    Counts counts{};

private:
    void NoteNoMemory(Entry& entry, u64 address, size_t bytes, std::span<const Run> runs) noexcept {
        entry.no_memory = s64{PagesIn(address, bytes)} - PagesOf(runs);
        counts.no_memory += static_cast<u64>(entry.no_memory);
    }

    static void Stop(Entry& entry) noexcept {
        for (const auto& job : entry.game) {
            job->Stop();
        }
        if (entry.download) {
            entry.download->Stop();
        }
    }

    /// Pages of `runs` that are in the working set at their address; -1 where that is not known,
    /// also when Windows refuses the question (never counted as present then).
    [[nodiscard]] static s64 Present(std::span<const Run> runs) {
        s64 present = 0;
        for (const Run& run : runs) {
            const s64 pages =
                Common::MemCensus::CountResidentPages(run.first, u64{run.pages} * PageBytes);
            if (pages < 0) {
                return -1;
            }
            present += pages;
        }
        return present;
    }

    u64 ahead_bytes{};
    Toucher toucher; ///< last: stopped and joined before the counts go
};

} // namespace VideoCommon::LandTouch
