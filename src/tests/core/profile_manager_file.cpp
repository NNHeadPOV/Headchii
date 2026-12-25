// SPDX-FileCopyrightText: Copyright 2026 Headchii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <cstdio>
#include <share.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "common/fs/file_lock.h"
#include "common/settings.h"
#include "common/uuid.h"
#include "core/file_sys/savedata_factory.h"
#include "core/hle/service/acc/profile_manager.h"
#include "tests/core/system_test_context.h"

namespace {

namespace fs = std::filesystem;
using Common::UUID;
using Service::Account::ProfileManager;

fs::path ProfilesFile() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
           "system/save/8000000000000010/su/avators/profiles.dat";
}

fs::path Beside(const std::string& name) {
    return ProfilesFile().parent_path() / name;
}

std::string Contents(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

// (The empty file that instances take turns with does not count.)
std::ptrdiff_t FilesBeside(const fs::path& path) {
    return std::count_if(
        fs::directory_iterator{path.parent_path()}, fs::directory_iterator{},
        [](const fs::directory_entry& entry) { return entry.path().extension() != ".lock"; });
}

void SetContents(const fs::path& path, const std::string& contents) {
    fs::create_directories(path.parent_path());
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file << contents;
}

fs::path UserSaves(const UUID& user) {
    const auto id = user.AsU128();
    return Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir) /
           "user/save/0000000000000000" / fmt::format("{:016X}{:016X}", id[1], id[0]);
}

// A made-up save, written so many hours ago.
void MakeSave(const UUID& user, int hours_ago = 0) {
    const auto file = UserSaves(user) / "0100000000001000/progress.bin";
    SetContents(file, "progress");
    fs::last_write_time(file, fs::file_time_type::clock::now() - std::chrono::hours{hours_ago});
}

bool Has(const std::vector<std::string>& names, const UUID& user) {
    return std::ranges::find(names, UserSaves(user).filename().string()) != names.end();
}

// A list of users, each with a name and the two IDs that are normally the same.
std::string List(const std::vector<std::pair<UUID, UUID>>& users) {
    std::string list(0x650, '\0');
    for (std::size_t i = 0; i < users.size(); ++i) {
        char* const record = list.data() + 0x10 + i * 0xC8;
        const std::string name = fmt::format("Player {}", i);
        std::memcpy(record, &users[i].first, 0x10);
        std::memcpy(record + 0x10, &users[i].second, 0x10);
        std::memcpy(record + 0x28, name.data(), name.size());
    }
    return list;
}

std::string TwoUsers(const UUID& first, const UUID& second) {
    return List({{first, first}, {second, second}});
}

} // namespace

