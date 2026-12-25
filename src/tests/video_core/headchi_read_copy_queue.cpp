// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "video_core/headchi_read_copy_queue.h"

using namespace Headchii::ReadCopyQueue;

namespace {
constexpr u32 GraphicsBit = 0x1;
constexpr u32 ComputeBit = 0x2;
constexpr u32 VideoDecodeBit = 0x20;

constexpr Family Main{GraphicsBit | ComputeBit | TransferBit | SparseBit, 16};
constexpr Family Copy{TransferBit | SparseBit, 2};
constexpr Family Compute{ComputeBit | TransferBit | SparseBit, 8};
constexpr Family Video{VideoDecodeBit | TransferBit, 1};
} // namespace

TEST_CASE("ReadCopyQueue: only 1 and 2 switch it on", "[video_core]") {
    REQUIRE(Parse(nullptr) == 0);
    REQUIRE(Parse("") == 0);
    REQUIRE(Parse("0") == 0);
    REQUIRE(Parse("1") == 1);
    REQUIRE(Parse("2") == 2);
    REQUIRE(Parse("3") == 0);
    REQUIRE(Parse("11") == 0);
    REQUIRE(Parse("on") == 0);
}

TEST_CASE("ReadCopyQueue: takes the family that can only copy", "[video_core]") {
    const std::array families{Main, Compute, Video, Copy};
    REQUIRE(Pick(families, 0, 0, std::nullopt) == std::optional<u32>{3});
}

TEST_CASE("ReadCopyQueue: no copy-only family, no queue", "[video_core]") {
    REQUIRE(!Pick(std::array{Main}, 0, 0, std::nullopt));
    REQUIRE(!Pick(std::array{Main, Compute, Video}, 0, 0, std::nullopt));
    REQUIRE(!Pick(std::array{Main, Family{TransferBit, 0}}, 0, 0, std::nullopt));
    REQUIRE(!Pick({}, 0, 0, std::nullopt));
}

TEST_CASE("ReadCopyQueue: a family another user has is left alone", "[video_core]") {
    const std::array families{Main, Copy, Copy};
    REQUIRE(Pick(families, 0, 0, std::nullopt) == std::optional<u32>{1});
    REQUIRE(Pick(families, 0, 0, std::optional<u32>{1}) == std::optional<u32>{2});
    REQUIRE(Pick(families, 0, 1, std::nullopt) == std::optional<u32>{2});
    REQUIRE(!Pick(families, 0, 1, std::optional<u32>{2}));
}

TEST_CASE("ReadCopyQueue: waits are counted apart by whether the write was finished",
          "[video_core]") {
    Waits waits;
    waits.Note(50'000, true);
    waits.Note(150'000, true);
    waits.Note(2'200'000, true);
    waits.Note(700'000, false);
    REQUIRE(waits.Take() ==
            "write already finished: 3 reads, 0.800 ms each, longest 2.20, by ms "
            "<0.1/<0.25/<0.5/<1/<2/more 1/1/0/0/0/1 | write not finished yet: 1 reads, 0.700 ms "
            "each, longest 0.70, by ms <0.1/<0.25/<0.5/<1/<2/more 0/0/0/1/0/0");
}

TEST_CASE("ReadCopyQueue: a limit belongs to the next step, and the line starts again",
          "[video_core]") {
    Waits waits;
    waits.Note(0, true);
    for (const u64 limit : Waits::Limits) {
        waits.Note(limit, true);
    }
    const std::string first = waits.Take();
    REQUIRE(first.find("6 reads") != std::string::npos);
    REQUIRE(first.find("more 1/1/1/1/1/1 |") != std::string::npos);
    const std::string second = waits.Take();
    REQUIRE(second.find("already finished: 0 reads, 0.000 ms each, longest 0.00") !=
            std::string::npos);
}
