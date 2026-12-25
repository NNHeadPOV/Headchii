// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A read of game memory by GPUBack first asks the caches for newer data the GPU wrote there
// (RasterizerVulkan::FlushRegion). GPUBack answers that itself for pages nothing was ever
// written on, but only while the render thread has played everything: a queued draw could still
// register an image there. Otherwise it parks until the render thread is through its whole queue,
// and that is long in the frames in which new textures appear.
//
// Two boot switches, both off by default. Neither changes what is read or when anyone waits.
//
// HEADCHI_FLUSH_WHY=1 counts those parked flushes by reason and, for the long ones, says who asked.
//
// HEADCHI_CODE_READ_CHECK=1 compares every read of shader code (header and instructions): the
// bytes in game memory before the read's flush against the bytes the read returned. A difference
// is a program that would have been wrong without the flush. The counts are split by what the
// read's flushes did, see Waited.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <memory>

#include "common/common_types.h"

namespace Headchii::CodeRead {

/// Why GPUBack cannot answer a flush itself. Bits.
enum Reason : u32 {
    BufferWritten = 1, ///< the GPU wrote a buffer on one of the pages
    ReportPage = 2,    ///< a report was written there
    ImagePage = 4,     ///< an image was registered there at some time
    RenderBehind = 8,  ///< the render thread has packets left to play
};
inline constexpr u32 NumReasonSets = 16;

/// What the flushes of one read did.
enum class Waited : u32 {
    No,        ///< none parked, or the read was not GPUBack's
    OnlyQueue, ///< all that parked did so for the render thread's queue alone
    Other,     ///< one or more parked for a written page (with or without others for the queue)
};
inline constexpr size_t NumWaited = 3;

namespace Detail {
inline std::atomic<int> g_check{-1};
inline std::atomic<int> g_why{-1};
inline bool Read(std::atomic<int>& kept, const char* name) noexcept {
    int value = kept.load(std::memory_order_relaxed);
    if (value < 0) [[unlikely]] {
        const char* const text = std::getenv(name);
        value = text != nullptr && std::atoi(text) == 1 ? 1 : 0;
        kept.store(value, std::memory_order_relaxed);
    }
    return value != 0;
}
} // namespace Detail

[[nodiscard]] inline bool Why() noexcept {
    return Detail::Read(Detail::g_why, "HEADCHI_FLUSH_WHY");
}
[[nodiscard]] inline bool Checking() noexcept {
    return Detail::Read(Detail::g_check, "HEADCHI_CODE_READ_CHECK");
}
/// Either switch: a parked flush notes its reasons.
[[nodiscard]] inline bool Active() noexcept {
    return Why() || Checking();
}
/// For the tests.
inline void SetForTest(bool why, bool check) noexcept {
    Detail::g_why.store(why ? 1 : 0, std::memory_order_relaxed);
    Detail::g_check.store(check ? 1 : 0, std::memory_order_relaxed);
}

/// This thread's current read of shader code; its flushes report to it.
struct Reading {
    bool active{};
    u32 parked_for_queue{};
    u32 parked_for_pages{};

    void NoteParked(u32 reasons) noexcept {
        // No reason left means the queue ran empty since the first look.
        ++((reasons & ~static_cast<u32>(RenderBehind)) == 0 ? parked_for_queue : parked_for_pages);
    }
    [[nodiscard]] Waited Result() const noexcept {
        return parked_for_pages != 0   ? Waited::Other
               : parked_for_queue != 0 ? Waited::OnlyQueue
                                       : Waited::No;
    }
};
inline thread_local Reading t_reading{};

/// Since start.
struct Stats {
    std::array<std::atomic<u64>, NumWaited> compared{}; ///< reads, by Waited
    std::array<std::atomic<u64>, NumWaited> differed{}; ///< of those: other bytes after the flush
    std::atomic<u64> image_there{}; ///< queue-only flushes: an image the GPU wrote lay there
    std::atomic<u64> image_came{};  ///< queue-only flushes: an image was registered meanwhile
};
inline Stats g_stats;

/// Reads shader code. `read(destination)` is the read with its flush, `peek(destination)` the
/// same bytes without one, `differs(waited, offset)` is told of a difference and where it starts.
template <typename Read, typename Peek, typename Differs>
void Run(void* destination, size_t size, Read&& read, Peek&& peek, Differs&& differs) {
    if (!Active()) [[likely]] {
        read(destination);
        return;
    }
    struct Restore {
        Reading before{t_reading};
        ~Restore() {
            t_reading = before;
        }
    } const restore;
    std::unique_ptr<u8[]> seen;
    if (Checking()) {
        seen = std::make_unique<u8[]>(size);
        peek(static_cast<void*>(seen.get()));
    }
    t_reading = Reading{.active = true};
    read(destination);
    if (!seen) {
        return;
    }
    const Waited waited = t_reading.Result();
    const auto index = static_cast<size_t>(waited);
    g_stats.compared[index].fetch_add(1, std::memory_order_relaxed);
    const u8* const now = static_cast<const u8*>(destination);
    const u8* const at = std::mismatch(now, now + size, seen.get()).first;
    if (at != now + size) {
        g_stats.differed[index].fetch_add(1, std::memory_order_relaxed);
        differs(waited, static_cast<size_t>(at - now));
    }
}

/// Counts of the parked flushes since the last line, by reason set. One a thread.
struct Window {
    struct Row {
        u64 count{};
        u64 ns{};
        u64 longest_ns{};
    };
    std::array<std::array<Row, NumReasonSets>, 2> rows{}; ///< [shader code][reasons]
    u64 begin_ns{};
    u32 lines{};

    void Note(bool code, u32 reasons, u64 ns) noexcept {
        Row& row = rows[code ? 1 : 0][reasons % NumReasonSets];
        ++row.count;
        row.ns += ns;
        row.longest_ns = row.longest_ns > ns ? row.longest_ns : ns;
    }
    /// True once every 10 s; the caller logs `rows` and calls Restart.
    [[nodiscard]] bool Due(u64 now_ns) noexcept {
        if (begin_ns == 0) {
            begin_ns = now_ns;
        }
        return now_ns - begin_ns >= 10'000'000'000ULL;
    }
    void Restart(u64 now_ns) noexcept {
        *this = Window{};
        begin_ns = now_ns;
    }
};

} // namespace Headchii::CodeRead