TEST_CASE("A list that Headchii 1.5 finds players in is used exactly as in 1.5",
          "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    std::vector<UUID> ids;
    for (int i = 0; i < 9; ++i) {
        ids.push_back(UUID::MakeRandom());
    }
    const UUID stray = UUID::MakeRandom();
    const UUID owner = ids[8]; // has saves, and is in no list
    MakeSave(owner);

    std::string list;
    std::vector<int> choices;
    SECTION("the first record has only a stray second ID") {
        list = List({{UUID{}, stray}, {ids[0], ids[0]}, {ids[1], ids[1]}});
        MakeSave(ids[0], 1);
        MakeSave(ids[1], 2);
        choices = {0, 1, 2};
    }
    SECTION("a full list with one changed second ID") {
        std::vector<std::pair<UUID, UUID>> users;
        for (int i = 0; i < 8; ++i) {
            users.emplace_back(ids[i], i == 2 ? stray : ids[i]);
        }
        list = List(users);
        choices = {0, 2, 7};
    }
    SECTION("the chosen player has no saves and a stray second ID") {
        list = List({{ids[0], stray}, {ids[1], ids[1]}});
        MakeSave(ids[1], 1);
        choices = {0};
    }
    SECTION("the chosen player has no saves and the second ID of someone who has") {
        list = List({{ids[0], owner}, {ids[1], ids[1]}});
        choices = {0};
    }

    // What 1.5 reads: every record with a first ID, in order; the first player if the chosen place
    // is empty.
    std::vector<std::pair<UUID, std::string>> expected;
    for (std::size_t record = 0x10; record < list.size(); record += 0xC8) {
        UUID id;
        std::memcpy(&id, list.data() + record, sizeof(id));
        if (id.IsValid()) {
            expected.emplace_back(id, list.substr(record + 0x28, 0x20));
        }
    }

    for (const int choice : choices) {
        SetContents(ProfilesFile(), list);
        Settings::values.current_user = choice;
        const int place = choice < static_cast<int>(expected.size()) ? choice : 0;

        ProfileManager manager;
        CHECK(manager.GetUserCount() == expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) {
            Service::Account::ProfileBase base{};
            REQUIRE(manager.GetProfileBase(i, base));
            CHECK(base.user_uuid == expected[i].first);
            CHECK(std::memcmp(base.username.data(), expected[i].second.data(), 0x20) == 0);
        }
        CHECK(manager.GetLastOpenedUser() == expected[place].first);
        CHECK(Settings::values.current_user.GetValue() == place);
        CHECK_FALSE(manager.AreUsersTemporary());
        // The saves of nobody in the list are only reported.
        CHECK(manager.FindOrphanedProfiles().size() == 1);
        CHECK(Has(manager.FindOrphanedProfiles(), owner));
        // Nothing is written, not even a copy or the file of the lock.
        CHECK(Contents(ProfilesFile()) == list);
        CHECK(std::distance(fs::directory_iterator{ProfilesFile().parent_path()},
                            fs::directory_iterator{}) == 1);
    }
}

TEST_CASE("Without a player in the list, the ones with saves are taken back",
          "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const auto older = UUID::MakeRandom();
    const auto newer = UUID::MakeRandom();
    const auto empty = UUID::MakeRandom();
    MakeSave(older, 48);
    MakeSave(newer, 1);
    fs::create_directories(UserSaves(empty) / "0100000000001000");
    // The saves of the whole system, and a game's folder copied to the wrong place
    MakeSave(UUID{});
    SetContents(UserSaves(older).parent_path() / "0100000000001000/progress.bin", "progress");
    Settings::values.current_user = 1;

    std::optional<std::string> list;
    SECTION("missing") {}
    SECTION("empty") {
        list = "";
    }
    SECTION("cut off") {
        list = TwoUsers(older, newer).substr(0, 0x64F);
    }
    SECTION("nothing but zeros") {
        list = std::string(0x650, '\0');
    }
    SECTION("no record with a first ID") {
        list = List({{UUID{}, older}});
    }
    if (list) {
        SetContents(ProfilesFile(), *list);
    }

    for (int start = 0; start < 2; ++start) {
        ProfileManager manager;
        CHECK(manager.GetUserCount() == 2);
        CHECK(manager.GetUser(0) == newer); // the one played last
        CHECK(manager.GetUser(1) == older);
        CHECK(manager.GetLastOpenedUser() == newer);
        CHECK(Settings::values.current_user.GetValue() == 0);
        CHECK(manager.FindOrphanedProfiles().empty());
        CHECK(fs::file_size(ProfilesFile()) == 0x650);
        CHECK(fs::exists(Beside("profiles.dat.damaged")) == list.has_value());
        CHECK(Contents(Beside("profiles.dat.damaged")) == list.value_or(""));
    }
}

