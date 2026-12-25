// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/astc_on_card.h"

namespace {

using namespace VideoCommon::AstcOnCard;

constexpr std::uint64_t OtherGame = 0x0400000000010000ULL;

// A card of its own memory whose whole budget is the main heap's.
constexpr Way OnCard(std::uint64_t program_id, std::uint64_t card, std::uint64_t room) {
    return Choose(program_id, room, card, room);
}

} // Anonymous namespace

TEST_CASE("AstcOnCard: Ocarina of Time may keep uncompressed textures on a 16 GB card",
          "[video_core]") {
    // Cards sold as 16 GB, with 768 MiB, 1 GiB and 2 GiB taken by other programs.
    for (const std::uint64_t card : {15992ULL, 16376ULL, 16384ULL}) {
        for (const std::uint64_t others : {768ULL, 1024ULL, 2048ULL}) {
            CHECK(OnCard(OcarinaOfTime, card * MiB, (card - others) * MiB) == Way::KeepOcarina);
        }
    }
    // Any other game as before.
    CHECK(OnCard(OtherGame, 16376 * MiB, 15297 * MiB) == Way::Bc3);
    CHECK(OnCard(0, 16376 * MiB, 15297 * MiB) == Way::Bc3);
}

TEST_CASE("AstcOnCard: smaller cards stay as they were", "[video_core]") {
    for (const std::uint64_t card : {8188ULL, 12282ULL, 15359ULL}) {
        CHECK(OnCard(OcarinaOfTime, card * MiB, card * MiB) == Way::Bc3);
    }
    CHECK(OnCard(OcarinaOfTime, 15360 * MiB, 15360 * MiB) == Way::KeepOcarina);
    // Graphics that share the PC's memory count as no card of their own.
    CHECK(OnCard(OcarinaOfTime, 0, 16384 * MiB) == Way::Bc3);
}

TEST_CASE("AstcOnCard: other programs hold much of a 16 GB card", "[video_core]") {
    CHECK(OnCard(OcarinaOfTime, 16376 * MiB, OcarinaBudget) == Way::KeepOcarina);
    CHECK(OnCard(OcarinaOfTime, 16376 * MiB, OcarinaBudget - 1) == Way::Bc3);
    // What the other heaps add to the renderer's figure is no room on the card.
    CHECK(Choose(OcarinaOfTime, OcarinaBudget + 512 * MiB, 16376 * MiB, OcarinaBudget - 1) ==
          Way::Bc3);
    // The driver does not tell.
    CHECK(Choose(OcarinaOfTime, 7168 * MiB, 16376 * MiB, 0) == Way::Bc3);
}

TEST_CASE("AstcOnCard: from a 20 GiB budget on every game keeps them, as before", "[video_core]") {
    for (const std::uint64_t program : {OcarinaOfTime, OtherGame}) {
        CHECK(OnCard(program, 24564 * MiB, AnyGameBudget) == Way::Keep);
        CHECK(OnCard(program, 32187 * MiB, 31419 * MiB) == Way::Keep);
        CHECK(Choose(program, AnyGameBudget, 0, 0) == Way::Keep);
    }
    // Between the two only Ocarina of Time does: a 24 GB card with 6 GB taken.
    CHECK(OnCard(OcarinaOfTime, 24564 * MiB, 18400 * MiB) == Way::KeepOcarina);
    CHECK(OnCard(OtherGame, 24564 * MiB, 18400 * MiB) == Way::Bc3);
}
