// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// Adapted from Lichii #2043 (Zortos, merged) and #2569 (lgqdaxia).

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <latch>

#include "common/common_types.h"

namespace VideoCommon {

/// Reads one byte of each page of a range, shared by the caller and a helper. Held by
/// std::shared_ptr: a helper that starts late finds nothing left and reads no guest memory, so
/// the caller waits for pages being read, never for a helper that has not started.
class PrefaultPages {
public:
    static constexpr size_t PageSize = 4096;
    static constexpr size_t Batch = 16;

    PrefaultPages(const u8* first_, size_t count_)
        : first{first_}, count{count_}, remaining{static_cast<std::ptrdiff_t>(count_)} {}

    void Touch() noexcept {
        for (;;) {
            const size_t begin = cursor.fetch_add(Batch, std::memory_order_relaxed);
            if (begin >= count) {
                return;
            }
            const size_t end = (std::min)(begin + Batch, count);
            for (size_t page = begin; page < end; ++page) {
                static_cast<void>(*static_cast<const volatile u8*>(first + page * PageSize));
            }
            remaining.count_down(static_cast<std::ptrdiff_t>(end - begin));
        }
    }

    /// After this returns, nobody reads the range through this object again.
    void Wait() const noexcept {
        remaining.wait();
    }

private:
    const u8* const first;
    const size_t count;
    std::atomic<size_t> cursor{0};
    std::latch remaining;
};

} // namespace VideoCommon