TEST_CASE("Saves in the newer place are found too", "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const auto owner = UUID::MakeRandom();
    const auto lost = UUID::MakeRandom();
    const auto newer = [](const UUID& user) {
        return Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir) / "user/save/account" /
               user.RawString();
    };
    SetContents(newer(owner) / "0100000000001000/0/progress.bin", "progress");

    ProfileManager manager;
    CHECK(manager.GetUserCount() == 1);
    CHECK(manager.GetUser(0) == owner);
    CHECK(manager.FindOrphanedProfiles().empty());

    SetContents(newer(lost) / "0100000000001000/0/progress.bin", "progress");
    CHECK(manager.FindOrphanedProfiles() ==
          std::vector<std::string>{"account/" + lost.RawString()});
}

TEST_CASE("Without a list, a start waits for the instance that is making one",
          "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const auto first = UUID::MakeRandom();
    const auto list = TwoUsers(first, UUID::MakeRandom());
    fs::create_directories(ProfilesFile().parent_path());

    std::optional<UUID> user;
    std::optional<bool> temporary;
    std::atomic_bool started{};
    const unsigned won_before = Common::FS::FileLock::won_retries;
    // Waits until the start finds the lock still taken when it tries again. Without such a try, or
    // when it goes on without the lock, that never happens.
    const auto retried_in_vain = [&started] {
        const unsigned before = Common::FS::FileLock::failed_retries;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (Common::FS::FileLock::failed_retries == before) {
            if (started || std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return true;
    };
    {
        std::jthread starting;
        const Common::FS::FileLock lock{Beside("profiles.dat.lock")};
        REQUIRE(lock.Held());
        starting = std::jthread{[&] {
            const ProfileManager manager;
            user = manager.GetUser(0);
            temporary = manager.AreUsersTemporary();
            started = true;
        }};
        // It has read that there is no list, and tried again in vain: only now is there one, and
        // the lock stays taken until it has tried in vain once more.
        REQUIRE(retried_in_vain());
        SetContents(ProfilesFile(), list);
        REQUIRE(retried_in_vain());
        CHECK_FALSE(started);
        CHECK(Common::FS::FileLock::won_retries == won_before);
    }
    // No other lock was taken in this test: it was this one that a retry got. A start that gives up
    // waiting reads the list as well, but without the lock.
    CHECK(Common::FS::FileLock::won_retries == won_before + 1);
    CHECK(user == first);
    CHECK(temporary == false);
    CHECK(Contents(ProfilesFile()) == list);
    CHECK(FilesBeside(ProfilesFile()) == 1);
}

TEST_CASE("A new list is not written without the lock", "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    fs::create_directories(ProfilesFile().parent_path());
    std::optional<Common::FS::FileLock> lock;
    SECTION("another instance has it") {
        lock.emplace(Beside("profiles.dat.lock"));
        REQUIRE(lock->Held());
    }
    SECTION("its file cannot be opened") {
        fs::create_directories(Beside("profiles.dat.lock"));
    }

    ProfileManager emulator;
    const ProfileManager game;
    CHECK(emulator.AreUsersTemporary());
    CHECK(emulator.GetLastOpenedUser().IsValid());
    CHECK(emulator.GetLastOpenedUser() == game.GetLastOpenedUser());
    REQUIRE(emulator.CreateNewUser(UUID::MakeRandom(), "Second").IsSuccess());
    emulator.WriteUserSaveFile();
    CHECK_FALSE(fs::exists(ProfilesFile()));
}

TEST_CASE("Damaged profiles files do not replace each other", "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    for (const auto& damaged : {"one", "two"}) {
        SetContents(ProfilesFile(), damaged);
        CHECK(ProfileManager{}.GetUserCount() == 1);
    }
    CHECK(Contents(Beside("profiles.dat.damaged")) == "one");
    CHECK(Contents(Beside("profiles.dat.damaged2")) == "two");
    CHECK(FilesBeside(ProfilesFile()) == 3);
}

TEST_CASE("A folder with the name of the copy does not count as one", "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const std::string damaged = GENERATE("", "damaged");
    SetContents(ProfilesFile(), damaged);
    fs::create_directories(Beside("profiles.dat.damaged"));

    CHECK_FALSE(ProfileManager{}.AreUsersTemporary());
    CHECK(fs::file_size(ProfilesFile()) == 0x650);
    CHECK(fs::is_directory(Beside("profiles.dat.damaged")));
    REQUIRE(fs::is_regular_file(Beside("profiles.dat.damaged2")));
    CHECK(Contents(Beside("profiles.dat.damaged2")) == damaged);
}

TEST_CASE("A damaged profiles file that cannot be replaced is copied only once",
          "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const auto protect = [](const fs::path& path, bool on) {
        fs::permissions(path,
                        fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write,
                        on ? fs::perm_options::remove : fs::perm_options::add);
    };
    const auto read = [&protect] {
        protect(ProfilesFile(), true);
        for (int reader = 0; reader < 3; ++reader) {
            CHECK(ProfileManager{}.AreUsersTemporary());
        }
        protect(ProfilesFile(), false);
    };

    SetContents(ProfilesFile(), "damaged");
    read();
    CHECK(Contents(ProfilesFile()) == "damaged");
    CHECK(Contents(Beside("profiles.dat.damaged")) == "damaged");
    CHECK(FilesBeside(ProfilesFile()) == 2);

    // Another one gets a copy of its own, also with the size and the time of the first,
    const auto time = fs::last_write_time(ProfilesFile());
    SetContents(ProfilesFile(), "DAMAGED");
    fs::last_write_time(ProfilesFile(), time);
    REQUIRE(fs::last_write_time(ProfilesFile()) == time);
    read();
    CHECK(Contents(Beside("profiles.dat.damaged")) == "damaged");
    CHECK(Contents(Beside("profiles.dat.damaged2")) == "DAMAGED");
    CHECK(FilesBeside(ProfilesFile()) == 3);

    // and so does one whose copy is gone.
    protect(Beside("profiles.dat.damaged2"), false); // copied with the file
    fs::remove(Beside("profiles.dat.damaged2"));
    read();
    CHECK(Contents(Beside("profiles.dat.damaged2")) == "DAMAGED");
    CHECK(FilesBeside(ProfilesFile()) == 3);

    // Every reading tries again to replace it.
    CHECK_FALSE(ProfileManager{}.AreUsersTemporary());
    CHECK(fs::file_size(ProfilesFile()) == 0x650);
    CHECK(FilesBeside(ProfilesFile()) == 3);
    protect(Beside("profiles.dat.damaged"), false);
    protect(Beside("profiles.dat.damaged2"), false);
}

