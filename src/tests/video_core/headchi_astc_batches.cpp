// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/headchi_astc_batches.h"

using namespace Vulkan::AstcBatches;

namespace {

struct Seen {
    u32 calls;
    VkPipelineStageFlags from;
    VkPipelineStageFlags to;
    u32 memory_barriers;
    VkAccessFlags before;
    VkAccessFlags after;
};
Seen seen{};

VKAPI_ATTR void VKAPI_CALL FakePipelineBarrier(VkCommandBuffer, VkPipelineStageFlags from,
                                               VkPipelineStageFlags to, VkDependencyFlags,
                                               u32 memory_count, const VkMemoryBarrier* memory, u32,
                                               const VkBufferMemoryBarrier*, u32,
                                               const VkImageMemoryBarrier*) {
    ++seen.calls;
    seen.from = from;
    seen.to = to;
    seen.memory_barriers = memory_count;
    if (memory_count != 0) {
        seen.before = memory[0].srcAccessMask;
        seen.after = memory[0].dstAccessMask;
    }
}

} // Anonymous namespace

TEST_CASE("ASTC batches: the next one waits for the last one's reads and writes",
          "[video_core][headchi_astc_batches]") {
    seen = {};
    Vulkan::vk::DeviceDispatch dld{};
    dld.vkCmdPipelineBarrier = FakePipelineBarrier;
    RecordBetweenBatches(Vulkan::vk::CommandBuffer{VkCommandBuffer{}, dld});
    REQUIRE(seen.calls == 1);
    REQUIRE(seen.memory_barriers == 1);
    // The encode read the decode image and wrote the blocks
    REQUIRE((seen.from & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) != 0);
    REQUIRE((seen.before & VK_ACCESS_SHADER_READ_BIT) != 0);
    REQUIRE((seen.before & VK_ACCESS_SHADER_WRITE_BIT) != 0);
    // The copy read the blocks
    REQUIRE((seen.from & VK_PIPELINE_STAGE_TRANSFER_BIT) != 0);
    REQUIRE((seen.before & VK_ACCESS_TRANSFER_READ_BIT) != 0);
    // The next decode and encode write both
    REQUIRE((seen.to & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) != 0);
    REQUIRE((seen.after & VK_ACCESS_SHADER_WRITE_BIT) != 0);
}

TEST_CASE("ASTC batches: only 1 turns them on", "[video_core][headchi_astc_batches]") {
    REQUIRE_FALSE(Parse(nullptr));
    REQUIRE_FALSE(Parse(""));
    REQUIRE_FALSE(Parse("0"));
    REQUIRE_FALSE(Parse("10"));
    REQUIRE(Parse("1"));
}

TEST_CASE("ASTC batches: only a large array is split", "[video_core][headchi_astc_batches]") {
    // The array of zortos293/Lichii#3369, Ocarina of Time on an 8 GB card
    REQUIRE(BatchLayers(1365, 1365, 11, 90) == 10);
    // Small textures are decoded whole, on today's path
    REQUIRE(BatchLayers(1024, 1024, 11, 1) == 1);
    REQUIRE(BatchLayers(341, 341, 9, 16) == 16);
    REQUIRE(BatchLayers(1365, 1365, 11, 10) == 10);
    REQUIRE(BatchLayers(1365, 1365, 11, 11) == 10);
    // One layer at least, also when it is over the limit alone
    REQUIRE(BatchLayers(8192, 8192, 1, 4) == 1);
}

TEST_CASE("ASTC batches: every layer is decoded once", "[video_core][headchi_astc_batches]") {
    constexpr u64 stride = 0x9A000;
    for (const u32 layers : {1U, 9U, 10U, 11U, 90U, 91U}) {
        // The last layer may end early
        for (const u64 size : {stride * layers, stride * layers - 0x1200}) {
            // 10 as chosen; 5, 3, 2 and 1 as halved when memory is short
            for (const u32 step : {10U, 5U, 3U, 2U, 1U}) {
                u32 next = 0;
                u64 bytes = 0;
                bool ended = false;
                for (u32 first = 0; first < layers; first += step) {
                    const Batch b = BatchAt(first, step, layers, stride, size);
                    REQUIRE_FALSE(ended);
                    REQUIRE(b.first == next);
                    REQUIRE(b.count >= 1);
                    REQUIRE(b.count <= step);
                    REQUIRE(b.guest_offset == u64{first} * stride);
                    REQUIRE(b.guest_offset + b.guest_size <= size);
                    next += b.count;
                    bytes += b.guest_size;
                    ended = b.last;
                }
                REQUIRE(ended);
                REQUIRE(next == layers);
                REQUIRE(bytes == size);
            }
        }
    }
}
