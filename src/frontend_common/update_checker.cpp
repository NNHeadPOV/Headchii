// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <charconv>
#include <fmt/format.h>
#include "common/logging.h"
#include "common/scm_rev.h"
#include "frontend_common/update_checker.h"

namespace UpdateChecker {

namespace {

constexpr std::string_view TagPrefix = "headchii-v";

std::optional<u64> ParseBuildNumber(std::string_view tag) {
    constexpr std::string_view prefix = "build-";
    if (!tag.starts_with(prefix)) {
        return std::nullopt;
    }
    tag.remove_prefix(prefix.size());
    u64 number{};
    const auto [end, error] = std::from_chars(tag.data(), tag.data() + tag.size(), number);
    if (error != std::errc{} || end != tag.data() + tag.size() || number == 0) {
        return std::nullopt;
    }
    return number;
}

std::optional<u32> ParseNumber(std::string_view text) {
    if (text.empty() || (text.size() > 1 && text.front() == '0') ||
        !std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; })) {
        return std::nullopt;
    }
    u32 number{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
    if (error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return number;
}

bool AsciiEqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        const unsigned char la =
            (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + ('a' - 'A')) : ca;
        const unsigned char lb =
            (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + ('a' - 'A')) : cb;
        if (la != lb) {
            return false;
        }
    }
    return true;
}

} // namespace

Failure ClassifyFailure(int status) {
    if (status == 403 || status == 429) {
        return Failure::RateLimited;
    }
    return status >= 400 ? Failure::Http : Failure::Network;
}

std::optional<Common::Net::Release> SelectUpdate(std::span<const Common::Net::Release> releases,
                                                 std::string_view build_tag,
                                                 std::string_view platform,
                                                 Common::Net::LinuxPackage package) {
    auto newest = ParseBuildNumber(build_tag);
    if (!newest) {
        return std::nullopt;
    }

    const Common::Net::Release* selected = nullptr;
    for (const auto& release : releases) {
        const auto number = ParseBuildNumber(release.tag);
        if (number && *number > *newest && !release.GetPlatformAssets(platform, package).empty()) {
            newest = number;
            selected = &release;
        }
    }
    return selected ? std::make_optional(*selected) : std::nullopt;
}

std::string Version::ToString() const {
    return fmt::format("{}.{}", major, minor);
}

std::optional<Version> ParseHeadchiiVersion(std::string_view text) {
    const auto dot = text.find('.');
    const auto major = ParseNumber(text.substr(0, dot));
    if (!major) {
        return std::nullopt;
    }
    if (dot == std::string_view::npos) {
        if (*major == 0) {
            return std::nullopt;
        }
        return Version{.major = *major, .minor = 0};
    }
    const auto rest = text.substr(dot + 1);
    if (rest.find('.') != std::string_view::npos) {
        return std::nullopt;
    }
    const auto minor = ParseNumber(rest);
    if (!minor || (*major == 0 && *minor == 0)) {
        return std::nullopt;
    }
    return Version{.major = *major, .minor = *minor};
}

std::optional<Version> ParseHeadchiiTag(std::string_view tag) {
    if (!tag.starts_with(TagPrefix)) {
        return std::nullopt;
    }
    return ParseHeadchiiVersion(tag.substr(TagPrefix.size()));
}

std::optional<std::string> FormatReleaseVersion(std::string_view tag) {
    if (!ParseHeadchiiTag(tag)) {
        return std::nullopt;
    }
    constexpr std::string_view name_prefix = "headchii-";
    return std::string{tag.substr(name_prefix.size())};
}

std::optional<Version> ParseBuildVersion(std::string_view build_version) {
    for (const std::string_view prefix : {"Headchii v", "Fritchii v", "v"}) {
        if (build_version.starts_with(prefix)) {
            return ParseHeadchiiVersion(build_version.substr(prefix.size()));
        }
    }
    return std::nullopt;
}

std::optional<Version> RunningVersion() {
    return ParseBuildVersion(Common::g_build_version);
}

bool IsValidReleaseUrl(std::string_view url, std::string_view repo) {
    constexpr std::string_view scheme_host = "https://github.com/";
    constexpr std::string_view releases_seg = "/releases/";
    if (repo.empty() || url.empty() || !url.starts_with(scheme_host)) {
        return false;
    }
    if (repo.size() > url.size() ||
        url.size() - repo.size() <= scheme_host.size() + releases_seg.size()) {
        return false;
    }
    const std::size_t repo_offset = scheme_host.size();
    if (!AsciiEqualsIgnoreCase(url.substr(repo_offset, repo.size()), repo)) {
        return false;
    }
    const std::size_t releases_offset = repo_offset + repo.size();
    if (url.substr(releases_offset, releases_seg.size()) != releases_seg) {
        return false;
    }
    const std::string_view tail = url.substr(releases_offset + releases_seg.size());
    for (const unsigned char c : tail) {
        if (c <= 0x20 || c >= 0x7f || c == '@' || c == '\\' || c == '?' || c == '#' || c == '%') {
            return false;
        }
    }
    std::size_t pos = 0;
    while (pos <= tail.size()) {
        const auto slash = tail.find('/', pos);
        const std::string_view segment =
            slash == std::string_view::npos ? tail.substr(pos) : tail.substr(pos, slash - pos);
        if (segment.empty() || segment == "." || segment == "..") {
            return false;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }
    return true;
}

std::optional<Common::Net::Release> SelectHeadchiiUpdate(
    std::span<const Common::Net::Release> releases, const Version& current,
    std::string_view repo) {
    const Common::Net::Release* selected = nullptr;
    Version newest = current;
    for (const auto& release : releases) {
        if (release.prerelease) {
            continue;
        }
        const auto version = ParseHeadchiiTag(release.tag);
        if (!version || *version <= newest) {
            continue;
        }
        if (!IsValidReleaseUrl(release.html_url, repo)) {
            continue;
        }
        newest = *version;
        selected = &release;
    }
    return selected ? std::make_optional(*selected) : std::nullopt;
}

CheckResult CheckFromJson(std::string_view json, const Version& current, std::string_view repo) {
    if (repo.empty()) {
        return {.failure = Failure::NoSource};
    }
    const auto releases =
        Common::Net::Release::TryListFromJson(json, "https://api.github.com", std::string{repo});
    if (!releases) {
        return {.failure = Failure::Parse};
    }
    return {.update = SelectHeadchiiUpdate(*releases, current, repo), .failure = Failure::None};
}

CheckResult Check() {
    if constexpr (Common::Net::UpdateRepository.empty()) {
        return {.failure = Failure::NoSource};
    } else {
        const auto running = RunningVersion();
        if (!running) {
            return {};
        }
        const auto list = Common::Net::GetReleases();
        if (!list.ok) {
            const auto failure = list.status == 200 ? Failure::Parse : ClassifyFailure(list.status);
            LOG_WARNING(Frontend, "Update check failed with status {}", list.status);
            return {.failure = failure, .status = list.status};
        }
        auto update = SelectHeadchiiUpdate(list.releases, *running, Common::Net::UpdateRepository);
        if (update) {
            LOG_INFO(Frontend, "Update available: {}", update->tag);
        }
        return {.update = std::move(update), .failure = Failure::None, .status = list.status};
    }
}

std::optional<Common::Net::Release> GetUpdate() {
    return Check().update;
}

} // namespace UpdateChecker
