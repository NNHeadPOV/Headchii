// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>

#include "common/common_types.h"

namespace Tegra::Texture::ASTC {

void Decompress(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                uint32_t block_width, uint32_t block_height, std::span<uint8_t> output);

/// One area of an image, on the calling thread. `block_pitch` is the bytes between rows of blocks,
/// `output_pitch` the bytes between rows of texels. Both buffers must hold the whole area.
void DecompressTile(const u8* blocks, size_t block_pitch, u32 width, u32 height, u32 block_width,
                    u32 block_height, u8* output, size_t output_pitch);

/// True if no 16-byte block in `data` decodes to alpha below 1.
bool IsOpaque(std::span<const uint8_t> data);

/// True if no 16-byte block across all 16-byte-aligned `spans` decodes to alpha below 1.
bool IsOpaque(std::span<const std::span<const uint8_t>> spans);

} // namespace Tegra::Texture::ASTC
