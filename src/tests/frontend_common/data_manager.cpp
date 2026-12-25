// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// From zortos293/Lichii#3488 (commit f72440497). The last case is new.

#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "frontend_common/data_manager.h"

namespace fs = std::filesystem;
namespace DM = FrontendCommon::DataManager;
using Common::FS::EdenPath;

namespace {

class SaveDirFixture {
public:
    SaveDirFixture()
        : previous_save_dir{Common::FS::GetEdenPath(EdenPath::SaveDir)},
          root{fs::temp_directory_path() /
               fmt::format("headchii-data-manager-test-{}", std::random_device{}())},
          save_dir{root / "save"} {
        REQUIRE(fs::create_directories(save_dir));
        Common::FS::SetEdenPath(EdenPath::SaveDir, save_dir);
    }

    ~SaveDirFixture() {
        Common::FS::SetEdenPath(EdenPath::SaveDir, previous_save_dir);
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    fs::path TargetDir(const std::string& user_id) const {
        return DM::GetDataDir(DM::DataDir::Saves, user_id);
    }

    const fs::path& Root() const {
        return root;
    }

    static void WriteFile(const fs::path& path, const std::string& contents) {
        fs::create_directories(path.parent_path());
        std::ofstream file{path, std::ios::binary};
        file << contents;
        REQUIRE(file.good());
    }

    static std::string ReadFile(const fs::path& path) {
        std::ifstream file{path, std::ios::binary};
        return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    }

    static bool HasImportArtifacts(const fs::path& parent_dir) {
        if (!fs::exists(parent_dir)) {
            return false;
        }
        for (const auto& entry : fs::directory_iterator(parent_dir)) {
            const auto name = entry.path().filename().string();
            if (name.starts_with(".headchii_import_")) {
                return true;
            }
        }
        return false;
    }

private:
    fs::path previous_save_dir;
    fs::path root;
    fs::path save_dir;
};

} // namespace

TEST_CASE("AtomicReplaceDataDir preserves live data when callback returns false",
          "[frontend_common][data_manager]") {
    const SaveDirFixture fixture;
    const std::string user_id = "00000000000000010000000000000000";
    const fs::path target_dir = fixture.TargetDir(user_id);
    SaveDirFixture::WriteFile(target_dir / "title_a" / "save.bin", "live-save-data");

    const bool ok = DM::AtomicReplaceDataDir(
        DM::DataDir::Saves, user_id, [](const fs::path& staging_dir) {
            SaveDirFixture::WriteFile(staging_dir / "title_b" / "partial.bin", "partial");
            return false;
        });

    CHECK_FALSE(ok);
    CHECK(fs::exists(target_dir / "title_a" / "save.bin"));
    CHECK(SaveDirFixture::ReadFile(target_dir / "title_a" / "save.bin") == "live-save-data");
    CHECK_FALSE(fs::exists(target_dir / "title_b"));
    CHECK_FALSE(SaveDirFixture::HasImportArtifacts(target_dir.parent_path()));
}

TEST_CASE("AtomicReplaceDataDir preserves live data when callback throws",
          "[frontend_common][data_manager]") {
    const SaveDirFixture fixture;
    const std::string user_id = "00000000000000010000000000000000";
    const fs::path target_dir = fixture.TargetDir(user_id);
    SaveDirFixture::WriteFile(target_dir / "title_a" / "save.bin", "live-save-data");

    bool ok = true;
    REQUIRE_NOTHROW(ok = DM::AtomicReplaceDataDir(
                        DM::DataDir::Saves, user_id, [](const fs::path& staging_dir) -> bool {
                            SaveDirFixture::WriteFile(staging_dir / "title_b" / "partial.bin",
                                                      "partial");
                            throw std::runtime_error("simulated extraction failure");
                        }));

    CHECK_FALSE(ok);
    CHECK(fs::exists(target_dir / "title_a" / "save.bin"));
    CHECK(SaveDirFixture::ReadFile(target_dir / "title_a" / "save.bin") == "live-save-data");
    CHECK_FALSE(fs::exists(target_dir / "title_b"));
    CHECK_FALSE(SaveDirFixture::HasImportArtifacts(target_dir.parent_path()));
}

TEST_CASE("AtomicReplaceDataDir atomically replaces existing data and cleans up backup",
          "[frontend_common][data_manager]") {
    const SaveDirFixture fixture;
    const std::string user_id = "00000000000000010000000000000000";
    const fs::path target_dir = fixture.TargetDir(user_id);
    SaveDirFixture::WriteFile(target_dir / "old_title" / "old.bin", "old-data");

    const bool ok = DM::AtomicReplaceDataDir(
        DM::DataDir::Saves, user_id, [](const fs::path& staging_dir) {
            SaveDirFixture::WriteFile(staging_dir / "new_title" / "new.bin", "new-data");
            return true;
        });

    REQUIRE(ok);
    CHECK_FALSE(fs::exists(target_dir / "old_title"));
    CHECK(fs::exists(target_dir / "new_title" / "new.bin"));
    CHECK(SaveDirFixture::ReadFile(target_dir / "new_title" / "new.bin") == "new-data");
    CHECK_FALSE(SaveDirFixture::HasImportArtifacts(target_dir.parent_path()));
}

TEST_CASE("AtomicReplaceDataDir populates a non-existent target directory",
          "[frontend_common][data_manager]") {
    const SaveDirFixture fixture;
    const std::string user_id = "00000000000000010000000000000000";
    const fs::path target_dir = fixture.TargetDir(user_id);
    REQUIRE_FALSE(fs::exists(target_dir));

    const bool ok = DM::AtomicReplaceDataDir(
        DM::DataDir::Saves, user_id, [](const fs::path& staging_dir) {
            SaveDirFixture::WriteFile(staging_dir / "fresh_title" / "fresh.bin", "fresh-data");
            return true;
        });

    REQUIRE(ok);
    CHECK(fs::is_directory(target_dir));
    CHECK(SaveDirFixture::ReadFile(target_dir / "fresh_title" / "fresh.bin") == "fresh-data");
    CHECK_FALSE(SaveDirFixture::HasImportArtifacts(target_dir.parent_path()));
}

TEST_CASE("AtomicReplaceDataDir rejects filesystem root paths without invoking callback",
          "[frontend_common][data_manager]") {
    const fs::path previous_load_dir = Common::FS::GetEdenPath(EdenPath::LoadDir);
    const fs::path root_path = fs::temp_directory_path().root_path();
    REQUIRE(fs::is_directory(root_path));
    SCOPE_EXIT {
        Common::FS::SetEdenPath(EdenPath::LoadDir, previous_load_dir);
    };

    Common::FS::SetEdenPath(EdenPath::LoadDir, root_path);
    REQUIRE(Common::FS::GetEdenPath(EdenPath::LoadDir) == root_path);

    bool callback_called = false;
    const bool ok = DM::AtomicReplaceDataDir(
        DM::DataDir::Mods, "", [&callback_called](const fs::path&) {
            callback_called = true;
            return true;
        });

    CHECK_FALSE(ok);
    CHECK_FALSE(callback_called);
}

TEST_CASE("AtomicReplaceDataDir handles trailing separators when user_id is empty",
          "[frontend_common][data_manager]") {
    const SaveDirFixture fixture;
    const fs::path target_dir = Common::FS::RemoveTrailingSeparators(fixture.TargetDir(""));
    SaveDirFixture::WriteFile(target_dir / "shared.bin", "old-shared");

    const bool ok = DM::AtomicReplaceDataDir(
        DM::DataDir::Saves, "", [](const fs::path& staging_dir) {
            SaveDirFixture::WriteFile(staging_dir / "shared.bin", "new-shared");
            return true;
        });

    REQUIRE(ok);
    CHECK(SaveDirFixture::ReadFile(target_dir / "shared.bin") == "new-shared");
    CHECK_FALSE(SaveDirFixture::HasImportArtifacts(target_dir.parent_path()));
}

TEST_CASE("AtomicReplaceDataDir removes backup containing read-only subdirectories and files",
          "[frontend_common][data_manager]") {
    const SaveDirFixture fixture;
    const std::string user_id = "00000000000000010000000000000000";
    const fs::path target_dir = fixture.TargetDir(user_id);
    const fs::path readonly_subdir = target_dir / "readonly_title";
    const fs::path readonly_file = readonly_subdir / "save.bin";
    SaveDirFixture::WriteFile(readonly_file, "readonly-live-data");

    constexpr auto all_write =
        fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;
    std::error_code ec;
    fs::permissions(readonly_file, all_write, fs::perm_options::remove, ec);
    REQUIRE_FALSE(ec);
    REQUIRE((fs::status(readonly_file).permissions() & fs::perms::owner_write) ==
            fs::perms::none);
    fs::permissions(readonly_subdir, all_write, fs::perm_options::remove, ec);
    REQUIRE_FALSE(ec);

    SCOPE_EXIT {
        std::error_code restore_ec;
        fs::permissions(readonly_subdir, fs::perms::owner_all,
                        fs::perm_options::add | fs::perm_options::nofollow, restore_ec);
        fs::permissions(readonly_file, fs::perms::owner_all,
                        fs::perm_options::add | fs::perm_options::nofollow, restore_ec);
    };

    const bool ok = DM::AtomicReplaceDataDir(
        DM::DataDir::Saves, user_id, [](const fs::path& staging_dir) {
            SaveDirFixture::WriteFile(staging_dir / "new_title" / "save.bin", "replaced-data");
            return true;
        });

    REQUIRE(ok);
    CHECK_FALSE(fs::exists(readonly_subdir));
    CHECK(SaveDirFixture::ReadFile(target_dir / "new_title" / "save.bin") == "replaced-data");
    CHECK_FALSE(SaveDirFixture::HasImportArtifacts(target_dir.parent_path()));
}

TEST_CASE("AtomicReplaceDataDir preserves read-only mode on external hard links",
          "[frontend_common][data_manager]") {
    const SaveDirFixture fixture;
    const std::string user_id = "00000000000000010000000000000000";
    const fs::path target_dir = fixture.TargetDir(user_id);
    const fs::path linked_file = target_dir / "linked_title" / "save.bin";
    const fs::path external_link = fixture.Root() / "external_save.bin";
    SaveDirFixture::WriteFile(linked_file, "shared-hardlink-data");

    constexpr auto all_write =
        fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;
    std::error_code ec;
    fs::create_hard_link(linked_file, external_link, ec);
    REQUIRE_FALSE(ec);
    fs::permissions(linked_file, all_write, fs::perm_options::remove, ec);
    REQUIRE_FALSE(ec);
    REQUIRE((fs::status(external_link).permissions() & fs::perms::owner_write) ==
            fs::perms::none);

    SCOPE_EXIT {
        std::error_code restore_ec;
        fs::permissions(external_link, fs::perms::owner_all,
                        fs::perm_options::add | fs::perm_options::nofollow, restore_ec);
        fs::permissions(linked_file, fs::perms::owner_all,
                        fs::perm_options::add | fs::perm_options::nofollow, restore_ec);
    };

    const bool ok = DM::AtomicReplaceDataDir(
        DM::DataDir::Saves, user_id, [](const fs::path& staging_dir) {
            SaveDirFixture::WriteFile(staging_dir / "new_title" / "save.bin", "replaced-data");
            return true;
        });

    REQUIRE(ok);
    CHECK(SaveDirFixture::ReadFile(target_dir / "new_title" / "save.bin") == "replaced-data");
    CHECK(SaveDirFixture::ReadFile(external_link) == "shared-hardlink-data");
    CHECK((fs::status(external_link).permissions() & fs::perms::owner_write) == fs::perms::none);
}

TEST_CASE("The data folders keep a name that is not ASCII", "[frontend_common][data_manager]") {
    const SaveDirFixture fixture;
    const fs::path previous_load_dir = Common::FS::GetEdenPath(EdenPath::LoadDir);
    SCOPE_EXIT {
        Common::FS::SetEdenPath(EdenPath::LoadDir, previous_load_dir);
    };
    const fs::path mods = fixture.Root() / fs::path{u8"J\u00fcrgen \u30bc\u30eb\u30c0"};
    REQUIRE(fs::create_directories(mods));
    SaveDirFixture::WriteFile(mods / "mod.txt", "mod");
    Common::FS::SetEdenPath(EdenPath::LoadDir, mods);

    CHECK(fs::equivalent(DM::GetDataDir(DM::DataDir::Mods), mods));
    CHECK(DM::GetDataDirString(DM::DataDir::Mods) == Common::FS::PathToUTF8String(mods));
    CHECK(DM::DataDirSize(DM::DataDir::Mods) == 3);
    DM::ClearDir(DM::DataDir::Mods);
    CHECK(fs::is_directory(mods));
    CHECK_FALSE(fs::exists(mods / "mod.txt"));
}

// From zortos293/Lichii#3948 (commit fab2df883347).
TEST_CASE("A data folder that can't be made still has a path", "[frontend_common][data_manager]") {
    const SaveDirFixture fixture;
    const std::string user_id = "00000000000000010000000000000000";
    const fs::path file = fixture.Root() / "save" / "user";
    SaveDirFixture::WriteFile(file, "not a folder");

    std::string path;
    REQUIRE_NOTHROW(path = DM::GetDataDirString(DM::DataDir::Saves, user_id));
    CHECK(fs::path{path} == fixture.TargetDir(user_id));
    CHECK(SaveDirFixture::ReadFile(file) == "not a folder");
}

TEST_CASE("The size of a data folder counts what can be measured",
          "[frontend_common][data_manager]") {
    const SaveDirFixture fixture;
    const fs::path saves = fixture.TargetDir("");

    std::uint64_t size = 1;
    REQUIRE_NOTHROW(size = DM::DataDirSize(DM::DataDir::Saves));
    CHECK(size == 0); // No such folder

    SaveDirFixture::WriteFile(saves / "user" / "title" / "save.bin", "12345");
    SaveDirFixture::WriteFile(saves / "other.bin", "678");
    REQUIRE_NOTHROW(size = DM::DataDirSize(DM::DataDir::Saves));
    CHECK(size == 8);

    // A link to nowhere can't be measured. Windows makes links only for some users.
    std::error_code ec;
    fs::create_symlink("missing", saves / "user" / "link.bin", ec);
    if (!ec) {
        REQUIRE_NOTHROW(size = DM::DataDirSize(DM::DataDir::Saves));
        CHECK(size == 8);
    }

    // Only the folder that can't be read is left out, not what is listed after it.
    const fs::path closed = saves / "user" / "closed";
    SaveDirFixture::WriteFile(closed / "save.bin", "1234567");
    for (const char* const name : {"a", "b", "y", "z"}) {
        SaveDirFixture::WriteFile(saves / "user" / name / "save.bin", "1");
    }
    fs::permissions(closed, fs::perms::none);
    const bool is_closed = fs::directory_iterator{closed, ec} == fs::directory_iterator{} && ec;
    REQUIRE_NOTHROW(size = DM::DataDirSize(DM::DataDir::Saves));
    fs::permissions(closed, fs::perms::owner_all);
    if (!is_closed) {
        CHECK(size == 19);
        SKIP("A folder cannot be closed this way here (Windows, or an administrator)");
    }
    CHECK(size == 12);
}
