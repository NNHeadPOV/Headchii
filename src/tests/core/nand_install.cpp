// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Installing the updates and DLC of a package or a card image, and card images that are malformed or
// cut off. The helpers and the first three tests are from zortos293/Lichii#3167 (commit 76e5dc1f0),
// the partition table tests from zortos293/Lichii#947 (commit 59e3d227a). Every input is made here;
// no game data.

#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/common_funcs.h"
#include "common/hex_util.h"
#include "core/core.h"
#include "core/file_sys/card_image.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/fssystem/fssystem_nca_header.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/partition_filesystem.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/submission_package.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/loader/loader.h"
#include "core/loader/xci.h"
#include "frontend_common/content_manager.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace FileSys;

template <typename T>
void Put(std::vector<u8>& out, size_t offset, const T& value) {
    if (out.size() < offset + sizeof(T)) {
        out.resize(offset + sizeof(T));
    }
    std::memcpy(out.data() + offset, &value, sizeof(T));
}

// PFS0 with one 0x18-byte entry per name, the names packed into the string table.
std::vector<u8> MakePfs0(const std::vector<std::string>& names) {
    std::string strtab;
    std::vector<u32> name_offsets;
    for (const auto& name : names) {
        name_offsets.push_back(static_cast<u32>(strtab.size()));
        strtab += name;
        strtab += '\0';
    }

    const u32 num_entries = static_cast<u32>(names.size());
    std::vector<u8> out;
    Put(out, 0, Common::MakeMagic('P', 'F', 'S', '0'));
    Put(out, 4, num_entries);
    Put(out, 8, static_cast<u32>(strtab.size()));
    out.resize(0x10 + num_entries * 0x18);
    for (u32 i = 0; i < num_entries; ++i) {
        Put(out, 0x10 + i * 0x18 + 0x10, name_offsets[i]);
    }
    out.insert(out.end(), strtab.begin(), strtab.end());
    return out;
}

// PFS0 holding the given files, like an NSP.
std::vector<u8> MakePfs0WithFiles(const std::vector<std::pair<std::string, std::vector<u8>>>& files) {
    std::vector<std::string> names;
    for (const auto& file : files) {
        names.push_back(file.first);
    }
    auto out = MakePfs0(names);
    u64 offset = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        const u64 size = files[i].second.size();
        Put(out, 0x10 + i * 0x18, offset);
        Put(out, 0x10 + i * 0x18 + 8, size);
        offset += size;
    }
    for (const auto& file : files) {
        out.insert(out.end(), file.second.begin(), file.second.end());
    }
    return out;
}

std::vector<u8> MakeDiscoveryNca(u64 title_id, NcaHeader::ContentType type,
                                 const std::vector<u8>& partition) {
    std::vector<u8> bytes(0xC00);
    NcaHeader header{};
    header.magic = NcaHeader::MagicDecrypted;
    header.content_type = type;
    header.program_id = title_id;
    header.sdk_addon_version = 0x000C0000;
    header.fs_info[0].start_sector = 6;
    header.fs_info[0].end_sector = 6 + static_cast<u32>((partition.size() + 0x1FF) / 0x200);
    NcaFsHeader fs{};
    fs.version = 2;
    fs.fs_type = NcaFsHeader::FsType::PartitionFs;
    fs.hash_type = NcaFsHeader::HashType::None;
    fs.encryption_type = NcaFsHeader::EncryptionType::None;
    Put(bytes, 0, header);
    Put(bytes, sizeof(header), fs);
    bytes.insert(bytes.end(), partition.begin(), partition.end());
    bytes.resize(size_t{header.fs_info[0].end_sector} * 0x200);
    return bytes;
}

// A card image whose root HFS0 holds empty partitions with the given names.
std::vector<u8> MakeXci(const std::vector<std::string>& partitions) {
    std::vector<u8> partition;
    Put(partition, 0, Common::MakeMagic('H', 'F', 'S', '0'));
    partition.resize(0x10);

    std::string strtab;
    std::vector<u8> root;
    Put(root, 0, Common::MakeMagic('H', 'F', 'S', '0'));
    Put(root, 4, static_cast<u32>(partitions.size()));
    root.resize(0x10 + partitions.size() * 0x40);
    for (size_t i = 0; i < partitions.size(); ++i) {
        Put(root, 0x10 + i * 0x40, static_cast<u64>(i * partition.size()));
        Put(root, 0x10 + i * 0x40 + 8, static_cast<u64>(partition.size()));
        Put(root, 0x10 + i * 0x40 + 0x10, static_cast<u32>(strtab.size()));
        strtab += partitions[i];
        strtab += '\0';
    }
    Put(root, 8, static_cast<u32>(strtab.size()));
    root.insert(root.end(), strtab.begin(), strtab.end());
    for (size_t i = 0; i < partitions.size(); ++i) {
        root.insert(root.end(), partition.begin(), partition.end());
    }

    std::vector<u8> out(0x200);
    Put(out, 0x100, Common::MakeMagic('H', 'E', 'A', 'D'));
    Put(out, 0x130, u64{0x200});
    Put(out, 0x138, static_cast<u64>(root.size()));
    out.insert(out.end(), root.begin(), root.end());
    return out;
}

