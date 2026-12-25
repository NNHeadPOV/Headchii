// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <map>
#include <span>
#include <vector>

#include "common/common_types.h"

namespace InputCommon {

/// Decides which of the controllers SDL lists still have to be opened. A controller is normally
/// opened by the one message SDL sends when it is connected; one whose message did not arrive (it
/// was switched on while a game was loading), or whose opening failed, was never tried again.
///
/// After zortos293/Lichii#3203 (commit 799cfd5aa), which tries for as long as a controller is
/// listed: here a controller that cannot be opened is given up after MaxTries. Its id is forgotten
/// once SDL does not list it any more, so connecting it again starts anew.
class MissedJoysticks {
public:
    static constexpr u32 MaxTries = 10;

    /// Another driver has this controller: do not open it here while it stays connected.
    void LeaveAlone(u32 id) {
        tries[id] = MaxTries;
    }

    /// The ids of `listed` to open now. `is_open(id)` tells whether the driver has it already.
    template <typename IsOpen>
    [[nodiscard]] std::vector<u32> Next(std::span<const u32> listed, IsOpen&& is_open) {
        std::erase_if(tries, [listed](const auto& entry) {
            return std::ranges::find(listed, entry.first) == listed.end();
        });
        std::vector<u32> missed;
        for (const u32 id : listed) {
            if (is_open(id)) {
                tries.erase(id);
                continue;
            }
            if (u32& count = tries[id]; count < MaxTries) {
                ++count;
                missed.push_back(id);
            }
        }
        return missed;
    }

private:
    std::map<u32, u32> tries; ///< How often each controller that is not open was tried
};

} // namespace InputCommon
