// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <openssl/evp.h>

#include "common/logging.h"
#include "common/scope_exit.h"
#include "core/file_sys/nup_container.h"
#include "tests/common/test_log.h"

namespace {

constexpr std::size_t TocOffset = 0x80;
constexpr std::size_t PackageOffset = TocOffset + 0x30;
constexpr std::size_t DirOffset = PackageOffset + 0x40;
constexpr std::size_t FileSize = 0x50;

void Put(std::vector<u8>& bytes, std::size_t offset, u64 value, std::size_t width = 8) {
    for (std::size_t i = 0; i < width; ++i) {
        bytes[offset + i] = static_cast<u8>(value >> (8 * i));
    }
}

struct NupFixture {
    explicit NupFixture(const std::vector<std::vector<u32>>& dirs = {{1}}, std::size_t files = 1) {
        file_offset = DirOffset + dirs.size() * 0x18;
        const std::size_t children_offset = file_offset + files * FileSize;
        std::size_t child_count{};
        for (const auto& children : dirs) {
            child_count += children.size();
        }
        toc_size = children_offset + child_count * sizeof(u32) - TocOffset;
        const std::size_t blob_offset = (TocOffset + toc_size + 15) & ~std::size_t{15};
        bytes.resize(blob_offset + 16);
        std::copy(FileSys::NupContainer::HeaderMagic.begin(),
                  FileSys::NupContainer::HeaderMagic.end(), bytes.begin());
        Put(bytes, 0x04, 0x80, 2);
        Put(bytes, 0x08, TocOffset);
        Put(bytes, 0x10, toc_size);
        Put(bytes, 0x38, blob_offset);
        Put(bytes, 0x40, bytes.size());
        Put(bytes, 0x48, 1, 4);
        Put(bytes, TocOffset, 0x01434F54, 4);
        Put(bytes, TocOffset + 0x04, 1, 4);
        Put(bytes, TocOffset + 0x08, dirs.size());
        Put(bytes, TocOffset + 0x10, files);
        Put(bytes, TocOffset + 0x18, toc_size);
        std::size_t slot{};
        for (std::size_t i = 0; i < dirs.size(); ++i) {
            Put(bytes, DirOffset + i * 0x18 + 0x08, slot, 4);
            Put(bytes, DirOffset + i * 0x18 + 0x0C, dirs[i].size(), 4);
            for (u32 child : dirs[i]) {
                Put(bytes, children_offset + slot++ * sizeof(u32), child, 4);
            }
        }
        // Every file has the same extent.
        for (std::size_t i = 0; i < files; ++i) {
            Put(bytes, file_offset + i * FileSize + 0x08, 1);
            Put(bytes, file_offset + i * FileSize + 0x10, blob_offset);
            Put(bytes, file_offset + i * FileSize + 0x18, 1);
        }
        bytes[blob_offset] = 0x42;
        UpdateHash();
    }

    void UpdateHash() {
        std::array<u8, 32> hash{};
        unsigned int length{};
        REQUIRE(EVP_Digest(bytes.data() + TocOffset, toc_size, hash.data(), &length, EVP_sha256(),
                           nullptr) == 1);
        REQUIRE(length == hash.size());
        std::copy(hash.begin(), hash.end(), bytes.begin() + 0x18);
    }

    FileSys::NupContainer Parse() const {
        return FileSys::NupContainer(std::make_shared<FileSys::VectorVfsFile>(bytes));
    }

    std::vector<u8> bytes;
    std::size_t file_offset{};
    std::size_t toc_size{};
};

// The warnings logged while `run` runs about sizes that are not the stored length.
template <typename Run>
std::vector<std::string> SizeWarnings(Run&& run) {
    Tests::InitializeTestLog();
    Common::Log::SetRingCapacity(256);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
    };
    run();
    std::vector<std::string> lines;
    for (const auto& line : Common::Log::ReadRing(0)) {
        if (line.text.find("record a size other than their stored length") != std::string::npos) {
            lines.push_back(line.text);
        }
    }
    return lines;
}

} // namespace

TEST_CASE("NUP rejects wrapping table counts", "[nup][nup-validation]") {
    NupFixture fixture;
    SECTION("directory records") {
        Put(fixture.bytes, TocOffset + 0x08, (u64{1} << 61) + 1);
    }
    SECTION("file records") {
        Put(fixture.bytes, TocOffset + 0x10, (u64{1} << 60) + 1);
    }
    fixture.UpdateHash();
    REQUIRE(fixture.Parse().GetStatus() == Loader::ResultStatus::ErrorNUPBadFormat);
}

