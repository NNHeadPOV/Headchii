// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <string>
#include <thread>
#include <vector>
#include <fmt/format.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "common/httplib.h"
#include "common/net/net.h"
#include "common/scm_rev.h"
#include "frontend_common/update_checker.h"

namespace {

std::string Repo() {
    return std::string{Common::g_build_auto_update_repo};
}

Common::Net::Release MakeRelease(std::string tag, std::string filename) {
    const std::string repo = Repo();
    const nlohmann::json json{
        {"tag_name", tag},
        {"name", "Headchii " + tag},
        {"prerelease", true},
        {"assets",
         {{{"browser_download_url",
            "https://github.com/" + repo + "/releases/download/" + tag + "/" + filename}}}},
    };
    return Common::Net::Release::FromJson(json, "https://api.github.com", repo).value();
}

} // namespace

TEST_CASE("Lichii updates compare build numbers, not tag strings", "[updater]") {
    const auto releases = std::array{
        MakeRelease("build-9", "lichii-windows-x86_64.zip"),
        MakeRelease("build-100", "lichii-windows-x86_64.zip"),
        MakeRelease("build-99", "lichii-windows-x86_64.zip"),
    };
    const auto update = UpdateChecker::SelectUpdate(releases, "build-70", "windows-x86_64");
    REQUIRE(update);
    CHECK(update->tag == "build-100");
    CHECK_FALSE(UpdateChecker::SelectUpdate(releases, "build-100", "windows-x86_64"));
    CHECK_FALSE(UpdateChecker::SelectUpdate(releases, "build-101", "windows-x86_64"));
    CHECK_FALSE(UpdateChecker::SelectUpdate({}, "build-70", "windows-x86_64"));
}

TEST_CASE("Lichii ignores dev builds and malformed release tags", "[updater]") {
    const std::string tag =
        GENERATE("", "nx2", "v0.2.0", "abc123-nx2", "nx2-build-71", "build-", "build-0", "build--1",
                 "build-+71", "build-71junk", "build- 71", "build-18446744073709551616");
    const auto releases = std::array{MakeRelease("build-71", "lichii-windows-x86_64.zip")};
    CHECK_FALSE(UpdateChecker::SelectUpdate(releases, tag, "windows-x86_64"));
    auto invalid = releases;
    invalid[0].tag = tag;
    invalid[0].assets = {"https://github.com/" + Repo() + "/releases/download/" + tag +
                         "/lichii-windows-x86_64.zip"};
    CHECK_FALSE(UpdateChecker::SelectUpdate(invalid, "build-70", "windows-x86_64"));
}

TEST_CASE("Lichii selects only the matching platform and PGO variant", "[updater]") {
    const std::string platform =
        GENERATE("windows-x86_64", "windows-x86_64-pgo", "linux-x86_64", "linux-x86_64-pgo",
                 "linux-aarch64", "linux-aarch64-pgo", "macos-arm64");
    auto release = MakeRelease("build-71", "unrelated.zip");
    for (const auto name :
         {"windows-x86_64.zip", "windows-x86_64-pgo.zip", "linux-x86_64.tar.gz",
          "linux-x86_64-pgo.tar.gz", "linux-aarch64.tar.gz", "linux-aarch64-pgo.tar.gz",
          "macos-arm64.zip", "linux-x86_64.AppImage", "linux-x86_64-pgo.AppImage",
          "linux-aarch64.AppImage", "linux-aarch64-pgo.AppImage"}) {
        release.assets.push_back(
            "https://github.com/" + Repo() + "/releases/download/build-71/lichii-" +
            std::string{name});
    }
    const auto selected = release.GetPlatformAssets(platform);
    REQUIRE(selected.size() == 1);
    CHECK(selected[0].filename ==
          "lichii-" + platform + (platform.starts_with("linux-") ? ".AppImage" : ".zip"));
    CHECK(selected[0].url == "https://github.com");
    CHECK(selected[0].path ==
          "/" + Repo() + "/releases/download/build-71/" + selected[0].filename);
    CHECK_FALSE(release.GetPlatformAssets("android-arm64").size());
    CHECK_FALSE(release.GetPlatformAssets("").size());
}

