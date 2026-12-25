// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdlib>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

/// HEADCHI_ASTC_BATCHES (boot, 0 = off, default): an ASTC texture array that is stored again as
/// BC1 or BC3 is decoded a few layers at a time. Today all layers are decoded at once: 1365x1365
/// with 90 layers takes about 850 MiB of RGBA8 and up to 210 MiB of blocks for one upload, too
/// much to be kept for the next one. 1 = through one decode image and one block buffer that hold
/// MaxDecodeBytes of RGBA8 and its blocks, kept for reuse. Smaller textures are decoded as today.
/// The same shaders run over the same texels, so the stored texture should be the same (no run has
/// compared them yet).
/// The batches are Lichii's (zortos293/Lichii#3412 and #3881, danieljesus), without its fused pass.
namespace Vulkan::AstcBatches {

[[nodiscard]] constexpr bool Parse(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

[[nodiscard]] inline bool Enabled() noexcept {
    static const bool enabled = Parse(std::getenv("HEADCHI_ASTC_BATCHES"));
    return enabled;
}

/// The most RGBA8 one decode holds at a time.
inline constexpr u64 MaxDecodeBytes = u64{96} << 20;

/// How many of `layers` to decode at a time: all of them when they fit in MaxDecodeBytes.
[[nodiscard]] constexpr u32 BatchLayers(u32 width, u32 height, u32 levels, u32 layers) noexcept {
    u64 layer_bytes = 0;
    for (u32 level = 0; level < levels; ++level) {
        layer_bytes += u64{(std::max)(width >> level, 1U)} * (std::max)(height >> level, 1U) * 4;
    }
    if (layer_bytes == 0 || layer_bytes * layers <= MaxDecodeBytes) {
        return layers;
    }
    return static_cast<u32>((std::max)(MaxDecodeBytes / layer_bytes, u64{1}));
}

/// The layers of one batch and where their guest data lies in the upload buffer.
struct Batch {
    u32 first;
    u32 count;
    u64 guest_offset;
    u64 guest_size;
    bool last;
};

[[nodiscard]] constexpr Batch BatchAt(u32 first, u32 batch, u32 layers, u64 layer_stride,
                                      u64 guest_size) noexcept {
    const u32 count = (std::min)(batch, layers - first);
    const u64 offset = u64{first} * layer_stride;
    return Batch{
        .first = first,
        .count = count,
        .guest_offset = offset,
        // The last layer's end may be cut off where nothing uses it.
        .guest_size = (std::min)(u64{count} * layer_stride,
                                 guest_size - (std::min)(guest_size, offset)),
        .last = first + count >= layers,
    };
}

/// Between two batches. The previous one's encode (compute) read the decode image and wrote the
/// blocks, and its copy (transfer) read the blocks. The next one's decode and encode (compute)
/// write both again. ASTCDecoderPass::AssembleInto's own barrier names only shader writes.
inline constexpr VkPipelineStageFlags BetweenBatchesFrom =
    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
inline constexpr VkPipelineStageFlags BetweenBatchesTo = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
inline constexpr VkMemoryBarrier BetweenBatches{
    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
    .pNext = nullptr,
    .srcAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
};

inline void RecordBetweenBatches(vk::CommandBuffer cmdbuf) {
    cmdbuf.PipelineBarrier(BetweenBatchesFrom, BetweenBatchesTo, 0, BetweenBatches);
}

} // namespace Vulkan::AstcBatches