TEST_CASE("NUP rejects wrapping ranges", "[nup][nup-validation]") {
    NupFixture fixture;
    SECTION("TOC size") {
        Put(fixture.bytes, 0x10, std::numeric_limits<u64>::max());
    }
    SECTION("TOC offset") {
        Put(fixture.bytes, 0x08, std::numeric_limits<u64>::max() - 15);
    }
    SECTION("string pool") {
        Put(fixture.bytes, TocOffset + 0x20,
            std::numeric_limits<u64>::max() - fixture.toc_size + 1);
    }
    SECTION("directory children") {
        Put(fixture.bytes, DirOffset + 0x08, std::numeric_limits<u32>::max(), 4);
        Put(fixture.bytes, DirOffset + 0x0C, 1, 4);
    }
    SECTION("directory name") {
        Put(fixture.bytes, DirOffset, std::numeric_limits<u32>::max(), 4);
        Put(fixture.bytes, DirOffset + 0x04, 1, 4);
    }
    SECTION("file name") {
        Put(fixture.bytes, fixture.file_offset, std::numeric_limits<u32>::max(), 4);
        Put(fixture.bytes, fixture.file_offset + 0x04, 1, 4);
    }
    SECTION("file extent") {
        Put(fixture.bytes, fixture.file_offset + 0x10, std::numeric_limits<u64>::max() - 15);
        Put(fixture.bytes, fixture.file_offset + 0x18, 32);
    }
    fixture.UpdateHash();
    REQUIRE(fixture.Parse().GetStatus() == Loader::ResultStatus::ErrorNUPBadFormat);
}

TEST_CASE("NUP opens a raw file whose size is not its stored length", "[nup][nup-validation]") {
    NupFixture fixture;
    const std::vector<u8> stored{1, 2, 3, 4, 5, 6, 7, 8};
    // The blob is the last 16 bytes.
    std::ranges::copy(stored, fixture.bytes.end() - 16);
    REQUIRE(EVP_Digest(stored.data(), stored.size(), &fixture.bytes[fixture.file_offset + 0x20],
                       nullptr, EVP_sha256(), nullptr) == 1);
    Put(fixture.bytes, fixture.file_offset + 0x18, stored.size());
    for (const u64 size : {u64{7}, u64{8}, u64{9}}) {
        CAPTURE(size);
        Put(fixture.bytes, fixture.file_offset + 0x08, size);
        fixture.UpdateHash();
        auto container = fixture.Parse();
        REQUIRE(container.GetStatus() == Loader::ResultStatus::Success);
        const auto dir = container.GetExeFSDir(0);
        REQUIRE(dir != nullptr);
        REQUIRE(dir->GetFiles().size() == 1);
        CHECK(dir->GetFiles()[0]->ReadAllBytes() == stored);
        // The integrity check is what refuses it.
        CHECK((container.VerifyIntegrity({}) == Loader::ResultStatus::Success) == (size == 8));
    }
}

TEST_CASE("NUP warns once per opening about sizes that are not the stored length",
          "[nup][nup-validation]") {
    // Both files store 8 bytes.
    NupFixture fixture{{{1, 2}}, 2};
    const auto warnings = [&](u64 first, u64 second) {
        Put(fixture.bytes, fixture.file_offset + 0x08, first);
        Put(fixture.bytes, fixture.file_offset + 0x18, 8);
        Put(fixture.bytes, fixture.file_offset + FileSize + 0x08, second);
        Put(fixture.bytes, fixture.file_offset + FileSize + 0x18, 8);
        fixture.UpdateHash();
        return SizeWarnings(
            [&] { REQUIRE(fixture.Parse().GetStatus() == Loader::ResultStatus::Success); });
    };
    CHECK(warnings(8, 8).empty());
    for (const u64 size : {u64{7}, u64{9}}) {
        CAPTURE(size);
        const auto lines = warnings(8, size);
        REQUIRE(lines.size() == 1);
        INFO(lines[0]);
        CHECK(lines[0].find("NUP: 1 uncompressed") != std::string::npos);
        CHECK(lines[0].find(size == 7 ? "(7 bytes, 8 stored)" : "(9 bytes, 8 stored)") !=
              std::string::npos);
    }
    // One line for both, which gives the first.
    const auto lines = warnings(7, 9);
    REQUIRE(lines.size() == 1);
    INFO(lines[0]);
    CHECK(lines[0].find("NUP: 2 uncompressed") != std::string::npos);
    CHECK(lines[0].find("(7 bytes, 8 stored)") != std::string::npos);
}

TEST_CASE("NUP rejects a raw file stored past the end", "[nup][nup-validation]") {
    // The blob is the last 16 bytes: a file of 16 still fits.
    for (const u64 length : {u64{16}, u64{17}, u64{24}}) {
        for (const u64 size : {u64{8}, length}) {
            CAPTURE(length, size);
            NupFixture fixture;
            Put(fixture.bytes, fixture.file_offset + 0x08, size);
            Put(fixture.bytes, fixture.file_offset + 0x18, length);
            fixture.UpdateHash();
            CHECK(fixture.Parse().GetStatus() == (length == 16
                                                      ? Loader::ResultStatus::Success
                                                      : Loader::ResultStatus::ErrorNUPBadFormat));
        }
    }
}

