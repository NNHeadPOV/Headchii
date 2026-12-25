// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/small_amd_card.h"
#include "video_core/small_card.h"

using namespace VideoCore::SmallAmdCard;

namespace {
constexpr u64 MiB = u64{1} << 20;
}

TEST_CASE("Small AMD card: 4 GB AMD cards only", "[video_core][headchi_small_amd_card]") {
    REQUIRE(Applies(Mode::Auto, true, 2048 * MiB));
    REQUIRE(Applies(Mode::Auto, true, 3840 * MiB)); // 4 GB without its 256 MiB window
    REQUIRE(Applies(Mode::Auto, true, 4096 * MiB));
    // 6 GB: 5.75 GiB beside the 256 MiB window, or one heap
    REQUIRE_FALSE(Applies(Mode::Auto, true, 5888 * MiB));
    REQUIRE_FALSE(Applies(Mode::Auto, true, 6128 * MiB));
    REQUIRE_FALSE(Applies(Mode::Auto, true, 8176 * MiB));
    REQUIRE_FALSE(Applies(Mode::Auto, true, 0));
    // Never another vendor, however small
    REQUIRE_FALSE(Applies(Mode::Auto, false, 2048 * MiB));
    REQUIRE_FALSE(Applies(Mode::Auto, false, 32607 * MiB));
}

TEST_CASE("Small AMD card: the switch values", "[video_core][headchi_small_amd_card]") {
    REQUIRE(ParseMode(nullptr) == Mode::Auto);
    REQUIRE(ParseMode("") == Mode::Auto);
    REQUIRE(ParseMode("1") == Mode::Auto);
    REQUIRE(ParseMode("0") == Mode::Off);
    REQUIRE(ParseMode("2") == Mode::Force);
    REQUIRE_FALSE(Applies(Mode::Off, true, 3840 * MiB));
    REQUIRE(Applies(Mode::Force, false, 32607 * MiB));
}

TEST_CASE("Small AMD card: the drivers", "[video_core][headchi_small_amd_card]") {
    REQUIRE(IsAmdDriver(VK_DRIVER_ID_AMD_PROPRIETARY));
    REQUIRE(IsAmdDriver(VK_DRIVER_ID_AMD_OPEN_SOURCE));
    REQUIRE(IsAmdDriver(VK_DRIVER_ID_MESA_RADV));
    REQUIRE_FALSE(IsAmdDriver(VK_DRIVER_ID_NVIDIA_PROPRIETARY));
    REQUIRE_FALSE(IsAmdDriver(VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS));
}

TEST_CASE("Small AMD card: the heap comes from the card check at boot",
          "[video_core][headchi_small_amd_card]") {
    namespace SmallCard = VideoCore::SmallCard;
    const u64 heap = SmallCard::g_main_heap.load();
    const u64 budget = SmallCard::g_boot_budget.load();
    const int detected = SmallCard::g_detected.load();
    SmallCard::Decide(4096 * MiB, 3219 * MiB, false);
    REQUIRE(SmallCard::g_main_heap.load() == 4096 * MiB);
    SmallCard::g_main_heap.store(heap);
    SmallCard::g_boot_budget.store(budget);
    SmallCard::g_detected.store(detected);
}
