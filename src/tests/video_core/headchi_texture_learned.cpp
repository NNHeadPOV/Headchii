// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/surface.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/texture_ahead.h"
#include "video_core/texture_cache/texture_learned.h"

namespace {

using namespace VideoCommon;
using namespace VideoCommon::TextureLearned;

ImageInfo Info() {
    ImageInfo info{};
    info.format = VideoCore::Surface::PixelFormat::ASTC_2D_6X6_UNORM;
    info.type = ImageType::e2D;
    info.size.width = 256;
    info.size.height = 128;
    info.size.depth = 1;
    info.resources.levels = 9;
    info.resources.layers = 1;
    return info;
}

void Burst(List& list, u64 first, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        list.Note(first + i);
    }
}

bool Load(List& list, const std::string& bytes) {
    std::istringstream in{bytes, std::ios::binary};
    return list.Read(in);
}

} // namespace

TEST_CASE("TextureLearned: switch values", "[video_core]") {
    using TextureAhead::ParseLearn;
    CHECK(ParseLearn(nullptr) == 0);
    CHECK(ParseLearn("") == 0);
    CHECK(ParseLearn("0") == 0);
    CHECK(ParseLearn("1024") == 1024);
    CHECK(ParseLearn("999999") == TextureAhead::MaxLearnMiB);
    CHECK(ParseLearn("-1") == -1);
    CHECK(ParseLearn("-7") == -1);

    using TextureAhead::ModeOf;
    // Both off: nothing runs. Textures ahead, if set, is left as it is.
    CHECK(ModeOf(0, 0) == 0);
    CHECK(ModeOf(1500, 0) == 1500);
    CHECK(ModeOf(-1, 1024) == -1);
    CHECK(ModeOf(0, 1024) == TextureAhead::LearnMicroseconds);
    CHECK(ModeOf(0, -1) == -1);
}

TEST_CASE("TextureLearned: the pieces stay inside the texture", "[video_core]") {
    for (const u32 size : {1U, 64U, 255U, 256U, 257U, 512U, 4096U, 87552U, 16U << 20, ~0U}) {
        u32 total = 0;
        for (u32 i = 0; i < Samples; ++i) {
            const Piece piece = PieceOf(size, i);
            CHECK(u64{piece.offset} + piece.size <= size);
            CHECK(piece.size <= SampleBytes);
            total += piece.size;
        }
        CHECK(total == (size <= SampleBytes ? size : SampleBytes * Samples));
    }
}

TEST_CASE("TextureLearned: a texture is known by its shape and bytes", "[video_core]") {
    const ImageInfo info = Info();
    SampleData bytes{};
    const u64 mark = MarkOf(info, bytes);
    CHECK(mark != 0);
    CHECK(MarkOf(info, bytes) == mark);

    SampleData others = bytes;
    others.back() = 1;
    CHECK(MarkOf(info, others) != mark);

    ImageInfo other = info;
    other.size.width = 512;
    CHECK(MarkOf(other, bytes) != mark);
    other = info;
    other.resources.levels = 1;
    CHECK(MarkOf(other, bytes) != mark);
    other = info;
    other.format = VideoCore::Surface::PixelFormat::ASTC_2D_8X8_UNORM;
    CHECK(MarkOf(other, bytes) != mark);
}

TEST_CASE("TextureLearned: only bursts are learned", "[video_core]") {
    List list;
    Burst(list, 1, BurstTextures - 1);
    CHECK(list.EndFrame(1) == 0);
    CHECK(list.Size() == 0);
    // Two small frames are no burst together.
    Burst(list, 1, BurstTextures - 1);
    CHECK(list.EndFrame(1) == 0);

    Burst(list, 100, BurstTextures);
    CHECK(list.EndFrame(1) == BurstTextures);
    CHECK(list.Knows(100));
    CHECK(list.Knows(100 + BurstTextures - 1));
    CHECK_FALSE(list.Knows(1));
    // Again: nothing new. A mark of 0 means "could not be read" and is not one.
    Burst(list, 100, BurstTextures);
    CHECK(list.EndFrame(1) == 0);
    for (size_t i = 0; i < BurstTextures; ++i) {
        list.Note(0);
    }
    CHECK(list.EndFrame(1) == 0);
    CHECK_FALSE(list.Knows(0));
}