TEST_CASE("Lichii skips releases without its asset and falls back to Linux archives", "[updater]") {
    const auto releases = std::array{
        MakeRelease("build-73", "lichii-linux-x86_64.AppImage"),
        MakeRelease("build-71", "lichii-linux-x86_64-pgo.tar.gz"),
        MakeRelease("build-72", "lichii-linux-aarch64-pgo.AppImage"),
    };
    const auto update = UpdateChecker::SelectUpdate(releases, "build-70", "linux-x86_64");
    REQUIRE(update);
    CHECK(update->tag == "build-73");
    CHECK(update->GetPlatformAssets("linux-x86_64")[0].filename == "lichii-linux-x86_64.AppImage");
    CHECK_FALSE(UpdateChecker::SelectUpdate(releases, "build-70", "windows-x86_64"));

    const auto archive = UpdateChecker::SelectUpdate(releases, "build-70", "linux-x86_64-pgo",
                                                     Common::Net::LinuxPackage::Archive);
    REQUIRE(archive);
    CHECK(archive->tag == "build-71");
    CHECK(archive->GetPlatformAssets("linux-x86_64-pgo", Common::Net::LinuxPackage::Archive)[0]
              .filename == "lichii-linux-x86_64-pgo.tar.gz");
}

TEST_CASE("PGO builds fall back to the standard asset, standard builds never get PGO", "[updater]") {
    auto release = MakeRelease("build-71", "lichii-windows-x86_64.zip");
    const auto pgo = release.GetPlatformAssets("windows-x86_64-pgo");
    REQUIRE(pgo.size() == 1);
    CHECK(pgo[0].name == "Standard");
    CHECK(pgo[0].filename == "lichii-windows-x86_64.zip");

    release.assets.push_back(
        "https://github.com/" + Repo() + "/releases/download/build-71/lichii-windows-x86_64-pgo.zip");
    const auto preferred = release.GetPlatformAssets("windows-x86_64-pgo");
    REQUIRE(preferred.size() == 1);
    CHECK(preferred[0].name == "PGO");
    CHECK(preferred[0].filename == "lichii-windows-x86_64-pgo.zip");
    CHECK(release.GetPlatformAssets("windows-x86_64")[0].filename == "lichii-windows-x86_64.zip");

    const auto pgo_only = MakeRelease("build-72", "lichii-windows-x86_64-pgo.zip");
    CHECK(pgo_only.GetPlatformAssets("windows-x86_64").empty());
    CHECK_FALSE(UpdateChecker::SelectUpdate(std::array{pgo_only}, "build-70", "windows-x86_64"));
    CHECK(UpdateChecker::SelectUpdate(std::array{pgo_only}, "build-70", "windows-x86_64-pgo"));
    CHECK(release.GetPlatformAssets("macos-arm64-pgo").empty());
}

TEST_CASE("Linux installs only get the package they were installed from", "[updater]") {
    auto release = MakeRelease("build-71", "lichii-linux-x86_64.AppImage");
    release.assets.push_back(
        "https://github.com/" + Repo() + "/releases/download/build-71/lichii-linux-x86_64.tar.gz");
    CHECK(release.GetPlatformAssets("linux-x86_64", Common::Net::LinuxPackage::AppImage)[0]
              .filename == "lichii-linux-x86_64.AppImage");
    CHECK(release.GetPlatformAssets("linux-x86_64", Common::Net::LinuxPackage::Archive)[0]
              .filename == "lichii-linux-x86_64.tar.gz");

    const auto appimage_only = MakeRelease("build-72", "lichii-linux-x86_64.AppImage");
    CHECK(appimage_only.GetPlatformAssets("linux-x86_64", Common::Net::LinuxPackage::Archive)
              .empty());
}

