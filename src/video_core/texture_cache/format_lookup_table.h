// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "video_core/surface.h"
#include "video_core/textures/texture.h"

namespace VideoCommon {

VideoCore::Surface::PixelFormat PixelFormatFromTextureInfo(
    Tegra::Texture::TextureFormat format, Tegra::Texture::ComponentType red_component,
    Tegra::Texture::ComponentType green_component, Tegra::Texture::ComponentType blue_component,
    Tegra::Texture::ComponentType alpha_component, bool is_srgb) noexcept;

#ifdef HEADCHI_EARLY_TEXTURES
/// As above, but unknown or partially written descriptors have no format.
VideoCore::Surface::PixelFormat TryEarlyFormat(const Tegra::Texture::TICEntry& tic) noexcept;
#endif
} // namespace VideoCommon
