// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/headchi_card_class.h"

/// Performance profiles: the switches that suit a card's memory, in two text files next to the
/// executable (profiles/16gb-or-more.txt and profiles/under-16gb.txt, NAME=VALUE lines). main.cpp
/// applies one of them over the built-in switches and under both nx2_switches.txt files and the
/// environment. What a profile holds is only in its file; here is only what it may hold. No Qt and
/// no emulator code but one constant in this header, so the tests reach all of it.
namespace PerformanceProfile {

/// The box in the graphics settings, saved as [UI] performance_profile in qt-config.ini. 1 is the
/// profile for the larger cards and 2 the one for the smaller, wherever the line between them is.
enum class Choice : std::uint32_t { Automatic = 0, From16Gb = 1, Under16Gb = 2 };

enum class Profile { None, From16Gb, Under16Gb };

/// The profile's name in the log and its file's name without ".txt".
[[nodiscard]] constexpr std::string_view Name(Profile profile) noexcept {
    switch (profile) {
    case Profile::From16Gb:
        return "16gb-or-more";
    case Profile::Under16Gb:
        return "under-16gb";
    case Profile::None:
        break;
    }
    return "none";
}

/// A switch a profile file may set, and the whole numbers it takes. Only switches that keep the
/// picture and are safe for every player belong here: test and diagnostic ones do not, and one that
/// costs card memory has its own row in the settings (util/memory_options.h).
struct AllowedSwitch {
    std::string_view name;
    std::uint32_t least;
    std::uint32_t most;
    /// Read when the program starts, before the card is known: Automatic can only set it when both
    /// files give it the same value.
    bool at_start;
};

inline constexpr std::array AllowedSwitches{
    AllowedSwitch{"EDEN_NX2_WARM_VIEW", 0, 1, true},
    AllowedSwitch{"HEADCHI_COPY_SHARE", 0, 8, false},
    AllowedSwitch{"HEADCHI_LIST_AHEAD", 0, 2, false},
    AllowedSwitch{"HEADCHI_LIST_AHEAD_KNOWN", 0, 2, false},
    AllowedSwitch{"HEADCHI_LIST_AHEAD_CUT", 0, 1, false},
    AllowedSwitch{"HEADCHI_FLOAT_ATOMICS", 0, 1, false},
    AllowedSwitch{"HEADCHI_VIEW_ONCE", 0, 2, false},
};

[[nodiscard]] constexpr const AllowedSwitch* FindAllowed(std::string_view name) noexcept {
    for (const AllowedSwitch& allowed : AllowedSwitches) {
        if (allowed.name == name) {
            return &allowed;
        }
    }
    return nullptr;
}

using Switches = std::map<std::string, std::string>;

struct Contents {
    Switches switches;
    std::vector<std::string> notes; ///< What was left out and why, for the log
};

/// A file larger than this is not a profile.
inline constexpr std::size_t MaxFileBytes = 64 * 1024;

namespace Detail {

[[nodiscard]] constexpr std::string_view Trim(std::string_view text) noexcept {
    constexpr std::string_view blank = " \t\r";
    const auto first = text.find_first_not_of(blank);
    if (first == std::string_view::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(blank) - first + 1);
}

/// A piece of a player's file as it may stand in a log line.
[[nodiscard]] inline std::string Quoted(std::string_view text) {
    constexpr std::size_t most = 60;
    std::string out{"\""};
    for (const char c : text.substr(0, most)) {
        out += c >= ' ' && c <= '~' ? c : '?';
    }
    return out + (text.size() > most ? "...\"" : "\"");
}

/// Digits only, at most nine of them: no sign, no hexadecimal, nothing after the number.
[[nodiscard]] constexpr std::optional<std::uint32_t> ParseWhole(std::string_view text) noexcept {
    if (text.empty() || text.size() > 9) {
        return std::nullopt;
    }
    std::uint32_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<std::uint32_t>(c - '0');
    }
    return value;
}

} // namespace Detail

