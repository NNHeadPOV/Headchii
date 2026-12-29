// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/mii/mii_manager.h"
#include "core/hle/service/mii/mii_result.h"
#include "core/hle/service/mii/mii_util.h"
#include "core/hle/service/mii/types/char_info.h"
#include "tests/core/system_test_context.h"

namespace {
using namespace Service::Mii;

constexpr Common::UUID LegacyAuthor{
    {'y', 'u', 'z', 'u', ' ', 'D', 'e', 'f', 'a', 'u', 'l', 't', ' ', 'U', 'I', 'D'}};
using Record = std::array<u8, sizeof(StoreData)>;

StoreData EditorMii(u32 index) {
    StoreData mii{};
    mii.BuildDefault(index);
    auto bytes = std::bit_cast<Record>(mii);
    constexpr auto payload_size = sizeof(StoreData) - sizeof(u16);
    std::array<u8, sizeof(LegacyAuthor) + payload_size> payload{};
    std::memcpy(payload.data(), &LegacyAuthor, sizeof(LegacyAuthor));
    std::memcpy(payload.data() + sizeof(LegacyAuthor), bytes.data(), payload_size);
    const auto checksum = MiiUtil::CalculateCrc16(payload.data(), payload.size());
    std::memcpy(bytes.data() + payload_size, &checksum, sizeof(checksum));
    return std::bit_cast<StoreData>(bytes);
}

std::string ReadDatabase(const std::filesystem::path& path) {
    std::ifstream file{path, std::ios::binary};
    REQUIRE(file.is_open());
    return {std::istreambuf_iterator<char>{file}, {}};
}
} // namespace

TEST_CASE("Mii editor records use the system settings author across sessions", "[core][mii]") {
    ScopedSystemTestContext environment;
    const auto path = environment.Directory() / "system/save/8000000000000030/MiiDatabase.dat";
    const auto first = EditorMii(0);
    auto second = EditorMii(1);
    {
        MiiManager manager;
        DatabaseSessionMetadata session{.interface_version = 1, .author_id = LegacyAuthor};
        REQUIRE(manager.Initialize(session).IsSuccess());
        REQUIRE(manager.AddOrReplace(session, first).IsSuccess());
        REQUIRE(manager.AddOrReplace(session, second).IsSuccess());
        second.SetNickname({u'E', u'd', u'i', u't'});
        second.SetDataChecksum();
        REQUIRE(manager.AddOrReplace(session, second).IsSuccess());
        const auto saved = ReadDatabase(path);
        REQUIRE(saved.size() == sizeof(NintendoFigurineDatabase));

        auto damaged = std::bit_cast<Record>(first);
        damaged[0x40] ^= 1;
        CHECK(manager.AddOrReplace(session, std::bit_cast<StoreData>(damaged)) ==
              ResultInvalidStoreData);
        StoreData wrong_author{};
        wrong_author.BuildDefault(2);
        CHECK(manager.AddOrReplace(session, wrong_author) == ResultInvalidStoreData);
        CHECK(ReadDatabase(path) == saved);
        CHECK(manager.GetCount(session, SourceFlag::Database) == 2);
    }
    MiiManager reopened;
    DatabaseSessionMetadata session{.interface_version = 1, .author_id = LegacyAuthor};
    REQUIRE(reopened.Initialize(session).IsSuccess());
    std::array<StoreDataElement, 2> entries{};
    u32 count{};
    REQUIRE(reopened.Get(session, entries, count, SourceFlag::Database).IsSuccess());
    REQUIRE(count == 2);
    CHECK(std::bit_cast<Record>(entries[0].store_data) == std::bit_cast<Record>(first));
    CHECK(std::bit_cast<Record>(entries[1].store_data) == std::bit_cast<Record>(second));

    std::array<StoreData, 6> defaults{};
    count = 0;
    REQUIRE(reopened.Get(session, defaults, count, SourceFlag::Default).IsSuccess());
    REQUIRE(count == defaults.size());
    for (const auto& mii : defaults) {
        CHECK(mii.IsValid(LegacyAuthor) == ValidationResult::NoErrors);
    }

    const auto saved = ReadDatabase(path);
    DatabaseSessionMetadata fresh{};
    REQUIRE(reopened.Initialize(fresh).IsSuccess());
    count = 0;
    REQUIRE(reopened.Get(fresh, entries, count, SourceFlag::Database).IsSuccess());
    REQUIRE(count == 2);
    CHECK(entries[1].store_data.IsValid(fresh.author_id) == ValidationResult::NoErrors);
    CHECK(ReadDatabase(path) == saved);
}

