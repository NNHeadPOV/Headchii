// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/literals.h"
#include "video_core/buffer_cache/buffer_keep.h"

using namespace Common::Literals;
using VideoCommon::BufferKeep;
using VideoCommon::BufferLimits;
using VideoCommon::BufferMemory;

namespace {
constexpr BufferLimits Usual{.collect_from = 512_MiB, .aggressive_from = 1_GiB};
constexpr BufferLimits Raised{.collect_from = 1536_MiB, .aggressive_from = 2_GiB};

/// A 16 GB card: textures are collected from 8832 MiB on at a 15 GiB budget.
constexpr BufferMemory Roomy{
    .used = 6_GiB,
    .budget = 15_GiB,
    .hint = BufferKeep::PackHint(15_GiB, 8832_MiB),
    .buffers = 600_MiB,
};
} // namespace

TEST_CASE("BufferKeep: the limits are the usual ones until there is room",
          "[video_core][buffer_keep]") {
    BufferKeep keep;
    CHECK(keep.Limits() == Usual);
    CHECK(keep.Update(0, Roomy));
    CHECK(keep.Limits() == Raised);
    CHECK_FALSE(keep.Update(1, Roomy)); // no change
    CHECK(keep.Limits() == Raised);
    CHECK_FALSE(keep.Releases(1));
}

TEST_CASE("BufferKeep: an unknown threshold or a budget up to 2 GiB is no room",
          "[video_core][buffer_keep]") {
    CHECK(BufferKeep::PackHint(0, 0) == BufferKeep::NoRoom);
    CHECK(BufferKeep::PackHint(1_GiB, 512_MiB) == BufferKeep::NoRoom);
    CHECK(BufferKeep::PackHint(2_GiB, 1_GiB) == BufferKeep::NoRoom);
    CHECK(BufferKeep::PackHint(3_GiB, 0) == BufferKeep::NoRoom);
    CHECK(BufferKeep::PackHint(3_GiB, 4_GiB) == BufferKeep::NoRoom); // no wrap below zero
    CHECK(BufferKeep::PackHint(3_GiB, 1920_MiB) != BufferKeep::NoRoom);
    CHECK(BufferKeep::PublishedExpected(BufferKeep::PackHint(3_GiB, 1920_MiB)) == 1920_MiB);

    const u64 published = BufferKeep::PackHint(15_GiB, 15_GiB);
    for (const u64 budget : {u64{0}, u64{1_GiB}, u64{2_GiB}}) {
        // Nothing in use, and a hint from before the budget fell.
        const BufferMemory memory{
            .used = 0, .budget = budget, .hint = published, .buffers = 1536_MiB};
        CHECK(BufferKeep::TexturesFrom(memory) == 0);
        CHECK_FALSE(BufferKeep::HasRoom(memory));
    }
    CHECK(BufferKeep::HasRoom({.used = 0,
                               .budget = 2_GiB + 1,
                               .hint = BufferKeep::PackHint(2_GiB + 1, 2_GiB + 1),
                               .buffers = 1536_MiB}));
    CHECK_FALSE(BufferKeep::HasRoom({.used = 0,
                                     .budget = 32_GiB,
                                     .hint = BufferKeep::NoRoom,
                                     .buffers = 1536_MiB}));
}

TEST_CASE("BufferKeep: a budget that falls to 2 GiB ends the room at once",
          "[video_core][buffer_keep]") {
    BufferKeep keep;
    BufferMemory memory = Roomy;
    REQUIRE(keep.Update(0, memory));
    SECTION("before the texture cache saw it") {
        memory.budget = 2_GiB;
    }
    SECTION("after the texture cache saw it") {
        memory.budget = 2_GiB;
        memory.hint = BufferKeep::PackHint(2_GiB, 8832_MiB);
        CHECK(keep.NeedsUpdate(0, memory.hint));
    }
    CHECK(keep.Update(1, memory));
    CHECK(keep.Limits() == Usual);
    CHECK(keep.Releases(1));
}

TEST_CASE("BufferKeep: a nearly full 32 GiB card", "[video_core][buffer_keep]") {
    // The texture thresholds raised as far as they go: collected from 2 GiB below the budget on.
    constexpr u64 budget = 31_GiB;
    BufferMemory memory{.used = 27648_MiB - 1,
                        .budget = budget,
                        .hint = BufferKeep::PackHint(budget, 29696_MiB),
                        .buffers = 512_MiB};
    // With nothing kept yet, 1 GiB for what may be kept and 1 GiB for textures stay free.
    CHECK(BufferKeep::HasRoom(memory));
    memory.used = 27648_MiB;
    CHECK_FALSE(BufferKeep::HasRoom(memory));
    // With all of it kept, the 1 GiB for textures.
    memory.buffers = 1536_MiB;
    memory.used = 28672_MiB - 1;
    CHECK(BufferKeep::HasRoom(memory));
    memory.used = 28672_MiB;
    CHECK_FALSE(BufferKeep::HasRoom(memory));
    // More than the raised limit keeps nothing more.
    memory.buffers = 3_GiB;
    CHECK_FALSE(BufferKeep::HasRoom(memory));
}