/// Reads a profile file's text. A line that is not usable is left out with a note and never spoils
/// the others; the last line of a name counts, as in nx2_switches.txt.
[[nodiscard]] inline Contents Parse(std::string_view text) {
    using Detail::Quoted;
    Contents result;
    if (text.starts_with("\xEF\xBB\xBF")) {
        text.remove_prefix(3);
    }
    if (text.size() > MaxFileBytes || text.find('\0') != std::string_view::npos) {
        result.notes.emplace_back("the file is not plain text, nothing in it is used");
        return result;
    }
    while (!text.empty()) {
        const auto end = text.find('\n');
        const std::string_view line = Detail::Trim(text.substr(0, end));
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (line.empty() || line.front() == '#') {
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string_view::npos) {
            result.notes.push_back(Quoted(line) + " is not NAME=VALUE, ignored");
            continue;
        }
        const std::string_view name = Detail::Trim(line.substr(0, eq));
        const std::string_view value = Detail::Trim(line.substr(eq + 1));
        const AllowedSwitch* const allowed = FindAllowed(name);
        if (allowed == nullptr) {
            result.notes.push_back(Quoted(name) + " may not be set by a profile, ignored");
            continue;
        }
        const auto number = Detail::ParseWhole(value);
        if (!number || *number < allowed->least || *number > allowed->most) {
            result.notes.push_back(std::string{name} + ": " + Quoted(value) +
                                   " is not a whole number from " + std::to_string(allowed->least) +
                                   " to " + std::to_string(allowed->most) + ", ignored");
            continue;
        }
        result.switches.insert_or_assign(std::string{name}, std::to_string(*number));
    }
    if (result.switches.empty()) {
        result.notes.emplace_back("the file sets nothing");
    }
    return result;
}

/// A saved value from qt-config.ini's text, as the settings write it: section "UI", the key and its
/// "\default" twin. The settings count the value only when that twin says false; empty otherwise.
[[nodiscard]] constexpr std::string_view ReadUiValue(std::string_view ini,
                                                     std::string_view wanted) noexcept {
    bool in_ui = false;
    bool is_default = true;
    std::string_view value;
    while (!ini.empty()) {
        const auto end = ini.find('\n');
        const std::string_view line = Detail::Trim(ini.substr(0, end));
        ini = end == std::string_view::npos ? std::string_view{} : ini.substr(end + 1);
        if (line.starts_with('[')) {
            in_ui = line == "[UI]";
            continue;
        }
        const auto eq = line.find('=');
        if (!in_ui || eq == std::string_view::npos) {
            continue;
        }
        const std::string_view key = Detail::Trim(line.substr(0, eq));
        const std::string_view text = Detail::Trim(line.substr(eq + 1));
        if (key == wanted) {
            value = text;
        } else if (key.starts_with(wanted) && key.substr(wanted.size()) == "\\default") {
            is_default = text != "false" && text != "0";
        }
    }
    return is_default ? std::string_view{} : value;
}

/// The saved choice of the profile box.
[[nodiscard]] constexpr Choice ReadChoice(std::string_view ini) noexcept {
    const auto value = Detail::ParseWhole(ReadUiValue(ini, "performance_profile"));
    if (!value || *value > static_cast<std::uint32_t>(Choice::Under16Gb)) {
        return Choice::Automatic;
    }
    return static_cast<Choice>(*value);
}

/// HEADCHI_PROFILE, for tests: "0" or "off" = no profile, a profile's name = that one. Unset or
/// anything else = the box decides.
[[nodiscard]] constexpr std::optional<Profile> ParseForced(std::string_view value) noexcept {
    if (value == "0" || value == "off") {
        return Profile::None;
    }
    for (const Profile profile : {Profile::From16Gb, Profile::Under16Gb}) {
        if (value == Name(profile)) {
            return profile;
        }
    }
    // The names before 16 GB cards moved to the upper profile.
    if (value == "over-16gb") {
        return Profile::From16Gb;
    }
    if (value == "16gb-or-less") {
        return Profile::Under16Gb;
    }
    return std::nullopt;
}

