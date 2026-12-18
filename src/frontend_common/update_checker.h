// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <compare>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include "common/net/net.h"

namespace UpdateChecker {

enum class Failure {
    None,
    // GitHub refused the request because of rate limiting.
    RateLimited,
    // GitHub answered with an HTTP error.
    Http,
    // No usable answer arrived, for example when offline.
    Network,
    // The response body was not a valid JSON release list.
    Parse,
    NoSource,
};

struct CheckResult {
    std::optional<Common::Net::Release> update;
    Failure failure{Failure::None};
    int status{};
};

// Classify a failed release request by its HTTP status, or 0 when no response arrived.
Failure ClassifyFailure(int status);

CheckResult Check();
std::optional<Common::Net::Release> GetUpdate();
std::optional<Common::Net::Release> SelectUpdate(
    std::span<const Common::Net::Release> releases, std::string_view build_tag,
    std::string_view platform, Common::Net::LinuxPackage package = Common::Net::LinuxPackage::Any);

// Headchii release versions are numeric major[.minor]: 1 == 1.0 < 1.1 < 1.10 < 2 == 2.0.
struct Version {
    u32 major{};
    u32 minor{};

    auto operator<=>(const Version&) const = default;
    std::string ToString() const;
};

// Parses numeric "major" or "major.minor" (rejects extra dots, suffixes, leading zeros, 0 / 0.0).
std::optional<Version> ParseHeadchiiVersion(std::string_view text);

// Parses only Headchii tags of the form "headchii-v<major>[.<minor>]".
std::optional<Version> ParseHeadchiiTag(std::string_view tag);

// Returns the display version string (e.g. "v1.1", "v2") for a valid Headchii tag.
std::optional<std::string> FormatReleaseVersion(std::string_view tag);

// Parses a build version string such as "v1", "v1.0", "Headchii v1", or "Fritchii v1".
std::optional<Version> ParseBuildVersion(std::string_view build_version);

// The version of the running build, read from Common::g_build_version (dist/frizti_version.txt).
std::optional<Version> RunningVersion();

// Strictly validates that `url` points to a release page on GitHub under `repo`:
// must begin with "https://github.com/<repo>/releases/" with a clean relative path
// (no whitespace/control characters, userinfo/@, query/fragment, backslashes, or traversal).
[[nodiscard]] bool IsValidReleaseUrl(std::string_view url,
                                     std::string_view repo = Common::Net::UpdateRepository);

// Picks the highest valid non-prerelease Headchii release newer than `current` whose `html_url`
// passes IsValidReleaseUrl.
std::optional<Common::Net::Release> SelectHeadchiiUpdate(
    std::span<const Common::Net::Release> releases, const Version& current,
    std::string_view repo = Common::Net::UpdateRepository);

// End-to-end JSON parse + release selection against `current` and `repo`.
CheckResult CheckFromJson(std::string_view json, const Version& current,
                          std::string_view repo = Common::Net::UpdateRepository);

} // namespace UpdateChecker
