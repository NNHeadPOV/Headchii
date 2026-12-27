// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Vulkan::Nvn {

[[nodiscard]] constexpr u64 PipelineUrgency(u32 width, u32 height, u32 elements) {
    constexpr u32 UNKNOWN_ELEMENTS = 3000;
    const u64 pixels = std::max<u64>(u64{width} * height, 1);
    return pixels * std::min<u32>(elements != 0 ? elements : UNKNOWN_ELEMENTS, 1u << 24);
}

template <typename T>
class UrgentQueue {
public:
    void Push(T value, u64 urgency) {
        entries.push_back({urgency, next_order++, std::move(value)});
        std::ranges::push_heap(entries, Later);
    }

    [[nodiscard]] std::optional<T> Pop() {
        if (entries.empty()) {
            return std::nullopt;
        }
        std::ranges::pop_heap(entries, Later);
        T value = std::move(entries.back().value);
        entries.pop_back();
        return value;
    }

private:
    struct Entry {
        u64 urgency;
        u64 order;
        T value;
    };

    [[nodiscard]] static bool Later(const Entry& a, const Entry& b) {
        return a.urgency != b.urgency ? a.urgency < b.urgency : a.order > b.order;
    }

    std::vector<Entry> entries;
    u64 next_order{};
};

class SceneStart {
public:
    static constexpr u64 HISTORY = 30;
    static constexpr u32 MIN_DRAWS = 100;
    static constexpr size_t FIRST_BATCH = 16;
    static constexpr size_t NEXT_BATCH = 4;
    static constexpr std::chrono::nanoseconds LONGEST_LOADING{std::chrono::seconds{8}};
    static constexpr std::chrono::nanoseconds LONGEST_PLAY{std::chrono::milliseconds{100}};

    void NoteDraws(u32 draws, u64 frame) {
        Entry& entry = history[frame % HISTORY];
        if (entry.frame != frame) {
            entry = {frame, 0};
        }
        entry.draws += draws;
    }

    [[nodiscard]] bool Holding(u64 frame) const {
        return last_batch != 0 && frame >= last_batch && frame - last_batch <= HISTORY;
    }

    [[nodiscard]] bool MayHold(u32 draws, u64 frame) const {
        return Holding(frame) || (draws >= MIN_DRAWS && !Established(draws, frame));
    }

    [[nodiscard]] bool Holds(size_t missing, u64 frame, bool loading) {
        const bool holding = Holding(frame);
        if (missing < (holding ? NEXT_BATCH : FIRST_BATCH)) {
            return false;
        }
        if (!holding) {
            held = {};
            limit = LONGEST_PLAY;
        }
        if (loading) {
            limit = LONGEST_LOADING;
        }
        if (Remaining() == std::chrono::nanoseconds{}) {
            return false;
        }
        last_batch = frame;
        return true;
    }

    void NoteHeld(std::chrono::nanoseconds elapsed) {
        held += elapsed;
    }

    [[nodiscard]] std::chrono::nanoseconds Held() const {
        return held;
    }

    [[nodiscard]] std::chrono::nanoseconds Remaining() const {
        return held < limit ? limit - held : std::chrono::nanoseconds{};
    }

    [[nodiscard]] bool AfterLoading() const {
        return limit == LONGEST_LOADING;
    }

private:
    static constexpr u32 ESTABLISHED_FRAMES = 10;

    struct Entry {
        u64 frame{};
        u32 draws{};
    };

    [[nodiscard]] bool Established(u32 draws, u64 frame) const {
        const auto busy = std::ranges::count_if(history, [&](const Entry& entry) {
            return entry.frame < frame && frame - entry.frame <= HISTORY &&
                   u64{entry.draws} * 2 >= draws;
        });
        return busy >= ESTABLISHED_FRAMES;
    }

    std::array<Entry, HISTORY> history{};
    u64 last_batch{};
    std::chrono::nanoseconds held{};
    std::chrono::nanoseconds limit{LONGEST_PLAY};
};

enum class SkippedKind : u32 { ShadesDepth, WritesDepth, TestsDepth, NoDepth };

[[nodiscard]] constexpr std::string_view SkippedKindName(SkippedKind kind) {
    switch (kind) {
    case SkippedKind::ShadesDepth:
        return "colour after a depth pass";
    case SkippedKind::WritesDepth:
        return "colour with its own depth";
    case SkippedKind::TestsDepth:
        return "colour over the depth";
    case SkippedKind::NoDepth:
        break;
    }
    return "without depth test";
}

class PipelineBacklog {
public:
    static constexpr u64 QUIET_FRAMES = 5;

    struct Draw {
        SkippedKind kind{};
        u32 width{};
        u32 height{};
        u32 elements{};
    };

    struct Missing {
        u64 pipeline{};
        u64 first{};
        u64 last{};
        u32 draws{};
        Draw largest;

        [[nodiscard]] u64 Frames() const {
            return last - first + 1;
        }
    };

    struct Report {
        u64 first{};
        u64 frames{};
        std::array<u32, 4> draws{};
        std::vector<Missing> longest;
    };

    void Note(u64 pipeline, const Draw& draw, u64 frame) {
        first = missing.empty() ? frame : first;
        last = frame;
        ++draws[static_cast<size_t>(draw.kind)];
        Missing& entry = missing.try_emplace(pipeline, Missing{pipeline, frame, frame, 0, draw})
                             .first->second;
        entry.last = frame;
        ++entry.draws;
        if (Size(draw) > Size(entry.largest)) {
            entry.largest = draw;
        }
    }

    [[nodiscard]] std::optional<Report> Finish(u64 frame) {
        if (missing.empty() || frame <= last + QUIET_FRAMES) {
            return std::nullopt;
        }
        Report report{first, last - first + 1, draws, {}};
        for (const auto& [pipeline, entry] : missing) {
            report.longest.push_back(entry);
        }
        std::ranges::sort(report.longest, [](const Missing& a, const Missing& b) {
            return a.Frames() != b.Frames() ? a.Frames() > b.Frames()
                                            : Size(a.largest) > Size(b.largest);
        });
        missing.clear();
        draws = {};
        return report;
    }

private:
    [[nodiscard]] static u64 Size(const Draw& draw) {
        return PipelineUrgency(draw.width, draw.height, draw.elements);
    }

    std::unordered_map<u64, Missing> missing;
    std::array<u32, 4> draws{};
    u64 first{};
    u64 last{};
};

}
