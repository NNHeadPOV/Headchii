// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <thread>
#include <type_traits>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include "common/common_types.h"
#include "common/div_ceil.h"
#include "common/lowend_sim.h"
#include "common/thread.h"
#include "video_core/headchi_copy_share.h"

/// HEADCHI_COPY_AWAKE=N (boot, default 0 = off): 1 only counts; 2 to 4: a buffer upload of 64 KiB
/// or more reads the game's memory on N threads (fewer on a smaller processor), the caller and
/// helpers of its own, while many uploads come one after the other. Moment, order and bytes are
/// the same as without it: the caller goes on only after the last piece.
///
/// For the frames in which new parts of the world come into view: GPUBack reads some 40 MiB in
/// several hundred uploads of about 0.1 MiB there. HEADCHI_COPY_SHARE wakes a sleeping worker for
/// each upload, which only pays for the large ones. Here the helpers stay awake between uploads,
/// for SpinNs after the last one, and are woken only once HotBytes came close together: they sleep
/// through ordinary frames. Uploads of LargeBytes or more stay with HEADCHI_COPY_SHARE when it is
/// on: it has more threads.
///
/// Reads the game's memory on several threads as HEADCHI_COPY_SHARE does, and needs the same of
/// ReservedPageHandler.
namespace Headchii::CopyAwake {

inline constexpr u32 MaxThreads = 4;
inline constexpr u64 MinBytes = 64 * 1024;
inline constexpr u64 PieceBytes = 32 * 1024;
inline constexpr u64 LargeBytes = 4 * 1024 * 1024;
inline constexpr u64 LargePieceBytes = 256 * 1024;
/// Uploads of MinBytes or more, each at most GapNs after the one before, count together.
inline constexpr u64 HotBytes = 512 * 1024;
inline constexpr u64 GapNs = 1'000'000;
/// A helper without work looks for more this long, then it sleeps.
inline constexpr u64 SpinNs = 300'000;
/// The caller looks this long for the last pieces, then it sleeps too (a helper lost its turn).
inline constexpr u64 JoinSpinNs = 20'000;

enum Mode : u32 { Off = 0, Count = 1 };

[[nodiscard]] inline u32 Parse(const char* value) noexcept {
    const long mode = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return mode <= 0 ? 0 : static_cast<u32>((std::min)(mode, static_cast<long>(MaxThreads)));
}

/// The switch: 0 off, 1 count, else the threads asked for.
[[nodiscard]] inline u32 Wanted() noexcept {
    static const u32 wanted = Parse(std::getenv("HEADCHI_COPY_AWAKE"));
    return wanted;
}

/// With the caller; 0: nobody helps.
[[nodiscard]] inline u32 Threads() noexcept {
    static const u32 threads = CopyShare::ThreadsFor(Wanted() < 2 ? 0 : Wanted(),
                                                     Common::LowEndSim::LogicalProcessors());
    return threads;
}

[[nodiscard]] inline u64 NowNs() noexcept {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

inline void Pause() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

/// Whether so much comes that waking the helpers pays.
class Burst {
public:
    [[nodiscard]] bool Note(u64 size, u64 now) noexcept {
        if (now - last > GapNs) {
            bytes = 0;
        }
        last = now;
        bytes += size;
        return bytes >= HotBytes;
    }

private:
    u64 last{};
    u64 bytes{};
};

/// For a line every 600 frames. Written and read under the buffer cache's mutex.
struct Counts {
    struct Sum {
        u64 uploads{};
        u64 bytes{};
        u64 ns{};
        u64 shared{}; ///< of `uploads`: divided

        void Add(const Sum& other) noexcept {
            uploads += other.uploads;
            bytes += other.bytes;
            ns += other.ns;
            shared += other.shared;
        }
    };
    /// Under 64 KiB, 256 KiB, 1 MiB, 4 MiB, and the rest.
    static constexpr size_t Sizes = 5;
    std::array<Sum, Sizes> sizes{};
    Sum frame{}; ///< since the last EndFrame
    Sum worst{}; ///< the frame that took longest
    u64 helper_bytes{};
    u64 wakes{};   ///< the caller had to wake helpers
    u64 waits{};   ///< the caller had to wait for a piece a helper had begun
    u64 sleeps{};  ///< of `waits`: longer than JoinSpinNs
    u64 wait_ns{};
    u64 longest_wait_ns{};

    [[nodiscard]] static constexpr size_t SizeOf(u64 bytes) noexcept {
        size_t i = 0;
        for (u64 limit = MinBytes; i + 1 < Sizes && bytes >= limit; limit *= 4) {
            ++i;
        }
        return i;
    }

    void Note(u64 bytes, u64 ns, bool shared) noexcept {
        const Sum one{1, bytes, ns, shared ? u64{1} : u64{0}};
        sizes[SizeOf(bytes)].Add(one);
        frame.Add(one);
    }

    void NoteWait(u64 took) noexcept {
        ++waits;
        sleeps += took > JoinSpinNs ? 1 : 0;
        wait_ns += took;
        longest_wait_ns = (std::max)(longest_wait_ns, took);
    }

    void EndFrame() noexcept {
        if (frame.ns > worst.ns) {
            worst = frame;
        }
        frame = {};
    }
};
inline Counts g_counts;
inline Burst g_burst;

/// Helpers that divide one caller's work at a time.
class Pool {
public:
    explicit Pool(u32 helpers) {
        try {
            threads.reserve(helpers);
            for (u32 i = 0; i < helpers; ++i) {
                threads.emplace_back([this] { Loop(); });
            }
        } catch (const std::exception&) {
            // Fewer helpers, or none: Share then says so.
        }
    }
    ~Pool() {
        stopping.store(true);
        wake.fetch_add(1);
        wake.notify_all();
        for (std::thread& thread : threads) {
            thread.join();
        }
    }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    /// Runs `work(offset, size)` for pieces that together are [0, bytes), each once, on the caller
    /// and the helpers. True once all of it is done; false, with `work` never run, without helpers,
    /// for nothing to do, or while another caller is in here. The caller takes every piece no
    /// helper has begun. `work` may refer to the caller's locals: nobody runs it after the return.
    template <typename Work>
    [[nodiscard]] bool Share(u64 bytes, const Work& work, Counts& counts) {
        static_assert(std::is_nothrow_invocable_v<const Work&, u64, u64>);
        if (threads.empty() || bytes == 0 || busy.test_and_set(std::memory_order_acquire)) {
            return false;
        }
        // Every piece of the job before is done, so no helper looks at these: it does so only
        // between taking a piece and reporting it.
        job.run = [](const void* context, u64 offset, u64 size) noexcept {
            (*static_cast<const Work*>(context))(offset, size);
        };
        job.context = &work;
        job.bytes = bytes;
        job.piece = bytes < LargeBytes ? PieceBytes : LargePieceBytes;
        job.level = Common::CurrentThreadPriorityLevel();
        const u32 pieces = static_cast<u32>(Common::DivCeil(bytes, job.piece));
        job.pieces = pieces;
        helper_bytes.store(0, std::memory_order_relaxed);
        done.store(0, std::memory_order_relaxed);
        ++number;
        // In one total order with Sleep: either this sees the sleeper, or it sees the work.
        claim.store(u64{number} << 32 | pieces);
        if (sleeping.exchange(0) != 0) {
            wake.fetch_add(1);
            wake.notify_all();
            ++counts.wakes;
        }
        while (RunOne(nullptr)) {
        }
        if (done.load(std::memory_order_acquire) != pieces) {
            counts.NoteWait(Join(pieces));
        }
        // Each helper counted its piece before it reported it done.
        counts.helper_bytes += helper_bytes.load(std::memory_order_relaxed);
        busy.clear(std::memory_order_release);
        return true;
    }

private:
    struct Job {
        void (*run)(const void*, u64, u64) noexcept {};
        const void* context{};
        u64 bytes{};
        u64 piece{};
        u32 pieces{};
        int level{};
    };

    /// Takes a piece and does it; false if none is left. `level`: a helper's own priority.
    bool RunOne(int* level) noexcept {
        // The job's number stands above the pieces left, so a helper that read the word of a job
        // long over cannot take a piece with it.
        u64 word = claim.load(std::memory_order_acquire);
        do {
            if (static_cast<u32>(word) == 0) {
                return false;
            }
        } while (!claim.compare_exchange_weak(word, word - 1, std::memory_order_acq_rel,
                                              std::memory_order_acquire));
        if (level != nullptr && job.level > *level) {
            // As urgent as the caller, or it would wait for a helper that lost its turn. The
            // helpers do nothing else, so it stays; refused, it is not asked again.
            (void)Common::SetCurrentThreadPriorityLevel(job.level);
            *level = job.level;
        }
        const u32 pieces = job.pieces;
        const u64 offset = (static_cast<u32>(word) - 1) * job.piece;
        const u64 size = (std::min)(job.piece, job.bytes - offset);
        job.run(job.context, offset, size);
        if (level != nullptr) {
            helper_bytes.fetch_add(size, std::memory_order_relaxed);
        }
        // A locked instruction on x86: it also empties this core's write-combining buffers, so
        // the staging memory is complete before anybody hears of it. After it the job may be gone.
        if (done.fetch_add(1, std::memory_order_acq_rel) + 1 == pieces) {
            done.notify_all();
        }
        return true;
    }

    /// Waits for the pieces the helpers have begun. Returns how long.
    u64 Join(u32 pieces) noexcept {
        const u64 from = NowNs();
        for (;;) {
            const u32 now_done = done.load(std::memory_order_acquire);
            const u64 took = NowNs() - from;
            if (now_done == pieces) {
                return took;
            }
            if (took > JoinSpinNs) {
                done.wait(now_done, std::memory_order_acquire);
            } else {
                Pause();
            }
        }
    }

    void Loop() {
        Common::SetCurrentThreadName("CopyAwake");
        int level = Common::CurrentThreadPriorityLevel();
        u64 last = NowNs();
        while (!stopping.load(std::memory_order_relaxed)) {
            bool worked = false;
            while (RunOne(&level)) {
                worked = true;
            }
            if (worked) {
                last = NowNs();
            }
            for (u32 i = 0; i < 32 && static_cast<u32>(claim.load(std::memory_order_relaxed)) == 0;
                 ++i) {
                Pause();
            }
            if (NowNs() - last > SpinNs) {
                Sleep();
                last = NowNs();
            }
        }
    }

    void Sleep() noexcept {
        const u32 seen = wake.load();
        sleeping.fetch_add(1);
        // A job or the end that came before `sleeping` was raised is seen here; one that comes
        // after it changes `wake`.
        if (static_cast<u32>(claim.load()) == 0 && !stopping.load()) {
            wake.wait(seen);
        }
    }

    Job job;
    u32 number{};
    std::atomic_flag busy{};
    alignas(64) std::atomic<u64> claim{}; ///< the job's number, below it the pieces left to take
    alignas(64) std::atomic<u32> done{};
    std::atomic<u64> helper_bytes{};
    alignas(64) std::atomic<u32> sleeping{}; ///< went to sleep since the last wake, at least
    std::atomic<u32> wake{};
    std::atomic<bool> stopping{};
    std::vector<std::thread> threads; ///< last: they use all of the above
};

/// Made by the buffer cache's constructor, not by the first upload that needs it.
[[nodiscard]] inline Pool& GetPool() {
    static Pool pool{Threads() < 2 ? 0 : Threads() - 1};
    return pool;
}

/// Which way a buffer upload of `bytes` is read. `share`: HEADCHI_COPY_SHARE's threads.
enum class Way { Alone, Share, Awake };

[[nodiscard]] constexpr Way WayFor(u64 bytes, u32 share, u32 awake, bool hot) noexcept {
    const bool may_share = share >= 2 && bytes >= CopyShare::MinBytes;
    if (awake >= 2 && hot && bytes >= MinBytes && (bytes < LargeBytes || !may_share)) {
        return Way::Awake;
    }
    return may_share ? Way::Share : Way::Alone;
}

} // namespace Headchii::CopyAwake
