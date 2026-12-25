// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Tegra::Texture::ASTC {

void Decompress(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                uint32_t block_width, uint32_t block_height, std::span<uint8_t> output);

/// True if no 16-byte block in `data` decodes to alpha below 1.
bool IsOpaque(std::span<const uint8_t> data);

/// What one 16-byte block's endpoint modes say about two-channel data (HEADCHI_BC7).
enum class LumaAlpha {
    Neither, ///< it holds colour (or HDR): not two-channel data
    Luma,    ///< luminance only, or a block that decodes to the error colour: says nothing
    Both,    ///< luminance and alpha
};
LumaAlpha BlockLumaAlpha(std::span<const uint8_t, 16> block);

} // namespace Tegra::Texture::ASTC