TEST_CASE("TextureLearned: the list has an end", "[video_core]") {
    List list;
    Burst(list, 1, MaxEntries + 50);
    CHECK(list.EndFrame(1) == MaxEntries);
    CHECK(list.Size() == MaxEntries);
    List next;
    CHECK(Load(next, list.Bytes()));
    CHECK(next.Size() == MaxEntries);
}

TEST_CASE("TextureLearned: the next run knows them, and forgets after many", "[video_core]") {
    List list;
    Burst(list, 100, BurstTextures);
    Burst(list, 500, BurstTextures);
    (void)list.EndFrame(1);
    std::string bytes = list.Bytes();
    const u32 learned_in = list.Run();

    // 100 and on are used in every run, 500 and on never again.
    for (u32 i = 0; i < KeepRuns; ++i) {
        List next;
        REQUIRE(Load(next, bytes));
        CHECK(next.Run() == learned_in + i + 1);
        CHECK(next.Knows(500));
        Burst(next, 100, BurstTextures);
        CHECK(next.EndFrame(1) == 0);
        bytes = next.Bytes();
    }
    List last;
    REQUIRE(Load(last, bytes));
    CHECK(last.Knows(100));
    CHECK_FALSE(last.Knows(500));
}

TEST_CASE("TextureLearned: a damaged file is no list", "[video_core]") {
    List list;
    Burst(list, 100, BurstTextures);
    (void)list.EndFrame(1);
    const std::string bytes = list.Bytes();

    List read;
    CHECK(Load(read, bytes));
    CHECK_FALSE(Load(read, ""));
    CHECK(read.Size() == 0);
    CHECK_FALSE(Load(read, bytes.substr(0, bytes.size() - 1)));
    CHECK_FALSE(Load(read, bytes + "x"));
    for (const size_t place : {size_t{0}, size_t{4}, size_t{12}, size_t{20}, bytes.size() - 1}) {
        std::string damaged = bytes;
        damaged[place] = static_cast<char>(damaged[place] ^ 0x40);
        CHECK_FALSE(Load(read, damaged));
        CHECK(read.Size() == 0);
    }
}

