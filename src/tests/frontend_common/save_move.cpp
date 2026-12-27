// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Whatever step fails, and wherever the program ends, the old saves and those already at the new
// place stay as they were, and no half of a copy is taken for saves.

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "frontend_common/save_move.h"
#include "tests/common/restore_eden_path.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <sys/stat.h>
#ifdef __linux__
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif
#endif

namespace {

namespace fs = std::filesystem;
using FrontendCommon::SaveHook;
using FrontendCommon::SavesFound;
using FrontendCommon::SaveStep;
using FrontendCommon::SaveTarget;
using Contents = std::map<std::string, std::string>;

/// Thrown from a step: the program ends there, and nothing after it runs.
struct ProgramEnd {};

const std::string Profile = "0000000000000000/00000000000000010000000000000000/";

struct SaveDirs {
    SaveDirs() {
        fs::create_directories(from);
        fs::create_directories(to);
        Write(from, Profile + "0400486024DEC000/file.bin", "old zelda");
        Write(from, Profile + "0100000000010000/deep/file.bin", "old other");
    }
    ~SaveDirs() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    SaveDirs(const SaveDirs&) = delete;
    SaveDirs& operator=(const SaveDirs&) = delete;

    static void Write(const fs::path& directory, const std::string& name, const std::string& text) {
        const fs::path path = FrontendCommon::SaveFolder(directory) / name;
        fs::create_directories(path.parent_path());
        std::ofstream{path, std::ios::binary} << text;
    }

    /// Every file of the saves with what is in it
    static Contents Read(const fs::path& directory) {
        Contents files;
        const fs::path folder = FrontendCommon::SaveFolder(directory);
        if (!fs::exists(folder)) {
            return files;
        }
        for (const auto& entry : fs::recursive_directory_iterator{folder}) {
            if (entry.is_regular_file()) {
                std::ifstream file{entry.path(), std::ios::binary};
                files[entry.path().lexically_relative(folder).generic_string()] =
                    std::string(std::istreambuf_iterator<char>{file}, {});
            }
        }
        return files;
    }

    /// Fills the new place too, with a save of the same game and one of another
    void FillTarget() const {
        Write(to, Profile + "0400486024DEC000/other name.bin", "there zelda");
        Write(to, Profile + "01007EF00011E000/file.bin", "there third");
    }

    /// The names in a folder, sorted, with "copy" for the folder a copy is made in
    static std::vector<std::string> Names(const fs::path& folder) {
        std::vector<std::string> names;
        for (const auto& entry : fs::directory_iterator{folder}) {
            const std::string name = entry.path().filename().string();
            names.push_back(name.starts_with(".lichii-copy-") ? "copy" : name);
        }
        std::ranges::sort(names);
        return names;
    }

    const fs::path root =
        fs::temp_directory_path() / fmt::format("lichii-save-move-{:08x}", std::random_device{}());
    const fs::path from = root / u8"old ゼルダ";
    const fs::path to = root / "new";
    const Contents Old{{Profile + "0400486024DEC000/file.bin", "old zelda"},
                       {Profile + "0100000000010000/deep/file.bin", "old other"}};
    const Contents There{{Profile + "0400486024DEC000/other name.bin", "there zelda"},
                         {Profile + "01007EF00011E000/file.bin", "there third"}};
    // The save both have comes from the old place, not mixed of the two
    const Contents Both{{Profile + "0400486024DEC000/file.bin", "old zelda"},
                        {Profile + "0100000000010000/deep/file.bin", "old other"},
                        {Profile + "01007EF00011E000/file.bin", "there third"}};
};

SaveHook FailAt(int number) {
    return [count = 0, number](SaveStep) mutable { return ++count != number; };
}

SaveHook EndAt(int number) {
    return [count = 0, number](SaveStep) mutable -> bool {
        if (++count == number) {
            throw ProgramEnd{};
        }
        return true;
    };
}

using Names = std::vector<std::string>;

/// Makes `link` lead to a folder. On Windows it is a junction, as only some users may make a
/// symbolic link there.
bool LinkFolder(const fs::path& folder, const fs::path& link) {
    std::error_code ec;
#ifdef _WIN32
    const std::wstring shown = fs::canonical(folder).wstring();
    const std::wstring leads_to = L"\\??\\" + shown;
    const auto size = [](const std::wstring& text) {
        return static_cast<WORD>(text.size() * sizeof(wchar_t));
    };
    // The rest of a REPARSE_DATA_BUFFER, which the Windows headers for programs do not have:
    // where the two names are, and their sizes. A zero stands behind each name.
    const WORD places[]{0, size(leads_to), static_cast<WORD>(size(leads_to) + sizeof(wchar_t)),
                        size(shown)};
    const std::wstring names = leads_to + L'\0' + shown + L'\0';
    const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
    const WORD sizes[]{static_cast<WORD>(sizeof(places) + size(names)), 0};
    std::string data;
    data.append(reinterpret_cast<const char*>(&tag), sizeof(tag));
    data.append(reinterpret_cast<const char*>(sizes), sizeof(sizes));
    data.append(reinterpret_cast<const char*>(places), sizeof(places));
    data.append(reinterpret_cast<const char*>(names.data()), size(names));

    if (!fs::create_directory(link, ec)) {
        return false;
    }
    const HANDLE file =
        CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD unused{};
    const BOOL made =
        DeviceIoControl(file, FSCTL_SET_REPARSE_POINT, data.data(),
                        static_cast<DWORD>(data.size()), nullptr, 0, &unused, nullptr);
    CloseHandle(file);
    return made != FALSE;
#else
    fs::create_directory_symlink(folder, link, ec);
    return !ec;
#endif
}

} // Anonymous namespace