TEST_CASE("A copy that differs only behind its first part does not count",
          "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    // Longer than a list, but without a player; the last byte is all that tells them apart.
    const std::string damaged = std::string(0x1FFF, '\0') + 'a';
    SetContents(Beside("profiles.dat.damaged"), std::string(0x1FFF, '\0') + 'b');
    SetContents(ProfilesFile(), damaged);
    CHECK_FALSE(ProfileManager{}.AreUsersTemporary());
    REQUIRE(fs::exists(Beside("profiles.dat.damaged2")));
    CHECK(Contents(Beside("profiles.dat.damaged2")) == damaged);
}

TEST_CASE("A damaged profiles file that cannot be kept aside is not replaced",
          "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const auto owner = UUID::MakeRandom();
    MakeSave(owner);
    Settings::values.current_user = 2;
    SetContents(ProfilesFile(), "damaged");
    // Every name for it is taken.
    fs::create_directories(Beside("profiles.dat.damaged"));
    for (int i = 2; i < 100; ++i) {
        fs::create_directories(Beside(fmt::format("profiles.dat.damaged{}", i)));
    }

    // The emulator and the game come to the same player, and the choice is not changed.
    for (int reader = 0; reader < 2; ++reader) {
        ProfileManager manager;
        CHECK(manager.AreUsersTemporary());
        CHECK(manager.GetLastOpenedUser() == owner);
        CHECK(manager.GetUser(2) == owner);
        CHECK(Settings::values.current_user.GetValue() == 2);
        manager.WriteUserSaveFile();
        CHECK(Contents(ProfilesFile()) == "damaged");
    }

    fs::remove(Beside("profiles.dat.damaged"));
    CHECK(ProfileManager{}.GetUser(0) == owner);
    CHECK(Contents(Beside("profiles.dat.damaged")) == "damaged");
    CHECK(fs::file_size(ProfilesFile()) == 0x650);
}

