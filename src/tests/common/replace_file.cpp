// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// ReplaceFileContents: whatever goes wrong, the old file stays whole.

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "common/fs/file.h"

namespace {

namespace fs = std::filesystem;

struct Directory {
    Directory() {
        fs::create_directories(path);
    }
    ~Directory() {
        std::error_code error;
        fs::remove_all(path, error);
    }
    void Write(std::string_view name, std::string_view text) const {
        std::ofstream{path / name, std::ios::binary} << text;
    }
    std::string Read(std::string_view name) const {
        std::ifstream file{path / name, std::ios::binary};
        return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    }
    std::ptrdiff_t Entries() const {
        return std::distance(fs::directory_iterator{path}, fs::directory_iterator{});
    }
    fs::path path = fs::temp_directory_path() /
                    fmt::format("headchii-replace-file-{}",
                                std::chrono::steady_clock::now().time_since_epoch().count());
};

} // namespace

TEST_CASE("A file opens by a UTF-8 name with letters outside the code page",
          "[common][fs][io_file]") {
    const Directory dir;
    const fs::path path = dir.path / u8"Épona ゼルダ.bin";
    std::ofstream{path, std::ios::binary} << "amiibo";

    const std::string name = Common::FS::PathToUTF8String(path);
    const auto check = [&path](Common::FS::IOFile file) {
        REQUIRE(file.IsOpen());
        CHECK(file.GetPath() == path);
        CHECK(file.ReadString(7) == "amiibo");
    };
    check(Common::FS::IOFile{name, Common::FS::FileAccessMode::Read});
    check(Common::FS::IOFile{std::string_view{name}, Common::FS::FileAccessMode::Read});

    // How std::filesystem reads the same bytes. Where that is UTF-8 too (Linux, a Windows with UTF-8
    // as its code page), the checks above would pass without the change as well.
    bool shows_the_difference = true;
    try {
        shows_the_difference = fs::path{name} != path;
    } catch (const std::system_error&) {
        // Bytes that the code page does not have
    }
    if (!shows_the_difference) {
        SKIP("This PC reads narrow paths as UTF-8: the test cannot show the difference here");
    }
}

TEST_CASE("ReplaceFileContents creates and replaces a file and leaves nothing else",
          "[common][fs][replace_file]") {
    const Directory dir;
    CHECK(Common::FS::ReplaceFileContents(dir.path / "a.ini", "first, longer\n"));
    CHECK(dir.Read("a.ini") == "first, longer\n");
    CHECK(Common::FS::ReplaceFileContents(dir.path / "a.ini", "second\n"));
    CHECK(dir.Read("a.ini") == "second\n");
    CHECK(Common::FS::ReplaceFileContents(dir.path / "a.ini", ""));
    CHECK(dir.Read("a.ini").empty());
    CHECK(dir.Entries() == 1);
}

TEST_CASE("ReplaceFileContents is not disturbed by what an ended save left",
          "[common][fs][replace_file]") {
    const Directory dir;
    dir.Write("a.ini", "old");
    dir.Write("a.ini.tmp.1.0", "half a fi");
    CHECK(Common::FS::ReplaceFileContents(dir.path / "a.ini", "new"));
    CHECK(dir.Read("a.ini") == "new");
    CHECK(dir.Entries() == 2);
}

TEST_CASE("ReplaceFileContents keeps what it cannot replace", "[common][fs][replace_file]") {
    const Directory dir;
    SECTION("a folder with something in it") {
        fs::create_directories(dir.path / "a.ini" / "in_use");
        CHECK_FALSE(Common::FS::ReplaceFileContents(dir.path / "a.ini", "new"));
        CHECK(fs::is_directory(dir.path / "a.ini" / "in_use"));
    }
    SECTION("a write-protected file") {
        dir.Write("a.ini", "old");
        fs::permissions(dir.path / "a.ini", fs::perms::owner_write | fs::perms::group_write |
                                                fs::perms::others_write,
                        fs::perm_options::remove);
        CHECK_FALSE(Common::FS::ReplaceFileContents(dir.path / "a.ini", "new"));
        fs::permissions(dir.path / "a.ini", fs::perms::owner_write, fs::perm_options::add);
        CHECK(dir.Read("a.ini") == "old");
    }
#ifdef _WIN32
    SECTION("a file another program has open") {
        dir.Write("a.ini", "old");
        {
            const std::ifstream reader{dir.path / "a.ini"};
            REQUIRE(reader.is_open());
            CHECK_FALSE(Common::FS::ReplaceFileContents(dir.path / "a.ini", "new"));
        }
        CHECK(dir.Read("a.ini") == "old");
        CHECK(Common::FS::ReplaceFileContents(dir.path / "a.ini", "new"));
        CHECK(dir.Read("a.ini") == "new");
    }
#endif
    CHECK(dir.Entries() == 1);
}

