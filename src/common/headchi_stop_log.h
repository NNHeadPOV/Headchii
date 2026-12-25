// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdlib>
#include <string>

#include "common/common_types.h"

/// HEADCHI_STOP_LOG=<ms> (boot, default 0 = off, else at least 200): what the GPU
/// threads were doing while no picture came for that long. The stall snapshot names the wait each
/// one was in, but not what the last of them was waiting for, and the hang report starts at 5 s. A
/// thread of its own looks every 10 ms; in a stop it takes the stacks of the GPU threads and the
/// one follower's state at 1, 2, 4, 8 and 16 times that time (nx2_hitch.cpp). The lines are written
/// when the stop is over. The pictures time it: the thread that presents them notes the first one
/// after the stop. A sample during which a picture came is thrown away. Off while the hang report
/// is off.
namespace Common::HeadchiStopLog {

inline constexpr u32 MaxSamples = 5;
/// Stops written in one launch.
inline constexpr u32 MaxStops = 60;

[[nodiscard]] inline u64 ParseThresholdNs(const char* value) noexcept {
    const long ms = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return ms <= 0 ? 0 : static_cast<u64>((std::clamp)(ms, 200L, 5000L)) * 1'000'000;
}

/// The pictures as the presenting thread counts them. Written and read as a whole, under one lock.
struct Pictures {
    u64 count{};
    u64 last_ns{};    ///< of the last one
    u64 stop_count{}; ///< `count` during the last gap of at least the threshold
    u64 stop_end{};   ///< and the picture that ended that gap

    void Note(u64 now, u64 threshold) noexcept {
        if (now - last_ns >= threshold) {
            stop_count = count;
            stop_end = now;
        }
        ++count;
        last_ns = now;
    }
};

/// When to look and when to write. All times on one clock, in ns.
class Watch {
public:
    enum class Step : u8 { None, Sample, Write };

    explicit Watch(u64 threshold_) noexcept : threshold{threshold_} {}

    /// `now` was read before `pictures`: a stop that is due then ends later than that. `session`
    /// changes with every boot and shutdown; `running` is false while the game is paused.
    [[nodiscard]] Step Poll(u64 now, const Pictures& pictures, u64 session, bool running) noexcept {
        if (session != seen_session || !running) {
            // The time counts from here. A boot is no stop: nothing before the first picture.
            counting = counting && session == seen_session;
            seen_session = session;
            seen_count = pictures.count;
            from = now;
            samples = 0;
            return Step::None;
        }
        if (pictures.count != seen_count) {
            const bool stopped = samples != 0;
            const bool end_seen = pictures.stop_count == seen_count && pictures.stop_end > from;
            length = end_seen ? pictures.stop_end - from : 0;
            seen_count = pictures.count;
            from = pictures.last_ns;
            counting = true;
            samples = 0;
            return stopped ? Step::Write : Step::None;
        }
        if (!counting || samples == MaxSamples || now < from + (threshold << samples)) {
            return Step::None;
        }
        ++samples;
        return Step::Sample;
    }

    /// After a sample: no picture came while it was taken.
    [[nodiscard]] bool StillStopped(const Pictures& pictures) const noexcept {
        return pictures.count == seen_count;
    }
    /// Of this stop; 1 = the first one.
    [[nodiscard]] u32 Samples() const noexcept {
        return samples;
    }
    /// Without a picture until now.
    [[nodiscard]] u64 Since(u64 now) const noexcept {
        return now > from ? now - from : 0;
    }
    /// Of the stop to be written, up to the first picture after it. 0 = not known: another stop
    /// ended before this thread looked again.
    [[nodiscard]] u64 Length() const noexcept {
        return length;
    }

private:
    u64 threshold;
    u64 seen_session{~u64{0}};
    u64 seen_count{};
    u64 from{};
    u64 length{};
    u32 samples{};
    bool counting{};
};

/// The renderer's part of a sample. It is called from the watching thread, and not any more once
/// SetState(nullptr) returned.
void SetState(std::string (*state)());

} // namespace Common::HeadchiStopLog
