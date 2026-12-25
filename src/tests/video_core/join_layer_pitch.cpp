// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// Lichii #3828 (d75fcc3797) by Zortos. Its first test runs JoinImages in a texture cache fixture
// this tree does not have: here the same join goes through the functions JoinImages calls.

#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "video_core/engines/maxwell_3d.h"
#include "video_core/texture_cache/image_base.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/util.h"

namespace {

using namespace VideoCommon;

constexpr GPUVAddr GpuAddr = 0x100000;
constexpr VAddr CpuAddr = 0x10000;

ImageInfo ArrayInfo(Extent3D block, SubresourceExtent resources) {
    ImageInfo info{};
    info.type = ImageType::e2D;
    info.format = VideoCore::Surface::PixelFormat::R16G16B16A16_FLOAT;
    info.size = {32, 32, 1};
    info.block = block;
    info.resources = resources;
    info.num_samples = 1;
    info.layer_stride = CalculateLayerStride(info);
    info.maybe_unaligned_layer_stride = CalculateLayerSize(info);
    return info;
}

} // namespace

TEST_CASE("Joining a render target from inside a layered image preserves the layer pitch",
          "[video_core][texture_cache][join_layer_pitch]") {
    const ImageInfo existing = ArrayInfo({0, 2, 0}, {3, 4});
    REQUIRE(existing.layer_stride != existing.maybe_unaligned_layer_stride);
    const ImageBase array{existing, GpuAddr, CpuAddr};

    Tegra::Engines::Maxwell3D::Regs::RenderTargetConfig rt{};
    rt.width = existing.size.width;
    rt.height = existing.size.height;
    rt.format = Tegra::RenderTargetFormat::R16G16B16A16_FLOAT;
    rt.tile_mode.block_height.Assign(existing.block.height);
    rt.depth.Assign(1);
    ImageInfo joined{rt, Tegra::Texture::MsaaMode::Msaa1x1};
    REQUIRE(joined.layer_stride == 0);

    const GPUVAddr target_addr = GpuAddr + existing.layer_stride;
    const auto solution = ResolveOverlap(joined, target_addr, CpuAddr + existing.layer_stride,
                                         array, true, false, false);
    REQUIRE(solution.has_value());
    joined.resources = solution->resources;
    TakeLayerPitch(joined, existing);

    CHECK(solution->gpu_addr == GpuAddr);
    CHECK(joined.resources.levels == 3);
    CHECK(joined.resources.layers == 4);
    CHECK(joined.layer_stride == existing.layer_stride);
    CHECK(joined.maybe_unaligned_layer_stride == existing.maybe_unaligned_layer_stride);
    const ImageBase image{joined, solution->gpu_addr, solution->cpu_addr};
    CHECK(image.guest_size_bytes == CalculateGuestSizeInBytes(existing));
    // What FindRenderTargetView asks for the target; without the pitch there is no answer.
    const std::optional<SubresourceBase> target_base = image.TryFindBase(target_addr);
    REQUIRE(target_base.has_value());
    CHECK(target_base->layer == 1);
    CHECK(target_base->level == 0);
    const std::optional<SubresourceBase> array_base = image.TryFindBase(array.gpu_addr);
    REQUIRE(array_base.has_value());
    const auto copies = MakeShrinkImageCopies(joined, existing, *array_base);
    REQUIRE(copies.size() == 3);
    for (const ImageCopy& copy : copies) {
        CHECK(copy.src_subresource.num_layers == 4);
        CHECK(copy.dst_subresource.num_layers == 4);
    }
}

TEST_CASE("An interior mip cannot supply missing pitch to a larger render target",
          "[video_core][texture_cache][join_layer_pitch]") {
    const ImageInfo existing = ArrayInfo({0, 0, 0}, {2, 4});
    const ImageBase image{existing, GpuAddr, CpuAddr};
    const u32 offset = existing.layer_stride + CalculateMipLevelOffsets(existing)[1];
    const std::optional<SubresourceBase> base = image.TryFindBase(GpuAddr + offset);
    REQUIRE(base.has_value());
    REQUIRE(base->level == 1);
    REQUIRE(base->layer == 1);

    ImageInfo target = existing;
    target.size = {64, 64, 1};
    target.resources = {1, 1};
    target.layer_stride = target.maybe_unaligned_layer_stride = 0;
    CHECK_FALSE(ResolveOverlap(target, GpuAddr + offset, CpuAddr + offset, image, true, false,
                               false)
                    .has_value());

    target.layer_stride = existing.layer_stride;
    CHECK(ResolveOverlap(target, GpuAddr + offset, CpuAddr + offset, image, true, false, false)
              .has_value());
}

TEST_CASE("A joined image keeps a pitch of its own and a single layer needs none",
          "[video_core][texture_cache][join_layer_pitch]") {
    const ImageInfo existing = ArrayInfo({0, 2, 0}, {3, 4});
    ImageInfo own = existing;
    own.layer_stride = own.maybe_unaligned_layer_stride = existing.layer_stride + 0x800;
    TakeLayerPitch(own, existing);
    CHECK(own.layer_stride == existing.layer_stride + 0x800);
    CHECK(own.maybe_unaligned_layer_stride == existing.layer_stride + 0x800);

    ImageInfo single = existing;
    single.resources = {1, 1};
    single.layer_stride = single.maybe_unaligned_layer_stride = 0;
    TakeLayerPitch(single, existing);
    CHECK(single.layer_stride == 0);
    CHECK(single.maybe_unaligned_layer_stride == 0);
}