TEST_CASE("A failed Mii editor save keeps the last good database", "[core][mii]") {
    ScopedSystemTestContext environment;
    const auto path = environment.Directory() / "system/save/8000000000000030/MiiDatabase.dat";
    MiiManager manager;
    DatabaseSessionMetadata session{};
    REQUIRE(manager.Initialize(session).IsSuccess());
    StoreData first{};
    first.BuildDefault(0);
    REQUIRE(manager.AddOrReplace(session, first).IsSuccess());
    const auto saved = ReadDatabase(path);

    SECTION("the database directory becomes unavailable") {
        const auto moved = environment.Directory() / "moved";
        std::filesystem::rename(path.parent_path(), moved);
        std::ofstream{path.parent_path()}.put('x');
        StoreData second{};
        second.BuildDefault(1);
        CHECK(manager.AddOrReplace(session, second).IsFailure());
        CHECK(manager.GetCount(session, SourceFlag::Database) == 1);
        CHECK(ReadDatabase(moved / path.filename()) == saved);
    }
    SECTION("the database cannot be read completely") {
        std::filesystem::resize_file(path, saved.size() - 1);
        MiiManager reopened;
        REQUIRE(reopened.Initialize(session).IsFailure());
        CHECK(reopened.AddOrReplace(session, first).IsFailure());
        CHECK(ReadDatabase(path) == saved.substr(0, saved.size() - 1));
        const auto unavailable = environment.Directory() / "unavailable";
        std::filesystem::rename(path, unavailable);
        CHECK(reopened.IsBrokenWithClearFlag(session));
        CHECK(reopened.AddOrReplace(session, first).IsFailure());
        CHECK_FALSE(std::filesystem::exists(path));
        std::filesystem::rename(unavailable, path);
        REQUIRE(reopened.IsBrokenWithClearFlag(session));
        REQUIRE(reopened.AddOrReplace(session, first).IsSuccess());
        CHECK_FALSE(reopened.IsBrokenWithClearFlag(session));
        MiiManager recovered;
        REQUIRE(recovered.Initialize(session).IsSuccess());
        CHECK(recovered.GetCount(session, SourceFlag::Database) == 1);
        bool preserved{};
        for (const auto& entry : std::filesystem::directory_iterator(path.parent_path())) {
            if (entry.path().extension() == ".broken") {
                preserved = ReadDatabase(entry.path()) == saved.substr(0, saved.size() - 1);
            }
        }
        CHECK(preserved);
    }
    SECTION("the database checksum is wrong") {
        std::fstream file{path, std::ios::binary | std::ios::in | std::ios::out};
        file.seekp(-1, std::ios::end);
        file.put(static_cast<char>(saved.back() ^ 1));
        file.close();
        REQUIRE(file.good());
        const auto damaged = ReadDatabase(path);
        MiiManager reopened;
        REQUIRE(reopened.Initialize(session) == ResultInvalidDatabaseChecksum);
        CHECK(reopened.AddOrReplace(session, first).IsFailure());
        CHECK(ReadDatabase(path) == damaged);
        REQUIRE(reopened.Format(session).IsSuccess());
        REQUIRE(reopened.AddOrReplace(session, first).IsSuccess());
    }
}

TEST_CASE("A full Mii database reopens without losing the last record", "[core][mii]") {
    ScopedSystemTestContext environment;
    MiiManager manager;
    DatabaseSessionMetadata session{};
    REQUIRE(manager.Initialize(session).IsSuccess());
    StoreData mii{};
    for (std::size_t i = 0; i < MaxDatabaseLength; ++i) {
        mii.BuildDefault(0);
        REQUIRE(manager.AddOrReplace(session, mii).IsSuccess());
    }
    MiiManager reopened;
    REQUIRE(reopened.Initialize(session).IsSuccess());
    CHECK(reopened.IsFullDatabase());
    CHECK(reopened.FindIndex(mii.GetCreateId(), false) == MaxDatabaseLength - 1);
    mii.BuildDefault(0);
    CHECK(reopened.AddOrReplace(session, mii) == ResultDatabaseFull);
}

TEST_CASE("A later save cannot publish a rejected Mii edit", "[core][mii]") {
    ScopedSystemTestContext environment;
    MiiManager manager;
    DatabaseSessionMetadata session{};
    REQUIRE(manager.Initialize(session).IsSuccess());
    StoreData first{};
    first.BuildDefault(0);
    StoreData second{};
    second.BuildDefault(1);
    REQUIRE(manager.AddOrReplace(session, first).IsSuccess());
    REQUIRE(manager.AddOrReplace(session, second).IsSuccess());
    const auto before = session.update_counter;

    const auto dir = environment.Directory() / "system/save/8000000000000030";
    const auto moved = environment.Directory() / "moved";
    std::filesystem::rename(dir, moved);
    SECTION("delete") {
        CHECK(manager.Delete(session, first.GetCreateId()) == ResultUnknown);
    }
    SECTION("move") {
        CHECK(manager.Move(session, 1, first.GetCreateId()) == ResultUnknown);
    }
    SECTION("append") {
        CharInfo info{};
        manager.BuildDefault(info, 2);
        CHECK(manager.Append(session, info) == ResultUnknown);
    }
    CHECK(session.update_counter == before);
    CHECK_FALSE(manager.IsUpdated(session, SourceFlag::Database));
    CHECK(manager.GetCount(session, SourceFlag::Database) == 2);
    CHECK(manager.FindIndex(first.GetCreateId(), false) == 0);

    std::filesystem::rename(moved, dir);
    REQUIRE(manager.AddOrReplace(session, second).IsSuccess());
    MiiManager reopened;
    REQUIRE(reopened.Initialize(session).IsSuccess());
    CHECK(reopened.GetCount(session, SourceFlag::Database) == 2);
    CHECK(reopened.FindIndex(first.GetCreateId(), false) == 0);
    CHECK(reopened.FindIndex(second.GetCreateId(), false) == 1);
}
