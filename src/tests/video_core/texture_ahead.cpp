// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "video_core/texture_cache/texture_ahead.h"

namespace {

using namespace VideoCommon::TextureAhead;

constexpr u64 GiB = u64{1} << 30;
constexpr size_t Space = 1;
constexpr GPUVAddr Address = 0x1000;

Tegra::Texture::TICEntry MakeHeader() {
    using namespace Tegra::Texture;
    TICEntry header{};
    header.address_low = 0x100000;
    header.format.Assign(TextureFormat::BC7U);
    header.r_type.Assign(ComponentType::UNORM);
    header.g_type.Assign(ComponentType::UNORM);
    header.b_type.Assign(ComponentType::UNORM);
    header.a_type.Assign(ComponentType::UNORM);
    header.texture_type.Assign(TextureType::Texture2D);
    header.header_version.Assign(TICHeaderVersion::BlockLinear);
    header.width_minus_one.Assign(255);
    header.height_minus_1.Assign(255);
    header.max_mip_level.Assign(8);
    return header;
}

} // Anonymous namespace

TEST_CASE("Textures ahead follow the current setting", "[video_core][texture_ahead]") {
    auto& setting = Settings::values.prepare_textures;
    const bool previous = setting.GetValue();
    SCOPE_EXIT {
        setting.SetValue(previous);
    };
    setting.SetValue(false);
    CHECK(MostHeld() == 0);
    setting.SetValue(true);
    CHECK(MostHeld() == 6 * GiB);
}

TEST_CASE("Textures ahead hold only what others leave free", "[video_core][texture_ahead]") {
    // No budget reported: nothing.
    CHECK(HeldLimit(6 * GiB, 0, 24 * GiB, 0) == 0);
    // A large card: the setting's most.
    CHECK(HeldLimit(6 * GiB, 32 * GiB, 30 * GiB, 9 * GiB) == 6 * GiB);
    // 16 GiB: a quarter stays free.
    CHECK(HeldLimit(6 * GiB, 16 * GiB, 15 * GiB, 9 * GiB) == 3 * GiB);
    // 8 GiB and less: at least 2 GiB stay free.
    CHECK(HeldLimit(6 * GiB, 8 * GiB, 7 * GiB, 5 * GiB) == GiB);
    CHECK(HeldLimit(6 * GiB, 4 * GiB, 3 * GiB, 3 * GiB) == 0);
    CHECK(HeldLimit(6 * GiB, GiB, GiB, 0) == 0);
    // The collector's own threshold, when that is lower (host memory runs short).
    CHECK(HeldLimit(6 * GiB, 32 * GiB, 10 * GiB, 9 * GiB) == GiB);
    CHECK(HeldLimit(0, 32 * GiB, 30 * GiB, 0) == 0);
}

TEST_CASE("Textures ahead are plain block-compressed 2D ones", "[video_core][texture_ahead]") {
    using namespace Tegra::Texture;
    CHECK(Suits(MakeHeader()));
    const auto changed = [](auto&& change) {
        TICEntry header = MakeHeader();
        change(header);
        return Suits(header);
    };
    CHECK_FALSE(changed([](TICEntry& h) { h.format.Assign(TextureFormat::A8B8G8R8); }));
    CHECK_FALSE(changed([](TICEntry& h) { h.r_type.Assign(ComponentType::FLOAT); }));
    CHECK_FALSE(changed([](TICEntry& h) { h.texture_type.Assign(TextureType::Texture2DArray); }));
    CHECK_FALSE(changed([](TICEntry& h) { h.depth_minus_1.Assign(1); }));
    CHECK_FALSE(changed([](TICEntry& h) { h.block_depth.Assign(1); }));
    CHECK_FALSE(changed([](TICEntry& h) { h.header_version.Assign(TICHeaderVersion::Pitch); }));
    // More levels than the size has.
    CHECK_FALSE(changed([](TICEntry& h) { h.max_mip_level.Assign(9); }));
    CHECK(changed([](TICEntry& h) { h.srgb_conversion.Assign(1); }));

    CHECK(HashOf(TICEntry{}) == 0);
    CHECK(HashOf(MakeHeader()) != 0);
}

TEST_CASE("Textures ahead wait until a table entry has settled", "[video_core][texture_ahead]") {
    Table table;
    REQUIRE(table.Follow(Space, Address, 99, 0));
    CHECK(table.Size() == 100);
    CHECK_FALSE(table.Holds(5, 7));
    CHECK_FALSE(table.Replaced(5, 7)); // not read yet

    CHECK_FALSE(table.Look(5, 7, 0));
    CHECK(table.Holds(5, 7));
    CHECK_FALSE(table.Look(5, 7, SettleFrames - 1));
    CHECK_FALSE(table.Look(5, 8, SettleFrames)); // changed: from the start
    CHECK(table.Replaced(5, 7));
    CHECK_FALSE(table.Look(5, 8, 2 * SettleFrames - 1));
    CHECK(table.Look(5, 8, 2 * SettleFrames));
    table.Set(5, 7, State::Done); // of what it held before
    CHECK(table.Look(5, 8, 2 * SettleFrames));
    table.Set(5, 8, State::Made);
    CHECK_FALSE(table.Look(5, 8, 3 * SettleFrames));

    // Empty entries never.
    CHECK_FALSE(table.Look(6, 0, 0));
    CHECK_FALSE(table.Look(6, 0, SettleFrames));
}