TEST_CASE("ReplaceFileContents fails without a folder to write in", "[common][fs][replace_file]") {
    const Directory dir;
    CHECK_FALSE(Common::FS::ReplaceFileContents(dir.path / "missing" / "a.ini", "new"));
    CHECK(dir.Entries() == 0);
}

TEST_CASE("ReplaceFileWith replaces a file only once the new one is whole",
          "[common][fs][replace_file]") {
    const Directory dir;
    dir.Write("a.zip", "old");
    dir.Write("a.zip.part", "someone else's");
    const bool whole = GENERATE(true, false);
    int calls = 0;
    const bool replaced =
        Common::FS::ReplaceFileWith(dir.path / "a.zip", [&](const fs::path& unfinished) {
            ++calls;
            // A new, empty file beside the old one, which is still there
            CHECK(unfinished.parent_path() == dir.path);
            // In a folder whose path is so long that just a.zip fits, this has to fit as well.
            CHECK(unfinished.native().size() <= (dir.path / "a.zip").native().size());
            CHECK(fs::file_size(unfinished) == 0);
            CHECK(dir.Entries() == 3);
            dir.Write(unfinished.filename().string(), "new");
            CHECK(dir.Read(unfinished.filename().string()) == "new");
            CHECK(dir.Read("a.zip") == "old");
            return whole;
        });
    CHECK(calls == 1);
    CHECK(replaced == whole);
    CHECK(dir.Read("a.zip") == (whole ? "new" : "old"));
    CHECK(dir.Read("a.zip.part") == "someone else's");
    CHECK(dir.Entries() == 2);
}

TEST_CASE("Two that replace the same file at once do not touch each other's",
          "[common][fs][replace_file]") {
    const Directory dir;
    dir.Write("a.zip", "old");
    const bool second_whole = GENERATE(true, false);
    CHECK(Common::FS::ReplaceFileWith(dir.path / "a.zip", [&](const fs::path& first) {
        dir.Write(first.filename().string(), "first");
        // The second starts and ends while the first is not done.
        CHECK(second_whole ==
              Common::FS::ReplaceFileWith(dir.path / "a.zip", [&](const fs::path& second) {
                  CHECK(second != first);
                  dir.Write(second.filename().string(), "second");
                  return second_whole;
              }));
        CHECK(dir.Read("a.zip") == (second_whole ? "second" : "old"));
        CHECK(dir.Read(first.filename().string()) == "first");
        return true;
    }));
    CHECK(dir.Read("a.zip") == "first");
    CHECK(dir.Entries() == 1);
}

TEST_CASE("ReplaceFileWith replaces a file with the longest name there can be",
          "[common][fs][replace_file]") {
    const Directory dir;
    // The limit of a name, else that of a whole path in Windows (259)
    std::string name(255, 'a');
    dir.Write(name, "old");
    if (dir.Read(name) != "old") {
        REQUIRE(dir.path.native().size() < 250);
        name.resize(259 - 1 - dir.path.native().size());
        dir.Write(name, "old");
    }
    REQUIRE(dir.Read(name) == "old");
    CHECK(Common::FS::ReplaceFileWith(dir.path / name, [&](const fs::path& unfinished) {
        dir.Write(unfinished.filename().string(), "new");
        return true;
    }));
    CHECK(dir.Read(name) == "new");
    CHECK(dir.Entries() == 1);
}

TEST_CASE("ReplaceFileWith keeps what it cannot replace", "[common][fs][replace_file]") {
    const Directory dir;
    int calls = 0;
    const auto write = [&](const fs::path& unfinished) {
        ++calls;
        dir.Write(unfinished.filename().string(), "new");
        return true;
    };
    CHECK_FALSE(Common::FS::ReplaceFileWith(dir.path / "missing" / "a.zip", write));
    CHECK(calls == 0); // nowhere to write
#ifdef _WIN32
    dir.Write("a.zip", "old");
    {
        const std::ifstream reader{dir.path / "a.zip"};
        REQUIRE(reader.is_open());
        CHECK_FALSE(Common::FS::ReplaceFileWith(dir.path / "a.zip", write));
        CHECK(calls == 1);
    }
    CHECK(dir.Read("a.zip") == "old");
    CHECK(dir.Entries() == 1);
    CHECK(Common::FS::ReplaceFileWith(dir.path / "a.zip", write));
    CHECK(dir.Read("a.zip") == "new");
#endif
}
