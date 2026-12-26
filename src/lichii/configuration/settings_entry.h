// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/// One settings window at a time, and none while a game session is being started or ended.
///
/// A settings window runs an event loop of its own, and so do a launch that asks which user
/// plays and a session that is stopping. A request to open the settings that was queued
/// meanwhile (a controller shortcut is not held back by a modal window or an overlay) arrives
/// inside that loop. A second window built there edits the same settings as the first, and takes
/// the first one's picture tuning preview away when it closes. A window built inside a launch,
/// or after the core lost its program and before the interface put the settings for all games
/// back, shows the game's own values as the values for all games.
///
/// Used on the interface thread only.
class SettingsEntry {
public:
    /// What the interface knows of the game session when a settings window is asked for.
    struct Session {
        /// A launch has begun and has neither failed nor handed over to a running session.
        bool launch_in_progress{};
        /// A session exists: from the end of its launch until the interface begins its cleanup.
        bool open{};
        /// The core was asked to stop or is being torn down. Stays set after the session until
        /// the next launch, so it only counts while a session is open.
        bool shutting_down{};
        /// The core holds a program.
        bool powered_on{};
        /// The interface's cleanup of the session has begun and the settings for all games are
        /// not back in use yet.
        bool restoring{};
    };

    /// Whether no settings window may be built now. An open session counts as ending once the
    /// core was asked to stop or no longer holds its program, whichever thread got there first.
    [[nodiscard]] static constexpr bool Closed(const Session& session) {
        return session.launch_in_progress || session.restoring ||
               (session.open && (session.shutting_down || !session.powered_on));
    }

    /// Whether a row of a settings window can be edited.
    ///
    /// idle: the window was built for a core that held no program, as its builder saw it.
    /// own_possible: the row is in the settings for all games and its setting can hold a
    /// game's own value. global_at_entry: the setting used its value for all games when the row
    /// was built.
    ///
    /// In the settings for all games a row that shows a game's own value is never editable,
    /// whatever the core looked like to the builder: a core that has just lost its program
    /// looks idle while the game's own values are still in use. The reading that locks the row
    /// is the one that later decides whether it is stored (global_at_entry), so a row is either
    /// editable and stored for all games, or neither.
    [[nodiscard]] static constexpr bool RowEditable(bool idle, bool runtime_modifiable,
                                                    bool own_possible, bool global_at_entry) {
        return (idle || runtime_modifiable) && (!own_possible || global_at_entry);
    }

    /// Whether a hand-over to the running game's own settings, offered by a window that was
    /// built in the session `offered`, is still good: that session is the one that is open.
    /// offered is null once its session is gone, so a later session at the same address does not
    /// count.
    [[nodiscard]] static constexpr bool SameSession(bool open, const void* offered,
                                                    const void* current) {
        return open && offered != nullptr && offered == current;
    }

    /// Held by the function that shows a settings window. Declared before the window, so it is
    /// released only after the window is destroyed. A request that is not admitted releases
    /// nothing. closed: Closed() of the session as it is now.
    class Hold {
    public:
        Hold(SettingsEntry& entry_, bool closed)
            : entry{entry_}, admitted{!entry_.held && !closed} {
            if (admitted) {
                entry.held = true;
            }
        }
        ~Hold() {
            if (admitted) {
                entry.held = false;
            }
        }
        Hold(const Hold&) = delete;
        Hold& operator=(const Hold&) = delete;

        /// Whether the window may be built.
        [[nodiscard]] explicit operator bool() const {
            return admitted;
        }

    private:
        SettingsEntry& entry;
        const bool admitted;
    };

    /// Whether a settings window is open, or being built or destroyed.
    [[nodiscard]] bool Held() const {
        return held;
    }

private:
    bool held = false;
};
