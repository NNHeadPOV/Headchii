// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <string>

#include <fmt/format.h>

#include "common/common_types.h"

/// HEADCHI_READ_SIDE_MAKE (boot, default 0): what the copy for a game's read waits for when it
/// runs on the second queue (FRITCHII_READ_SIDE_COPY >= 2, vk_side_queue.h).
///   0  as before: the newest write mark over the bytes.
///   1  the later of that mark and the making of the buffers the bytes are copied from.
///
/// Why: a new buffer is cleared and gets the contents of the buffers it replaces from commands on
/// the main queue (BufferCache::CreateBuffer), and those make no write mark. A read right after
/// that found the old mark, and its copy on the second queue could run before the new buffer had
/// its contents. With 1 such a read is copied on the main queue while the making is not submitted
/// yet, the way a write in the open submission always was, and waits for it otherwise.
///
/// FRITCHII_READ_SIDE_COPY=2 compares both copies and counts, with 0 and 1, how many reads met
/// such a buffer: no difference proves nothing if none did.
namespace Headchii::ReadSideMake {

[[nodiscard]] inline bool Parse(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

[[nodiscard]] inline bool On() noexcept {
    static const bool on = Parse(std::getenv("HEADCHI_READ_SIDE_MAKE"));
    return on;
}

/// One read's download, in submissions of the main queue.
struct Moment {
    u64 write{};   ///< the newest write mark over the bytes
    u64 made{};    ///< the newest making of a buffer they are copied from (0: not asked)
    u64 known{};   ///< the last one the card has finished
    u64 current{}; ///< the open one

    /// A buffer was made after the write, and the card has not finished that yet.
    [[nodiscard]] constexpr bool Late() const noexcept {
        return made > write && made > known;
    }

    /// The submission the copy on the second queue has to wait for.
    [[nodiscard]] constexpr u64 WaitFor(bool on) const noexcept {
        return on ? (std::max)(write, made) : write;
    }

    /// Only a submission that is closed can be waited for there.
    [[nodiscard]] constexpr bool Eligible(bool on) const noexcept {
        return WaitFor(on) < current;
    }
};

class Counts {
public:
    void Asked(const Moment& moment, bool on) noexcept {
        if (moment.Late()) {
            Add(late);
            if (moment.Eligible(false) && !moment.Eligible(on)) {
                Add(kept);
            }
        }
    }

    void Compared(const Moment& moment, bool differs) noexcept {
        Add(moment.Late() ? (differs ? late_differs : late_equal)
                          : (differs ? other_differs : other_equal));
    }

    /// The text of the 600-frame line; the counts start again.
    [[nodiscard]] std::string Take() {
        const auto take = [](std::atomic<u64>& count) {
            return count.exchange(0, std::memory_order_relaxed);
        };
        const u64 all = take(late);
        const u64 main = take(kept);
        const u64 equal_late = take(late_equal);
        const u64 differs_late = take(late_differs);
        const u64 equal_other = take(other_equal);
        const u64 differs_other = take(other_differs);
        return fmt::format("{} met a buffer made after the write and not finished, {} of them "
                           "kept on the main queue for it | compared, with such a buffer: {} "
                           "equal, {} differ; without: {} equal, {} differ",
                           all, main, equal_late, differs_late, equal_other, differs_other);
    }

private:
    static void Add(std::atomic<u64>& count) noexcept {
        count.fetch_add(1, std::memory_order_relaxed);
    }

    std::atomic<u64> late{};
    std::atomic<u64> kept{};
    std::atomic<u64> late_equal{};
    std::atomic<u64> late_differs{};
    std::atomic<u64> other_equal{};
    std::atomic<u64> other_differs{};
};

inline Counts g_counts;

} // namespace Headchii::ReadSideMake