TEST_CASE("A copy cannot recreate a disconnected save destination",
          "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const auto before = SaveDirs::Read(dirs.from);
    std::string error;
    REQUIRE(FrontendCommon::LookAtSaveTarget(dirs.from, dirs.to, error) == SaveTarget::Free);
    const auto offline = dirs.root / "offline";
    fs::rename(dirs.to, offline);
    CHECK(FrontendCommon::LookAtSaveTarget(dirs.from, dirs.to, error) == SaveTarget::CannotCheck);
    CHECK_FALSE(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
    CHECK_FALSE(fs::exists(dirs.to));
    CHECK(SaveDirs::Read(dirs.from) == before);

    fs::rename(offline, dirs.to);
    error.clear();
    REQUIRE(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
    CHECK(SaveDirs::Read(dirs.to) == before);
}

TEST_CASE("A missing save root blocks play until it returns", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const auto disconnected = dirs.root / "offline";
    fs::rename(dirs.from, disconnected);
    FrontendCommon::SaveTreeMark active;
    CHECK_FALSE(active.PrepareForWrite(dirs.from));
    REQUIRE_FALSE(fs::exists(dirs.from));
    fs::rename(disconnected, dirs.from);
    REQUIRE(active.PrepareForWrite(dirs.from));
    CHECK(SaveDirs::Read(dirs.from) == dirs.Old);
}

TEST_CASE("Saves are copied to a place without any", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    SECTION("Nothing there") {}
    SECTION("An empty save folder there") {
        fs::create_directories(FrontendCommon::SaveFolder(dirs.to));
    }
    std::string error;
    CHECK(FrontendCommon::LookForSaves(dirs.from, error) == SavesFound::Some);
    CHECK(FrontendCommon::LookAtSaveTarget(dirs.from, dirs.to, error) == SaveTarget::Free);
    CHECK(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
    CHECK(SaveDirs::Read(dirs.to) == dirs.Old);
    CHECK(SaveDirs::Read(dirs.from) == dirs.Old);
    CHECK(SaveDirs::Names(dirs.to / "user") == Names{"save"});
}

TEST_CASE("Migration uses the factory spelling for account and device folders",
          "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const std::string title = "0100000000012300/0/Device/Keep.bin";
    const std::string user = "abcdef01000000000000000000000000/";
    SaveDirs::Write(dirs.from, "DEVICE/" + title, "device");
    SaveDirs::Write(dirs.from, "Account/" + user + title, "account");
    const auto before = SaveDirs::Read(dirs.from);
    std::string error;
    fs::path result;
    SECTION("Copy") {
        REQUIRE(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
        result = dirs.to;
    }
    SECTION("Combine") {
        dirs.FillTarget();
        result = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
        REQUIRE_FALSE(result.empty());
        CHECK(SaveDirs::Read(dirs.to) == dirs.There);
    }
    const auto copied = SaveDirs::Read(result);
    CHECK(copied.at("device/" + title) == "device");
    CHECK(copied.at("account/" + user + title) == "account");
    CHECK(SaveDirs::Read(dirs.from) == before);
}

TEST_CASE("A renamed device folder cannot hide the current destination save",
          "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const std::string title = "0100000000012300/0/data";
    SaveDirs::Write(dirs.from, "DEVICE/" + title, "source");
    SaveDirs::Write(dirs.to, "device/" + title, "current");
    const auto before = SaveDirs::Read(dirs.from);
    const auto there = SaveDirs::Read(dirs.to);
    std::string error;
    const auto result = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
    if (fs::exists(FrontendCommon::SaveFolder(dirs.from) / "device" / title)) {
        REQUIRE_FALSE(result.empty());
        CHECK(SaveDirs::Read(result).at("device/" + title) == "source");
    } else {
        CHECK(result.empty());
        CHECK(error.find("hide another save") != std::string::npos);
    }
    CHECK(SaveDirs::Read(dirs.from) == before);
    CHECK(SaveDirs::Read(dirs.to) == there);
}

TEST_CASE("Migration spells save IDs as the factory opens them", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const std::string legacy = "0000000000000000/abcdef01000000000000000000000000/";
    const std::string canonical = "0000000000000000/ABCDEF01000000000000000000000000/";
    const std::string mixed = "0400486024dec000/";
    const std::string game = "0400486024DEC000/";
    const std::string payload = "abcdef0100000000/Mixed.bin";
    SaveDirs::Write(dirs.from, legacy + mixed + payload, "legacy");
    SaveDirs::Write(dirs.from, "device/" + mixed + "0/" + payload, "device");
    SaveDirs::Write(dirs.from, "account/ABCDEF01000000000000000000000000/" + mixed + "0/data",
                    "account");
    const auto before = SaveDirs::Read(dirs.from);
    std::string error;
    fs::path result;
    SECTION("Copy") {
        REQUIRE(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
        result = dirs.to;
    }
    SECTION("Combine") {
        dirs.FillTarget();
        result = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
        REQUIRE_FALSE(result.empty());
        CHECK(SaveDirs::Read(dirs.to) == dirs.There);
    }
    SECTION("A renamed legacy source cannot displace a canonical destination") {
        SaveDirs::Write(dirs.to, canonical + game + "current.bin", "current");
        const auto there = SaveDirs::Read(dirs.to);
        const auto both = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
        if (fs::exists(FrontendCommon::SaveFolder(dirs.from) / (canonical + game + payload))) {
            REQUIRE_FALSE(both.empty());
            const auto saved = SaveDirs::Read(both);
            CHECK(saved.at(canonical + game + payload) == "legacy");
            CHECK_FALSE(saved.contains(canonical + game + "current.bin"));
        } else {
            CHECK(both.empty());
            CHECK(error.find("hide another save") != std::string::npos);
        }
        CHECK(SaveDirs::Read(dirs.from) == before);
        CHECK(SaveDirs::Read(dirs.to) == there);
        return;
    }
    SECTION("A copied future save cannot become active over a legacy save") {
        SaveDirs::Write(dirs.from, "0000000000000000/00000000000000000000000000000000/" +
                                       game + "current.bin", "current");
        const auto active = "device/" + game + "0/" + payload;
        if (fs::exists(FrontendCommon::SaveFolder(dirs.from) / active)) {
            REQUIRE(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
            CHECK(SaveDirs::Read(dirs.to).at(active) == "device");
        } else {
            CHECK_FALSE(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
            CHECK(error.find("hide another save") != std::string::npos);
            CHECK_FALSE(fs::exists(FrontendCommon::SaveFolder(dirs.to)));
        }
        return;
    }
    // Check the actual entries even when the local filesystem ignores case.
    const auto copied = SaveDirs::Read(result);
    CHECK(copied.at(canonical + game + payload) == "legacy");
    CHECK(copied.at("device/" + game + "0/" + payload) == "device");
    CHECK(copied.at("account/abcdef01000000000000000000000000/" + game + "0/data") == "account");
    CHECK(SaveDirs::Read(dirs.from) == before);
}

TEST_CASE("A save move that fails at any step changes nothing", "[frontend_common][save_move]") {
    // Two files copied, two compared, put in place
    for (int number = 1; number <= 5; ++number) {
        CAPTURE(number);
        const SaveDirs dirs;
        std::string error;
        CHECK_FALSE(FrontendCommon::CopySaves(dirs.from, dirs.to, FailAt(number), error));
        CHECK_FALSE(error.empty());
        CHECK(SaveDirs::Read(dirs.from) == dirs.Old);
        CHECK(SaveDirs::Names(dirs.to / "user").empty());
        CHECK(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
        CHECK(SaveDirs::Read(dirs.to) == dirs.Old);
    }
}

TEST_CASE("Wherever the program ends, no half of a save move is used",
          "[frontend_common][save_move]") {
    for (int number = 1; number <= 5; ++number) {
        CAPTURE(number);
        const SaveDirs dirs;
        std::string error;
        CHECK_THROWS_AS(FrontendCommon::CopySaves(dirs.from, dirs.to, EndAt(number), error),
                        ProgramEnd);
        CHECK(SaveDirs::Read(dirs.from) == dirs.Old);
        CHECK(SaveDirs::Names(dirs.to / "user") == Names{"copy"});
        // It is not taken for saves, and trying again works. What was left stays there.
        CHECK(FrontendCommon::LookAtSaveTarget(dirs.from, dirs.to, error) == SaveTarget::Free);
        CHECK(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
        CHECK(SaveDirs::Read(dirs.to) == dirs.Old);
        CHECK(SaveDirs::Names(dirs.to / "user") == Names{"copy", "save"});
    }
}

TEST_CASE("A copy of saves that change meanwhile is not used", "[frontend_common][save_move]") {
    const std::string other = Profile + "0100000000010000/deep/file.bin";
    // Before each step: two files copied, two compared, put in place (the last one there is)
    for (int number = 1; number <= 5; ++number) {
        for (const char* const name : {"new save.bin", "0400486024DEC000/file.bin"}) {
            CAPTURE(number, name);
            const SaveDirs dirs;
            std::string error;
            int count = 0;
            CHECK_FALSE(FrontendCommon::CopySaves(
                dirs.from, dirs.to,
                [&](SaveStep) {
                    if (++count == number) { // As a game in another window does
                        SaveDirs::Write(dirs.from, Profile + name, "written just now");
                    }
                    return true;
                },
                error));
            CHECK_FALSE(error.empty());
            CHECK(SaveDirs::Names(dirs.to / "user").empty());
            CHECK(SaveDirs::Read(dirs.from).at(Profile + name) == "written just now");
            CHECK(SaveDirs::Read(dirs.from).at(other) == "old other");
        }
    }
}

TEST_CASE("A same-size rewrite with its old time is caught before installation",
          "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const auto name = Profile + "0400486024DEC000/file.bin";
    const auto file = FrontendCommon::SaveFolder(dirs.from) / name;
    const auto time = fs::last_write_time(file);
    std::string error;
    bool final_check = false;
    const auto change = [&](SaveStep step) {
        CHECK_FALSE(final_check);
        if (step == SaveStep::PutInPlace) {
            final_check = true;
            SaveDirs::Write(dirs.from, name, "new zelda");
            fs::last_write_time(file, time);
        }
        return true;
    };
    CHECK_FALSE(FrontendCommon::CopySaves(dirs.from, dirs.to, change, error));
    CHECK(final_check);
    CHECK_FALSE(fs::exists(FrontendCommon::SaveFolder(dirs.to)));
    CHECK(SaveDirs::Read(dirs.from).at(name) == "new zelda");
}

TEST_CASE("An inactive source cannot displace an active mixed-case destination",
          "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const std::string game = "0400486024DEC000";
    std::string error;
    // Change only an empty directory in the disposable fixture. Check actual
    // lookups below since per-directory case policies are optional.
    const auto source = FrontendCommon::SaveFolder(dirs.from) / "device";
    const auto target = FrontendCommon::SaveFolder(dirs.to) / "device";
    REQUIRE(fs::create_directories(source));
    REQUIRE(fs::create_directories(target));
#if defined(_WIN32) && defined(NTDDI_WIN10_19H1) && NTDDI_VERSION >= NTDDI_WIN10_19H1 && \
    defined(FILE_CS_FLAG_CASE_SENSITIVE_DIR)
    const HANDLE folder = CreateFileW(source.c_str(), FILE_WRITE_ATTRIBUTES,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (folder != INVALID_HANDLE_VALUE) {
        FILE_CASE_SENSITIVE_INFO info{FILE_CS_FLAG_CASE_SENSITIVE_DIR};
        (void)SetFileInformationByHandle(folder, FileCaseSensitiveInfo, &info, sizeof(info));
        CloseHandle(folder);
    }
#elif defined(__linux__) && defined(FS_CASEFOLD_FL)
    const int fd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        int flags{};
        if (::ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0) {
            flags |= FS_CASEFOLD_FL;
            (void)::ioctl(fd, FS_IOC_SETFLAGS, &flags);
        }
        ::close(fd);
    }
#endif
    const std::string mixed = "device/0400486024dec000/0/";
    SaveDirs::Write(dirs.from, mixed + "stale.bin", "stale");
    SaveDirs::Write(dirs.to, mixed + "current.bin", "current");
    const auto before = SaveDirs::Read(dirs.from);
    const auto there = SaveDirs::Read(dirs.to);
    REQUIRE(before.at(mixed + "stale.bin") == "stale");
    REQUIRE(there.at(mixed + "current.bin") == "current");
    if (fs::exists(source / game / "0") || !fs::exists(target / game / "0")) {
        SKIP("The temporary volume does not provide these two case policies");
    }
    CHECK(FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error).empty());
    CHECK(error.find("hide another save") != std::string::npos);
    CHECK(SaveDirs::Read(dirs.from) == before);
    CHECK(SaveDirs::Read(dirs.to) == there);
    CHECK(SaveDirs::Names(dirs.to) == Names{"user"});
}

TEST_CASE("Combine respects the source game across save layouts", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const std::string account = "account/00000000000000000100000000000000/";
    const std::string other = "account/00000000000000010000000000000000/";
    const std::string game = "0400486024DEC000/";
    const std::string empty = "01007EF00011E000/";
    fs::create_directories(FrontendCommon::SaveFolder(dirs.from) / (Profile + empty));
    SaveDirs::Write(dirs.to, other + game + "0/new.bin", "other profile");
    SaveDirs::Write(dirs.to, Profile + empty + "new.bin", "empty in source");
    SaveDirs::Write(dirs.to, Profile + "0400486024DEC001/file.bin", "another program");
    std::string error;
    SECTION("An empty account title parent cannot stand in for its numbered save") {
        fs::create_directories(FrontendCommon::SaveFolder(dirs.from) / (account + game));
        SaveDirs::Write(dirs.to, account + game + "0/new.bin", "shared");
        CHECK(FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error).empty());
        CHECK(error.find("shared save") != std::string::npos);
        CHECK(SaveDirs::Read(dirs.from) == dirs.Old);
        CHECK(SaveDirs::Read(dirs.to).at(account + game + "0/new.bin") == "shared");
        CHECK(SaveDirs::Names(dirs.to) == Names{"user"});
    }
    SECTION("A device title parent without a numbered save leaves the other save available") {
        const std::string device = "device/" + game;
        fs::create_directories(FrontendCommon::SaveFolder(dirs.from) / device);
        SaveDirs::Write(dirs.to, device + "0/new.bin", "shared");
        const auto both = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
        REQUIRE_FALSE(both.empty());
        CHECK(SaveDirs::Read(both).at(device + "0/new.bin") == "shared");
    }
    SECTION("Changing case cannot activate a stale save over a legacy save") {
        const std::string legacy = "0000000000000000/00000000000000000000000000000000/";
        const auto check_side = [&](const fs::path& side) {
            SaveDirs::Write(side, legacy + game + "current.bin", "current");
            SaveDirs::Write(side, "device/0400486024dec000/0/stale.bin", "stale");
            const auto before = SaveDirs::Read(side);
            const auto both = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
            const auto active = "device/" + game + "0/stale.bin";
            if (fs::exists(FrontendCommon::SaveFolder(side) / active)) {
                REQUIRE_FALSE(both.empty());
                const auto saved = SaveDirs::Read(both);
                CHECK(saved.at(active) == "stale");
                CHECK(saved.at(legacy + game + "current.bin") == "current");
            } else {
                CHECK(both.empty());
                CHECK(error.find("hide another save") != std::string::npos);
                CHECK(SaveDirs::Names(dirs.to) == Names{"user"});
            }
            CHECK(SaveDirs::Read(side) == before);
        };
        SECTION("Both saves at the source") {
            check_side(dirs.from);
        }
        SECTION("Both saves at the destination") {
            check_side(dirs.to);
        }
    }
    SECTION("A canonical source wins over a stale lowercase destination") {
        SaveDirs::Write(dirs.from, "device/" + game + "0/current.bin", "current");
        SaveDirs::Write(dirs.to, "device/0400486024dec000/0/stale.bin", "stale");
        const auto both = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
        REQUIRE_FALSE(both.empty());
        const auto combined = SaveDirs::Read(both);
        CHECK(combined.at("device/" + game + "0/current.bin") == "current");
        CHECK_FALSE(combined.contains("device/" + game + "0/stale.bin"));
        CHECK(combined.at(other + game + "0/new.bin") == "other profile");
    }
    SECTION("A renamed source cannot displace either destination layout") {
        SaveDirs::Write(dirs.from, "device/0400486024dec000/0/stale.bin", "stale");
        SECTION("Legacy") {
            SaveDirs::Write(dirs.to, "0000000000000000/00000000000000000000000000000000/" +
                                         game + "current.bin", "current");
        }
        SECTION("Numbered") {
            SaveDirs::Write(dirs.to, "device/" + game + "0/current.bin", "current");
        }
        const auto before = SaveDirs::Read(dirs.to);
        const auto both = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
        const auto active = "device/" + game + "0/stale.bin";
        if (fs::exists(FrontendCommon::SaveFolder(dirs.from) / active)) {
            REQUIRE_FALSE(both.empty());
            const auto saved = SaveDirs::Read(both);
            CHECK(saved.at(active) == "stale");
            CHECK_FALSE(saved.contains("device/" + game + "0/current.bin"));
            CHECK_FALSE(saved.contains("0000000000000000/00000000000000000000000000000000/" +
                                       game + "current.bin"));
        } else {
            CHECK(both.empty());
            CHECK(error.find("hide another save") != std::string::npos);
        }
        CHECK(SaveDirs::Read(dirs.to) == before);
    }
    SECTION("Mixed case title parents keep the numbered save at the factory path") {
        const std::string mixed = "0400486024dec000/";
        const std::string user = "account/abcdef01000000000000000000000000/";
        const std::string upper = "account/ABCDEF01000000000000000000000000/";
        fs::create_directories(FrontendCommon::SaveFolder(dirs.from) / ("device/" + game));
        fs::create_directories(FrontendCommon::SaveFolder(dirs.from) / (upper + mixed));
        SaveDirs::Write(dirs.to, "device/" + mixed + "0/new.bin", "device");
        SaveDirs::Write(dirs.to, user + game + "0/New.bin", "account");
        const auto both = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
        REQUIRE_FALSE(both.empty());
        const auto combined = SaveDirs::Read(both);
        CHECK(combined.at("device/" + game + "0/new.bin") == "device");
        CHECK(combined.at(user + game + "0/New.bin") == "account");
    }
    SECTION("A shared save may also serve an ID with no legacy entry") {
        SaveDirs::Write(dirs.to, account + game + "0/new.bin", "shared");
        const auto before = SaveDirs::Read(dirs.to);
        CHECK(FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error).empty());
        CHECK(error.find("shared save") != std::string::npos);
        CHECK(SaveDirs::Read(dirs.to) == before);
        CHECK(SaveDirs::Read(dirs.from) == dirs.Old);
        CHECK(SaveDirs::Names(dirs.to) == Names{"user"});
        return;
    }
    SECTION("Other profiles and distinct legacy programs can be combined") {
        const auto both = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
        REQUIRE_FALSE(both.empty());
        const auto combined = SaveDirs::Read(both);
        CHECK(combined.at(Profile + game + "file.bin") == "old zelda");
        CHECK_FALSE(fs::exists(FrontendCommon::SaveFolder(both) / (account + game + "0")));
        CHECK(combined.at(other + game + "0/new.bin") == "other profile");
        CHECK(fs::is_empty(FrontendCommon::SaveFolder(both) / (Profile + empty)));
        CHECK(combined.at(Profile + "0400486024DEC001/file.bin") == "another program");
        CHECK(SaveDirs::Read(dirs.to).size() == 3);
    }
}

#ifdef _WIN32
TEST_CASE("Flushing a read-only save preserves its attributes", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const auto relative = Profile + "0400486024DEC000/file.bin";
    const auto source = FrontendCommon::SaveFolder(dirs.from) / relative;
    const auto attributes = GetFileAttributesW(source.c_str());
    REQUIRE(attributes != INVALID_FILE_ATTRIBUTES);
    REQUIRE(SetFileAttributesW(source.c_str(), attributes | FILE_ATTRIBUTE_READONLY));
    std::string error;
    fs::path result;
    SECTION("Copy") {
        CHECK(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
        result = dirs.to;
    }
    SECTION("Combine") {
        dirs.FillTarget();
        result = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
        CHECK_FALSE(result.empty());
    }
    CHECK(GetFileAttributesW(source.c_str()) == (attributes | FILE_ATTRIBUTE_READONLY));
    CHECK(SetFileAttributesW(source.c_str(), attributes));
    if (!result.empty()) {
        const auto copy = FrontendCommon::SaveFolder(result) / relative;
        const auto copied = GetFileAttributesW(copy.c_str());
        REQUIRE(copied != INVALID_FILE_ATTRIBUTES);
        CHECK((copied & FILE_ATTRIBUTE_READONLY) != 0);
        CHECK(SetFileAttributesW(copy.c_str(), attributes));
    }
}
#else
TEST_CASE("Publication flushes linked destination folders", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const auto alias = dirs.root / "alias";
    std::string error;
    fs::create_directory_symlink(dirs.to, alias);
    SECTION("Linked destination") {
        CHECK(FrontendCommon::CopySaves(dirs.from, alias, {}, error));
        CHECK(SaveDirs::Read(dirs.to) == dirs.Old);
    }
    SECTION("Linked user folder") {
        fs::create_directory(dirs.root / "user");
        fs::create_directory_symlink(dirs.root / "user", dirs.to / "user");
        CHECK(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
        CHECK(SaveDirs::Read(dirs.to) == dirs.Old);
    }
    SECTION("Combine") {
        dirs.FillTarget();
        const auto combined = FrontendCommon::CombineSaves(dirs.from, alias, {}, error);
        REQUIRE_FALSE(combined.empty());
        CHECK(SaveDirs::Read(combined) == dirs.Both);
    }
}
#endif

TEST_CASE("Saves at the new place are never written to", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    dirs.FillTarget();
    std::string error;
    CHECK(FrontendCommon::LookAtSaveTarget(dirs.from, dirs.to, error) == SaveTarget::Filled);

    SECTION("They are no free place") {
        CHECK_FALSE(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
        CHECK_FALSE(error.empty());
        CHECK(SaveDirs::Names(dirs.to / "user") == Names{"save"});
    }

    SECTION("Both are combined in a new folder") {
        fs::create_directories(dirs.to / "Lichii saves"); // Another one's
        const fs::path both = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
        CHECK((both == dirs.to / "Lichii saves (2)"));
        CHECK(SaveDirs::Read(both) == dirs.Both);
        CHECK(fs::is_empty(dirs.to / "Lichii saves"));
        CHECK(SaveDirs::Names(dirs.to) == Names{"Lichii saves", "Lichii saves (2)", "user"});
    }

    CHECK(SaveDirs::Read(dirs.to) == dirs.There);
    CHECK(SaveDirs::Read(dirs.from) == dirs.Old);
}

TEST_CASE("What appears at the new place meanwhile stays", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const fs::path target = FrontendCommon::SaveFolder(dirs.to);
    const auto copy_while = [&dirs](const std::function<void()>& act) {
        std::string error;
        const bool copied = FrontendCommon::CopySaves(
            dirs.from, dirs.to,
            [&act](SaveStep step) {
                if (step == SaveStep::PutInPlace) {
                    act();
                }
                return true;
            },
            error);
        CHECK(copied == error.empty());
        return copied;
    };
    const auto check_the_rest = [&dirs] {
        CHECK(SaveDirs::Names(dirs.to / "user") == Names{"save"});
        CHECK(SaveDirs::Read(dirs.from) == dirs.Old);
    };

    SECTION("Saves") {
        CHECK_FALSE(copy_while([&dirs] { dirs.FillTarget(); }));
        CHECK(SaveDirs::Read(dirs.to) == dirs.There);
        check_the_rest();
    }
    SECTION("A file") {
        CHECK_FALSE(copy_while([&target] { std::ofstream{target} << "a file"; }));
        CHECK(fs::is_regular_file(target));
        CHECK(fs::file_size(target) == 6);
        check_the_rest();
    }
    SECTION("An empty file") {
        CHECK_FALSE(copy_while([&target] { std::ofstream{target}; }));
        CHECK(fs::is_regular_file(target));
        check_the_rest();
    }
    SECTION("A link to an empty folder") {
        const fs::path elsewhere = dirs.root / "elsewhere";
        fs::create_directory(elsewhere);
        bool linked = false;
        CHECK_FALSE(copy_while([&] { linked = LinkFolder(elsewhere, target); }));
        REQUIRE(linked);
        CHECK(fs::equivalent(target, elsewhere)); // The link is still there
        CHECK(fs::is_empty(elsewhere));
        check_the_rest();
    }
}

TEST_CASE("Only an empty folder is removed", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const fs::path folder = dirs.root / "folder";
    fs::create_directory(folder);
    std::ofstream{folder / "file"} << "text";
    CHECK_FALSE(FrontendCommon::RemoveEmptyFolder(folder));
    CHECK_FALSE(FrontendCommon::RemoveEmptyFolder(folder / "file"));
    CHECK(fs::file_size(folder / "file") == 4);
    CHECK_FALSE(FrontendCommon::RemoveEmptyFolder(dirs.root / "missing"));
    fs::remove(folder / "file");

    REQUIRE(LinkFolder(folder, dirs.root / "link"));
    CHECK_FALSE(FrontendCommon::RemoveEmptyFolder(dirs.root / "link"));
    CHECK(fs::equivalent(dirs.root / "link", folder));
    CHECK(FrontendCommon::RemoveEmptyFolder(folder));
    CHECK_FALSE(fs::exists(folder));
}

#ifndef _WIN32
TEST_CASE("A staged and published save tree stays private", "[frontend_common][save_move]") {
    for (const bool combine : {false, true}) {
        const SaveDirs dirs;
        if (combine) {
            dirs.FillTarget();
        }
        bool seen = false;
        const auto private_root = [](const fs::path& path) {
            return (fs::status(path).permissions() & (fs::perms::group_all |
                    fs::perms::others_all)) == fs::perms::none;
        };
        const auto inspect = [&](SaveStep) {
            const auto parent = combine ? dirs.to : FrontendCommon::SaveFolder(dirs.to).parent_path();
            for (const auto& entry : fs::directory_iterator{parent}) {
                if (entry.path().filename().string().starts_with(".lichii-copy-")) {
                    seen = true;
                    CHECK(private_root(entry.path()));
                }
            }
            return true;
        };
        std::string error;
        if (combine) {
            const auto both = FrontendCommon::CombineSaves(dirs.from, dirs.to, inspect, error);
            REQUIRE(!both.empty());
            CHECK(private_root(both));
        } else {
            REQUIRE(FrontendCommon::CopySaves(dirs.from, dirs.to, inspect, error));
            CHECK(private_root(FrontendCommon::SaveFolder(dirs.to)));
        }
        CHECK(seen);
    }
}
#endif

#ifdef _WIN32
// Run this case only as a peer of the test below. Its working directory supplies
// isolated names so the test never takes the actual application's marks.
TEST_CASE("Check save move marks in a second process", "[.save_move_peer]") {
    const auto name = fs::current_path().filename().string();
    REQUIRE(name.starts_with("lichii-save-move-"));
    FrontendCommon::RunningMark peer{name};
    REQUIRE(peer.Registered());
    CHECK(peer.OtherRuns());
    CHECK(FrontendCommon::RunningMark::MigrationPending(name + "-move"));
}

TEST_CASE("A second process sees a save migration until commit", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const auto name = dirs.root.filename().string();
    FrontendCommon::RunningMark running{name};
    REQUIRE(running.Registered());
    CHECK_FALSE(FrontendCommon::RunningMark::MigrationPending(name + "-move"));
    {
        FrontendCommon::RunningMark migration{name + "-move",
                                              FrontendCommon::RunningMark::Kind::Migration};
        REQUIRE(migration.Registered());
        std::wstring exe(32768, L'\0');
        const DWORD len = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
        REQUIRE(len > 0);
        REQUIRE(len < exe.size());
        exe.resize(len);
        std::wstring command = L"\"" + exe + L"\" \"Check save move marks in a second process\"";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        REQUIRE(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE,
                               CREATE_NO_WINDOW, nullptr, dirs.root.c_str(), &startup, &process));
        CloseHandle(process.hThread);
        const auto wait = WaitForSingleObject(process.hProcess, 15000);
        if (wait != WAIT_OBJECT_0) {
            TerminateProcess(process.hProcess, 1);
            WaitForSingleObject(process.hProcess, 5000);
        }
        DWORD code = 1;
        const auto read = GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hProcess);
        REQUIRE(wait == WAIT_OBJECT_0);
        REQUIRE(read);
        REQUIRE(code == 0);
    }
    CHECK_FALSE(FrontendCommon::RunningMark::MigrationPending(name + "-move"));
}
#endif

TEST_CASE("Another Lichii that runs is noticed", "[frontend_common][save_move]") {
#ifndef _WIN32
    const SaveDirs dirs;
    using Common::FS::EdenPath;
    struct RestoreConfig {
        fs::path path = Common::FS::GetEdenPath(EdenPath::ConfigDir);
        ~RestoreConfig() {
            Tests::RestoreEdenPath(EdenPath::ConfigDir, path);
        }
    } restore_config;
    Common::FS::SetEdenPath(EdenPath::ConfigDir, dirs.root);
    const char* const old_home = std::getenv("HOME");
    struct RestoreHome {
        bool present;
        std::string value;
        ~RestoreHome() {
            if (present) {
                ::setenv("HOME", value.c_str(), 1);
            } else {
                ::unsetenv("HOME");
            }
        }
    } restore{old_home != nullptr, old_home ? old_home : ""};
    REQUIRE(::setenv("HOME", (dirs.root / "missing").c_str(), 1) == 0);
    struct RestoreMask {
        mode_t previous = ::umask(0777);
        ~RestoreMask() {
            ::umask(previous);
        }
    } restore_mask;
#endif
    const std::string name = fmt::format("lichii-test-{:08x}", std::random_device{}());
    FrontendCommon::RunningMark mine{name};
    REQUIRE(mine.Registered());
#ifdef _WIN32
    const auto probe_name = fs::path{"Local\\" + name + "-running-probe"}.wstring();
    const HANDLE probe = CreateMutexExW(nullptr, probe_name.c_str(), 0, SYNCHRONIZE);
    REQUIRE(probe != nullptr);
    CHECK(mine.OtherRuns());
    CHECK(mine.Registered());
    CloseHandle(probe);
#else
    const auto locks = dirs.root / ".lichii-locks";
    CHECK((fs::status(locks).permissions() & fs::perms::all) == fs::perms::owner_all);
    fs::permissions(locks, fs::perms::others_read, fs::perm_options::add);
    CHECK(FrontendCommon::RunningMark{name}.Registered());
    fs::permissions(locks, fs::perms::owner_all);
#endif
    CHECK_FALSE(FrontendCommon::RunningMark::MigrationPending(name + "-move"));
    CHECK_FALSE(mine.OtherRuns());
    {
        FrontendCommon::RunningMark other{name};
        REQUIRE(other.Registered());
        FrontendCommon::RunningMark migration{name + "-move",
                                              FrontendCommon::RunningMark::Kind::Migration};
        REQUIRE(migration.Registered());
        CHECK(FrontendCommon::RunningMark::MigrationPending(name + "-move"));
        CHECK(mine.OtherRuns());
        CHECK(other.OtherRuns());
        CHECK(mine.OtherRuns());
    }
    CHECK_FALSE(mine.OtherRuns());
    CHECK_FALSE(FrontendCommon::RunningMark::MigrationPending(name + "-move"));
}

#ifndef _WIN32
TEST_CASE("Combine excludes other profiles using either destination path",
          "[frontend_common][save_move]") {
    const SaveDirs dirs;
    fs::create_directories(dirs.to / "user");
    fs::create_directory_symlink(dirs.to / "user", dirs.root / "user");
    FrontendCommon::SaveTreeMark mover;
    {
        FrontendCommon::SaveTreeMark peer;
        REQUIRE(peer.Acquire(dirs.to));
        dirs.FillTarget();
        CHECK_FALSE(mover.BeginMove(dirs.to));
        REQUIRE(mover.EndMove());
        CHECK_FALSE(mover.BeginMove(dirs.root));
        REQUIRE(mover.EndMove());
    }
    REQUIRE(mover.BeginMove(dirs.to));
    FrontendCommon::SaveTreeMark startup;
    CHECK_FALSE(startup.Acquire(dirs.root));
    CHECK_FALSE(startup.Acquire(dirs.to));
}

TEST_CASE("A user link to the save root does not conflict with itself",
          "[frontend_common][save_move]") {
    const SaveDirs dirs;
    fs::create_directory_symlink(".", dirs.to / "user");
    std::string error;
    FrontendCommon::SaveTreeMark active;
    REQUIRE(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error, &active));
    CHECK_FALSE(FrontendCommon::SaveTreeMark{}.Acquire(dirs.to));
    REQUIRE(active.EndMove());
    CHECK(SaveDirs::Read(dirs.to) == dirs.Old);
    {
        FrontendCommon::SaveTreeMark peer;
        REQUIRE(peer.Acquire(dirs.to));
        CHECK_FALSE(active.BeginMove(dirs.to));
        REQUIRE(active.EndMove());
    }
    REQUIRE(active.BeginMove(dirs.to));
    CHECK_FALSE(FrontendCommon::SaveTreeMark{}.Acquire(dirs.to));
    REQUIRE(active.EndMove());
}

TEST_CASE("Copy excludes peers at a free destination through commit",
          "[frontend_common][save_move]") {
    const SaveDirs dirs;
    SECTION("Only the root exists") {
        REQUIRE_FALSE(fs::exists(dirs.to / "user"));
    }
    SECTION("A peer has the empty save directory open") {
        fs::create_directories(FrontendCommon::SaveFolder(dirs.to));
    }
    std::string error;
    FrontendCommon::SaveTreeMark destination;
    {
        FrontendCommon::SaveTreeMark peer;
        REQUIRE(peer.Acquire(dirs.to));
        CHECK_FALSE(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error, &destination));
        CHECK(SaveDirs::Read(dirs.to).empty());
    }
    REQUIRE(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error, &destination));
    CHECK_FALSE(FrontendCommon::SaveTreeMark{}.Acquire(dirs.to));
    FrontendCommon::SaveTreeMark active;
    active.Swap(destination);
    REQUIRE(active.EndMove());
    CHECK(FrontendCommon::SaveTreeMark{}.Acquire(dirs.to));
    fs::create_directories(dirs.root / "user");
    fs::create_directory_symlink(FrontendCommon::SaveFolder(dirs.to),
                                 FrontendCommon::SaveFolder(dirs.root));
    FrontendCommon::SaveTreeMark mover;
    CHECK_FALSE(mover.BeginMove(dirs.root));
    CHECK(SaveDirs::Read(dirs.to) == dirs.Old);
}

TEST_CASE("A first save is protected through a peer's link", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    FrontendCommon::SaveTreeMark peer;
    REQUIRE(peer.Acquire(dirs.to));
    REQUIRE_FALSE(fs::exists(FrontendCommon::SaveFolder(dirs.to)));
    REQUIRE(peer.PrepareForWrite(dirs.to));
    fs::create_directories(dirs.root / "user");
    fs::create_directory_symlink(FrontendCommon::SaveFolder(dirs.to),
                                 FrontendCommon::SaveFolder(dirs.root));
    FrontendCommon::SaveTreeMark mover;
    CHECK_FALSE(mover.BeginMove(dirs.root));
    REQUIRE(mover.EndMove());
}

TEST_CASE("A refused save location cannot be written", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    FrontendCommon::SaveTreeMark mover;
    REQUIRE(mover.BeginMove(dirs.from));
    FrontendCommon::SaveTreeMark peer;
    REQUIRE(peer.Acquire(dirs.to));
    CHECK_FALSE(peer.PrepareForWrite(dirs.from));
    CHECK_FALSE(fs::exists(FrontendCommon::SaveFolder(dirs.to)));
}

TEST_CASE("Save locks follow a linked save directory", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    fs::create_directories(dirs.to / "user");
    fs::create_directory_symlink(FrontendCommon::SaveFolder(dirs.from),
                                 FrontendCommon::SaveFolder(dirs.to));
    {
        FrontendCommon::SaveTreeMark peer;
        REQUIRE(peer.Acquire(dirs.to));
        FrontendCommon::SaveTreeMark mover;
        CHECK_FALSE(mover.BeginMove(dirs.from));
        REQUIRE(mover.EndMove());
    }
    FrontendCommon::SaveTreeMark mover;
    REQUIRE(mover.BeginMove(dirs.to));
    bool busy = false;
    CHECK_FALSE(FrontendCommon::SaveTreeMark{}.Acquire(dirs.from, &busy));
    CHECK(busy);
}

TEST_CASE("A failed source upgrade keeps the active registration", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    FrontendCommon::SaveTreeMark active;
    REQUIRE(active.Acquire(dirs.from));
    {
        FrontendCommon::SaveTreeMark other;
        REQUIRE(other.Acquire(dirs.from));
        CHECK_FALSE(active.BeginMove(dirs.from));
        REQUIRE(active.EndMove());
        CHECK_FALSE(other.BeginMove(dirs.from));
        REQUIRE(other.EndMove());
    }
    REQUIRE(active.BeginMove(dirs.from));
    CHECK_FALSE(FrontendCommon::SaveTreeMark{}.Acquire(dirs.from));
    REQUIRE(active.EndMove());
    CHECK(FrontendCommon::SaveTreeMark{}.Acquire(dirs.from));
}
#endif

TEST_CASE("Combining saves leaves a whole folder or none", "[frontend_common][save_move]") {
    // Three files copied, three compared, put in place
    for (int number = 1; number <= 7; ++number) {
        for (const bool ends : {false, true}) {
            CAPTURE(number, ends);
            const SaveDirs dirs;
            dirs.FillTarget();
            std::string error;
            if (ends) {
                CHECK_THROWS_AS(
                    FrontendCommon::CombineSaves(dirs.from, dirs.to, EndAt(number), error),
                    ProgramEnd);
            } else {
                CHECK(FrontendCommon::CombineSaves(dirs.from, dirs.to, FailAt(number), error)
                          .empty());
                CHECK_FALSE(error.empty());
            }
            CHECK(SaveDirs::Read(dirs.to) == dirs.There);
            CHECK(SaveDirs::Read(dirs.from) == dirs.Old);
            CHECK(SaveDirs::Names(dirs.to) == (ends ? Names{"copy", "user"} : Names{"user"}));

            const fs::path both = FrontendCommon::CombineSaves(dirs.from, dirs.to, {}, error);
            CHECK((both == dirs.to / "Lichii saves"));
            CHECK(SaveDirs::Read(both) == dirs.Both);
            CHECK(SaveDirs::Read(dirs.to) == dirs.There);
            CHECK(SaveDirs::Read(dirs.from) == dirs.Old);
        }
    }
}

TEST_CASE("An offline linked save tree is unavailable until it returns",
          "[frontend_common][save_move]") {
    const SaveDirs dirs;
    const auto disk = dirs.root / "disk";
    const auto offline = dirs.root / "offline";
    fs::create_directory(disk);
    auto link = dirs.to / "user";
    SECTION("Linked user folder") {}
    SECTION("Linked save folder") {
        fs::create_directory(link);
        link /= "save";
    }
    REQUIRE(LinkFolder(disk, link));
    std::string error;
    CHECK(FrontendCommon::LookForSaves(dirs.to, error) == SavesFound::None);
    SaveDirs::Write(dirs.to, Profile + "0400486024DEC000/data", "live");
    fs::rename(disk, offline);
    CHECK(FrontendCommon::LookForSaves(dirs.to, error) == SavesFound::CannotCheck);
    CHECK_FALSE(error.empty());
    CHECK(FrontendCommon::LookAtSaveTarget(dirs.from, dirs.to, error) == SaveTarget::CannotCheck);
    FrontendCommon::SaveTreeMark mark;
    CHECK_FALSE(mark.PrepareForWrite(dirs.to));
    REQUIRE_FALSE(fs::exists(disk));
    fs::rename(offline, disk);
    CHECK(FrontendCommon::LookForSaves(dirs.to, error) == SavesFound::Some);
    CHECK(mark.PrepareForWrite(dirs.to));
    CHECK(SaveDirs::Read(dirs.to).at(Profile + "0400486024DEC000/data") == "live");
}

TEST_CASE("Saves that can't be looked at are not taken for none", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    std::string error;
    CHECK(FrontendCommon::LookForSaves(dirs.to, error) == SavesFound::None);
    CHECK(error.empty());

    SECTION("The save data directory is gone, as with a drive that is unplugged") {
        CHECK(FrontendCommon::LookForSaves(dirs.root / "gone", error) == SavesFound::CannotCheck);
        CHECK_FALSE(error.empty());
    }

    SECTION("The save folder is not a folder") {
        fs::create_directories(dirs.to / "user");
        std::ofstream{dirs.to / "user" / "save"} << "a file";
        CHECK(FrontendCommon::LookForSaves(dirs.to, error) == SavesFound::CannotCheck);
        CHECK(FrontendCommon::LookAtSaveTarget(dirs.from, dirs.to, error) ==
              SaveTarget::CannotCheck);
        CHECK_FALSE(FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error));
        CHECK(fs::file_size(dirs.to / "user" / "save") == 6);
    }

    SECTION("The save folder is closed to us") {
        const fs::path folder = FrontendCommon::SaveFolder(dirs.from);
#ifdef _WIN32
        // Held by a program that lets no other one read it
        const HANDLE held = CreateFileW(folder.c_str(), FILE_LIST_DIRECTORY, 0, nullptr,
                                        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        REQUIRE(held != INVALID_HANDLE_VALUE);
#else
        fs::permissions(folder, fs::perms::none);
#endif
        std::error_code ec;
        const fs::directory_iterator open{folder, ec};
        const bool closed = static_cast<bool>(ec);
        const SavesFound found = FrontendCommon::LookForSaves(dirs.from, error);
        const bool copied = FrontendCommon::CopySaves(dirs.from, dirs.to, {}, error);
#ifdef _WIN32
        CloseHandle(held);
        CHECK(closed);
#else
        fs::permissions(folder, fs::perms::owner_all);
        if (!closed) { // Nothing may follow the sections: it would run once more after this
            SKIP("No folder is closed to an administrator");
        }
#endif
        CHECK(found == SavesFound::CannotCheck);
        CHECK_FALSE(copied);
        CHECK(FrontendCommon::LookForSaves(dirs.to, error) == SavesFound::None);
    }
}

TEST_CASE("The new place can be the old one or lie inside it", "[frontend_common][save_move]") {
    const SaveDirs dirs;
    std::string error;
    CHECK(FrontendCommon::LookAtSaveTarget(dirs.from, dirs.to / ".." / dirs.from.filename(),
                                           error) == SaveTarget::Same);
    const fs::path inside = FrontendCommon::SaveFolder(dirs.from) / "in";
    CHECK(FrontendCommon::LookAtSaveTarget(dirs.from, inside, error) == SaveTarget::InsideOld);
    CHECK_FALSE(FrontendCommon::CopySaves(dirs.from, inside, {}, error));

#ifndef _WIN32
    const auto overlap = dirs.from / "user";
    CHECK_FALSE(FrontendCommon::CopySaves(dirs.from, overlap, {}, error));
    CHECK_FALSE(fs::exists(FrontendCommon::SaveFolder(overlap)));
#endif

    // By way of a link to a folder below the old saves
    fs::create_directory(inside);
    REQUIRE(LinkFolder(inside, dirs.root / "link"));
    CHECK(FrontendCommon::LookAtSaveTarget(dirs.from, dirs.root / "link", error) ==
          SaveTarget::InsideOld);
    CHECK_FALSE(FrontendCommon::CopySaves(dirs.from, dirs.root / "link", {}, error));
    CHECK(fs::is_empty(inside));
}
