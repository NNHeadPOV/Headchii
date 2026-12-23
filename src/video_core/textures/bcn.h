// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "common/common_types.h"

namespace Tegra::Texture::BCN {

void CompressBC1(std::span<const u8> data, u32 width, u32 height, u32 depth, std::span<u8> output);

void CompressBC3(std::span<const u8> data, u32 width, u32 height, u32 depth, std::span<u8> output);

/// One area of an image, on the calling thread. `pitch` is the bytes between rows of texels,
/// `output_pitch` the bytes between rows of blocks. Both buffers must hold the whole area.
void CompressTileBC1(const u8* data, size_t pitch, u32 width, u32 height, u8* output,
                     size_t output_pitch);

void CompressTileBC3(const u8* data, size_t pitch, u32 width, u32 height, u8* output,
                     size_t output_pitch);

} // namespace Tegra::Texture::BCN
