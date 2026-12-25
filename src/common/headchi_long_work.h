// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "common/common_types.h"

/// Two things a long frame was made of that the Hitch line did not name: old pictures written back
/// to the game's memory (TextureCache::LandCollectDownloads), and which thread waited for each
/// read-back. Counted only with HEADCHI_LONG_FRAME_LOG on (the callers ask Nx2Hitch::LongFrame()).
/// The thread that presents takes and clears them at every present.
namespace Common::HeadchiLongWork {

/// The game's cores 0 to 7, then every other thread.
inline constexpr size_t OtherThread = 8;
inline constexpr size_t Threads = OtherThread + 1;

struct Sum {
    u64 ns{};
    u64 count{};
    u64 bytes{};
    u64 longest{};
};

class Slot {
public:
    void Note(u64 ns_, u64 bytes_) noexcept {
        ns.fetch_add(ns_, std::memory_order_relaxed);
        count.fetch_add(1, std::memory_order_relaxed);
        bytes.fetch_add(bytes_, std::memory_order_relaxed);
        u64 seen = longest.load(std::memory_order_relaxed);
        while (ns_ > seen &&
               !longest.compare_exchange_weak(seen, ns_, std::memory_order_relaxed)) {
        }
    }

    [[nodiscard]] Sum Take() noexcept {
        return Sum{
            .ns = ns.exchange(0, std::memory_order_relaxed),
            .count = count.exchange(0, std::memory_order_relaxed),
            .bytes = bytes.exchange(0, std::memory_order_relaxed),
            .longest = longest.exchange(0, std::memory_order_relaxed),
        };
    }

private:
    std::atomic<u64> ns{};
    std::atomic<u64> count{};
    std::atomic<u64> bytes{};
    std::atomic<u64> longest{};
};

/// "CPUCore_3" is 3; every other name is OtherThread.
[[nodiscard]] constexpr size_t ThreadSlot(std::string_view name) noexcept {
    constexpr std::string_view prefix{"CPUCore_"};
    if (name.size() != prefix.size() + 1 || !name.starts_with(prefix)) {
        return OtherThread;
    }
    const char digit = name.back();
    return digit >= '0' && digit < '0' + static_cast<char>(OtherThread)
               ? static_cast<size_t>(digit - '0')
               : OtherThread;
}

struct Frame {
    Sum pictures{};
    std::array<Sum, Threads> reads{};
};

struct Counters {
    Slot pictures{};
    std::array<Slot, Threads> reads{};

    void NotePicture(u64 ns, u64 bytes) noexcept {
        pictures.Note(ns, bytes);
    }

    void NoteRead(std::string_view thread, u64 ns) noexcept {
        reads[ThreadSlot(thread)].Note(ns, 0);
    }

    [[nodiscard]] Frame Take() noexcept {
        Frame frame{.pictures = pictures.Take()};
        for (size_t i = 0; i < Threads; ++i) {
            frame.reads[i] = reads[i].Take();
        }
        return frame;
    }
};

inline Counters g_counters;

/// For the end of the Hitch line's list; empty when the frame had neither. The pictures read like
/// every other cause. The threads have no "ms (": they are part of the read-backs named before.
[[nodiscard]] inline std::string Text(const Frame& frame) {
    std::string text;
    if (frame.pictures.count != 0) {
        text = fmt::format("old pictures written back {:.1f} ms ({}, {} MiB, longest {:.1f})",
                           static_cast<double>(frame.pictures.ns) / 1e6, frame.pictures.count,
                           frame.pictures.bytes >> 20,
                           static_cast<double>(frame.pictures.longest) / 1e6);
    }
    std::string threads;
    for (size_t i = 0; i < Threads; ++i) {
        const Sum& read = frame.reads[i];
        if (read.count == 0) {
            continue;
        }
        threads += fmt::format("{}{} {:.1f}/{}", threads.empty() ? "" : " ",
                               i == OtherThread ? std::string{"other"} : fmt::format("core{}", i),
                               static_cast<double>(read.ns) / 1e6, read.count);
    }
    if (!threads.empty()) {
        text += fmt::format("{}[read-backs by thread, ms/count: {}]", text.empty() ? "" : ", ",
                            threads);
    }
    return text;
}

} // namespace Common::HeadchiLongWork
