// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <optional>
#include <boost/algorithm/string/replace.hpp>

#include <fmt/format.h>
#include "common/scm_rev.h"
#include "net.h"

#include "common/logging.h"

#include "common/httplib.h"

#ifdef YUZU_BUNDLED_OPENSSL
#include <openssl/cert.h>
#endif

namespace Common::Net {

std::optional<std::string> ParseSha256Digest(std::string_view digest) {
    constexpr std::string_view prefix = "sha256:";
    if (!digest.starts_with(prefix) || digest.size() != prefix.size() + 64) {
        return std::nullopt;
    }
    std::string hex;
    hex.reserve(64);
    for (const char c : digest.substr(prefix.size())) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) {
            return std::nullopt;
        }
        hex.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return hex;
}

LinuxPackage CurrentLinuxPackage() {
#ifdef __linux__
    const char* appimage = std::getenv("APPIMAGE");
    return appimage && *appimage ? LinuxPackage::AppImage : LinuxPackage::Archive;
#else
    return LinuxPackage::Any;
#endif
}

std::vector<Asset> Release::GetPlatformAssets() const {
    return GetPlatformAssets(Common::g_build_release_platform, CurrentLinuxPackage());
}

std::vector<Asset> Release::GetPlatformAssets(std::string_view platform,
                                              LinuxPackage package) const {
    const bool pgo = platform.ends_with("-pgo");
    if (pgo) {
        platform.remove_suffix(4);
    }

    std::vector<std::string_view> extensions;
    if (platform == "linux-x86_64" || platform == "linux-aarch64") {
        if (package != LinuxPackage::Archive) {
            extensions.push_back(".AppImage");
        }
        if (package != LinuxPackage::AppImage) {
            extensions.push_back(".tar.gz");
        }
    } else if (platform == "windows-x86_64" || (platform == "macos-arm64" && !pgo)) {
        extensions = {".zip"};
    } else {
        return {};
    }

    const std::string host_url = "https://github.com";
    const auto path = fmt::format("/{}/releases/download/{}/", Common::g_build_auto_update_repo, tag);
    for (const std::string_view variant : pgo ? std::vector<std::string_view>{"-pgo", ""}
                                              : std::vector<std::string_view>{""}) {
        for (const auto extension : extensions) {
            const auto filename = fmt::format("lichii-{}{}{}", platform, variant, extension);
            const auto url = host_url + path + filename;
            if (std::ranges::find(assets, url) == assets.end()) {
                continue;
            }
            Asset asset{.name = variant.empty() ? "Standard" : "PGO",
                        .url = host_url,
                        .path = path + filename,
                        .filename = filename};
            if (const auto info = asset_info.find(url); info != asset_info.end()) {
                asset.sha256 = info->second.sha256;
                asset.size = info->second.size;
            }
            return {std::move(asset)};
        }
    }
    return {};
}

static inline u64 ParseIsoTimestamp(const std::string& iso) {
    if (iso.empty())
        return 0;

    std::string buf = iso;
    if (buf.back() == 'Z')
        buf.pop_back();

    std::tm tm{};
    std::istringstream ss(buf);
    ss >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
    if (ss.fail())
        return 0;

#ifdef _WIN32
    return static_cast<u64>(_mkgmtime(&tm));
#else
    return static_cast<u64>(timegm(&tm));
#endif
}

std::optional<Release> Release::FromJson(const nlohmann::json& json, const std::string& host,
                                         const std::string& repo) {
    Release rel;
    if (!json.is_object())
        return std::nullopt;
    if (json.contains("draft")) {
        if (!json["draft"].is_boolean() || json["draft"].get<bool>())
            return std::nullopt;
    }

    if (!json.contains("tag_name") || !json["tag_name"].is_string())
        return std::nullopt;
    rel.tag = json["tag_name"].get<std::string>();
    if (rel.tag.empty())
        return std::nullopt;

    rel.title = json.contains("name") && json["name"].is_string()
                    ? json["name"].get<std::string>() : rel.tag;
    rel.id = json.contains("id") && json["id"].is_number_unsigned()
                 ? json["id"].get<u64>()
                 : std::hash<std::string>{}(rel.title);

    rel.published = ParseIsoTimestamp(json.contains("published_at") && json["published_at"].is_string()
                                          ? json["published_at"].get<std::string>()
                                          : std::string{});
    if (json.contains("prerelease")) {
        if (!json["prerelease"].is_boolean())
            return std::nullopt;
        rel.prerelease = json["prerelease"].get<bool>();
    } else {
        rel.prerelease = false;
    }

    auto body = json.contains("body") && json["body"].is_string()
                    ? json["body"].get<std::string>() : rel.title;
    boost::replace_all(body, "\\r", "");
    boost::replace_all(body, "\\n", "\n");
    rel.body = body;

    rel.host = host;

    const auto release_base =
        fmt::format("{}/{}/releases", Common::g_build_auto_update_website, repo);
    const auto fallback_html = fmt::format("{}/tag/{}", release_base, rel.tag);
    if (json.contains("html_url")) {
        rel.html_url = json["html_url"].is_string() ? json["html_url"].get<std::string>() : std::string{};
    } else {
        rel.html_url = fallback_html;
    }

    rel.base_download_url = fmt::format("/{}/releases/download/{}", repo, rel.tag);
    const auto assets = json.contains("assets") ? json["assets"] : nlohmann::json::array();
    if (!assets.is_array()) {
        return std::nullopt;
    }
    for (const auto& asset : assets) {
        if (!asset.is_object()) {
            continue;
        }
        const auto url = asset.contains("browser_download_url") &&
                                 asset["browser_download_url"].is_string()
                             ? asset["browser_download_url"].get<std::string>()
                             : std::string{};
        rel.assets.emplace_back(url);

        AssetInfo info;
        if (asset.contains("size") && asset["size"].is_number_unsigned()) {
            info.size = asset["size"].get<u64>();
        }
        if (asset.contains("digest") && asset["digest"].is_string()) {
            info.sha256 = ParseSha256Digest(asset["digest"].get<std::string>()).value_or("");
        }
        rel.asset_info.emplace(url, std::move(info));
    }

    return rel;
}

