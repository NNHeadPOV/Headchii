// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/// Whether a controller hotkey's buttons are held down, so that one press counts once.
class HotkeyPress {
public:
    /// Takes whether all the hotkey's buttons are down now. True only when they just became so:
    /// a held hotkey must not fire again when other buttons change.
    [[nodiscard]] bool Update(bool matches) {
        const bool pressed = matches && !held;
        held = matches;
        return pressed;
    }

private:
    bool held{};
};