TEST_CASE("No more users are taken back than there is room for", "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    std::vector<UUID> users;
    for (int i = 0; i < 10; ++i) {
        users.push_back(UUID::MakeRandom());
        MakeSave(users.back(), i);
    }
    ProfileManager manager;
    CHECK(manager.GetUserCount() == Service::Account::MAX_USERS);
    const auto orphans = manager.FindOrphanedProfiles();
    CHECK(orphans.size() == 2);
    CHECK(Has(orphans, users[8]));
    CHECK(Has(orphans, users[9]));
}

TEST_CASE("Saves without a user are found in the save folder the player chose, and none is removed",
          "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const auto nand = Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir);
    const auto in_nand = UUID::MakeRandom();
    MakeSave(in_nand);
    fs::create_directories(nand / "chosen");
    Common::FS::SetEdenPath(Common::FS::EdenPath::SaveDir, nand / "chosen");

    ProfileManager manager;
    REQUIRE(manager.GetUserCount() == 1);
    CHECK_FALSE(manager.UserExists(in_nand)); // those are not the saves in use
    MakeSave(*manager.GetUser(0));

    const auto lost = UUID::MakeRandom();
    const auto with_size = UUID::MakeRandom();
    const auto only_size = UUID::MakeRandom();
    const auto empty = UUID::MakeRandom();
    const auto size_file = fs::path{"0100000000001000"} / FileSys::GetSaveDataSizeFileName();
    MakeSave(lost);
    MakeSave(with_size);
    SetContents(UserSaves(with_size) / size_file, "size");
    SetContents(UserSaves(only_size) / size_file, "size");
    fs::create_directories(UserSaves(empty) / "0100000000001000");

    const auto orphans = manager.FindOrphanedProfiles();
    CHECK(orphans.size() == 2);
    CHECK(Has(orphans, lost));
    CHECK(Has(orphans, with_size)); // a size file beside it does not hide a save
    CHECK(fs::exists(UserSaves(only_size) / size_file));
    CHECK(fs::exists(UserSaves(empty) / "0100000000001000"));
}

TEST_CASE("A profiles file that is there again is not replaced by a made-up user",
          "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const auto first = UUID::MakeRandom();
    const auto list = TwoUsers(first, UUID::MakeRandom());

    // No list, and a file in place of its folder: the new user cannot be saved.
    const auto folder = ProfilesFile().parent_path();
    SetContents(folder, "");
    ProfileManager manager;
    REQUIRE(manager.GetUserCount() == 1);
    fs::remove(folder);
    SetContents(ProfilesFile(), list);
    manager.WriteUserSaveFile();
    CHECK(Contents(ProfilesFile()) == list);
    CHECK(ProfileManager{}.GetUser(0) == first);
}

TEST_CASE("While the list of users cannot be read, nothing is changed and no save looks lost",
          "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const auto owner = UUID::MakeRandom();
    MakeSave(owner, 1);
    for (int i = 0; i < 9; ++i) { // more than the list has room for
        MakeSave(UUID::MakeRandom(), 10);
    }

    // Something is there, but not a file that can be read.
    fs::create_directories(ProfilesFile());
    for (const int chosen : {0, 1, 7}) {
        Settings::values.current_user = chosen;
        ProfileManager manager;
        CHECK(manager.AreUsersTemporary());
        CHECK(manager.GetLastOpenedUser() == owner); // for this session: the saves played last
        CHECK(manager.FindOrphanedProfiles().empty());
        CHECK(Settings::values.current_user.GetValue() == chosen);
        manager.WriteUserSaveFile();
        CHECK(fs::is_directory(ProfilesFile()));
        CHECK(FilesBeside(ProfilesFile()) == 1);
    }
}