// One title for a NAND install: a metadata NCA (named meta_digit x32) whose CNMT lists one NCA
// (named content_digit x32).
std::vector<std::pair<std::string, std::vector<u8>>> MakeInstallTitle(u64 id, TitleType type,
                                                                      u32 version, char meta_digit,
                                                                      char content_digit) {
    CNMTHeader header{};
    header.title_id = id;
    header.title_version = version;
    header.type = type;
    header.table_offset = sizeof(OptionalHeader);
    header.number_content_entries = 1;
    ContentRecord record{};
    record.nca_id = Common::HexStringToArray<16>(std::string(32, content_digit));
    record.type = type == TitleType::AOC ? ContentRecordType::Data : ContentRecordType::Program;
    const CNMT cnmt{header, {}, {record}, {}};
    const auto content_type =
        type == TitleType::AOC ? NcaHeader::ContentType::Data : NcaHeader::ContentType::Program;
    return {{std::string(32, meta_digit) + ".cnmt.nca",
             MakeDiscoveryNca(id, NcaHeader::ContentType::Meta,
                              MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}}))},
            {std::string(32, content_digit) + ".nca",
             MakeDiscoveryNca(id, content_type, MakePfs0WithFiles({{"main", {0}}}))}};
}

// A card image whose secure partition is the given PFS0.
std::vector<u8> MakeCardWithSecure(const std::vector<u8>& package) {
    auto card = MakeXci({"normal", "secure"});
    constexpr size_t SecureEntry = 0x210 + 0x40;
    Put(card, SecureEntry + 8, static_cast<u64>(package.size()));
    card.resize(card.size() - 0x10);
    card.insert(card.end(), package.begin(), package.end());
    Put(card, 0x138, static_cast<u64>(card.size() - 0x200));
    return card;
}

