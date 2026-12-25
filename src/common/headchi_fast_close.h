// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <stop_token>
#include <thread>

#include "common/polyfill_thread.h"

/// HEADCHI_FAST_CLOSE (boot, default 0): two threads that a close waits for sleep without looking at
/// the stop. With 1 they end their sleep when the teardown begins or stops them. Nothing is skipped:
/// what a close writes, and the order of its steps, stay the same.
namespace Common::FastClose {

inline bool Enabled() {
    const char* const value = std::getenv("HEADCHI_FAST_CLOSE");
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

/// The pause between two passes of a background thread. False once a stop was asked for.
/// Not fast: sleeps in whole seconds, so a stop waits for up to one second.
inline bool WaitSeconds(const std::stop_token& stop, int seconds, bool fast) {
    if (fast) {
        return Common::StoppableTimedWait(stop, std::chrono::seconds{seconds});
    }
    for (int i = 0; i < seconds && !stop.stop_requested(); ++i) {
        std::this_thread::sleep_for(std::chrono::seconds{1});
    }
    return !stop.stop_requested();
}

/// The audio renderer's pause for each request while the emulation shuts down. That begins a second
/// before the teardown, and the game still runs in that second: the pause stays whole then, whatever
/// the game does with its audio. Fast: from the start of the teardown on it ends within a step. Never
/// shorter than a step, so the threads that hand requests back and forth cannot spin.
/// One object lives as long as the audio core, so for one game.
class ShutdownPause {
public:
    static constexpr std::chrono::milliseconds Whole{200};
    static constexpr std::chrono::milliseconds OneStep{5};

    explicit ShutdownPause(bool fast_ = Enabled()) : fast{fast_} {}

    /// Only for the teardown, once the game's threads stand still. Holds from then on.
    void TeardownStarted() {
        teardown.store(true, std::memory_order_relaxed);
    }

    void Wait() const {
        if (!fast) {
            std::this_thread::sleep_for(Whole);
            return;
        }
        const auto end = std::chrono::steady_clock::now() + Whole;
        do {
            std::this_thread::sleep_for(OneStep);
        } while (!teardown.load(std::memory_order_relaxed) &&
                 std::chrono::steady_clock::now() < end);
    }

private:
    const bool fast;
    std::atomic_bool teardown{};
};

} // namespace Common::FastClose
