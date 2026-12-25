// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <memory>
#include <type_traits>
#include <utility>

#include "common/common_types.h"
#include "common/div_ceil.h"
#include "common/lowend_sim.h"
#include "common/thread.h"
#include "common/thread_worker.h"
#include "common/unique_function.h"
#include "video_core/textures/workers.h"

/// HEADCHI_COPY_SHARE=N (boot, default 0 = off, up to 8): a buffer upload of 1 MiB or more reads
/// the game's memory on up to N threads at once (fewer on a smaller processor, ThreadsFor): the
/// caller and idle texture workers. The same for
/// the look whether a new image of more than 4 MiB is all zero. Moment, order and bytes are the
/// same as without it: the caller goes on only after the last piece.
///
/// For the frame that loads the world: GPUBack reads 299 MiB for buffers there, most of it alone
/// while GPURender has nothing to do.
///
/// Needs the second look in ReservedPageHandler (host_memory.cpp), as HEADCHI_LAND_PARALLEL does;
/// video_core/CMakeLists.txt checks it.
namespace Headchii::CopyShare {

inline constexpr u32 MaxThreads = 8;
inline constexpr u64 MinBytes = 1024 * 1024;
inline constexpr u64 PieceBytes = 256 * 1024;
/// Waking a worker costs some microseconds: one thread for each of these.
inline constexpr u64 BytesPerThread = 512 * 1024;

[[nodiscard]] inline u32 ParseThreads(const char* value) noexcept {
    const long threads = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return threads < 2 ? 0 : static_cast<u32>((std::min)(threads, static_cast<long>(MaxThreads)));
}

/// A quarter of the PC's threads at most, the caller with them, and none below 8. The texture
/// workers are a quarter (workers.cpp), so one of them always stays free for textures. 32 threads
/// (i9-14900K): 8 as asked for. 8 cores with 16: 4. 6 with 12: 3. 4 with 8: 2. 6 without SMT: off.
[[nodiscard]] constexpr u32 ThreadsFor(u32 wanted, u32 processors) noexcept {
    const u32 threads = (std::min)(wanted, processors / 4);
    return threads < 2 ? 0 : threads;
}

[[nodiscard]] inline u32 Threads() noexcept {
    static const u32 threads = ThreadsFor(ParseThreads(std::getenv("HEADCHI_COPY_SHARE")),
                                          Common::LowEndSim::LogicalProcessors());
    return threads;
}

/// A caller that waits this long for a piece counts as held up: a piece takes some 10 us to copy.
inline constexpr u64 LongWaitNs = 500'000;

struct Counts {
    // Every upload of MinBytes or more, with the switch off as well
    u64 uploads{};
    u64 bytes{};
    u64 ns{};
    u64 longest_ns{};
    u64 longest_bytes{}; ///< of the upload that took longest_ns
    // Share's
    u64 cut{};          ///< divided into pieces
    u64 shared{};       ///< of `cut`: a worker did at least one piece; the caller did the rest
    u64 none_free{};    ///< of `cut`: no worker had room for the work
    u64 failed{};       ///< of `cut`: asking a worker threw (no memory, no pool)
    u64 asked{};        ///< workers that took the work, begun in time or not
    u64 helped{};       ///< of `asked`: did at least one piece
    u64 helper_bytes{}; ///< done by workers
    u64 waits{};        ///< of `cut`: the caller had to wait for a piece a worker had begun
    u64 wait_ns{};
    u64 longest_wait_ns{};
    u64 long_waits{};   ///< of `waits`: LongWaitNs or more
    u64 not_raised{};   ///< of `helped`: the system refused the caller's priority

    void NoteWait(u64 took) noexcept {
        ++waits;
        wait_ns += took;
        longest_wait_ns = (std::max)(longest_wait_ns, took);
        long_waits += took >= LongWaitNs ? 1 : 0;
    }

    void Note(u64 size, u64 took) noexcept {
        ++uploads;
        bytes += size;
        ns += took;
        if (took > longest_ns) {
            longest_ns = took;
            longest_bytes = size;
        }
    }
};
/// The buffer cache's, for a line every 600 frames. Written and read under its mutex.
inline Counts g_counts;

/// A worker runs at the caller's priority from before it takes a piece until it has none left, if
/// that is higher than its own. The GPU threads run at the highest and the texture workers at the
/// normal one: with every processor busy a worker could lose its turn in the middle of a piece, and
/// the caller would sleep until Windows gives it back. Raised, only threads as urgent as the caller
/// can take its turn. The system can refuse: then the worker copies at its own priority, and that
/// is counted (Counts::not_raised). Windows only; elsewhere both levels read 0 and nothing changes.
class PriorityLoan {
public:
    using Set = bool (*)(int);

