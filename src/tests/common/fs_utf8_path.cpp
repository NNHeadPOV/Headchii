// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "common/common_types.h"
#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"

namespace {
// U+2019 is in Windows-1252, so reading its UTF-8 bytes in the ANSI code page gives mojibake
// rather than an error; the CJK characters are in no single-byte code page.
struct NonAsciiDir {
    std::filesystem::path root;
    NonAsciiDir() {
        std::u8string name = u8"lichii-fs-utf8-Yoshi\u2019s Wooly World Amiibo-\u65e5\u672c-";
        name += Common::FS::ToU8String(std::to_string(std::random_device{}()));
        root = std::filesystem::temp_directory_path() / name;
        std::filesystem::create_directories(root);
    }
    ~NonAsciiDir() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};
} // namespace

TEST_CASE("Host file operations across path length boundaries", "[fs][long-path]") {
    namespace FS = Common::FS;
    const NonAsciiDir dir;
    constexpr size_t lengths[]{
        259, 260, 261, 512,
#ifdef __linux__
        1023, 1024, 1100,
#endif
    };
    const size_t extra = std::max(lengths[0], dir.root.native().size() + 11) - lengths[0];
    for (const size_t boundary : lengths) {
        const size_t length = boundary + extra;
        CAPTURE(length);
        auto parent = dir.root;
        while (parent.native().size() + 200 < length) {
            parent /= std::string(150, 'a');
        }
        REQUIRE(parent.native().size() + 10 < length);
        parent /= std::string(length - parent.native().size() - 10, 'b');
        const auto file = parent / "game.nup";
        REQUIRE(file.native().size() == length);
        REQUIRE(FS::CreateDirs(parent));
        REQUIRE(FS::ValidatePath(file));
        REQUIRE(FS::NewFile(file, 12));
        CHECK(FS::GetSize(file) == 12);
        CHECK(FS::IsFile(file));
        CHECK(FS::WriteStringToFile(file, FS::FileType::BinaryFile, "data") == 4);
        CHECK(FS::ReadStringFromFile(parent / "." / ".." / parent.filename() / "game.nup",
                                     FS::FileType::BinaryFile) == "data");
        {
            auto opened = FS::FileOpen(file, FS::FileAccessMode::Read, FS::FileType::BinaryFile,
                                       FS::FileShareFlag::ShareReadOnly);
            REQUIRE(opened);
            CHECK(opened->GetPath() == file);
            std::array<u8, 2> bytes{};
            CHECK(opened->ReadAt(1, bytes) == bytes.size());
            CHECK(bytes == std::array<u8, 2>{'a', 't'});
        }
        bool listed = false;
        FS::IterateDirEntries(parent, [&](const auto& entry) {
            listed |= entry.path().filename() == file.filename();
            return true;
        });
        CHECK(listed);
        const auto renamed = parent / "copy.nup";
        REQUIRE(FS::RenameFile(file, renamed));
        REQUIRE(FS::RemoveFile(renamed));
        REQUIRE(FS::RemoveDir(parent));
    }
    CHECK(FS::RemoveDirRecursively(dir.root));
}

#ifdef _WIN32
TEST_CASE("Windows host paths resolve before adding the extended prefix", "[fs][long-path]") {
    namespace FS = Common::FS;
    const std::wstring folder(240, L'x');
    CHECK(FS::NativePath(L"C:/games/short.nup").native() == L"C:/games/short.nup");
    CHECK(FS::NativePath(L"//server/share/games/../" + folder + L"/game.nup").native() ==
          LR"(\\?\UNC\server\share\)" + folder + L"\\game.nup");
    const auto relative = std::filesystem::path{folder} / L"another" / L"game.nup";
    const auto absolute = FS::NativePath(relative);
    CHECK(absolute.native() == LR"(\\?\)" + std::filesystem::absolute(relative).native());
    CHECK(FS::NativePath(absolute) == absolute);
    CHECK(FS::ValidatePath(std::filesystem::path{L"C:/"} / std::wstring(255, L'a')));
    CHECK_FALSE(FS::ValidatePath(std::filesystem::path{L"C:/"} / std::wstring(256, L'a')));
}
#endif

TEST_CASE("IOFile treats std::string paths as UTF-8", "[fs]") {
    using Common::FS::FileAccessMode;
    const NonAsciiDir dir;
    const auto native = dir.root / u8"amiibo.bin";
    const std::string utf8 = Common::FS::PathToUTF8String(native);
    constexpr std::array<u8, 4> data{0x04, 0x01, 0x02, 0x03};

    {
        Common::FS::IOFile file{utf8, FileAccessMode::Write};
        REQUIRE(file.IsOpen());
        CHECK(file.GetPath() == native);
        CHECK(file.Write(data) == data.size());
    }
    REQUIRE(std::filesystem::is_regular_file(native));
    CHECK(std::filesystem::file_size(native) == data.size());

    {
        const Common::FS::IOFile file{std::string_view{utf8}, FileAccessMode::Read};
        REQUIRE(file.IsOpen());
        std::array<u8, 4> read{};
        CHECK(file.Read(read) == read.size());
        CHECK(read == data);
    }

    Common::FS::IOFile file;
    file.Open(utf8, FileAccessMode::Read);
    CHECK(file.IsOpen());
    file.Open(std::string_view{utf8}, FileAccessMode::Read);
    CHECK(file.IsOpen());
}

TEST_CASE("IOFile::ReadAt supports concurrent reads and EOF", "[fs]") {
    using Common::FS::FileAccessMode;
    using Common::FS::FileShareFlag;
    using Common::FS::FileType;
    const NonAsciiDir dir;
    const auto path = dir.root / "concurrent.bin";
    constexpr size_t TotalBytes = 2 * 1024 * 1024 + 137;
    std::vector<u8> payload(TotalBytes);
    for (size_t i = 0; i < TotalBytes; ++i) {
        payload[i] = static_cast<u8>((i * 131 + (i >> 8) * 17) & 0xFF);
    }
    {
        Common::FS::IOFile writer{path, FileAccessMode::Write, FileType::BinaryFile};
        REQUIRE(writer.IsOpen());
        REQUIRE(writer.WriteSpan<u8>(payload) == TotalBytes);
    }

    Common::FS::IOFile moved_src{path, FileAccessMode::Read, FileType::BinaryFile,
                                 FileShareFlag::ShareReadOnly};
    REQUIRE(moved_src.IsOpen());
    Common::FS::IOFile reader{std::move(moved_src)};
    REQUIRE(reader.IsOpen());
    REQUIRE_FALSE(moved_src.IsOpen());

    std::atomic<bool> ok{true};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937 rng{static_cast<u32>(0xC0FFEE + t)};
            std::vector<u8> buf(65536);
            for (int iter = 0; iter < 120; ++iter) {
                const size_t offset = rng() % TotalBytes;
                const size_t len = 1 + (rng() % buf.size());
                const size_t expected = (std::min)(len, TotalBytes - offset);
                const size_t got = reader.ReadAt(offset, std::span<u8>{buf.data(), len});
                if (got != expected ||
                    std::memcmp(buf.data(), payload.data() + offset, expected) != 0) {
                    ok.store(false, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    REQUIRE(ok.load());

    std::array<u8, 16> past_eof{};
    CHECK(reader.ReadAt(TotalBytes + 64, past_eof) == 0);
}
