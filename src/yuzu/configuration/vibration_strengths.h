// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <span>

namespace ConfigurationShared {

/// One player's row of the Vibration dialog.
struct VibrationChoice {
    bool enabled{};
    int strength{};

    bool operator==(const VibrationChoice&) const = default;
};

/// Writes the rows that differ from what the dialog `shown` when it opened into `players`
/// (Settings::values.players): into the copy in use, so that a running game feels it at once, and
/// into the global players, which are the ones that are saved. While a game runs with settings of
/// its own, the setting points at the game's copy; a change written only there was lost.
///
/// The other rows are left alone: they show the game's copy, and the global players can differ.
///
/// After zortos293/Lichii#2988 (commit 2159c32a0).
template <typename PlayersSetting>
void ApplyVibration(PlayersSetting& players, std::span<const VibrationChoice> shown,
                    std::span<const VibrationChoice> chosen) {
    auto& in_use = players.GetValue();
    auto& global = players.GetValue(true);
    const std::size_t count = (std::min)({std::size(global), shown.size(), chosen.size()});
    for (std::size_t i = 0; i < count; ++i) {
        if (chosen[i] == shown[i]) {
            continue;
        }
        for (auto* const player : {&in_use[i], &global[i]}) {
            player->vibration_enabled = chosen[i].enabled;
            player->vibration_strength = chosen[i].strength;
        }
    }
}

} // namespace ConfigurationShared