    explicit PriorityLoan(int level, Set set_ = &Common::SetCurrentThreadPriorityLevel) noexcept
        : own{Common::CurrentThreadPriorityLevel()}, set{set_} {
        if (level > own) {
            raised = set(level);
            refused = !raised;
        }
    }
    ~PriorityLoan() {
        if (raised) {
            (void)set(own);
        }
    }
    [[nodiscard]] bool Refused() const noexcept {
        return refused;
    }
    PriorityLoan(const PriorityLoan&) = delete;
    PriorityLoan& operator=(const PriorityLoan&) = delete;

private:
    const int own;
    const Set set;
    bool raised{};
    bool refused{};
};

/// Share's `at_join` when nobody gives one. A function with a name, not a lambda in the default
/// argument: clang can give such a lambda the same symbol as the one Share hands to the workers.
/// Then one body serves both, and the caller runs a worker's part without a job.
inline void NothingAtJoin() noexcept {}

/// Runs `work(offset, size)` for pieces that together are [0, bytes), each once, shared between
/// the caller and up to `threads` - 1 workers. `try_queue` hands a task to an idle worker, or
/// returns false. True once all of it is done; false, with `work` never run, if it is not worth
/// dividing or cannot be. The caller takes every piece no worker has begun, so busy workers cost no
/// more than working alone. `work` may refer to the caller's locals: nobody runs it after the
/// return.
///
/// `at_join` runs on the caller each time it is about to wait for a piece (for the tests).
template <typename Work, typename TryQueue, typename AtJoin = void (*)()>
[[nodiscard]] bool Share(u64 bytes, u32 threads, const Work& work, Counts& counts,
                         TryQueue&& try_queue, AtJoin at_join = &NothingAtJoin) {
    // A worker that begins late destroys its share of the job after the caller went on.
    static_assert(std::is_trivially_destructible_v<Work>);
    static_assert(std::is_nothrow_invocable_v<const Work&, u64, u64>);
    if (threads < 2 || bytes < MinBytes) {
        return false;
    }
    struct Job {
        Job(const Work& work_, u64 bytes_)
            : work{work_}, bytes{bytes_}, pieces{Common::DivCeil(bytes_, PieceBytes)} {}

        const Work work;
        const u64 bytes;
        const u64 pieces;
        std::atomic<u64> next{};
        std::atomic<u64> done{};
        std::atomic<u32> helped{};
        std::atomic<u64> helper_bytes{};
        std::atomic<u32> not_raised{};

        /// A worker that begins too late to get a piece leaves its priority alone.
        void Help(int level) noexcept {
            if (next.load(std::memory_order_relaxed) < pieces) {
                const PriorityLoan loan{level};
                Run(true, loan.Refused());
            }
        }

        void Run(bool helper, bool refused = false) noexcept {
            bool first = helper;
            for (u64 piece = next.fetch_add(1, std::memory_order_relaxed); piece < pieces;
                 piece = next.fetch_add(1, std::memory_order_relaxed)) {
                const u64 offset = piece * PieceBytes;
                const u64 size = (std::min)(PieceBytes, bytes - offset);
                work(offset, size);
                if (helper) {
                    helper_bytes.fetch_add(size, std::memory_order_relaxed);
                    helped.fetch_add(first ? 1 : 0, std::memory_order_relaxed);
                    not_raised.fetch_add(first && refused ? 1 : 0, std::memory_order_relaxed);
                    first = false;
                }
                // A locked instruction on x86: it also empties this core's write-combining
                // buffers, so the staging memory is complete before anybody hears of it.
                if (done.fetch_add(1, std::memory_order_release) + 1 == pieces) {
                    done.notify_all();
                }
            }
        }
    };
    // Shared with the workers: one that starts after the caller is done finds no piece left and
    // touches nothing else.
    std::shared_ptr<Job> job;
    try {
        job = std::make_shared<Job>(work, bytes);
    } catch (const std::exception&) {
        return false; // nothing done, nobody else knows of it
    }
    const u32 wanted =
        static_cast<u32>((std::min)(bytes / BytesPerThread,
                                    static_cast<u64>((std::min)(threads, MaxThreads)))) - 1;
    const int level = Common::CurrentThreadPriorityLevel();
    u32 asked = 0;
    bool failed = false;
    try {
        while (asked < wanted &&
               try_queue(Common::UniqueFunction<void>{[job, level] { job->Help(level); }})) {
            ++asked;
        }
    } catch (const std::exception&) {
        // No memory for another task, or no pool. A worker may have the job already: whatever
        // happens here, the lines below do the rest and wait for every piece it began.
        failed = true;
    }
    job->Run(false);
    if (u64 done = job->done.load(std::memory_order_acquire); done < job->pieces) {
        const auto from = std::chrono::steady_clock::now();
        do {
            at_join();
            job->done.wait(done, std::memory_order_acquire);
            done = job->done.load(std::memory_order_acquire);
        } while (done < job->pieces);
        counts.NoteWait(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now() - from)
                                             .count()));
    }
    // Every worker counted its piece before it reported it done.
    const u32 helped = job->helped.load(std::memory_order_relaxed);
    ++counts.cut;
    counts.shared += helped != 0 ? 1 : 0;
    counts.none_free += asked == 0 && !failed ? 1 : 0;
    counts.failed += failed ? 1 : 0;
    counts.asked += asked;
    counts.helped += helped;
    counts.not_raised += job->not_raised.load(std::memory_order_relaxed);
    counts.helper_bytes += job->helper_bytes.load(std::memory_order_relaxed);
    return true;
}

/// The same with the texture workers.
template <typename Work>
[[nodiscard]] bool Share(u64 bytes, u32 threads, const Work& work, Counts& counts) {
    return Share(bytes, threads, work, counts, [](Common::UniqueFunction<void> task) {
        return Tegra::Texture::GetThreadWorkers().TryQueueWork(std::move(task));
    });
}

} // namespace Headchii::CopyShare