// A registered cache over a new directory, removed with it.
struct InstallCache {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        fmt::format("headchii-nand-install-{}",
                    std::chrono::steady_clock::now().time_since_epoch().count());
    RealVfsFilesystem vfs;
    RegisteredCache cache{vfs.CreateDirectory(path.string(), OpenMode::ReadWrite)};
    ~InstallCache() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

TEST_CASE("NAND install takes the update and DLC a container carries, not its base game",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 Dlc = Base + 0x1001;
    std::vector<std::pair<std::string, std::vector<u8>>> files;
    for (auto&& title : {MakeInstallTitle(Base, TitleType::Application, 0, 'a', '1'),
                         MakeInstallTitle(Update, TitleType::Update, 0x10000, 'b', '2'),
                         MakeInstallTitle(Dlc, TitleType::AOC, 0, 'c', '3')}) {
        files.insert(files.end(), title.begin(), title.end());
    }
    const auto package = MakePfs0WithFiles(files);
    const auto card = MakeCardWithSecure(package);

    std::string name;
    std::vector<u8> bytes;
    SECTION("NSP") {
        name = "game.nsp";
        bytes = package;
    }
    SECTION("XCI") {
        name = "game.xci";
        bytes = card;
    }
    SECTION("XCI-shaped XCZ") {
        name = "game.xcz";
        bytes = card;
    }
    SECTION("PFS0-shaped XCZ") {
        name = "game.xcz";
        bytes = package;
    }
    CAPTURE(name);

    InstallCache nand;
    const auto file = std::make_shared<VectorVfsFile>(std::move(bytes), name);
    REQUIRE(ContentManager::InstallContainer(nand.cache, file, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    CHECK(nand.cache.HasEntry(Update, ContentRecordType::Meta));
    CHECK(nand.cache.HasEntry(Update, ContentRecordType::Program));
    CHECK(nand.cache.HasEntry(Dlc, ContentRecordType::Meta));
    CHECK(nand.cache.HasEntry(Dlc, ContentRecordType::Data));
    CHECK_FALSE(nand.cache.HasEntry(Base, ContentRecordType::Meta));
}

TEST_CASE("NAND install reports a container whose later title fails after others installed",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 Dlc = Base + 0x1001;
    auto files = MakeInstallTitle(Update, TitleType::Update, 0x10000, 'b', '2');
    // The DLC's CNMT lists a data NCA the container doesn't hold.
    files.push_back(MakeInstallTitle(Dlc, TitleType::AOC, 0, 'c', '3').front());

    InstallCache nand;
    const auto file = std::make_shared<VectorVfsFile>(MakePfs0WithFiles(files), "game.nsp");
    CHECK(ContentManager::InstallContainer(nand.cache, file, &VfsRawCopy) ==
          ContentManager::InstallResult::PartialFailure);
    CHECK(nand.cache.HasEntry(Update, ContentRecordType::Program));
}

TEST_CASE("NAND install of a card image with only its base game reports the base install",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    InstallCache nand;
    const auto file = std::make_shared<VectorVfsFile>(
        MakeCardWithSecure(
            MakePfs0WithFiles(MakeInstallTitle(Base, TitleType::Application, 0, 'a', '1'))),
        "game.xci");
    CHECK(ContentManager::InstallContainer(nand.cache, file, &VfsRawCopy) ==
          ContentManager::InstallResult::BaseInstallAttempted);
    CHECK_FALSE(nand.cache.HasEntry(Base, ContentRecordType::Meta));
}

TEST_CASE("NAND install of an incomplete update keeps the installed one",
          "[core][file_sys][nand_install]") {
    constexpr u64 Update = 0x0100ABCD00010800ULL;
    InstallCache nand;
    const auto installed = std::make_shared<VectorVfsFile>(
        MakePfs0WithFiles(MakeInstallTitle(Update, TitleType::Update, 0x10000, 'b', '2')),
        "v1.nsp");
    REQUIRE(ContentManager::InstallContainer(nand.cache, installed, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);

    // The newer update lists a program NCA the file does not hold.
    auto files = MakeInstallTitle(Update, TitleType::Update, 0x20000, 'd', '4');
    const auto newer = std::make_shared<VectorVfsFile>(MakePfs0WithFiles(files), "v2.nsp");
    files.pop_back();
    const auto broken = std::make_shared<VectorVfsFile>(MakePfs0WithFiles(files), "v2.nsp");
    CHECK(ContentManager::InstallContainer(nand.cache, broken, &VfsRawCopy) ==
          ContentManager::InstallResult::Failure);
    CHECK(nand.cache.HasEntry(Update, ContentRecordType::Program));
    CHECK(nand.cache.GetEntryVersion(Update) == 0x10000u);

    CHECK(ContentManager::InstallContainer(nand.cache, newer, &VfsRawCopy) ==
          ContentManager::InstallResult::Overwrite);
    CHECK(nand.cache.GetEntryVersion(Update) == 0x20000u);
}

TEST_CASE("NAND install of an update that is cut off keeps the installed one",
          "[core][file_sys][nand_install]") {
    constexpr u64 Update = 0x0100ABCD00010800ULL;
    InstallCache nand;
    const auto installed = std::make_shared<VectorVfsFile>(
        MakePfs0WithFiles(MakeInstallTitle(Update, TitleType::Update, 0x10000, 'b', '2')),
        "v1.nsp");
    REQUIRE(ContentManager::InstallContainer(nand.cache, installed, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);

    // Every file is still listed at its full size; only the last byte of the last one is missing.
    const auto files = MakeInstallTitle(Update, TitleType::Update, 0x20000, 'd', '4');
    auto package = MakePfs0WithFiles(files);
    auto card = MakeCardWithSecure(package);
    package.pop_back();
    card.pop_back();
    for (const auto& file : {std::make_shared<VectorVfsFile>(package, "v2.nsp"),
                             std::make_shared<VectorVfsFile>(card, "v2.xci")}) {
        CAPTURE(file->GetName());
        CHECK(ContentManager::InstallContainer(nand.cache, file, &VfsRawCopy) ==
              ContentManager::InstallResult::Failure);
        CHECK(nand.cache.HasEntry(Update, ContentRecordType::Program));
        CHECK(nand.cache.GetEntryVersion(Update) == 0x10000u);
    }
}

TEST_CASE("NAND install of a file that is not there fails", "[core][file_sys][nand_install]") {
    InstallCache nand;
    CHECK(ContentManager::InstallContainer(nand.cache, nullptr, &VfsRawCopy) ==
          ContentManager::InstallResult::Failure);
}

TEST_CASE("A card image without a secure partition is refused, not opened",
          "[core][file_sys][card_image]") {
    // A valid card header and a root HFS0 that lists only "normal".
    const auto bytes = MakeXci({"normal"});
    for (const std::string name : {"game.xci", "game.xcz"}) {
        CAPTURE(name);
        const auto file = std::make_shared<VectorVfsFile>(bytes, name);
        InstallCache nand;
        CHECK(ContentManager::InstallContainer(nand.cache, file, &VfsRawCopy) ==
              ContentManager::InstallResult::Failure);
        CHECK(Loader::OpenContainerAsNsp(file, Loader::GuessFromFilename(name)) == nullptr);
        CHECK(Loader::AppLoader_XCI::IdentifyType(file) == Loader::FileType::Error);
    }

    XCI xci{std::make_shared<VectorVfsFile>(bytes, "game.xci")};
    CHECK(xci.GetStatus() == Loader::ResultStatus::ErrorXCIMissingPartition);
    CHECK(xci.GetSecurePartitionNSP() == nullptr);
    CHECK(xci.GetProgramTitleID() == 0);
    CHECK(xci.GetProgramTitleIDs().empty());
    CHECK(xci.GetNCAByType(NCAContentType::Control) == nullptr);
    CHECK(xci.GetProgramNCAFile() == nullptr);
    CHECK(xci.GetSystemUpdateVersion() == 0);
    CHECK(xci.GetPartitions().size() == 1);
    CHECK(xci.ConcatenatedPseudoDirectory()->GetFiles().empty());

    InstallCache nand;
    CHECK(nand.cache.InstallEntry(xci, true, &VfsRawCopy) == InstallResult::ErrorMetaFailed);
}

TEST_CASE("The game loader answers for a card image that was refused",
          "[core][file_sys][card_image]") {
    ScopedSystemTestContext environment;
    Core::System system;
    ManualContentProvider provider;
    Loader::AppLoader_XCI loader{
        std::make_shared<VectorVfsFile>(MakeXci({"normal"}), "game.xci"),
        system.GetFileSystemController(), provider, 0, 0};

    u64 id{};
    std::vector<u64> ids;
    std::string title;
    std::vector<u8> icon;
    VirtualFile file;
    CHECK(loader.ReadProgramId(id) != Loader::ResultStatus::Success);
    CHECK(loader.ReadProgramIds(ids) == Loader::ResultStatus::ErrorXCIMissingPartition);
    CHECK(ids.empty());
    CHECK(loader.ReadTitle(title) != Loader::ResultStatus::Success);
    CHECK(loader.ReadIcon(icon) != Loader::ResultStatus::Success);
    CHECK(loader.ReadRomFS(file) != Loader::ResultStatus::Success);
    CHECK(loader.ReadUpdateRaw(file) != Loader::ResultStatus::Success);
    CHECK(loader.ReadManualRomFS(file) == Loader::ResultStatus::ErrorXCIMissingPartition);
    CHECK(loader.VerifyIntegrity([](size_t, size_t) { return true; }) ==
          Loader::ResultStatus::ErrorXCIMissingPartition);
}

TEST_CASE("A card image needs its normal and secure partitions, not its update and logo",
          "[core][file_sys][card_image]") {
    const auto status = [](const std::vector<std::string>& partitions) {
        return XCI{std::make_shared<VectorVfsFile>(MakeXci(partitions), "game.xci")}.GetStatus();
    };
    CHECK(status({"normal", "secure"}) == Loader::ResultStatus::Success);
    CHECK(status({"update", "normal", "secure", "logo"}) == Loader::ResultStatus::Success);
    CHECK(status({"update", "secure", "logo"}) == Loader::ResultStatus::ErrorXCIMissingPartition);
    CHECK(status({"update", "normal", "logo"}) == Loader::ResultStatus::ErrorXCIMissingPartition);
    CHECK(status({}) == Loader::ResultStatus::ErrorXCIMissingPartition);
}

TEST_CASE("A card image that is cut off is refused", "[core][file_sys][card_image]") {
    const auto card = MakeCardWithSecure(
        MakePfs0WithFiles(MakeInstallTitle(0x0100ABCD00010800ULL, TitleType::Update, 1, 'b', '2')));
    REQUIRE(XCI{std::make_shared<VectorVfsFile>(card, "game.xci")}.GetStatus() ==
            Loader::ResultStatus::Success);

    // The root HFS0 is at 0x200, its data (the normal partition, then the secure one) after it.
    constexpr size_t RootData = 0x210 + 2 * 0x40 + sizeof("normal\0secure");
    constexpr size_t Secure = RootData + 0x10;
    for (const size_t size : {size_t{0}, size_t{0x100}, size_t{0x1FF}, size_t{0x200}, size_t{0x20F},
                              size_t{0x250}, RootData - 1, RootData, RootData + 8, Secure,
                              Secure + 8, Secure + 0x10, Secure + 0x40}) {
        CAPTURE(size);
        const std::vector<u8> cut(card.begin(), card.begin() + static_cast<std::ptrdiff_t>(size));
        const auto file = std::make_shared<VectorVfsFile>(cut, "game.xci");
        XCI xci{file};
        CHECK(xci.GetStatus() != Loader::ResultStatus::Success);
        CHECK(xci.GetProgramTitleID() == 0);
        CHECK(xci.GetNCAByType(NCAContentType::Program) == nullptr);
        CHECK(Loader::AppLoader_XCI::IdentifyType(file) == Loader::FileType::Error);
        CHECK(Loader::OpenContainerAsNsp(file, Loader::FileType::XCI) == nullptr);
    }
}

TEST_CASE("A card image whose tables point past its end is refused",
          "[core][file_sys][card_image]") {
    const auto status = [](std::vector<u8> bytes) {
        return XCI{std::make_shared<VectorVfsFile>(std::move(bytes), "game.xci")}.GetStatus();
    };
    constexpr size_t SecureEntry = 0x210 + 0x40;

    auto root_past_end = MakeXci({"normal", "secure"});
    Put(root_past_end, 0x130, u64{0x10'0000});
    CHECK(status(root_past_end) == Loader::ResultStatus::ErrorBadXCIHeader);

    auto secure_past_end = MakeXci({"normal", "secure"});
    Put(secure_past_end, SecureEntry, u64{0x10'0000});
    CHECK(status(secure_past_end) == Loader::ResultStatus::ErrorBadPFSHeader);

    // The secure partition claims a terabyte, and a table of 16 GiB in it: refused without taking
    // the memory for it.
    auto huge_table = MakeXci({"normal", "secure"});
    Put(huge_table, SecureEntry + 8, u64{1} << 40);
    Put(huge_table, huge_table.size() - 0x10 + 4, u32{0x1000'0000});
    CHECK(status(huge_table) == Loader::ResultStatus::ErrorIncorrectPFSFileSize);

    CHECK(XCI{nullptr}.GetStatus() == Loader::ResultStatus::ErrorNullFile);
}

TEST_CASE("A partition table is checked before it is used", "[core][file_sys][card_image]") {
    const auto open = [](std::vector<u8> bytes) {
        return PartitionFilesystem{std::make_shared<VectorVfsFile>(std::move(bytes), "a.nsp")};
    };

    const auto good = open(MakePfs0({"main", "main.npdm"}));
    CHECK(good.GetStatus() == Loader::ResultStatus::Success);
    CHECK(good.GetFiles().size() == 2);
    CHECK(good.GetFile("main.npdm") != nullptr);

    auto name_past_table = MakePfs0({"main"});
    Put(name_past_table, 0x10 + 0x10, u32{0x7FFFFFF0});
    const auto bad_name = open(name_past_table);
    CHECK(bad_name.GetStatus() == Loader::ResultStatus::ErrorBadPFSHeader);
    CHECK(bad_name.GetFiles().empty());

    auto unended_name = MakePfs0({"main"});
    unended_name.back() = 'x';
    CHECK(open(unended_name).GetFile("mainx") != nullptr);

    auto huge_table = MakePfs0({"main"});
    Put(huge_table, 4, u32{0xFFFFFFFF});
    Put(huge_table, 8, u32{0xFFFFFFFF});
    CHECK(open(huge_table).GetStatus() == Loader::ResultStatus::ErrorIncorrectPFSFileSize);

    // More entries than 16 bits count.
    const auto many = open(MakePfs0(std::vector<std::string>(70000, "a")));
    CHECK(many.GetStatus() == Loader::ResultStatus::Success);
    CHECK(many.GetFiles().size() == 70000);

    CHECK(PartitionFilesystem{nullptr}.GetStatus() == Loader::ResultStatus::ErrorNullFile);
}

} // namespace
