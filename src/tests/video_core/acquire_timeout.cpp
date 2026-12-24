// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <limits>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/headchi_acquire_timeout.h"

using namespace Vulkan::HeadchiAcquire;

TEST_CASE("The window image wait has no limit unless asked", "[video_core][acquire_timeout]") {
    constexpr u64 no_limit = (std::numeric_limits<u64>::max)();
    CHECK(ParseTimeout(nullptr) == no_limit);
    CHECK(ParseTimeout("") == no_limit);
    CHECK(ParseTimeout("0") == no_limit);
    CHECK(ParseTimeout("-5") == no_limit);
    CHECK(ParseTimeout("off") == no_limit);
}

TEST_CASE("The window image wait limit is kept in range", "[video_core][acquire_timeout]") {
    CHECK(ParseTimeout("1000") == 1'000'000'000ULL);
    CHECK(ParseTimeout("1") == 250'000'000ULL);
    CHECK(ParseTimeout("999999") == 60'000'000'000ULL);
}

TEST_CASE("Only a wait without an image asks for a new swapchain", "[video_core][acquire_timeout]") {
    CHECK(GaveNoImage(VK_TIMEOUT));
    CHECK(GaveNoImage(VK_NOT_READY));
    CHECK_FALSE(GaveNoImage(VK_SUCCESS));
    CHECK_FALSE(GaveNoImage(VK_SUBOPTIMAL_KHR));
    CHECK_FALSE(GaveNoImage(VK_ERROR_DEVICE_LOST));
}
