// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdlib>
#include <string>

#include <fmt/format.h>

#include "common/common_types.h"

// HEADCHI_BUDGET_SECONDS=<1 to 9> (boot, default 0 = off): the overlay's "Frame budget" log line
// (common/frame_budget.cpp) comes about every so many seconds instead of every 10, so that two
// seconds of slower frames are not averaged away, and a "Frame counts" line follows it with how
// much work the game sent in the same seconds. The overlay reads the threads twice a second
// either way; nothing else is timed. Needs the performance overlay's time rows, as that line does.
// Off: one test of a static per draw, dispatch and submission, and the line as before.
namespace Common::FrameCounts {

enum class Kind : u32 {
    Draw,        ///< draws the render thread recorded
    Dispatch,    ///< the game's card programs
    KillProgram, ///< of those, the two that run only after an enemy died in Ocarina of Time
    Submission,  ///< command buffers begun for the card
    Count
};
inline constexpr size_t Kinds = static_cast<size_t>(Kind::Count);
using Counts = std::array<u64, Kinds>;

/// The switch's value: 1 to 9 seconds; anything else is off (0).
[[nodiscard]] constexpr u32 ParseSeconds(const char* value) {
    if (value == nullptr || value[0] < '1' || value[0] > '9' || value[1] != '\0') {
        return 0;
    }
    return static_cast<u32>(value[0] - '0');
}

[[nodiscard]] inline u32 Seconds() {
    static const u32 seconds = ParseSeconds(std::getenv("HEADCHI_BUDGET_SECONDS"));
    return seconds;
}

/// The seconds after which a report is written. The overlay looks every half second or a little
/// less: a tenth under the wish, or 1 s would come out as 1.5 whenever two looks take 0.99.
[[nodiscard]] constexpr double ReportAfter(u32 seconds) {
    return seconds == 0 ? 10.0 : static_cast<double>(seconds) - 0.1;
}

/// The two programs that run for some five seconds after an enemy died (Ocarina of Time). In
/// earlier logs both together ran 24, 48, 72 or 96 times a frame, read as one to four enemies.
[[nodiscard]] constexpr bool IsKillProgram(u64 shader_hash) {
    return shader_hash == 0xeb1da88462fbae81ULL || shader_hash == 0x72edae24e28bfcf8ULL;
}

namespace Detail {
struct alignas(64) Counter {
    std::atomic<u64> value{};
};
inline std::array<Counter, Kinds> g_counters;
} // namespace Detail

inline void Add(Kind kind) {
    if (Seconds() != 0) [[unlikely]] {
        Detail::g_counters[static_cast<size_t>(kind)].value.fetch_add(1, std::memory_order_relaxed);
    }
}

inline void AddDispatch(u64 shader_hash) {
    if (Seconds() != 0) [[unlikely]] {
        Add(Kind::Dispatch);
        if (IsKillProgram(shader_hash)) {
            Add(Kind::KillProgram);
        }
    }
}

/// What was counted since the last call.
[[nodiscard]] inline Counts TakeCounts() {
    Counts counts{};
    for (size_t i = 0; i < Kinds; ++i) {
        counts[i] = Detail::g_counters[i].value.exchange(0, std::memory_order_relaxed);
    }
    return counts;
}

/// "a frame: draws 2517.0, ..."; without a frame, the plain numbers.
[[nodiscard]] inline std::string Text(const Counts& counts, double frames) {
    const double by = frames > 0 ? frames : 1.0;
    const auto of = [&](Kind kind) {
        return static_cast<double>(counts[static_cast<size_t>(kind)]) / by;
    };
    return fmt::format("{}: draws {:.1f}, dispatches {:.1f}, kill programs {:.1f}, submissions "
                       "{:.1f}",
                       frames > 0 ? "a frame" : "no frame, in all", of(Kind::Draw),
                       of(Kind::Dispatch), of(Kind::KillProgram), of(Kind::Submission));
}

} // namespace Common::FrameCounts