/// The memory a card counts with. `memory`: its largest own heap in bytes, 0 = unknown. `separate`:
/// a card with memory of its own, not graphics that share the PC's (those count as 0). `limit_mib`:
/// EDEN_NX2_VRAM_LIMIT_MIB, which makes the renderer treat the card as a smaller one (0 = unset).
[[nodiscard]] constexpr std::uint64_t CountedMemory(bool separate, std::uint64_t memory,
                                                    std::uint64_t limit_mib) noexcept {
    if (!separate) {
        return 0;
    }
    return limit_mib != 0 && limit_mib < (memory >> 20) ? limit_mib << 20 : memory;
}

/// The profile for the card games run on.
[[nodiscard]] constexpr Profile ForCard(bool separate, std::uint64_t memory,
                                        std::uint64_t limit_mib = 0) noexcept {
    return Common::CardClass::Is16GbOrMore(CountedMemory(separate, memory, limit_mib))
               ? Profile::From16Gb
               : Profile::Under16Gb;
}

/// The lines both files agree on: Automatic uses these from the start, whichever card it is.
[[nodiscard]] inline Switches Shared(const Switches& a, const Switches& b) {
    Switches both;
    std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::inserter(both, both.end()));
    return both;
}

/// Where a switch's value came from. The order is main.cpp's list of source names.
enum Source : int {
    FromEnvironment = 0,
    FromUserFile = 1,
    FromExeFile = 2,
    FromBuiltIn = 3,
    FromProfilingMode = 4,
    FromProfile = 5,
    FromOption = 6, ///< A row of its own in the graphics settings (util/memory_options.h)
};

/// Every switch this launch runs with. `environment` holds the names that were set before the
/// program started; they win over `values`.
struct Table {
    Switches environment;
    Switches values;
    std::map<std::string, int> origin; ///< A Source for each name in `values`
};

/// Puts a profile's switches into the table where nothing stronger than a built-in value stands,
/// and returns those it put there. `at_start`: the program is starting. Later only the switches
/// that are read when a game starts can still change; the others get a note. `source`: FromProfile,
/// or FromOption for a row of the settings, which wins over a profile too.
inline Switches Apply(Table& table, const Switches& profile, bool at_start,
                      std::vector<std::string>& notes, Source source = FromProfile) {
    Switches applied;
    for (const auto& [name, value] : profile) {
        const auto origin = table.origin.find(name);
        const bool taken = origin != table.origin.end() && origin->second != FromBuiltIn &&
                           origin->second != FromProfile && origin->second != source;
        if (taken || table.environment.contains(name)) {
            continue;
        }
        if (origin != table.origin.end() &&
            (origin->second == source || origin->second == FromProfile) &&
            table.values[name] == value) {
            continue; // in use since the start (Shared), or a row wants what the profile sets
        }
        if (const AllowedSwitch* const allowed = FindAllowed(name);
            !at_start && allowed != nullptr && allowed->at_start) {
            notes.push_back(name + " is read at the start and differs between the two files: it "
                                   "needs a profile picked in the graphics settings");
            continue;
        }
        table.values.insert_or_assign(name, value);
        table.origin.insert_or_assign(name, source);
        applied.emplace(name, value);
    }
    return applied;
}

/// How many of a profile's `listed` switches are in use and which, for the log:
/// "2 of its 3 switches used: A=1, B=2". The others were set in a place that wins over it.
[[nodiscard]] inline std::string UsedText(const Table& table, std::size_t listed) {
    std::size_t used = 0;
    std::string names;
    for (const auto& [name, value] : table.values) {
        const auto origin = table.origin.find(name);
        if (origin == table.origin.end() || origin->second != FromProfile) {
            continue;
        }
        names += (used == 0 ? ": " : ", ") + name + '=' + value;
        ++used;
    }
    return std::to_string(used) + " of its " + std::to_string(listed) + " switches used" + names;
}

} // namespace PerformanceProfile
