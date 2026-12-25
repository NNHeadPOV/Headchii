// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "common/common_types.h"

/// HEADCHI_READ_NAME=<ms> (boot, default 0 = off): one log line for every read of the game that
/// waited at least so many milliseconds for a result of the graphics card (GPU::OnCPURead): what
/// it read, on which thread, how long until the GPU threads had recorded the copy, and how long
/// from there until its bytes were in the game's memory. With FRITCHII_READ_RUNS=2 also what wrote
/// those bytes. The line is written when the read ends, so it belongs to the "Frame split" line
/// (HEADCHI_FRAME_SPLIT) whose frame ends next. It changes no order, no wait and no answer.
///
/// While the game waits here it sends no new commands: GPU runs out of them, then GPUBack.
namespace Headchii::ReadName {

inline constexpr long MaxMs = 1000;
/// Lines in WindowNs. About 57 reads a second wait in the game's first turn: all of them fit.
inline constexpr u64 MaxLines = 1000;
inline constexpr u64 WindowNs = 10'000'000'000;

/// The least wait that is logged, in ns; 0: off.
[[nodiscard]] inline u64 Parse(const char* value) noexcept {
    const long ms = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return ms <= 0 ? 0 : static_cast<u64>((std::min)(ms, MaxMs)) * 1'000'000;
}

[[nodiscard]] inline u64 LeastNs() noexcept {
    static const u64 least = Parse(std::getenv("HEADCHI_READ_NAME"));
    return least;
}

[[nodiscard]] inline bool On() noexcept {
    return LeastNs() != 0;
}

enum class Way : u8 {
    NewCopy,   ///< the GPU threads had to record a copy for it
    OnItsWay,  ///< an earlier read's copy covers it
    FenceCopy, ///< a copy made at a fence covers it
};

struct Read {
    std::string_view thread{};
    u64 address{}; ///< what the game read
    u64 size{};
    u64 area_begin{}; ///< what is copied for it
    u64 area_end{};
    Way way{Way::NewCopy};
    u64 total_ns{};
    /// Of it, first: a wait for a fence's copy that ran out (EDEN_NX2_EXP72); 0: there was none
    u64 fence_ns{};
    /// Of it, then: until the GPU threads had recorded the copy (NewCopy only)
    u64 recorded_ns{};

    // FRITCHII_READ_RUNS
    bool writers_on{};
    bool writer_found{};
    bool page_only{}; ///< the write is on the read's page but not over its bytes
    std::string_view writer{};
    u64 program{};
    u32 binding{};
    u64 age_ns{}; ///< from the write's recording to the read
    // FRITCHII_READ_RUNS=2
    bool cut{};
    u64 until_written_ns{}; ///< until the card had run the newest write over the read's pages
    u64 after_written_ns{}; ///< then until the copy was there
};

/// Before a new copy, after a wait for a fence's copy that ran out: what that wait noted about the
/// card (ReadRunStats::WriterAnswer) is not this copy's. Which write it was stays.
template <typename Answer>
void ForgetCut(Answer& answer) noexcept {
    answer.cut = false;
    answer.writer_wait_ns = 0;
    answer.rest_wait_ns = 0;
}

[[nodiscard]] inline std::string Text(const Read& r) {
    constexpr auto ms = [](u64 ns) { return static_cast<double>(ns) / 1e6; };
    const u64 before = r.fence_ns + r.recorded_ns;
    std::string text = fmt::format(
        "{:.2f} ms on {}: {} bytes at {:#x}, copied {} KiB from {:#x}, ", ms(r.total_ns), r.thread,
        r.size, r.address, (r.area_end - r.area_begin + 1023) / 1024, r.area_begin);
    if (r.fence_ns != 0) {
        text += fmt::format("{:.2f} ms for a fence's copy that did not come, then ",
                            ms(r.fence_ns));
    }
    switch (r.way) {
    case Way::NewCopy:
        text += fmt::format("a new copy: {:.2f} ms until recorded, {:.2f} ms from there",
                            ms(r.recorded_ns), ms(r.total_ns - (std::min)(before, r.total_ns)));
        break;
    case Way::OnItsWay:
        text += "an earlier read's copy";
        break;
    case Way::FenceCopy:
        text += "a fence's copy";
        break;
    }
    if (!r.writers_on) {
        return text;
    }
    if (!r.writer_found) {
        return text + " | no buffer write known for it";
    }
    text += fmt::format(" | {} {}, program {:016x} binding {}, recorded {:.2f} ms before the read",
                        r.page_only ? "only its page written by" : "written by", r.writer,
                        r.program, r.binding, ms(r.age_ns));
    if (r.cut) {
        text += fmt::format(" | on the card {:.2f} ms until the newest write there had run, "
                            "{:.2f} ms more for the copy",
                            ms(r.until_written_ns), ms(r.after_written_ns));
    }
    return text;
}

/// At most MaxLines lines in WindowNs.
class Gate {
public:
    struct Answer {
        bool log{};
        u64 skipped{}; ///< in the window before; given once, with the first line of a new one
    };

    [[nodiscard]] Answer Ask(u64 now) {
        std::scoped_lock lock{mutex};
        Answer answer;
        if (!started || now >= since + WindowNs) { // `now` may be from just before `since`
            started = true;
            since = now;
            answer.skipped = asked > MaxLines ? asked - MaxLines : 0;
            asked = 0;
        }
        answer.log = ++asked <= MaxLines;
        return answer;
    }

private:
    std::mutex mutex;
    bool started{};
    u64 since{};
    u64 asked{};
};

inline Gate g_gate;

} // namespace Headchii::ReadName
