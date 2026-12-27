// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>

namespace Tegra::Texture::ASTC {

void Decompress(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                uint32_t block_width, uint32_t block_height, std::span<uint8_t> output);

/// True if no 16-byte block in `data` decodes to alpha below 1.
bool IsOpaque(std::span<const uint8_t> data);

/// True if no 16-byte block across all 16-byte-aligned `spans` decodes to alpha below 1.
bool IsOpaque(std::span<const std::span<const uint8_t>> spans);

#ifdef LICHII_ENABLE_VTX_HLE
enum class Channels : uint8_t {
    Luminance = 0,
    LuminanceAlpha = 1,
    Rgb = 2,
    Rgba = 3,
};

[[nodiscard]] Channels ClassifyChannels(std::span<const uint8_t> data, uint32_t block_width,
                                        uint32_t block_height, bool* empty = nullptr);
#endif

} // namespace Tegra::Texture::ASTC
