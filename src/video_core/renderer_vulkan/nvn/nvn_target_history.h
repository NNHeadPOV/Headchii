// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Vulkan::Nvn {

struct TargetHistory {
    u64 last_drawn_frame{};
    u32 drawn_frames{};
    u64 cleared_frame{};
};

enum class TargetUse {
    Repeated,
    New,
};

inline constexpr u32 CLEARED_FRAMES = 4;
inline constexpr u32 SOON_CLEARED_FRAMES = 2;

[[nodiscard]] constexpr u32 ClearedFramesNeeded(u32 width, u32 height, bool keeps_pictures) {
    return keeps_pictures || width <= height ? CLEARED_FRAMES : SOON_CLEARED_FRAMES;
}

[[nodiscard]] constexpr TargetUse RedrawnUse(const TargetHistory& target, u64 frame,
                                             u32 cleared_frames = CLEARED_FRAMES) {
    if (target.last_drawn_frame == 0 || frame < target.last_drawn_frame ||
        frame - target.last_drawn_frame > 4) {
        return TargetUse::New;
    }
    const u32 needed = target.cleared_frame == frame ? cleared_frames : 8;
    return target.drawn_frames >= needed ? TargetUse::Repeated : TargetUse::New;
}

[[nodiscard]] constexpr bool IsRedrawnView(u32 width, u32 height, u32 drawn_frames) {
    return drawn_frames >= 8 && width > height;
}

class KeptPictures {
public:
    void NoteKept(u32 width, u32 height) {
        if (!Keeps(width, height)) {
            kept.push_back({width, height});
        }
    }

    [[nodiscard]] bool Keeps(u32 width, u32 height) const {
        return std::ranges::find(kept, std::pair{width, height}) != kept.end();
    }

private:
    std::vector<std::pair<u32, u32>> kept;
};

enum class AfterSkip {
    Undecided,
    Redrawn,
    Kept,
    Unused,
};

[[nodiscard]] constexpr AfterSkip UseAfterSkip(u64 skipped_frame, u64 last_drawn_frame,
                                               u64 last_used_frame, u64 frame) {
    constexpr u64 FRAMES_BETWEEN_DRAWS = 4;
    constexpr u64 FRAMES_REMEMBERED = 60;
    if (last_drawn_frame > skipped_frame) {
        return AfterSkip::Redrawn;
    }
    if (last_used_frame > skipped_frame + FRAMES_BETWEEN_DRAWS) {
        return AfterSkip::Kept;
    }
    return frame > skipped_frame + FRAMES_REMEMBERED ? AfterSkip::Unused : AfterSkip::Undecided;
}

[[nodiscard]] constexpr const char* TargetUseName(TargetUse use) {
    switch (use) {
    case TargetUse::Repeated:
        return "redrawn every frame";
    case TargetUse::New:
        return "not drawn for enough frames in a row";
    }
    return "";
}

}
