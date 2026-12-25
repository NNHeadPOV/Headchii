// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdint>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "video_core/buffer_cache/headchi_buffer_gc_retain.h"

using namespace VideoCommon::HeadchiBufferGcRetain;

TEST_CASE("HeadchiBufferGcRetain: the value", "[video_core]") {
    REQUIRE(Parse(nullptr) == 0);
    REQUIRE(Parse("") == 0);
    REQUIRE(Parse("0") == 0);
    REQUIRE(Parse("-5") == 0);
    REQUIRE(Parse("on") == 0);
    REQUIRE(Parse("1") == 1536 * MiB);
    REQUIRE(Parse("2") == 512 * MiB);
    REQUIRE(Parse("512") == 512 * MiB);
    REQUIRE(Parse("2048") == 2048 * MiB);
    REQUIRE(Parse("99999") == 4096 * MiB);
}

TEST_CASE("HeadchiBufferGcRetain: off keeps the old limits", "[video_core]") {
    for (const bool known : {false, true}) {
        for (const std::uint64_t used : {std::uint64_t{0}, 40'000 * MiB}) {
            const Limits limits = LimitsFor(0, {known, used, 29'575 * MiB, 20'000 * MiB});
            REQUIRE(limits.collect_from == 512 * MiB);
            REQUIRE(limits.aggressive_from == 1024 * MiB);
            REQUIRE(!limits.no_room);
        }
    }
}

TEST_CASE("HeadchiBufferGcRetain: on raises both limits while the device has room",
          "[video_core]") {
    const std::uint64_t critical = 29'575 * MiB;
    const std::uint64_t textures = TextureMargin + 1;
    const Limits room = LimitsFor(1536 * MiB, {true, critical - 1, critical, textures});
    REQUIRE(room.collect_from == 1536 * MiB);
    REQUIRE(room.aggressive_from == 2048 * MiB);
    REQUIRE(!room.no_room);
    // At the mark, where the device can't say what is in use, and close to where the texture cache
    // deletes what is in use: the old limits.
    for (const Limits full : {LimitsFor(1536 * MiB, {true, critical, critical, textures}),
                              LimitsFor(1536 * MiB, {false, 0, critical, textures}),
                              LimitsFor(1536 * MiB, {true, 0, critical, TextureMargin})}) {
        REQUIRE(full.collect_from == 512 * MiB);
        REQUIRE(full.aggressive_from == 1024 * MiB);
        REQUIRE(full.no_room);
    }
}

TEST_CASE("HeadchiBufferGcRetain: the mark follows the card's budget and stays below it",
          "[video_core]") {
    REQUIRE(RoomMark(0) == 0);
    REQUIRE(RoomMark(7'168 * MiB) == 5'376 * MiB);
    REQUIRE(RoomMark(15'297 * MiB) == 13'249 * MiB);
    REQUIRE(RoomMark(31'400 * MiB) == 29'352 * MiB);
}

TEST_CASE("HeadchiBufferGcRetain: another program taking memory ends the keeping on every card",
          "[video_core]") {
    constexpr std::uint64_t retain = 1536 * MiB;
    constexpr std::uint64_t plenty = 4096 * MiB; // the texture cache is far from its limit
    struct Card {
        std::uint64_t budget; ///< alone on the card
        std::uint64_t used;   ///< the driver's count, with room for more
        std::uint64_t taken;  ///< what the other program takes of the budget
    };
    // Sold as 6, 8, 12 and 16 GB.
    for (const Card& card : {Card{5'120 * MiB, 3'700 * MiB, 1'024 * MiB},
                             Card{7'168 * MiB, 5'300 * MiB, 1'024 * MiB},
                             Card{11'264 * MiB, 8'400 * MiB, 3'072 * MiB},
                             Card{15'297 * MiB, 8'400 * MiB, 7'297 * MiB}}) {
        const std::uint64_t mark = RoomMark(card.budget);
        // The reserve holds all that the switch can add, so buffers kept in the frames between
        // two readings stay within the budget.
        REQUIRE(card.budget - mark >= retain - UsualLimit);
        REQUIRE(LimitsFor(retain, {true, card.used, mark, plenty}).collect_from == retain);
        // Not one more past the mark, by the driver's count.
        REQUIRE(LimitsFor(retain, {true, mark, mark, plenty}).no_room);
        // The next reading of a smaller budget: back to 512 MiB, so what was kept goes too.
        const Limits after =
            LimitsFor(retain, {true, card.used, RoomMark(card.budget - card.taken), plenty});
        REQUIRE(after.no_room);
        REQUIRE(after.collect_from == UsualLimit);
        REQUIRE(after.aggressive_from == 2 * UsualLimit);
    }
    // Ocarina of Time at 1440p, about 8.4 GB: no room on the two smaller cards even alone.
    REQUIRE(LimitsFor(retain, {true, 8'400 * MiB, RoomMark(5'120 * MiB), plenty}).no_room);
    REQUIRE(LimitsFor(retain, {true, 8'400 * MiB, RoomMark(7'168 * MiB), plenty}).no_room);
}

namespace {
constexpr std::uint64_t Retain = 1536 * MiB;
constexpr Memory Room{true, 8'000 * MiB, 13'249 * MiB, 4'096 * MiB};
constexpr Memory Full{true, 13'249 * MiB, 13'249 * MiB, 4'096 * MiB};

/// What the last Frame said about a finished drop.
std::optional<Keeper::Drop> finished;

/// One frame: the collector deletes as much as it may, at most `most`, when told to drop.
/// `card_done`: with the submission those buffers were deleted in.
Keeper::Turn Frame(Keeper& keeper, const Memory& memory, std::uint64_t& buffers,
                   std::uint64_t most = 200 * MiB, bool asked = false, bool card_done = true) {
    const Keeper::Turn turn = keeper.Next(Retain, memory, buffers, asked);
    const std::uint64_t before = buffers;
    if (turn.drop) {
        buffers -= (std::min)(most, buffers - UsualLimit);
    }
    keeper.Done(turn, before, buffers, 7);
    finished = keeper.Freed([card_done](std::uint64_t stamp) { return card_done && stamp == 7; });
    return turn;
}
} // Anonymous namespace

TEST_CASE("HeadchiBufferGcRetain: a new renderer starts with nothing kept", "[video_core]") {
    g_kept_bytes = 5;
    g_can_give = true;
    g_drop_asked = true;
    g_texture_room = 0;
    Reset();
    REQUIRE(g_kept_bytes.load() == 0);
    REQUIRE(!BuffersFirst());
    REQUIRE(!g_drop_asked.load());
    REQUIRE(g_texture_room.load() == ~std::uint64_t{0});
}

TEST_CASE("HeadchiBufferGcRetain: off, the keeper gives the old limits and never drops",
          "[video_core]") {
    Reset();
    Keeper keeper;
    for (const Memory& memory : {Room, Full}) {
        const Keeper::Turn turn = keeper.Next(0, memory, 3'000 * MiB, true);
        REQUIRE(turn.limits.collect_from == UsualLimit);
        REQUIRE(turn.limits.aggressive_from == 2 * UsualLimit);
        REQUIRE(!turn.drop);
    }
    REQUIRE(!BuffersFirst());
}

TEST_CASE("HeadchiBufferGcRetain: without room the kept buffers go at once, then the old limits",
          "[video_core]") {
    Reset();
    Keeper keeper;
    std::uint64_t buffers = 1'312 * MiB;
    REQUIRE(Frame(keeper, Room, buffers).limits.collect_from == Retain);
    REQUIRE(g_kept_bytes.load() == 800 * MiB);
    // Another program took the budget: 200 MiB a frame go, and stay counted until the card is done.
    for (int frame = 0; frame < 4; ++frame) {
        const Keeper::Turn turn = Frame(keeper, Full, buffers);
        REQUIRE(turn.drop);
        REQUIRE(turn.drop_began == (frame == 0));
        REQUIRE(turn.limits.collect_from == UsualLimit);
        REQUIRE(g_kept_bytes.load() == 800 * MiB);
        REQUIRE(BuffersFirst());
        g_drop_asked = false;
    }
    REQUIRE(buffers == UsualLimit);
    // The memory comes back in the order it went.
    const std::uint64_t freed = g_freed_bytes.load();
    std::optional<Keeper::Drop> told;
    std::uint64_t last = 800 * MiB;
    for (std::uint32_t frame = 0; frame < Keeper::RingFrames; ++frame) {
        REQUIRE(!Frame(keeper, Full, buffers).drop);
        REQUIRE(g_kept_bytes.load() <= last);
        last = g_kept_bytes.load();
        REQUIRE(g_freed_bytes.load() - freed + last == 800 * MiB);
        REQUIRE(!(told && finished)); // once
        told = finished ? finished : told;
    }
    REQUIRE(last == 0);
    REQUIRE(told.has_value());
    REQUIRE(told->dropped == 800 * MiB);
    REQUIRE(told->freed == 800 * MiB);
    REQUIRE(!told->gave_up);
    // Nothing left to give: an image without memory is the texture collector's again.
    REQUIRE(!BuffersFirst());
}

TEST_CASE("HeadchiBufferGcRetain: room that comes back is used only after the pause",
          "[video_core]") {
    Reset();
    Keeper keeper;
    std::uint64_t buffers = 700 * MiB;
    REQUIRE(!Frame(keeper, Room, buffers).limits.no_room);
    REQUIRE(Frame(keeper, Full, buffers).drop);
    for (std::uint32_t frame = 1; frame < Keeper::PauseFrames; ++frame) {
        REQUIRE(Frame(keeper, Room, buffers).limits.no_room);
    }
    REQUIRE(!Frame(keeper, Room, buffers).limits.no_room);
}

TEST_CASE("HeadchiBufferGcRetain: a failed allocation drops, with room by the counts too",
          "[video_core]") {
    Reset();
    Keeper keeper;
    std::uint64_t buffers = 900 * MiB;
    (void)Frame(keeper, Room, buffers);
    REQUIRE(BuffersFirst());
    const bool asked = g_drop_asked.exchange(false);
    REQUIRE(asked);
    REQUIRE(Frame(keeper, Room, buffers, 1'000 * MiB, asked).drop);
    REQUIRE(buffers == UsualLimit);
}

TEST_CASE("HeadchiBufferGcRetain: buffers in use do not hold the textures' collector back",
          "[video_core]") {
    Reset();
    Keeper keeper;
    std::uint64_t buffers = 1'000 * MiB;
    (void)Frame(keeper, Room, buffers);
    // Nothing can go: all of it is in use or the GPU's. The first look says so, and from then on
    // the switch claims nothing any more.
    REQUIRE(Frame(keeper, Full, buffers, 0).drop);
    REQUIRE(finished.has_value());
    REQUIRE(finished->dropped == 0);
    REQUIRE(g_kept_bytes.load() == 0);
    REQUIRE(!BuffersFirst());
    REQUIRE(!Frame(keeper, Full, buffers, 0).drop);
}

TEST_CASE("HeadchiBufferGcRetain: nobody waits for memory the card does not give back",
          "[video_core]") {
    Reset();
    Keeper keeper;
    std::uint64_t buffers = 1'000 * MiB;
    (void)Frame(keeper, Room, buffers);
    const std::uint64_t freed = g_freed_bytes.load();
    // Everything is dropped at once, but the card never finishes that submission.
    for (std::uint32_t frame = 1; frame < Keeper::StallFrames; ++frame) {
        (void)Frame(keeper, Full, buffers, 1'000 * MiB, false, false);
        REQUIRE(buffers == UsualLimit);
        REQUIRE(!finished);
        REQUIRE(g_kept_bytes.load() == 488 * MiB);
        REQUIRE(BuffersFirst());
    }
    (void)Frame(keeper, Full, buffers, 1'000 * MiB, false, false);
    REQUIRE(finished.has_value());
    REQUIRE(finished->gave_up);
    REQUIRE(finished->dropped == 488 * MiB);
    REQUIRE(finished->freed == 0);
    REQUIRE(g_freed_bytes.load() == freed);
    REQUIRE(g_kept_bytes.load() == 0);
    REQUIRE(!BuffersFirst());
    // Freed later: counted, and nobody is told to wait again.
    (void)Frame(keeper, Full, buffers);
    REQUIRE(g_freed_bytes.load() == freed + 488 * MiB);
    REQUIRE(!BuffersFirst());
}

TEST_CASE("HeadchiBufferGcRetain: a drop counts only its own buffers", "[video_core]") {
    Reset();
    Keeper keeper;
    std::uint64_t buffers = 1'000 * MiB;
    std::uint64_t stamp = 0;
    bool card_done[2]{};
    const auto frame = [&](const Memory& memory) {
        const Keeper::Turn turn = keeper.Next(Retain, memory, buffers, false);
        const std::uint64_t before = buffers;
        buffers = turn.drop ? UsualLimit : buffers;
        keeper.Done(turn, before, buffers, stamp);
        finished = keeper.Freed([&](std::uint64_t of) { return card_done[of]; });
        return turn;
    };
    const std::uint64_t freed = g_freed_bytes.load();
    // The first drop, 488 MiB: the card does not finish its submission, nobody waits any more.
    (void)frame(Room);
    for (std::uint32_t i = 0; i < Keeper::StallFrames; ++i) {
        REQUIRE(!finished);
        (void)frame(Full);
    }
    REQUIRE(finished.has_value());
    REQUIRE(finished->gave_up);
    // After the pause buffers are kept again, and the second drop begins: 300 MiB.
    for (std::uint32_t i = 0; i < Keeper::PauseFrames; ++i) {
        (void)frame(Room);
    }
    buffers = 812 * MiB;
    stamp = 1;
    REQUIRE(!frame(Room).limits.no_room);
    REQUIRE(g_kept_bytes.load() == 300 * MiB);
    REQUIRE(frame(Full).drop_began);
    REQUIRE(!finished);
    REQUIRE(g_kept_bytes.load() == 300 * MiB);
    REQUIRE(g_freed_bytes.load() == freed);
    SECTION("the first one's buffers are freed during the second") {
        card_done[0] = card_done[1] = true;
        (void)frame(Full);
        REQUIRE(g_freed_bytes.load() == freed + 488 * MiB);
        REQUIRE(!finished);
        REQUIRE(g_kept_bytes.load() == 300 * MiB);
        for (std::uint32_t i = 3; i <= Keeper::RingFrames; ++i) {
            REQUIRE(!finished);
            (void)frame(Full);
        }
        REQUIRE(finished.has_value());
        REQUIRE(finished->dropped == 300 * MiB);
        REQUIRE(finished->freed == 300 * MiB);
        REQUIRE(!finished->gave_up);
        REQUIRE(g_freed_bytes.load() == freed + 788 * MiB);
    }
    SECTION("the first one's are never freed: the second does not wait for them") {
        card_done[1] = true;
        for (std::uint32_t i = 2; i <= Keeper::RingFrames; ++i) {
            REQUIRE(!finished);
            REQUIRE(g_kept_bytes.load() == 300 * MiB);
            (void)frame(Full);
        }
        REQUIRE(finished.has_value());
        REQUIRE(finished->freed == 300 * MiB);
        REQUIRE(g_kept_bytes.load() == 0);
        REQUIRE(!BuffersFirst());
        REQUIRE(!finished->gave_up);
        REQUIRE(g_freed_bytes.load() == freed + 300 * MiB);
    }
    SECTION("the first one's are no progress of the second") {
        (void)frame(Full);
        (void)frame(Full);
        card_done[0] = true;
        (void)frame(Full);
        REQUIRE(g_freed_bytes.load() == freed + 488 * MiB);
        for (std::uint32_t i = 5; i <= Keeper::StallFrames; ++i) {
            REQUIRE(!finished);
            (void)frame(Full);
        }
        REQUIRE(finished.has_value());
        REQUIRE(finished->gave_up);
        REQUIRE(finished->freed == 0);
        // The second one's own, later: only in the sum of all.
        card_done[1] = true;
        (void)frame(Full);
        REQUIRE(!finished);
        REQUIRE(g_freed_bytes.load() == freed + 788 * MiB);
    }
}

TEST_CASE("HeadchiBufferGcRetain: a failed allocation is always answered", "[video_core]") {
    Reset();
    Answer answer;
    // Nothing kept (or the switch off): at once, and once.
    REQUIRE(!answer.Due(false));
    REQUIRE(answer.Due(true));
    REQUIRE(!answer.Due(false));
    REQUIRE(answer.Due(true));
    REQUIRE(answer.Due(true));
    // Kept buffers go first. They gave too little: the answer comes, without another failure.
    g_can_give = true;
    REQUIRE(!answer.Due(true));
    REQUIRE(g_drop_asked.exchange(false));
    g_freed_bytes += Answer::Enough - 1;
    REQUIRE(!answer.Due(false));
    REQUIRE(answer.Waiting());
    g_can_give = false;
    REQUIRE(answer.Due(false));
    REQUIRE(!answer.Waiting());
    REQUIRE(!answer.Due(false));
    // They gave enough: nothing left to answer.
    g_can_give = true;
    REQUIRE(!answer.Due(true));
    g_freed_bytes += Answer::Enough;
    REQUIRE(!answer.Due(false));
    REQUIRE(!answer.Waiting());
    // Enough, but it failed again after that: answered.
    REQUIRE(!answer.Due(true));
    g_freed_bytes += Answer::Enough;
    REQUIRE(!answer.Due(true));
    g_can_give = false;
    REQUIRE(answer.Due(false));
    Reset();
}

TEST_CASE("HeadchiBufferGcRetain: by card, Ocarina of Time at 1440p", "[video_core]") {
    struct Card {
        std::uint64_t budget;
        bool keeps;
    };
    // The budgets of a simulated 8 and 16 GB card, none (0) and 32 GB; about 8.4 GB in use.
    for (const Card& card : {Card{7'424 * MiB, false}, Card{15'616 * MiB, true}, Card{0, false},
                             Card{31'419 * MiB, true}}) {
        Reset();
        Keeper keeper;
        std::uint64_t buffers = 600 * MiB;
        const Memory memory{true, 8'400 * MiB, RoomMark(card.budget), 4'096 * MiB};
        REQUIRE(Frame(keeper, memory, buffers).limits.no_room == !card.keeps);
        // Where nothing was ever kept nothing is dropped in a hurry either.
        REQUIRE(buffers == 600 * MiB);
    }
}

TEST_CASE("HeadchiBufferGcRetain: the texture ceiling follows the card with textures made ahead",
          "[video_core]") {
    struct Card {
        std::uint64_t budget;
        std::uint64_t ceiling;
    };
    // Sold as 8, 12, 16 and 32 GB, alone on the card.
    for (const Card& card :
         {Card{7'168 * MiB, 7'680 * MiB}, Card{11'264 * MiB, 9'216 * MiB},
          Card{15'297 * MiB, 13'249 * MiB}, Card{31'419 * MiB, 29'371 * MiB}}) {
        REQUIRE(TextureCeiling("auto", true, card.budget) == card.ceiling);
        // The switches of textures made ahead are off: the usual ceiling.
        REQUIRE(TextureCeiling("auto", false, card.budget) == UsualCeiling);
        // Another program leaves 6 GiB: never below the usual one. That much is not there then,
        // and the thresholds from the budget, which a ceiling only lowers, are the ones that count.
        REQUIRE(TextureCeiling("auto", true, 6'144 * MiB) == UsualCeiling);
        // A number is taken as before, whatever else is on.
        for (const bool made_ahead : {false, true}) {
            REQUIRE(TextureCeiling("7680", made_ahead, card.budget) == UsualCeiling);
            REQUIRE(TextureCeiling("12000", made_ahead, card.budget) == 12'000 * MiB);
            REQUIRE(TextureCeiling("0", made_ahead, card.budget) == 0);
            REQUIRE(TextureCeiling("2047", made_ahead, card.budget) == 0);
        }
    }
    // For every budget: at least the usual one, and above that the whole reserve stays free.
    for (std::uint64_t budget = 0; budget <= 49'152 * MiB; budget += 64 * MiB) {
        const std::uint64_t ceiling = TextureCeiling("auto", true, budget);
        REQUIRE(ceiling >= UsualCeiling);
        REQUIRE((ceiling == UsualCeiling || ceiling + 2'048 * MiB <= budget));
    }
}

TEST_CASE("HeadchiBufferGcRetain: textures come first under their ceiling", "[video_core]") {
    // A 16 GB card with Fritchii's ceiling of 7680 MiB: the budget has room, the textures decide.
    const std::uint64_t ceiling = 7'680 * MiB;
    const auto limits = [ceiling](std::uint64_t texture_view) {
        return LimitsFor(1536 * MiB, {true, 8'400 * MiB, RoomMark(15'297 * MiB),
                                      ceiling - (std::min)(ceiling, texture_view)});
    };
    REQUIRE(!limits(7'400 * MiB).no_room);
    REQUIRE(limits(7'424 * MiB).no_room);
    REQUIRE(limits(7'680 * MiB).no_room);
    REQUIRE(limits(9'000 * MiB).collect_from == UsualLimit);
}
