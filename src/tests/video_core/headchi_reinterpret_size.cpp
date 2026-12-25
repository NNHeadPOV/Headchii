// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/headchi_reinterpret_size.h"

namespace {

VideoCommon::ImageCopy Copy(u32 width, u32 height, s32 layers) {
    VideoCommon::ImageCopy copy{};
    copy.src_subresource.num_layers = layers;
    copy.dst_subresource.num_layers = layers;
    copy.extent = {width, height, 1};
    return copy;
}

} // Anonymous namespace

TEST_CASE("Reinterpret buffer: one layer takes what it took before",
          "[video_core][headchi_reinterpret_size]") {
    REQUIRE(Vulkan::ReinterpretBufferSize(std::array{Copy(2560, 1440, 1)}, 4) ==
            size_t{2560} * 1440 * 4);
    REQUIRE(Vulkan::ReinterpretBufferSize(std::array{Copy(64, 32, 1), Copy(32, 16, 1)}, 8) ==
            size_t{64} * 32 * 8 + 32 * 16 * 8);
}

TEST_CASE("Reinterpret buffer: every layer has room", "[video_core][headchi_reinterpret_size]") {
    REQUIRE(Vulkan::ReinterpretBufferSize(std::array{Copy(1024, 1024, 6)}, 4) ==
            size_t{1024} * 1024 * 4 * 6);
    // More than 32 bits hold
    REQUIRE(Vulkan::ReinterpretBufferSize(std::array{Copy(16384, 16384, 4)}, 8) == size_t{1} << 33);
    // Never less than one layer
    REQUIRE(Vulkan::ReinterpretBufferSize(std::array{Copy(16, 16, 0)}, 4) == size_t{16} * 16 * 4);
}