TEST_CASE("NUP ignores optional metadata with wrapping bounds", "[nup][nup-validation]") {
    NupFixture fixture;
    Put(fixture.bytes, PackageOffset + 0x20, std::numeric_limits<u64>::max() - 15);
    Put(fixture.bytes, PackageOffset + 0x28, 32, 4);
    fixture.UpdateHash();
    auto container = fixture.Parse();
    REQUIRE(container.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(container.GetPackages().size() == 1);
    CHECK(container.GetPackages()[0].meta_offset == 0);
    CHECK(container.GetPackages()[0].meta_size == 0);
}

TEST_CASE("NUP metadata keeps display versions separate from titles", "[nup][nup-validation]") {
    NupFixture fixture;
    auto& bytes = fixture.bytes;
    const auto start = bytes.size();
    const auto record = [&](u16 type, std::string_view value) {
        const auto offset = bytes.size();
        bytes.resize(offset + 8);
        Put(bytes, offset, type, 2);
        Put(bytes, offset + 4, value.size(), 4);
        bytes.insert(bytes.end(), value.begin(), value.end());
    };
    constexpr std::string_view title = "Synthetic adventure";
    SECTION("zero-based packer") {
        record(0, "META");
        record(3, "1.2.3");
        record(4, title);
        record(5, "Publisher");
    }
    SECTION("shifted update without program metadata") {
        record(3, "1.2.3");
        record(4, title);
        record(7, "update dump");
    }
    SECTION("spec numbering with a build ID") {
        record(4, "1.2.3");
        record(5, title);
        record(7, "0123456789abcdef0123456789abcdef");
    }
    SECTION("unknown tag zero without control data") {
        record(0, "vendor data");
        record(4, "1.2.3");
        record(5, title);
    }
    SECTION("a truncated binary build ID is not a source name") {
        record(4, "1.2.3");
        record(5, title);
        record(7, std::string(20, '\xFF'));
    }
    SECTION("shifted control without a marker") {
        record(1, std::string(0x4000, '\0'));
        record(3, "1.2.3");
        record(4, title);
    }
    SECTION("shifted icon without a marker") {
        record(2, "\xFF\xD8");
        record(3, "1.2.3");
        record(4, title);
    }
    SECTION("spec control takes precedence over an unregistered tag") {
        record(0, "vendor data");
        record(2, std::string(0x4000, '\0'));
        record(4, "1.2.3");
        record(5, title);
    }
    SECTION("spec icon takes precedence over a nonstandard build ID") {
        record(3, "\x89PNG");
        record(4, "1.2.3");
        record(5, title);
        record(7, "short");
    }
    Put(bytes, PackageOffset + 0x20, start);
    Put(bytes, PackageOffset + 0x28, bytes.size() - start, 4);
    Put(bytes, 0x40, bytes.size());
    fixture.UpdateHash();
    auto container = fixture.Parse();
    REQUIRE(container.GetStatus() == Loader::ResultStatus::Success);
    const auto& package = container.GetPackages().front();
    CHECK(package.display_version == "1.2.3");
    CHECK(package.title_name == title);
}

TEST_CASE("NUP rejects directory cycles", "[nup][nup-validation]") {
    SECTION("self reference") {
        REQUIRE(NupFixture({{0}}).Parse().GetStatus() == Loader::ResultStatus::ErrorNUPBadFormat);
    }
    SECTION("ancestor reference") {
        REQUIRE(NupFixture({{1}, {0}}).Parse().GetStatus() ==
                Loader::ResultStatus::ErrorNUPBadFormat);
    }
    SECTION("unreachable cycle") {
        REQUIRE(NupFixture({{}, {2}, {1}}).Parse().GetStatus() ==
                Loader::ResultStatus::ErrorNUPBadFormat);
    }
}

TEST_CASE("NUP bounds directory depth while allowing shared subtrees", "[nup][nup-validation]") {
    SECTION("depth limit") {
        std::vector<std::vector<u32>> dirs(128);
        for (u32 i = 0; i < dirs.size(); ++i) {
            dirs[i].push_back(i + 1);
        }
        auto container = NupFixture(dirs).Parse();
        REQUIRE(container.GetStatus() == Loader::ResultStatus::Success);
        auto dir = container.GetExeFSDir(0);
        for (u32 i = 1; i < dirs.size(); ++i) {
            REQUIRE(dir->GetSubdirectories().size() == 1);
            dir = dir->GetSubdirectories()[0];
        }
        REQUIRE(dir->GetFiles().size() == 1);
        CHECK(dir->GetFiles()[0]->ReadByte(0) == 0x42);
        dirs.push_back({129});
        REQUIRE(NupFixture(dirs).Parse().GetStatus() == Loader::ResultStatus::ErrorNUPBadFormat);
    }
    SECTION("shared subtree") {
        auto container = NupFixture({{1, 2}, {3}, {3}, {4}}).Parse();
        REQUIRE(container.GetStatus() == Loader::ResultStatus::Success);
        REQUIRE(container.GetExeFSDir(0)->GetSubdirectories().size() == 2);
    }
    SECTION("previously visited subtree exceeds depth limit") {
        std::vector<std::vector<u32>> dirs(129);
        for (u32 i = 1; i < dirs.size(); ++i) {
            dirs[i].push_back(i - 1);
        }
        REQUIRE(NupFixture(dirs).Parse().GetStatus() == Loader::ResultStatus::ErrorNUPBadFormat);
    }
}