TEST_CASE("BufferKeep: buffers that grow into the room do not end it",
          "[video_core][buffer_keep]") {
    BufferKeep keep;
    BufferMemory memory = Roomy;
    memory.buffers = 512_MiB;
    memory.used = 8832_MiB - 2_GiB - 1; // the last byte of room
    REQUIRE(keep.Update(0, memory));
    for (u64 frame = 1; memory.buffers < 1536_MiB; ++frame) {
        memory.buffers += 64_MiB;
        memory.used += 64_MiB;
        CHECK_FALSE(keep.Update(frame, memory));
        REQUIRE(keep.Limits() == Raised);
    }
    memory.used += 1; // textures
    CHECK(keep.Update(100, memory));
    CHECK(keep.Limits() == Usual);
}

TEST_CASE("BufferKeep: the threshold falls with the budget, before the texture cache moves it",
          "[video_core][buffer_keep]") {
    BufferKeep keep;
    BufferMemory memory = Roomy;
    memory.buffers = 1536_MiB; // room up to 7808 MiB
    REQUIRE(keep.Update(0, memory));
    memory.budget -= 7808_MiB - 6_GiB - 1;
    CHECK_FALSE(keep.Update(1, memory));
    memory.budget -= 1;
    CHECK(keep.Update(2, memory));
    CHECK(keep.Limits() == Usual);
}

TEST_CASE("BufferKeep: a budget rebound does not overstate the published texture threshold",
          "[video_core][buffer_keep]") {
    SECTION("VRAM budget rebounds before texture refresh") {
        const BufferMemory memory{
            .used = 9000_MiB,
            .budget = 31_GiB,
            .hint = BufferKeep::PackHint(15_GiB, 8832_MiB),
            .buffers = 1200_MiB,
        };
        CHECK(BufferKeep::TexturesFrom(memory) == 8832_MiB);
        CHECK_FALSE(BufferKeep::HasRoom(memory));
    }
    SECTION("Host commit caps expected memory while VRAM budget rises") {
        const BufferMemory memory{
            .used = 6000_MiB,
            .budget = 32_GiB,
            .hint = BufferKeep::PackHint(30_GiB, 6144_MiB),
            .buffers = 1200_MiB,
        };
        CHECK(BufferKeep::TexturesFrom(memory) == 6144_MiB);
        CHECK_FALSE(BufferKeep::HasRoom(memory));
    }
    SECTION("Lowered texture threshold wakes light ticks even when headroom shrinks") {
        BufferKeep keep;
        REQUIRE(keep.Update(0, Roomy));
        const u64 lowered = BufferKeep::PackHint(12_GiB, 6912_MiB);
        CHECK(keep.NeedsUpdate(0, lowered));
    }
}

TEST_CASE("BufferKeep: a pause follows the end of the room", "[video_core][buffer_keep]") {
    BufferKeep keep;
    REQUIRE(keep.Update(0, Roomy));
    BufferMemory full = Roomy;
    full.used = 8832_MiB;
    REQUIRE(keep.Update(10, full));
    CHECK(keep.Releases(10));
    CHECK(keep.Releases(10 + BufferKeep::ReleaseFrames - 1));
    CHECK_FALSE(keep.Releases(10 + BufferKeep::ReleaseFrames));
    CHECK_FALSE(keep.Update(10 + BufferKeep::PauseFrames - 1, Roomy));
    CHECK(keep.Limits() == Usual);
    CHECK(keep.Update(10 + BufferKeep::PauseFrames, Roomy));
    CHECK(keep.Limits() == Raised);
}

TEST_CASE("BufferKeep: memory that ran short ends the room and starts the pause again",
          "[video_core][buffer_keep]") {
    BufferKeep keep;
    REQUIRE(keep.Update(0, Roomy));
    CHECK_FALSE(keep.NeedsUpdate(0, Roomy.hint));
    CHECK(keep.NeedsUpdate(1, Roomy.hint));
    CHECK(keep.NoteShortages(5, 1));
    CHECK(keep.Limits() == Usual);
    CHECK(keep.Releases(5));
    CHECK_FALSE(keep.NeedsUpdate(1, Roomy.hint));
    CHECK_FALSE(keep.NoteShortages(6, 1));
    CHECK_FALSE(keep.Releases(300));
    CHECK(keep.NeedsUpdate(2, Roomy.hint));
    CHECK_FALSE(keep.NoteShortages(300, 2));
    CHECK(keep.Releases(300 + BufferKeep::ReleaseFrames - 1));
    CHECK_FALSE(keep.Releases(300 + BufferKeep::ReleaseFrames));
    CHECK_FALSE(keep.Update(5 + BufferKeep::PauseFrames, Roomy));
    CHECK_FALSE(keep.Update(300 + BufferKeep::PauseFrames - 1, Roomy));
    CHECK(keep.Update(300 + BufferKeep::PauseFrames, Roomy));
}

TEST_CASE("BufferKeep: below the usual limit nothing stays raised", "[video_core][buffer_keep]") {
    BufferKeep keep;
    REQUIRE(keep.Update(0, Roomy));
    keep.Rest();
    CHECK(keep.Limits() == Usual);
    CHECK_FALSE(keep.Releases(1));
    // Across it again with the card full: never raised.
    BufferMemory full = Roomy;
    full.used = 8832_MiB;
    CHECK_FALSE(keep.Update(1, full));
    CHECK(keep.Limits() == Usual);
    // And with room: at once, there was no end to pause after.
    CHECK(keep.Update(2, Roomy));
}
