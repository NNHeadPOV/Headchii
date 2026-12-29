// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string_view>

#include <fmt/format.h>

#include "qt_common/discord/ipc/discord_ipc.h"

namespace DiscordRPC {

inline constexpr char ApplicationId[] = "1568962546197602435";
inline constexpr char LogoUrl[] =
    "https://raw.githubusercontent.com/zortos293/Lichii/nx2/dist/lichii.png";

inline Ipc::Activity GameActivity(std::string_view title, std::string_view version,
                                  std::string_view cover_url, std::int64_t start,
                                  std::string_view emulator) {
    Ipc::Activity activity;
    activity.state = title;
    activity.details = version.empty() ? fmt::format("Currently in game | {}", emulator)
                                       : fmt::format("Version {} | {}", version, emulator);
    if (cover_url.empty()) {
        activity.large_image = LogoUrl;
        activity.large_text = emulator;
    } else {
        activity.large_image = cover_url;
        activity.large_text = title;
        activity.small_image = LogoUrl;
        activity.small_text = emulator;
    }
    activity.start_timestamp = start;
    activity.status_display_type = Ipc::StatusDisplayType::State;
    return activity;
}

inline Ipc::Activity IdleActivity(std::int64_t start, std::string_view emulator) {
    Ipc::Activity activity;
    activity.details = fmt::format("Currently not in game | {}", emulator);
    activity.large_image = LogoUrl;
    activity.large_text = "Lichii is an emulator for the Nintendo Switch";
    activity.start_timestamp = start;
    return activity;
}

} // namespace DiscordRPC
