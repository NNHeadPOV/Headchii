// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "yuzu/util/performance_profile.h"

/// The two speed settings that cost card memory. Each has its own row under the performance profile
/// in the graphics settings, because they do not suit every card. main.cpp puts their switches over
/// the built-in ones and the profile's, and under both nx2_switches.txt files and the environment.
/// No Qt and no emulator code in this header, so the tests reach all of it.
namespace MemoryOptions {

using PerformanceProfile::Switches;

enum class Option { TexturesAhead, KeepBuffers };

/// "Keep freed buffers", saved as [UI] keep_freed_buffers. Automatic goes by the card's memory.
enum class Keep : std::uint32_t { Automatic = 0, On = 1, Off = 2 };

/// The rows as saved. "Make textures ahead while loading" is [UI] textures_ahead.
struct Saved {
    bool textures_ahead{};
    Keep keep_buffers{};
};

[[nodiscard]] constexpr Saved ReadSaved(std::string_view ini) noexcept {
    using PerformanceProfile::ReadUiValue;
    const std::string_view textures = ReadUiValue(ini, "textures_ahead");
    const auto keep =
        PerformanceProfile::Detail::ParseWhole(ReadUiValue(ini, "keep_freed_buffers"));
    return {.textures_ahead = textures == "true" || textures == "1",
            .keep_buffers = keep && *keep <= static_cast<std::uint32_t>(Keep::Off)
                                ? static_cast<Keep>(*keep)
                                : Keep::Automatic};
}

/// Whether Automatic keeps freed buffers on this card: on the cards that get the profile for 16 GB
/// or more. The arguments are PerformanceProfile::ForCard's.
[[nodiscard]] constexpr bool KeepsOnCard(bool separate, std::uint64_t memory,
                                         std::uint64_t limit_mib = 0) noexcept {
    using namespace PerformanceProfile;
    return ForCard(separate, memory, limit_mib) == Profile::From16Gb;
}

/// What a row that is on sets. HEADCHI_VIEW_ONCE takes no card memory: without it the many textures
/// held cost Castle Town 5 fps. Both profile files set it too; the row does for a profile file that
/// is missing or was changed. With the usual texture ceiling of 7680 MiB the textures made ahead
/// would be deleted again soon after their first use, so it follows the card's memory ("auto").
[[nodiscard]] inline Switches SwitchesOf(Option option) {
    if (option == Option::TexturesAhead) {
        return {{"EDEN_NX2_TC_CEILING_MIB", "auto"},
                {"HEADCHI_TEXTURE_AHEAD", "1500"},
                {"HEADCHI_TEXTURE_AHEAD_NEAR", "6144"},
                {"HEADCHI_VIEW_ONCE", "2"}};
    }
    return {{"HEADCHI_BUFFER_GC_RETAIN", "1536"}};
}

/// Switches a row sets to go with its own ones, and which mean something without it too.
[[nodiscard]] constexpr bool GoesWith(std::string_view name) noexcept {
    return name == "HEADCHI_VIEW_ONCE" || name == "EDEN_NX2_TC_CEILING_MIB";
}

/// A switch set in a place that wins over the settings.
struct Override {
    std::string name;
    std::string value;
    int source{};     ///< PerformanceProfile::Source
    bool goes_with{}; ///< GoesWith: it wins over the row only while the row is on
};

/// Where this switch is set in a place that wins over the settings, if it is.
[[nodiscard]] inline std::optional<Override> FindOverride(const PerformanceProfile::Table& table,
                                                          std::string_view name) {
    const std::string key{name};
    if (const auto it = table.environment.find(key); it != table.environment.end()) {
        return Override{key, it->second, PerformanceProfile::FromEnvironment, GoesWith(name)};
    }
    const auto origin = table.origin.find(key);
    const auto value = table.values.find(key);
    if (origin == table.origin.end() || value == table.values.end()) {
        return std::nullopt;
    }
    switch (origin->second) {
    case PerformanceProfile::FromUserFile:
    case PerformanceProfile::FromExeFile:
    case PerformanceProfile::FromProfilingMode:
        return Override{key, value->second, origin->second, GoesWith(name)};
    default:
        return std::nullopt;
    }
}

/// Every switch that wins over this row. One that only goes with the row's own counts when its value
/// is not the row's.
[[nodiscard]] inline std::vector<Override> FindOverrides(const PerformanceProfile::Table& table,
                                                         Option option) {
    std::vector<Override> all;
    for (const auto& [name, value] : SwitchesOf(option)) {
        auto found = FindOverride(table, name);
        if (found && (!found->goes_with || found->value != value)) {
            all.push_back(std::move(*found));
        }
    }
    return all;
}

/// Every switch set to something other than what the performance profile sets, in a place that wins
/// over it.
[[nodiscard]] inline std::vector<Override> FindProfileOverrides(
    const PerformanceProfile::Table& table, const Switches& profile) {
    std::vector<Override> all;
    for (const auto& [name, value] : profile) {
        auto found = FindOverride(table, name);
        if (found && found->value != value) {
            all.push_back(std::move(*found));
        }
    }
    return all;
}

} // namespace MemoryOptions