TEST_CASE("TextureLearned: the file is written at the end and while playing", "[video_core]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("headchi_learned_" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto path = dir / "game" / "list.bin";
    {
        List list;
        list.Open(path); // neither file nor folder yet
        CHECK(list.Size() == 0);
        Burst(list, 100, BurstTextures);
        (void)list.EndFrame(1);
        list.SaveBeside();
        Burst(list, 500, BurstTextures);
        (void)list.EndFrame(1);
    } // writes the rest, after the thread
    {
        List list;
        list.Open(path);
        CHECK(list.FromFile() == 2 * BurstTextures);
        CHECK(list.Knows(100));
        CHECK(list.Knows(500));
        // Another game's list does not mix with it.
        list.Open(dir / "other" / "list.bin");
        CHECK(list.Size() == 0);
    }
    {
        std::ofstream{path, std::ios::binary | std::ios::trunc} << "not a list";
        List list;
        list.Open(path);
        CHECK(list.Size() == 0);
        CHECK(list.Run() == 1);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("TextureLearned: an entry the list does not know is looked at again", "[video_core]") {
    using namespace TextureAhead;
    // The game may fill the entry before the texture's memory.
    Slots slots;
    REQUIRE(slots.Follow(1, 0x1000, 63, 0));
    CHECK_FALSE(slots.Ready(5, 77, 0));
    u32 frame = SettleFrames;
    for (u32 look = 0; look < LearnLooks; ++look) {
        CHECK(slots.Ready(5, 77, frame));
        slots.NotLearned(5, 77, frame);
        CHECK(slots.At(5, 77, frame) == SlotState::Unlearned);
        CHECK_FALSE(slots.Ready(5, 77, frame + LookAgainFrames - 1));
        frame += LookAgainFrames;
    }
    // Then not any more, until another texture stands there.
    CHECK_FALSE(slots.Ready(5, 77, frame + 100000));
    CHECK_FALSE(slots.Ready(5, 78, frame));
    CHECK(slots.Ready(5, 78, frame + SettleFrames));
}

TEST_CASE("TextureLearned: the list knows which turn used a texture first", "[video_core]") {
    List list;
    // Bursts at most TurnFrames apart are one turn, however long it lasts.
    Burst(list, 100, BurstTextures);
    (void)list.EndFrame(5000);
    Burst(list, 200, BurstTextures);
    (void)list.EndFrame(5000 + TurnFrames);
    Burst(list, 300, BurstTextures);
    (void)list.EndFrame(5000 + 2 * TurnFrames);
    // A later one, that uses one of the first again.
    Burst(list, 400, BurstTextures);
    list.Note(100);
    (void)list.EndFrame(5001 + 3 * TurnFrames);
    CHECK(list.TurnOf(100) == 1);
    CHECK(list.TurnOf(200) == 1);
    CHECK(list.TurnOf(300) == 1);
    CHECK(list.TurnOf(400) == 2);
    CHECK(list.TurnOf(99) == 0);

    // The next run knows it, and what this run does first counts from then on.
    List next;
    REQUIRE(Load(next, list.Bytes()));
    CHECK(next.TurnOf(400) == 2);
    Burst(next, 400, BurstTextures);
    (void)next.EndFrame(10);
    CHECK(next.TurnOf(400) == 1);
    CHECK(next.TurnOf(100) == 1);
}

TEST_CASE("TextureLearned: the list knows how far this run is", "[video_core]") {
    List list;
    for (u64 turn = 1; turn <= 3; ++turn) {
        Burst(list, 100 * turn, 2 * BurstTextures);
        (void)list.EndFrame(1000 * turn);
    }
    CHECK(list.Reached() == 0); // the first run has nothing to go by
    List next;
    REQUIRE(Load(next, list.Bytes()));
    CHECK(next.Reached() == 0);
    Burst(next, 5000, BurstTextures); // unknown ones say nothing
    (void)next.EndFrame(10);
    CHECK(next.Reached() == 0);
    Burst(next, 200, BurstTextures); // most are of turn 2
    Burst(next, 300, 2);
    (void)next.EndFrame(20);
    CHECK(next.Reached() == 2);
    Burst(next, 200, BurstTextures); // used in this run already
    (void)next.EndFrame(30);
    CHECK(next.Reached() == 2);
}

namespace {

using namespace VideoCommon::TextureAhead;

/// A table of 64 entries that all hold a settled texture; entry i has the hash 1000 + i.
void Settle(Slots& slots) {
    REQUIRE(slots.Follow(1, 0x1000, 63, 0));
    for (u32 i = 0; i < 64; ++i) {
        CHECK_FALSE(slots.Ready(i, 1000 + i, 0));
    }
}
void AddWish(std::vector<Wish>& wishes, Slots& slots, u32 slot, u32 turn, u64 device) {
    REQUIRE(slots.Ready(slot, 1000 + slot, SettleFrames));
    wishes.push_back({.hash = 1000 + slot, .device = device, .slot = slot, .turn = turn});
    slots.MarkWished(slot, 1000 + slot);
    // It is looked at once, and a draw still sees it as known and not made.
    CHECK_FALSE(slots.Ready(slot, 1000 + slot, SettleFrames + 1));
    CHECK(slots.At(slot, 1000 + slot, SettleFrames + 1) == SlotState::Waiting);
}

} // namespace

TEST_CASE("TextureLearned: the next turn is made first, the small before the large",
          "[video_core]") {
    Slots slots;
    Settle(slots);
    std::vector<Wish> wishes;
    // In the table's order, as they were made before: 1 and 2 would take all the room.
    AddWish(wishes, slots, 1, 3, 40);
    AddWish(wishes, slots, 2, 3, 60);
    AddWish(wishes, slots, 3, 2, 50);
    AddWish(wishes, slots, 4, 2, 10);
    AddWish(wishes, slots, 5, 1, 30);
    AddWish(wishes, slots, 6, 2, 20);
    SortWishes(wishes, slots, 3); // turns 1 and 2 are over: they come last, turn 2 at the very end
    CHECK(wishes.back().slot == 1);
    CHECK(wishes.front().slot == 3);
    SortWishes(wishes, slots, 0);
    REQUIRE(wishes.size() == 6);

    u64 held = 0;
    std::vector<u32> made;
    const auto fits = [&](const Wish& wish) { return held + wish.device <= 100; };
    const auto make = [&](const Wish& wish) {
        held += wish.device;
        made.push_back(wish.slot);
        slots.Set(wish.slot, wish.hash, SlotState::Made);
        return true;
    };
    const auto no_room = MakeWished(wishes, slots, fits, make);
    CHECK(made == std::vector<u32>{5, 4, 6});
    CHECK(held <= 100);
    REQUIRE(no_room.has_value());
    CHECK(no_room->slot == 3);
    CHECK(wishes.size() == 3);

    // The turn used what was there: now the rest of it, and then the turn after.
    held = 0;
    REQUIRE(MakeWished(wishes, slots, fits, make).has_value());
    CHECK(made == std::vector<u32>{5, 4, 6, 3, 1});
    CHECK(wishes.size() == 1);
}

TEST_CASE("TextureLearned: a wish ends when its entry changes, is drawn or is refused",
          "[video_core]") {
    Slots slots;
    Settle(slots);
    std::vector<Wish> wishes;
    for (u32 slot = 1; slot <= 6; ++slot) {
        AddWish(wishes, slots, slot, 1, slot);
    }
    CHECK_FALSE(slots.Ready(1, 7777, SettleFrames + 2)); // another texture stands there
    slots.Set(2, 1002, SlotState::Drawn);
    SortWishes(wishes, slots, 0);
    REQUIRE(wishes.size() == 4);

    std::vector<u32> tried;
    const auto fits = [](const Wish&) { return true; };
    const auto make = [&](const Wish& wish) {
        tried.push_back(wish.slot);
        if (wish.slot == 3) {
            slots.Set(3, wish.hash, SlotState::Refused);
        } else if (wish.slot == 4) {
            slots.NotLearned(4, wish.hash, SettleFrames + 2); // its memory holds something else now
        } // 5: not now, its memory is being written
        return wish.slot != 5;
    };
    CHECK_FALSE(MakeWished(wishes, slots, fits, make).has_value());
    CHECK(tried == std::vector<u32>{3, 4, 5}); // and then the frame's time was spent
    REQUIRE(wishes.size() == 2);
    CHECK(wishes[1].slot == 5);
    CHECK(wishes[0].slot == 6);
    // The one whose memory changed is compared again later, and can be a wish again.
    CHECK(slots.Ready(4, 1004, SettleFrames + 2 + LookAgainFrames));
}

TEST_CASE("TextureLearned: made ones of a farther turn go for a nearer one", "[video_core]") {
    std::vector<Prepared> images(5);
    const std::array<u32, 5> turns{2, 3, 4, 4, 1};
    const std::array<u64, 5> bytes{90, 50, 10, 30, 90};
    for (size_t i = 0; i < images.size(); ++i) {
        images[i].turn = turns[i];
        images[i].bytes = bytes[i];
    }
    CHECK(MarkFartherTurns(images, 4, 0, 1000) == 0);
    CHECK(MarkFartherTurns(images, 2, 0, 35) == 2); // of turn 4, the large one first
    CHECK(images[3].drop);
    CHECK(images[2].drop);
    CHECK(images[3].gone == Gone::Room);
    CHECK(MarkFartherTurns(images, 2, 0, 35) == 0); // still on their way out
    CHECK(MarkFartherTurns(images, 2, 0, 1000) == 1);
    CHECK(images[1].drop);
    // Never one of the same turn or a nearer one.
    CHECK_FALSE(images[0].drop);
    CHECK_FALSE(images[4].drop);
    // Once turn 2 is reached, turn 1 is over: what it left unused goes, and turn 2 stays.
    CHECK(MarkFartherTurns(images, 2, 2, 1000) == 1);
    CHECK(images[4].drop);
    CHECK_FALSE(images[0].drop);
}

TEST_CASE("TextureLearned: one that had to go is looked at again after a pause", "[video_core]") {
    Slots slots;
    Settle(slots);
    slots.Set(5, 1005, SlotState::Made);
    slots.Set(6, 1006, SlotState::Made);
    slots.Drop(5, 1005, 100, Gone::Room);
    slots.Drop(6, 1006, 100, Gone::Changed);
    slots.AgainAfterRoom(5, 100 + RoomPauseFrames - 1);
    CHECK_FALSE(slots.Ready(5, 1005, 100 + RoomPauseFrames - 1));
    slots.AgainAfterRoom(5, 100 + RoomPauseFrames);
    CHECK(slots.Ready(5, 1005, 100 + RoomPauseFrames));
    slots.AgainAfterRoom(6, 100 + 100 * RoomPauseFrames);
    CHECK_FALSE(slots.Ready(6, 1006, 100 + 100 * RoomPauseFrames));
}
