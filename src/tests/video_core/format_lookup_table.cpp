// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/surface.h"
#include "video_core/texture_cache/format_lookup_table.h"
#include "video_core/textures/texture.h"

TEST_CASE("R32G32 texture lookup ignores unused B and A component types",
          "[video_core][format_lookup_table]") {
    using Tegra::Texture::ComponentType;
    using Tegra::Texture::TextureFormat;
    using VideoCore::Surface::PixelFormat;

    // Exact tuple hit by Oblivion Remastered (#3621): format=4 srgb=false components={4 4 4 3}.
    REQUIRE(VideoCommon::TryPixelFormatFromTextureInfo(
                TextureFormat::R32G32, ComponentType::UINT, ComponentType::UINT,
                ComponentType::UINT, ComponentType::SINT, false) == PixelFormat::R32G32_UINT);
    REQUIRE(VideoCommon::PixelFormatFromTextureInfo(
                TextureFormat::R32G32, ComponentType::UINT, ComponentType::UINT,
                ComponentType::UINT, ComponentType::SINT, false) == PixelFormat::R32G32_UINT);

    // Differing or zeroed unused B/A component types for all valid R32G32 data types.
    REQUIRE(VideoCommon::TryPixelFormatFromTextureInfo(
                TextureFormat::R32G32, ComponentType::UINT, ComponentType::UINT,
                ComponentType::UNORM, ComponentType::FLOAT, false) == PixelFormat::R32G32_UINT);
    REQUIRE(VideoCommon::TryPixelFormatFromTextureInfo(
                TextureFormat::R32G32, ComponentType::UINT, ComponentType::UINT,
                static_cast<ComponentType>(0), static_cast<ComponentType>(0), false) ==
            PixelFormat::R32G32_UINT);
    REQUIRE(VideoCommon::TryPixelFormatFromTextureInfo(
                TextureFormat::R32G32, ComponentType::FLOAT, ComponentType::FLOAT,
                ComponentType::UINT, ComponentType::SINT, false) == PixelFormat::R32G32_FLOAT);
    REQUIRE(VideoCommon::TryPixelFormatFromTextureInfo(
                TextureFormat::R32G32, ComponentType::SINT, ComponentType::SINT,
                ComponentType::FLOAT, ComponentType::UNORM, false) == PixelFormat::R32G32_SINT);
}

TEST_CASE("R32G32 texture lookup rejects mismatched R/G, unsupported types, and sRGB",
          "[video_core][format_lookup_table]") {
    using Tegra::Texture::ComponentType;
    using Tegra::Texture::TextureFormat;

    REQUIRE(!VideoCommon::TryPixelFormatFromTextureInfo(
        TextureFormat::R32G32, ComponentType::UINT, ComponentType::SINT, ComponentType::UINT,
        ComponentType::UINT, false));
    REQUIRE(!VideoCommon::TryPixelFormatFromTextureInfo(
        TextureFormat::R32G32, ComponentType::SINT, ComponentType::UINT, ComponentType::SINT,
        ComponentType::SINT, false));
    REQUIRE(!VideoCommon::TryPixelFormatFromTextureInfo(
        TextureFormat::R32G32, ComponentType::FLOAT, ComponentType::UINT, ComponentType::FLOAT,
        ComponentType::FLOAT, false));
    REQUIRE(!VideoCommon::TryPixelFormatFromTextureInfo(
        TextureFormat::R32G32, ComponentType::UNORM, ComponentType::UNORM, ComponentType::UNORM,
        ComponentType::UNORM, false));
    REQUIRE(!VideoCommon::TryPixelFormatFromTextureInfo(
        TextureFormat::R32G32, ComponentType::UINT, ComponentType::UINT, ComponentType::UINT,
        ComponentType::SINT, true));
}