std::optional<Release> Release::FromJson(const std::string_view& json, const std::string& host,
                                         const std::string& repo) {
    try {
        return FromJson(nlohmann::json::parse(json), host, repo);
    } catch (std::exception& e) {
        LOG_WARNING(Common, "Failed to parse JSON: {}", e.what());
    }

    return {};
}

std::vector<Release> Release::ListFromJson(const nlohmann::json& json, const std::string& host,
                                           const std::string& repo) {
    if (!json.is_array())
        return {};

    std::vector<Release> releases;
    for (const auto& obj : json) {
        auto rel = Release::FromJson(obj, host, repo);
        if (rel)
            releases.emplace_back(rel.value());
    }
    return releases;
}

std::optional<std::vector<Release>> Release::TryListFromJson(std::string_view json,
                                                             const std::string& host,
                                                             const std::string& repo) {
    if (json.empty()) {
        return std::nullopt;
    }
    try {
        const auto parsed = nlohmann::json::parse(json);
        if (!parsed.is_array()) {
            return std::nullopt;
        }
        return ListFromJson(parsed, host, repo);
    } catch (std::exception& e) {
        LOG_WARNING(Common, "Failed to parse JSON: {}", e.what());
    }

    return std::nullopt;
}

std::vector<Release> Release::ListFromJson(const std::string_view& json, const std::string& host,
                                           const std::string& repo) {
    return TryListFromJson(json, host, repo).value_or(std::vector<Release>{});
}

RequestResult Fetch(const std::string& url, const std::string& path) {
    try {
        constexpr std::size_t timeout_seconds = 5;

        std::unique_ptr<httplib::Client> client = std::make_unique<httplib::Client>(url);
        client->set_connection_timeout(timeout_seconds);
        client->set_read_timeout(timeout_seconds);
        client->set_write_timeout(timeout_seconds);

#ifdef YUZU_BUNDLED_OPENSSL
        client->load_ca_cert_store(kCert, sizeof(kCert));
#endif

        if (client == nullptr) {
            LOG_ERROR(Common, "Invalid URL {}{}", url, path);
            return {};
        }

        httplib::Request request{
            .method = "GET",
            .path = path,
            .headers = {{"Accept", "application/vnd.github+json"}, {"User-Agent", "Headchii"}},
        };

        client->set_follow_location(true);
        httplib::Result result = client->send(request);

        if (!result) {
            LOG_ERROR(Common, "GET to {}{} returned null", url, path);
            return {};
        }

        const auto& response = result.value();
        if (response.status >= 400) {
            LOG_ERROR(Common, "GET to {}{} returned error status code: {}", url, path,
                      response.status);
            return {.status = response.status};
        }
        if (!response.has_header("content-type")) {
            LOG_ERROR(Common, "GET to {}{} returned no content", url, path);
            return {.status = response.status};
        }

        return {.body = response.body, .status = response.status};
    } catch (std::exception& e) {
        LOG_ERROR(Common, "GET to {}{} failed during update check: {}", url, path, e.what());
        return {};
    }
}

std::optional<std::string> MakeRequest(const std::string& url, const std::string& path) {
    return Fetch(url, path).body;
}

ReleaseList GetReleases() {
    if constexpr (UpdateRepository.empty()) {
        return {.ok = true};
    } else {
        const auto path = fmt::format("/repos/{}/releases?per_page=100", UpdateRepository);
        const auto response = Fetch("https://api.github.com", path);
        if (!response.body) {
            LOG_WARNING(Common, "Failed to get Headchii releases");
            return {.status = response.status};
        }
        auto releases = Release::TryListFromJson(std::string_view{*response.body},
                                                 "https://api.github.com",
                                                 std::string{UpdateRepository});
        if (!releases) {
            LOG_WARNING(Common, "Failed to parse Headchii releases");
            return {.status = response.status};
        }
        return {.releases = std::move(*releases),
                .ok = true,
                .status = response.status};
    }
}

std::optional<std::string> GetReleasesBody() {
    if constexpr (UpdateRepository.empty()) {
        return std::nullopt;
    } else {
        return MakeRequest("https://api.github.com",
                           fmt::format("/repos/{}/releases?per_page=100", UpdateRepository));
    }
}

} // namespace Common::Net
