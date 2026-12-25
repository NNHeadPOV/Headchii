// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>

#include "common/common_types.h"
#include "common/frame_limit.h"

namespace Common::FrameBudget {

/// What the overlay has booked for the calling thread since it started.
struct OwnWaits {
    u64 ticks{};                         ///< the overlay's clock now
    u64 frames{};                        ///< the game's frames counted so far
    std::array<u64, WaitTargets> waited{}; ///< in that clock, by who ended the wait
};

/// For a thread that checks its own counts against the overlay (HEADCHI_GAP_COUNT). False for a
/// thread the overlay does not follow, and inside one of its waits. In frame_budget.cpp.
[[nodiscard]] bool ReadOwnWaits(OwnWaits& out) noexcept;

} // namespace Common::FrameBudget
