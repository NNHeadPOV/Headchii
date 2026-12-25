// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_QUIET_HALF (boot, default 0; Windows x64). GPU and GPUBack each own a performance core and
// may run on both of its logical processors. Windows sends a device's interrupts to one processor;
// if that is one half of such a core, the thread stands still there while they are handled: they
// come before every thread, whatever its priority, and Windows does not move the thread away.
//   0 = off: nothing is read, placement as today.
//   1 = once in 10 s the interrupt time of both halves is read. A half that is clearly the noisy
//       one in two windows in a row is left: the thread keeps to the other half of its own core.
//   2 = as 1, but nothing is moved: only the line. For a check launch.
// If the noise comes along to the other half, the thread gets both halves back and stays there.

#include <array>
#include <bit>
#include <cstdlib>

#include "common/common_types.h"

namespace Headchii::QuietHalf {

/// Interrupts of one logical processor, in ms per second.
using Noise = std::array<double, 64>;

inline constexpr double NoisyMs = 30.0; ///< a half below this is never left
inline constexpr double Ratio = 4.0;    ///< and the other half must have this many times less
inline constexpr u32 Windows = 2;       ///< windows in a row that must agree
inline constexpr u32 MaxMoves = 2;      ///< one more is the noise following the thread

[[nodiscard]] constexpr int ParseMode(const char* text) {
    if (text == nullptr || text[0] == '\0' || text[1] != '\0') {
        return 0;
    }
    return text[0] == '1' ? 1 : text[0] == '2' ? 2 : 0;
}

[[nodiscard]] inline int Mode() {
    static const int mode = ParseMode(std::getenv("HEADCHI_QUIET_HALF"));
    return mode;
}

/// Where a thread that may run on `now` should run: `now`, or the quiet half of `core`.
[[nodiscard]] constexpr u64 Choose(u64 core, u64 now, const Noise& noise) {
    if (std::popcount(core) != 2 || now == 0 || (now & ~core) != 0) {
        return now;
    }
    const u64 low = core & (~core + 1);
    for (const u64 half : {low, core ^ low}) {
        const double here = noise[static_cast<size_t>(std::countr_zero(half))];
        const double there = noise[static_cast<size_t>(std::countr_zero(core ^ half))];
        if ((now & half) != 0 && here >= NoisyMs && here >= Ratio * there) {
            return core ^ half;
        }
    }
    return now;
}

/// One thread's placement.
struct Placement {
    u64 core{};     ///< the two halves it was given
    u64 now{};      ///< where it may run
    u64 wanted{};   ///< the last window's choice, if it is not `now`
    u32 agreed{};   ///< windows in a row with that choice
    u32 moves{};
    bool gave_up{}; ///< the noise followed the thread

    constexpr void Start(u64 mask) {
        *this = {};
        core = now = mask;
    }

    /// One window. True if the thread is to be placed on `now` again.
    [[nodiscard]] constexpr bool Step(const Noise& noise) {
        if (gave_up) {
            return false;
        }
        const u64 choice = Choose(core, now, noise);
        if (choice == now) {
            agreed = 0;
            return false;
        }
        agreed = choice == wanted ? agreed + 1 : 1;
        wanted = choice;
        if (agreed < Windows) {
            return false;
        }
        agreed = 0;
        if (moves == MaxMoves) {
            gave_up = true;
            now = core;
            return true;
        }
        ++moves;
        now = choice;
        return true;
    }
};

} // namespace Headchii::QuietHalf
