// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/nvn/nvn_bc_encode.h"

namespace Vulkan::Nvn {

TEST_CASE("MKW native BC6H copies keep the last block at unequal mip edges", "[nvn][mkw][bc]") {
    VkImageCopy copy{
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 2},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 3, 66, 2},
        .extent = {512, 442, 1},
    };
    const auto staged = PlanStagedBcCopy(copy, {512, 442}, {1024, 1024}, 16);
    REQUIRE(staged);
    CHECK(staged->src.imageExtent.width == 512);
    CHECK(staged->src.imageExtent.height == 442);
    CHECK(staged->dst.imageExtent.width == 512);
    CHECK(staged->dst.imageExtent.height == 444);
    CHECK(staged->dst.imageSubresource.mipLevel == 3);
    CHECK(staged->dst.imageSubresource.baseArrayLayer == 66);
    CHECK(staged->dst.imageSubresource.layerCount == 2);
    CHECK(staged->bytes == 128 * 111 * 16 * 2);

    CHECK_FALSE(PlanStagedBcCopy(copy, {512, 442}, {512, 442}, 16));
    copy.extent.height = 440;
    CHECK_FALSE(PlanStagedBcCopy(copy, {512, 442}, {1024, 1024}, 16));
}

TEST_CASE("Native BC copy clips each dimension at its own mip edge", "[nvn][bc]") {
    const VkImageCopy copy{
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, 1},
        .srcOffset = {4, 0, 0},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 2, 0, 1},
        .dstOffset = {8, 4, 0},
        .extent = {509, 2, 1},
    };
    const auto staged = PlanStagedBcCopy(copy, {513, 256}, {1024, 6}, 16);
    REQUIRE(staged);
    CHECK(staged->src.imageOffset.x == 4);
    CHECK(staged->src.imageExtent.width == 509);
    CHECK(staged->src.imageExtent.height == 4);
    CHECK(staged->dst.imageOffset.x == 8);
    CHECK(staged->dst.imageOffset.y == 4);
    CHECK(staged->dst.imageExtent.width == 512);
    CHECK(staged->dst.imageExtent.height == 2);
    CHECK(staged->bytes == 128 * 16);
}

}
