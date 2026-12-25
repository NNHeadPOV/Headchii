// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/headchi_bc1_storage.h"

using Vulkan::HeadchiBc1Storage::Needed;

TEST_CASE("Pictures kept as BC1 are made without storage usage", "[video_core][bc1_storage]") {
    CHECK_FALSE(Needed(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, true));
    CHECK_FALSE(Needed(VK_FORMAT_BC1_RGBA_SRGB_BLOCK, true));
    // The GPU decoder writes these as storage.
    CHECK(Needed(VK_FORMAT_A8B8G8R8_UNORM_PACK32, true));
    CHECK(Needed(VK_FORMAT_A8B8G8R8_SRGB_PACK32, true));
}

TEST_CASE("With the switch off every replaced format keeps storage usage",
          "[video_core][bc1_storage]") {
    CHECK(Needed(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, false));
    CHECK(Needed(VK_FORMAT_BC1_RGBA_SRGB_BLOCK, false));
    CHECK(Needed(VK_FORMAT_A8B8G8R8_UNORM_PACK32, false));
    CHECK(Needed(VK_FORMAT_A8B8G8R8_SRGB_PACK32, false));
}