TEST_CASE("Textures ahead are made again a few times after writes", "[video_core][texture_ahead]") {
    Table table;
    REQUIRE(table.Follow(Space, Address, 9, 0));
    u32 frame = 0;
    CHECK_FALSE(table.Look(1, 7, frame));
    for (u32 i = 0; i < MaxRepeats; ++i) {
        frame += SettleFrames;
        REQUIRE(table.Look(1, 7, frame));
        table.Set(1, 7, State::Made);
        table.Again(1, 7, frame);
        CHECK_FALSE(table.Look(1, 7, frame + SettleFrames - 1));
    }
    frame += SettleFrames;
    REQUIRE(table.Look(1, 7, frame));
    table.Again(1, 7, frame);
    CHECK_FALSE(table.Look(1, 7, frame + SettleFrames));
}

TEST_CASE("Textures ahead begin beside those being drawn", "[video_core][texture_ahead]") {
    Table table;
    constexpr u32 Entries = 40 * GroupEntries;
    constexpr u32 Close = 21 * GroupEntries;
    constexpr u32 Distant = 2 * GroupEntries;
    REQUIRE(table.Follow(Space, Address, Entries - 1, 0));
    CHECK_FALSE(table.Look(Close, 1, 0));
    CHECK_FALSE(table.Look(Distant, 2, 0));
    table.MoveTo(Entries);
    CHECK(table.Cursor() == 0);

    // Nothing drawn: any.
    CHECK(table.Look(Close, 1, SettleFrames));
    CHECK(table.Look(Distant, 2, SettleFrames));

    table.NoteDrawn(20 * GroupEntries, SettleFrames, SettleFrames);
    CHECK(table.IsBeside(Close, SettleFrames));
    CHECK(table.IsBeside((20 + BesideGroups) * GroupEntries, SettleFrames));
    CHECK_FALSE(table.IsBeside((21 + BesideGroups) * GroupEntries, SettleFrames));
    CHECK_FALSE(table.IsBeside(Distant, SettleFrames));
    CHECK(table.Look(Close, 1, SettleFrames));
    CHECK_FALSE(table.Look(Distant, 2, SettleFrames));

    // The others once a whole pass saw none of the close ones left.
    table.Set(Close, 1, State::Made);
    table.MoveTo(Entries);
    CHECK_FALSE(table.Look(Distant, 2, SettleFrames));
    table.MoveTo(Entries);
    CHECK(table.Look(Distant, 2, SettleFrames));

    // One deleted unused comes back only beside a drawn one.
    table.Set(Close, 1, State::LetGo);
    CHECK(table.Look(Close, 1, SettleFrames));
    table.Set(Distant, 2, State::LetGo);
    CHECK_FALSE(table.Look(Distant, 2, SettleFrames));

    // Drawn long ago is not drawn.
    CHECK_FALSE(table.WantsLaterDraw(20 * GroupEntries, SettleFrames));
    CHECK(table.WantsLaterDraw(20 * GroupEntries, SettleFrames + DrawnFrames / 2));
    CHECK(table.IsBeside(Close, SettleFrames + DrawnFrames - 1));
    CHECK_FALSE(table.IsBeside(Close, SettleFrames + DrawnFrames));
}

TEST_CASE("Textures ahead follow one table at a time", "[video_core][texture_ahead]") {
    Table table;
    CHECK_FALSE(table.Follows(Space, Address));
    CHECK_FALSE(table.Follow(Space, Address, MaxEntries, 0));
    REQUIRE(table.Follow(Space, Address, 99, 0));
    CHECK_FALSE(table.Look(5, 7, 0));
    CHECK_FALSE(table.Follow(Space, Address + 1, 99, 59));
    CHECK(table.Follows(Space, Address));
    // A larger one at once, another as large when the first was not bound for a while.
    REQUIRE(table.Follow(Space, Address + 1, 199, 59));
    CHECK_FALSE(table.Holds(5, 7));
    CHECK_FALSE(table.Follow(Space, Address, 199, 118));
    REQUIRE(table.Follow(Space, Address, 199, 119));
    // The same table with fewer entries.
    REQUIRE(table.Follow(Space, Address, 9, 120));
    CHECK(table.Size() == 10);
    CHECK(table.Replaced(10, 7));
}