TEST_CASE("Asset digest and size come from the release JSON", "[updater]") {
    const std::string sha(64, 'A');
    const std::string repo = Repo();
    const nlohmann::json json{
        {"tag_name", "build-71"},
        {"assets",
         {{{"browser_download_url",
            "https://github.com/" + repo + "/releases/download/build-71/"
            "lichii-windows-x86_64.zip"},
           {"size", u64{1234}},
           {"digest", "sha256:" + sha}},
          {{"browser_download_url",
            "https://github.com/" + repo + "/releases/download/build-71/"
            "lichii-linux-x86_64.AppImage"},
           {"size", u64{5}},
           {"digest", "sha256:zz"}},
          {{"browser_download_url",
            "https://github.com/" + repo + "/releases/download/build-71/"
            "lichii-linux-x86_64.tar.gz"},
           {"digest", "md5:abc"}}}},
    };
    const auto release =
        Common::Net::Release::FromJson(json, "https://api.github.com", repo).value();
    const auto windows = release.GetPlatformAssets("windows-x86_64");
    REQUIRE(windows.size() == 1);
    CHECK(windows[0].sha256 == std::string(64, 'a'));
    CHECK(windows[0].size == 1234);
    const auto appimage = release.GetPlatformAssets("linux-x86_64");
    REQUIRE(appimage.size() == 1);
    CHECK(appimage[0].sha256.empty());
    CHECK(appimage[0].size == 5);
    const auto archive =
        release.GetPlatformAssets("linux-x86_64", Common::Net::LinuxPackage::Archive);
    REQUIRE(archive.size() == 1);
    CHECK(archive[0].sha256.empty());
    CHECK(archive[0].size == 0);
}

TEST_CASE("Failed release requests are classified by status", "[updater]") {
    CHECK(UpdateChecker::ClassifyFailure(403) == UpdateChecker::Failure::RateLimited);
    CHECK(UpdateChecker::ClassifyFailure(429) == UpdateChecker::Failure::RateLimited);
    CHECK(UpdateChecker::ClassifyFailure(404) == UpdateChecker::Failure::Http);
    CHECK(UpdateChecker::ClassifyFailure(500) == UpdateChecker::Failure::Http);
    CHECK(UpdateChecker::ClassifyFailure(0) == UpdateChecker::Failure::Network);
    CHECK(UpdateChecker::ClassifyFailure(200) == UpdateChecker::Failure::Network);
}

TEST_CASE("Lichii does not select Eden or lookalike download URLs", "[updater]") {
    const std::string repo = Repo();
    const std::string url = GENERATE_COPY(
        std::string{"https://github.com/eden-emu/eden/releases/download/build-71/lichii-windows-x86_64.zip"},
        "https://github.com/" + repo + "/releases/download/build-70/lichii-windows-x86_64.zip",
        "https://github.com/" + repo + "/releases/download/build-71/not-lichii-windows-x86_64.zip",
        "https://github.com.example.com/" + repo +
            "/releases/download/build-71/lichii-windows-x86_64.zip");
    auto release = MakeRelease("build-71", "lichii-windows-x86_64.zip");
    release.assets = {url};
    CHECK(release.GetPlatformAssets("windows-x86_64").empty());
}

TEST_CASE("GitHub failures and invalid JSON produce no releases", "[updater]") {
    const std::string_view json =
        GENERATE("", "not JSON", R"({"message":"API rate limit exceeded"})", "null", "[]",
                 R"([{"tag_name":42}])", R"([{"tag_name":"build-71","assets":null}])",
                 R"([{"tag_name":"build-71","draft":true}])");
    CHECK(Common::Net::Release::ListFromJson(json, "https://api.github.com", Repo()).empty());
}

TEST_CASE("GitHub optional fields can be null or missing", "[updater]") {
    const std::string repo = Repo();
    const std::string_view json = R"([{"tag_name":"build-71","name":null,"body":null}])";
    const auto releases =
        Common::Net::Release::ListFromJson(json, "https://api.github.com", repo);
    REQUIRE(releases.size() == 1);
    CHECK(releases[0].title == "build-71");
    CHECK(releases[0].assets.empty());
    CHECK(releases[0].html_url == "https://github.com/" + repo + "/releases/tag/build-71");
}

