// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>

#include <fmt/format.h>

#include "common/common_types.h"

/// HEADCHI_READ_COPY_QUEUE (boot, default 0): which queue of the graphics card copies what the
/// game reads back (FRITCHII_READ_SIDE_COPY >= 2, vk_side_queue.h).
///   0  as before: the second queue of the graphics family.
///   1  a queue of a family that can only copy, if the card has one, else as 0.
///   2  as 0, with the counter of 1 (the control).
///
/// Why: with 0 a read waits 0.6 to 0.9 ms for its few bytes, also when the card finished writing
/// them before the game asked. The likely reason (the counter of 1 against 2 decides it): both
/// graphics queues take turns on one unit of the card. A copy-only queue can have its own.
///
/// The order is the same as before: the copy waits for the write, and later work of the main queue
/// waits for the copy. Buffers that both families use are made for both
/// (VK_SHARING_MODE_CONCURRENT), so no ownership has to be handed over. To compare every byte with
/// a copy on the main queue: FRITCHII_READ_SIDE_COPY=2 with this switch at 1.
namespace Headchii::ReadCopyQueue {

[[nodiscard]] inline int Parse(const char* value) noexcept {
    return value != nullptr && (value[0] == '1' || value[0] == '2') && value[1] == '\0'
               ? value[0] - '0'
               : 0;
}

[[nodiscard]] inline int Mode() noexcept {
    static const int mode = Parse(std::getenv("HEADCHI_READ_COPY_QUEUE"));
    return mode;
}

/// The bits of VkQueueFlagBits used here (checked in vulkan_device.cpp).
inline constexpr u32 TransferBit = 0x4;
inline constexpr u32 SparseBit = 0x8;
inline constexpr u32 ProtectedBit = 0x10;

struct Family {
    u32 flags{};
    u32 queues{};
};

/// The first family that can copy and nothing else (no graphics, compute, video or optical flow),
/// and that nobody else has: `graphics`, `present` and `taken` (another user's) are left out.
[[nodiscard]] inline std::optional<u32> Pick(std::span<const Family> families, u32 graphics,
                                             u32 present, std::optional<u32> taken) noexcept {
    for (u32 index = 0; index < families.size(); ++index) {
        const Family& family = families[index];
        if (index == graphics || index == present || (taken && index == *taken) ||
            family.queues == 0 || (family.flags & TransferBit) == 0 ||
            (family.flags & ~(TransferBit | SparseBit | ProtectedBit)) != 0) {
            continue;
        }
        return index;
    }
    return std::nullopt;
}

/// How long the game waited for its copies, apart for writes the card had already finished when
/// the copy was asked for: those wait for the copy alone.
class Waits {
public:
    static constexpr std::array<u64, 5> Limits{100'000, 250'000, 500'000, 1'000'000, 2'000'000};

    void Note(u64 ns, bool written) noexcept {
        Row& row = rows[written ? 1 : 0];
        row.reads.fetch_add(1, std::memory_order_relaxed);
        row.ns.fetch_add(ns, std::memory_order_relaxed);
        size_t step = 0;
        while (step < Limits.size() && ns >= Limits[step]) {
            ++step;
        }
        row.steps[step].fetch_add(1, std::memory_order_relaxed);
        u64 longest = row.longest.load(std::memory_order_relaxed);
        while (ns > longest &&
               !row.longest.compare_exchange_weak(longest, ns, std::memory_order_relaxed)) {
        }
    }

    /// The text of the 600-frame line; the counts start again.
    [[nodiscard]] std::string Take() {
        return fmt::format("write already finished: {} | write not finished yet: {}", Text(rows[1]),
                           Text(rows[0]));
    }

private:
    struct Row {
        std::atomic<u64> reads{};
        std::atomic<u64> ns{};
        std::atomic<u64> longest{};
        std::array<std::atomic<u64>, Limits.size() + 1> steps{};
    };

    static std::string Text(Row& row) {
        const auto take = [](std::atomic<u64>& count) {
            return count.exchange(0, std::memory_order_relaxed);
        };
        const u64 reads = take(row.reads);
        const double ms = static_cast<double>(take(row.ns)) / 1e6;
        std::string text = fmt::format("{} reads, {:.3f} ms each, longest {:.2f}, by ms <0.1/<0.25/"
                                       "<0.5/<1/<2/more ",
                                       reads, reads != 0 ? ms / static_cast<double>(reads) : 0.0,
                                       static_cast<double>(take(row.longest)) / 1e6);
        for (size_t i = 0; i < row.steps.size(); ++i) {
            text += fmt::format("{}{}", i == 0 ? "" : "/", take(row.steps[i]));
        }
        return text;
    }

    std::array<Row, 2> rows{}; ///< [the write was finished]
};

inline Waits g_waits;

} // namespace Headchii::ReadCopyQueue
