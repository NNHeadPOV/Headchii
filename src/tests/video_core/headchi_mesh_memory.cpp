// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/headchi_mesh_memory.h"

using namespace Vulkan::MeshMemory;

namespace {
constexpr u64 MiB = u64{1} << 20;

struct Arena {
    u64 size{};
    u64 tick{};
};

/// A card with room for arenas of up to `largest` bytes, and for more once idle buffers are freed
struct Card {
    u64 largest{};
    u64 largest_after_free{};
    std::vector<Arena> arenas{};
    std::vector<u64> asked{};
    int freed{};

    auto Recover(u64 wanted) {
        return Vulkan::MeshMemory::Recover(
            arenas, wanted,
            [this] {
                ++freed;
                largest = largest_after_free;
            },
            [this](u64 size) {
                asked.push_back(size);
                if (size <= largest) {
                    arenas.push_back({.size = size});
                }
            });
    }
};
} // namespace

TEST_CASE("Mesh memory: the arena the GPU is done with first is taken, and none is made",
          "[video_core][headchi_mesh_memory]") {
    Card card{.largest = 256 * MiB, .largest_after_free = 256 * MiB};
    card.arenas = {{64 * MiB, 12}, {32 * MiB, 10}, {64 * MiB, 11}};
    const auto it = card.Recover(128 * MiB);
    REQUIRE(it != card.arenas.end());
    REQUIRE(it->tick == 10);
    REQUIRE(it->size == 32 * MiB);
    REQUIRE(card.asked.empty());
    REQUIRE(card.freed == 1);
}

TEST_CASE("Mesh memory: the wanted size is tried again once the idle buffers are freed",
          "[video_core][headchi_mesh_memory]") {
    Card card{.largest = 0, .largest_after_free = 64 * MiB};
    const auto it = card.Recover(64 * MiB);
    REQUIRE(it != card.arenas.end());
    REQUIRE(it->size == 64 * MiB);
    REQUIRE(it->tick == 0); // nothing to wait for
    REQUIRE(card.asked == std::vector<u64>{64 * MiB});
}

TEST_CASE("Mesh memory: without any arena the largest that fits is made",
          "[video_core][headchi_mesh_memory]") {
    Card card{.largest = 0, .largest_after_free = 40 * MiB};
    const auto it = card.Recover(256 * MiB);
    REQUIRE(it != card.arenas.end());
    REQUIRE(it->size == 32 * MiB);
    REQUIRE(card.arenas.size() == 1);
    REQUIRE(card.asked == std::vector<u64>{256 * MiB, 128 * MiB, 64 * MiB, 32 * MiB});
}

TEST_CASE("Mesh memory: with no room for the smallest arena there is none, and the draw is left out",
          "[video_core][headchi_mesh_memory]") {
    Card card{.largest = 0, .largest_after_free = MinArenaSize - 1};
    REQUIRE(card.Recover(64 * MiB) == card.arenas.end());
    REQUIRE(card.asked == std::vector<u64>{64 * MiB, 32 * MiB, 16 * MiB});
    REQUIRE(card.freed == 1);
}
