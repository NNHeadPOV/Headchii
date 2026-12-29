// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/net/ca_store.h"
#include "common/net/net.h"
#include "common/scope_exit.h"
#include "core/hle/service/bcat/news/builtin_news.h"
#include "core/hle/service/bcat/news/news_storage.h"
#include "core/internal_network/local_redirect.h"
#include "tests/common/restore_eden_path.h"
#include "tests/common/temp_dir.h"

using namespace std::chrono_literals;

namespace {

std::atomic<int> requests{};
std::atomic<int> answers{};
std::atomic<bool> hold_request{};
std::atomic<bool> hold_import{};
std::atomic<bool> importing{};
std::atomic<bool> stop_entered{};
bool isolated{};

void OnStopEntered() {
    stop_entered = true;
}

void WaitFor(const auto& condition) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!condition() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(condition());
}

} // namespace

bool Network::LocalRedirect::Isolated() {
    return isolated;
}

// This program has no network: these take the place of the ones in common/net/net.cpp. All that
// common needs from that file has to be here, or the linker takes that file too.
namespace Common::Net {

#ifdef LICHII_BUNDLED_OPENSSL
std::string BundledCaFile() {
    return {};
}
#endif

std::optional<std::string> GetReleasesBody() {
    ++requests;
    while (hold_request) {
        std::this_thread::sleep_for(1ms);
    }
    ++answers;
    return "releases";
}

std::vector<Release> Release::ListFromJson(const std::string_view&, const std::string&,
                                           const std::string&) {
    importing = true;
    while (hold_import) {
        std::this_thread::sleep_for(1ms);
    }
    std::vector<Release> releases(3);
    for (std::size_t i = 0; i < releases.size(); ++i) {
        releases[i].title = releases[i].body = "Release";
        releases[i].id = i + 1;
    }
    return releases;
}

} // namespace Common::Net

TEST_CASE("The news refresh leaves nothing running in the news after its session", "[core][news]") {
    using namespace Service::News;

    const Tests::TempDir directory{"news-refresh-test"};
    const auto cache = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir);
    Common::FS::SetEdenPath(Common::FS::EdenPath::CacheDir, directory.Path());
    SCOPE_EXIT {
        hold_request = false;
        hold_import = false;
        SetBuiltinNewsRefreshStopEnteredForTest(nullptr);
        StopBuiltinNewsRefresh();
        Tests::RestoreEdenPath(Common::FS::EdenPath::CacheDir, cache);
    };
    auto& storage = NewsStorage::Instance();

    StopBuiltinNewsRefresh();

    isolated = true;
    hold_request = true;
    const auto news = directory.Path() / "news";
    std::filesystem::create_directory(news);
    std::ofstream{news / "github_releases.json"} << "cached";
    EnsureBuiltinNewsLoaded();
    CHECK(storage.ListAll().size() == 3);
    CHECK(requests == 0);
    storage.Clear();
    importing = false;
    std::filesystem::remove_all(news);
    isolated = false;

    // The session ends before the answer. Ending it does not wait, and the answer is dropped.
    EnsureBuiltinNewsLoaded();
    WaitFor([] { return requests == 1; });
    StopBuiltinNewsRefresh();
    CHECK(answers == 0);
    isolated = true;
    EnsureBuiltinNewsLoaded();
    hold_request = false;
    WaitFor([] { return answers == 1; });
    WaitFor([] { return IsBuiltinNewsRefreshIdleForTest(); });
    CHECK_FALSE(importing);
    CHECK(storage.ListAll().empty());
    CHECK(std::filesystem::is_empty(directory.Path()));
    isolated = false;

    // The next one asks again. When it ends during the import, it waits for that.
    hold_import = true;
    EnsureBuiltinNewsLoaded();
    WaitFor([] { return importing.load(); });
    stop_entered = false;
    SetBuiltinNewsRefreshStopEnteredForTest(OnStopEntered);
    std::atomic<bool> stopped{};
    std::jthread stop{[&] {
        StopBuiltinNewsRefresh();
        stopped = true;
    }};
    SCOPE_EXIT {
        hold_import = false;
    };
    WaitFor([&] { return stop_entered.load(); });
    CHECK_FALSE(stopped);
    hold_import = false;
    stop.join();
    SetBuiltinNewsRefreshStopEnteredForTest(nullptr);
    CHECK(storage.ListAll().size() == 3);

    // Done once is enough for a run of the program.
    EnsureBuiltinNewsLoaded();
    StopBuiltinNewsRefresh();
    CHECK(requests == 2);
}