TEST_CASE("A file where the profiles' folder has to be is moved aside, not removed",
          "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const auto in_the_way = Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
                            "system/save/8000000000000010";
    SetContents(in_the_way, "a console's own");
    const ProfileManager manager;
    CHECK(fs::file_size(ProfilesFile()) == 0x650);
    CHECK(Contents(in_the_way.parent_path() / "8000000000000010.old") == "a console's own");
}

TEST_CASE("The user profiles are saved whole and read back", "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const auto second = Common::UUID::MakeRandom();
    Common::UUID first;
    {
        ProfileManager manager;
        REQUIRE(manager.GetUserCount() == 1);
        first = *manager.GetUser(0);
        REQUIRE(manager.CreateNewUser(second, "Second").IsSuccess());
        manager.WriteUserSaveFile();
    }
    CHECK(fs::file_size(ProfilesFile()) == 0x650);
    CHECK(FilesBeside(ProfilesFile()) == 1); // no temporary file stays behind

    const ProfileManager manager;
    CHECK(manager.GetUserCount() == 2);
    CHECK(manager.UserExists(first));
    CHECK(manager.UserExists(second));
}

TEST_CASE("A profiles file that cannot be replaced keeps its users", "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    ProfileManager manager;
    const auto before = Contents(ProfilesFile());
    REQUIRE(before.size() == 0x650);

    // Write-protected: the new contents cannot take its place.
    fs::permissions(ProfilesFile(), fs::perms::owner_write | fs::perms::group_write |
                                        fs::perms::others_write,
                    fs::perm_options::remove);
    REQUIRE(manager.CreateNewUser(Common::UUID::MakeRandom(), "Second").IsSuccess());
    manager.WriteUserSaveFile();
    CHECK(Contents(ProfilesFile()) == before);
    CHECK(FilesBeside(ProfilesFile()) == 1);

    // Still waiting to be saved: the next try does it.
    fs::permissions(ProfilesFile(), fs::perms::owner_write, fs::perm_options::add);
    manager.WriteUserSaveFile();
    CHECK(ProfileManager{}.GetUserCount() == 2);
}

#ifdef _WIN32
TEST_CASE("A profiles file that another program holds is not replaced by a new user",
          "[core][profile_manager]") {
    const ScopedSystemTestContext environment;
    const auto user = Common::UUID::MakeRandom();
    const auto owner = Common::UUID::MakeRandom();
    const auto before = TwoUsers(user, owner);
    SetContents(ProfilesFile(), before);
    MakeSave(owner);
    Settings::values.current_user = 1;

    std::FILE* const held = _wfsopen(ProfilesFile().c_str(), L"rb", _SH_DENYRW);
    REQUIRE(held != nullptr);
    ProfileManager blind;
    // It goes on with the user who has saves, which it does not write over the ones it could not
    // read: not now, and not once the file is free again.
    CHECK(blind.AreUsersTemporary());
    CHECK(blind.GetLastOpenedUser() == owner);
    CHECK_FALSE(blind.UserExists(user));
    REQUIRE(std::fclose(held) == 0);
    REQUIRE(blind.CreateNewUser(Common::UUID::MakeRandom(), "Second").IsSuccess());
    blind.WriteUserSaveFile();
    CHECK(Contents(ProfilesFile()) == before);

    // Reading it again ends that.
    blind.ResetUserSaveFile();
    CHECK(blind.UserExists(user));
    REQUIRE(blind.CreateNewUser(Common::UUID::MakeRandom(), "Third").IsSuccess());
    blind.WriteUserSaveFile();
    CHECK(ProfileManager{}.GetUserCount() == 3);
}
#endif
