// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "video_core/shader_environment.h"

namespace fs = std::filesystem;

namespace {

constexpr u32 Version = 7;
constexpr size_t HeaderSize = 8 + sizeof(u32);

/// A small compute program that read `values` constants, as the game's would be stored.
class StoredEnvironment final : public VideoCommon::GenericEnvironment {
public:
    explicit StoredEnvironment(u64 values) {
        stage = Shader::Stage::Compute;
        code.assign(4, 0x123456789abcdef0);
        cached_lowest = 0;
        cached_highest = 3 * sizeof(u64);
        for (u64 i = 0; i < values; ++i) {
            cbuf_values.emplace(i, 0);
        }
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
};

struct ListFile {
    const fs::path folder =
        fs::temp_directory_path() / fmt::format("headchii-shader-list-{}", std::random_device{}());
    const fs::path file = folder / "list.bin";

    ListFile() {
        fs::create_directories(folder);
    }
    ~ListFile() {
        std::error_code ec;
        fs::permissions(file, fs::perms::owner_all, ec);
        fs::remove_all(folder, ec);
    }
    ListFile(const ListFile&) = delete;
    ListFile& operator=(const ListFile&) = delete;

    void Add(u64 key, u64 values = 2) const {
        const StoredEnvironment env{values};
        const std::array<const VideoCommon::GenericEnvironment*, 1> envs{&env};
        VideoCommon::SerializePipeline(key, envs, file, Version);
    }
    /// The keys a start of the game loads.
    std::vector<u64> Load(u32 version = Version) const {
        std::vector<u64> keys;
        const auto read_key = [&keys](std::ifstream& stream) {
            u64 key{};
            stream.read(reinterpret_cast<char*>(&key), sizeof(key));
            keys.push_back(key);
        };
        VideoCommon::LoadPipelines(
            {}, file, version,
            [&](std::ifstream& stream, VideoCommon::FileEnvironment) { read_key(stream); },
            [&](std::ifstream& stream, std::vector<VideoCommon::FileEnvironment>) {
                read_key(stream);
            });
        return keys;
    }
    std::string Bytes() const {
        std::ifstream stream(file, std::ios::binary);
        return {std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
    }
    void Append(const std::string& bytes) const {
        std::ofstream(file, std::ios::binary | std::ios::app) << bytes;
    }
};

using Keys = std::vector<u64>;

} // Anonymous namespace

TEST_CASE("A shader list cut off in its last record keeps the others", "[video_core][shader_list]") {
    const ListFile list;
    list.Add(1);
    list.Add(2);
    const std::string whole = list.Bytes();
    list.Add(3);
    const size_t record = list.Bytes().size() - whole.size();
    REQUIRE(whole.size() == HeaderSize + 2 * record);
    REQUIRE(list.Load() == Keys{1, 2, 3});

    // Every length a crash can leave
    for (size_t left = 1; left < record; ++left) {
        fs::resize_file(list.file, whole.size());
        list.Add(3);
        fs::resize_file(list.file, whole.size() + left);
        CAPTURE(left);
        REQUIRE(list.Load() == Keys{1, 2});
        REQUIRE(list.Bytes() == whole);
    }
    list.Add(4);
    CHECK(list.Load() == Keys{1, 2, 4});
}

TEST_CASE("Zeros or garbage after a shader list's records are cut off",
          "[video_core][shader_list]") {
    const ListFile list;
    list.Add(1);
    list.Add(2);
    const std::string whole = list.Bytes();
    for (const std::string& tail : {std::string(4096, '\0'), std::string(4096, '\xff'),
                                    std::string("\1\0\0\0", 4) + std::string(4096, '\x7f')}) {
        list.Append(tail);
        CHECK(list.Load() == Keys{1, 2});
        CHECK(list.Bytes() == whole);
    }
}

TEST_CASE("A shader list of another version or without a header is removed",
          "[video_core][shader_list]") {
    const ListFile list;
    list.Add(1);
    CHECK(list.Load(Version + 1).empty());
    CHECK_FALSE(fs::exists(list.file));

    list.Append("yuzuc");
    CHECK(list.Load().empty());
    CHECK_FALSE(fs::exists(list.file));
}

TEST_CASE("A shader list that cannot be opened for writing stays", "[video_core][shader_list]") {
    const ListFile list;
    list.Add(1);
    const std::string before = list.Bytes();
    fs::permissions(list.file, fs::perms::owner_write | fs::perms::group_write |
                                   fs::perms::others_write,
                    fs::perm_options::remove);
    list.Add(2);
    REQUIRE(fs::exists(list.file));
    CHECK(list.Bytes() == before);
    CHECK(list.Load() == Keys{1});

    // It was the protection: the same record goes in without it.
    fs::permissions(list.file, fs::perms::owner_write, fs::perm_options::add);
    list.Add(2);
    CHECK(list.Load() == Keys{1, 2});
}

#ifdef _WIN32
TEST_CASE("A record that cannot be written whole costs only itself", "[video_core][shader_list]") {
    const ListFile list;
    list.Add(1);
    list.Add(2);
    const std::string before = list.Bytes();
    constexpr u64 Values = 10'000; // 12 bytes each: a record of 120 KB
    constexpr u64 Room = 40'000;

    // The control: with nothing in its way, this record goes in whole and loads.
    list.Add(3, Values);
    REQUIRE(list.Bytes().size() > before.size() + 2 * Room);
    REQUIRE(list.Load() == Keys{1, 2, 3});
    fs::resize_file(list.file, before.size());
    REQUIRE(list.Bytes() == before);

    // Writes to a locked range fail as they do on a full disk: the first part of the record goes
    // in piece by piece, up to the lock, and the rest does not.
    const HANDLE holder =
        CreateFileW(list.file.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(holder != INVALID_HANDLE_VALUE);
    OVERLAPPED place{};
    place.Offset = static_cast<DWORD>(before.size() + Room);
    const BOOL locked = LockFileEx(holder, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
                                   64 << 20, 0, &place);
    const u64 cut_before = VideoCommon::pipeline_cache_bytes_cut;
    list.Add(3, Values);
    const u64 cut = VideoCommon::pipeline_cache_bytes_cut - cut_before;
    CloseHandle(holder);
    REQUIRE(locked);
    // What was found behind the whole records, before it was cut off: a part of the record was
    // written when the write failed.
    CHECK(cut > 0);
    CHECK(cut <= Room);
    CHECK(list.Bytes() == before);
    list.Add(4);
    CHECK(list.Load() == Keys{1, 2, 4});
}
#endif