TEST_CASE("Release requests handle HTTP failures without throwing", "[updater]") {
    const int status = GENERATE(200, 403, 429, 500);
    httplib::Server server;
    server.Get("/releases", [status](const httplib::Request& request, httplib::Response& response) {
        response.status =
            request.get_header_value("User-Agent") == "Headchii" &&
                    request.get_header_value("Accept") == "application/vnd.github+json"
                ? status
                : 400;
        response.set_content("[]", "application/json");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    const std::jthread listener([&server](std::stop_token stop) {
        const std::stop_callback stop_server(stop, [&server] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();
    const auto response =
        Common::Net::MakeRequest("http://127.0.0.1:" + std::to_string(port), "/releases");
    CHECK(response.has_value() == (status == 200));
}

namespace {

using UpdateChecker::Version;

constexpr std::string_view HeadchiiRepo = "nnheadpov/Headchii";

const std::string ValidDigest =
    "sha256:597200A1BFFA3D2ECFB2F3F2A464515D57D7F6DC674060F16719830C790BADA7";

nlohmann::json MakeHeadchiiReleaseJson(std::string_view tag, std::string_view html_url = {},
                                       bool draft = false, bool prerelease = false) {
    const std::string url =
        html_url.empty()
            ? fmt::format("https://github.com/{}/releases/tag/{}", HeadchiiRepo, tag)
            : std::string{html_url};
    return nlohmann::json{
        {"tag_name", tag},
        {"name", fmt::format("Headchii {}", tag)},
        {"html_url", url},
        {"draft", draft},
        {"prerelease", prerelease},
        {"assets", nlohmann::json::array()},
    };
}

} // namespace

TEST_CASE("GitHub digests are parsed only when they are SHA-256", "[updater]") {
    CHECK(Common::Net::ParseSha256Digest(ValidDigest) ==
          "597200a1bffa3d2ecfb2f3f2a464515d57d7f6dc674060f16719830c790bada7");
    const std::string digest =
        GENERATE(std::string{}, std::string{"sha256:"}, "sha256:" + std::string(63, 'a'),
                 "sha256:" + std::string(65, 'a'), "sha256:" + std::string(63, 'a') + "g",
                 "SHA256:" + std::string(64, 'a'), "md5:" + std::string(64, 'a'),
                 " sha256:" + std::string(64, 'a'), std::string(64, 'a'));
    CHECK_FALSE(Common::Net::ParseSha256Digest(digest));
}

TEST_CASE("Headchii update repository and running build version are configured", "[updater]") {
    CHECK(Common::Net::UpdateRepository == HeadchiiRepo);
    CHECK(UpdateChecker::RunningVersion() == Version{1, 0});
    CHECK(UpdateChecker::ParseBuildVersion("v1") == Version{1, 0});
    CHECK(UpdateChecker::ParseBuildVersion("v1.0") == Version{1, 0});
    CHECK(UpdateChecker::ParseBuildVersion("Headchii v1.2") == Version{1, 2});
}

TEST_CASE("Headchii parses and compares numeric major[.minor] tags only", "[updater]") {
    CHECK(UpdateChecker::ParseHeadchiiTag("headchii-v1") == Version{1, 0});
    CHECK(UpdateChecker::ParseHeadchiiTag("headchii-v1.0") == Version{1, 0});
    CHECK(UpdateChecker::ParseHeadchiiTag("headchii-v1.1") == Version{1, 1});
    CHECK(UpdateChecker::ParseHeadchiiTag("headchii-v1.10") == Version{1, 10});
    CHECK(UpdateChecker::ParseHeadchiiTag("headchii-v2") == Version{2, 0});
    CHECK(UpdateChecker::ParseHeadchiiTag("headchii-v2.0") == Version{2, 0});
    CHECK(UpdateChecker::ParseHeadchiiTag("headchii-v0.9") == Version{0, 9});

    CHECK(Version{0, 9} < Version{1, 0});
    CHECK(Version{1, 0} < Version{1, 1});
    CHECK(Version{1, 9} < Version{1, 10});
    CHECK(Version{1, 10} < Version{2, 0});
    CHECK(Version{1, 0}.ToString() == "1.0");
    CHECK(Version{1, 1}.ToString() == "1.1");
    CHECK(UpdateChecker::FormatReleaseVersion("headchii-v1.1") == "v1.1");
    CHECK(UpdateChecker::FormatReleaseVersion("headchii-v2") == "v2");
    CHECK(UpdateChecker::FormatReleaseVersion("headchii-v2.0") == "v2.0");

    const std::string invalid = GENERATE(
        "", "v1.2", "fritchii-v6.5", "headchii-v1.2-rc1", "headchii-v", "headchii-v1.2.3",
        "headchii-v0", "headchii-v0.0", "headchii-v01", "headchii-v01.1", "headchii-v1.01",
        "headchii-v1.00", "headchii-v1.", "headchii-v.5", "headchii-1.1", "Headchii-v1.1",
        "headchii-v1.1 ", "headchii-v 1.1", "headchii-v-1", "headchii-v+1",
        "headchii-v99999999999", "build-99");
    CHECK_FALSE(UpdateChecker::ParseHeadchiiTag(invalid));
    CHECK_FALSE(UpdateChecker::FormatReleaseVersion(invalid));
}

TEST_CASE("Headchii release list selects newer minor and major releases", "[updater]") {
    // 1. Newer minor (headchii-v1.1 vs 1.0)
    const nlohmann::json minor_list = {MakeHeadchiiReleaseJson("headchii-v1.1")};
    const auto minor_res = UpdateChecker::CheckFromJson(minor_list.dump(), Version{1, 0});
    CHECK(minor_res.failure == UpdateChecker::Failure::None);
    REQUIRE(minor_res.update);
    CHECK(minor_res.update->tag == "headchii-v1.1");
    CHECK(minor_res.update->html_url ==
          "https://github.com/nnheadpov/Headchii/releases/tag/headchii-v1.1");

    // 2. Newer major (headchii-v2 and headchii-v2.0 vs 1.0) and highest selection
    for (const std::string_view tag : {"headchii-v2", "headchii-v2.0"}) {
        const nlohmann::json list = {
            MakeHeadchiiReleaseJson("headchii-v1.1"),
            MakeHeadchiiReleaseJson(tag),
            MakeHeadchiiReleaseJson("headchii-v1.9"),
        };
        const auto res = UpdateChecker::CheckFromJson(list.dump(), Version{1, 0});
        CHECK(res.failure == UpdateChecker::Failure::None);
        REQUIRE(res.update);
        CHECK(res.update->tag == tag);
    }
}

TEST_CASE("Headchii never treats equal or older releases as newer", "[updater]") {
    // 3. Equal (headchii-v1 and headchii-v1.0 vs 1.0)
    for (const std::string_view tag : {"headchii-v1", "headchii-v1.0"}) {
        const nlohmann::json list = {MakeHeadchiiReleaseJson(tag)};
        const auto res = UpdateChecker::CheckFromJson(list.dump(), Version{1, 0});
        CHECK(res.failure == UpdateChecker::Failure::None);
        CHECK_FALSE(res.update);
    }

    // 4. Older (headchii-v0.9 vs 1.0, and headchii-v1.0 vs 1.1)
    const nlohmann::json older_09 = {MakeHeadchiiReleaseJson("headchii-v0.9")};
    const auto res_09 = UpdateChecker::CheckFromJson(older_09.dump(), Version{1, 0});
    CHECK(res_09.failure == UpdateChecker::Failure::None);
    CHECK_FALSE(res_09.update);

    const nlohmann::json older_10 = {MakeHeadchiiReleaseJson("headchii-v1.0")};
    const auto res_10 = UpdateChecker::CheckFromJson(older_10.dump(), Version{1, 1});
    CHECK(res_10.failure == UpdateChecker::Failure::None);
    CHECK_FALSE(res_10.update);
}

TEST_CASE("Headchii ignores prereleases, drafts, and malformed tags", "[updater]") {
    // 5. Prerelease ignored
    const nlohmann::json pre_only = {
        MakeHeadchiiReleaseJson("headchii-v1.2", {}, false, true),
    };
    const auto pre_res = UpdateChecker::CheckFromJson(pre_only.dump(), Version{1, 0});
    CHECK(pre_res.failure == UpdateChecker::Failure::None);
    CHECK_FALSE(pre_res.update);

    // 6. Draft ignored
    const nlohmann::json draft_only = {
        MakeHeadchiiReleaseJson("headchii-v2.0", {}, true, false),
    };
    const auto draft_res = UpdateChecker::CheckFromJson(draft_only.dump(), Version{1, 0});
    CHECK(draft_res.failure == UpdateChecker::Failure::None);
    CHECK_FALSE(draft_res.update);

    // 7. Malformed tags ignored while valid release still wins
    const nlohmann::json mixed = {
        MakeHeadchiiReleaseJson("v9.9"),
        MakeHeadchiiReleaseJson("fritchii-v6.5"),
        MakeHeadchiiReleaseJson("headchii-v1.2-rc1"),
        MakeHeadchiiReleaseJson("headchii-v"),
        MakeHeadchiiReleaseJson("headchii-v1.2.3"),
        MakeHeadchiiReleaseJson("headchii-v3.0", {}, true, false),
        MakeHeadchiiReleaseJson("headchii-v2.5", {}, false, true),
        MakeHeadchiiReleaseJson("headchii-v1.1"),
    };
    const auto mixed_res = UpdateChecker::CheckFromJson(mixed.dump(), Version{1, 0});
    CHECK(mixed_res.failure == UpdateChecker::Failure::None);
    REQUIRE(mixed_res.update);
    CHECK(mixed_res.update->tag == "headchii-v1.1");
}

TEST_CASE("Headchii strictly refuses foreign or malformed release html_url values", "[updater]") {
    CHECK(UpdateChecker::IsValidReleaseUrl(
        "https://github.com/nnheadpov/Headchii/releases/tag/headchii-v1.1"));
    CHECK(UpdateChecker::IsValidReleaseUrl(
        "https://github.com/NNHeadPOV/Headchii/releases/tag/headchii-v1"));
    CHECK(UpdateChecker::IsValidReleaseUrl(
        "https://github.com/NNHEADPOV/headchii/releases/tag/headchii-v1.1"));

    // Live GitHub API returns canonical mixed-case owner/repo in html_url.
    const nlohmann::json live_case_list = {
        MakeHeadchiiReleaseJson(
            "headchii-v1.1",
            "https://github.com/NNHeadPOV/Headchii/releases/tag/headchii-v1.1"),
    };
    const auto live_case_res = UpdateChecker::CheckFromJson(live_case_list.dump(), Version{1, 0});
    CHECK(live_case_res.failure == UpdateChecker::Failure::None);
    REQUIRE(live_case_res.update);
    CHECK(live_case_res.update->tag == "headchii-v1.1");
    CHECK(live_case_res.update->html_url ==
          "https://github.com/NNHeadPOV/Headchii/releases/tag/headchii-v1.1");

    // 8. Foreign, non-HTTPS, traversal, userinfo, and malformed URLs refused
    const std::string bad_url = GENERATE(
        "https://evil.example/nnheadpov/Headchii/releases/tag/headchii-v1.1",
        "https://github.com.evil.com/nnheadpov/Headchii/releases/tag/headchii-v1.1",
        "https://GitHub.com.evil.com/NNHeadPOV/Headchii/releases/tag/x",
        "https://GitHub.com/NNHeadPOV/Headchii/releases/tag/headchii-v1.1",
        "HTTPS://github.com/NNHeadPOV/Headchii/releases/tag/headchii-v1.1",
        "https://github.com/NNHeadPOV/Headchii/RELEASES/tag/headchii-v1.1",
        "https://github.com/NNHeadPOVx/Headchii/releases/tag/x",
        "https://github.com/NNHeadPOV/Headchii2/releases/tag/x",
        "https://github.com/NNHeadPOV/Headchii/releases/",
        "https://github.com/other/repo/releases/tag/headchii-v1.1",
        "http://github.com/nnheadpov/Headchii/releases/tag/headchii-v1.1",
        "https://github.com/nnheadpov/Headchii/releases/../evil",
        "https://github.com/nnheadpov/Headchii/releases/tag/..",
        "https://github.com/nnheadpov/Headchii/releases/./tag/headchii-v1.1",
        "https://github.com/nnheadpov/Headchii/releases//tag/headchii-v1.1",
        "https://github.com/nnheadpov/Headchii/releases/tag/headchii-v1.1@evil.com",
        "https://github.com/nnheadpov/Headchii/releases/tag/headchii-v1.1 extra",
        "https://github.com/nnheadpov/Headchii/releases/tag/headchii-v1.1\n",
        "https://github.com/nnheadpov/Headchii/releases/tag/headchii-v1.1?x=1",
        "https://github.com/nnheadpov/Headchii/releases/tag/headchii-v1.1#frag",
        "https://github.com/nnheadpov/Headchii/releases/%2e%2e/evil",
        "https://github.com/nnheadpov/Headchii/releases/tag\\evil",
        "https://github.com/nnheadpov/Headchii/releases/",
        "");
    CHECK_FALSE(UpdateChecker::IsValidReleaseUrl(bad_url));

    nlohmann::json bad_entry = MakeHeadchiiReleaseJson("headchii-v2.0");
    bad_entry["html_url"] = bad_url;
    const nlohmann::json only_bad = {bad_entry};
    const auto bad_res = UpdateChecker::CheckFromJson(only_bad.dump(), Version{1, 0});
    CHECK(bad_res.failure == UpdateChecker::Failure::None);
    CHECK_FALSE(bad_res.update);

    // A spoofed newer release must not suppress a valid newer release.
    const nlohmann::json bad_and_good = {bad_entry, MakeHeadchiiReleaseJson("headchii-v1.1")};
    const auto good_res = UpdateChecker::CheckFromJson(bad_and_good.dump(), Version{1, 0});
    CHECK(good_res.failure == UpdateChecker::Failure::None);
    REQUIRE(good_res.update);
    CHECK(good_res.update->tag == "headchii-v1.1");

    // Non-string html_url (null) is refused without throwing.
    nlohmann::json null_url = MakeHeadchiiReleaseJson("headchii-v1.2");
    null_url["html_url"] = nullptr;
    const auto null_res =
        UpdateChecker::CheckFromJson(nlohmann::json::array({null_url}).dump(), Version{1, 0});
    CHECK(null_res.failure == UpdateChecker::Failure::None);
    CHECK_FALSE(null_res.update);
}

TEST_CASE("Headchii handles empty release lists and HTTP or parse errors", "[updater]") {
    // 9. Empty list []
    const auto empty_res = UpdateChecker::CheckFromJson("[]", Version{1, 0});
    CHECK(empty_res.failure == UpdateChecker::Failure::None);
    CHECK_FALSE(empty_res.update);

    // 10. Parse errors (invalid JSON, non-array, empty body)
    const std::string_view bad_body =
        GENERATE("", "not JSON", "[{", R"({"message":"API rate limit exceeded"})", "null", "42",
                 R"("hello")");
    const auto parse_res = UpdateChecker::CheckFromJson(bad_body, Version{1, 0});
    CHECK(parse_res.failure == UpdateChecker::Failure::Parse);
    CHECK_FALSE(parse_res.update);

    // 10b. HTTP status and parse errors via loopback server
    const int status = GENERATE(200, 403, 404, 429, 500);
    httplib::Server server;
    server.Get("/repos/nnheadpov/Headchii/releases",
               [status](const httplib::Request& request, httplib::Response& response) {
                   const bool ok_headers =
                       request.get_header_value("User-Agent") == "Headchii" &&
                       request.get_header_value("Accept") == "application/vnd.github+json";
                   response.status = ok_headers ? status : 400;
                   response.set_content(status == 200 ? "not-json" : R"({"message":"err"})",
                                        "application/json");
               });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    const std::jthread listener([&server](std::stop_token stop) {
        const std::stop_callback stop_server(stop, [&server] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();
    const auto fetched = Common::Net::Fetch("http://127.0.0.1:" + std::to_string(port),
                                            "/repos/nnheadpov/Headchii/releases");
    CHECK(fetched.status == status);
    if (status == 200) {
        REQUIRE(fetched.body);
        const auto res = UpdateChecker::CheckFromJson(*fetched.body, Version{1, 0});
        CHECK(res.failure == UpdateChecker::Failure::Parse);
    } else {
        CHECK_FALSE(fetched.body);
        const auto failure = UpdateChecker::ClassifyFailure(fetched.status);
        CHECK((failure == UpdateChecker::Failure::Http ||
               failure == UpdateChecker::Failure::RateLimited));
    }
}
