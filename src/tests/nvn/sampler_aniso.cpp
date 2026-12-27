// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bit>
#include <cmath>
#include <limits>

#include <catch2/catch_test_macros.hpp>

#include "video_core/nvn/nvn_types.h"

#include "tests/nvn/ampere_exec.h"
#include "video_core/renderer_vulkan/nvn/nvn_sampler_aniso.h"

namespace {

using Settings::AnisotropyMode;
using namespace Vulkan::Nvn;

VideoCommon::Nvn::SamplerDesc TrilinearSampler(f32 max_anisotropy) {
    VideoCommon::Nvn::SamplerDesc desc{};
    desc.min_filter = 3;
    desc.mag_filter = 1;
    desc.compare_mode = 0;
    desc.reduction = 0;
    desc.lod_min = 0.0f;
    desc.lod_max = 1000.0f;
    desc.max_anisotropy = max_anisotropy;
    return desc;
}

}

TEST_CASE("Anisotropy boost steps follow the setting", "[nvn][sampler-aniso]") {
    CHECK(AnisotropyBoostSteps(AnisotropyMode::Default, 1) == 0);
    CHECK(AnisotropyBoostSteps(AnisotropyMode::X2, 1) == 1);
    CHECK(AnisotropyBoostSteps(AnisotropyMode::X4, 3) == 2);
    CHECK(AnisotropyBoostSteps(AnisotropyMode::X8, 1) == 3);
    CHECK(AnisotropyBoostSteps(AnisotropyMode::X16, 1) == 4);
    CHECK(AnisotropyBoostSteps(AnisotropyMode::Automatic, 0) == 0);
    CHECK(AnisotropyBoostSteps(AnisotropyMode::Automatic, 1) == 0);
    CHECK(AnisotropyBoostSteps(AnisotropyMode::Automatic, 2) == 1);
    CHECK(AnisotropyBoostSteps(AnisotropyMode::Automatic, 4) == 3);
}

TEST_CASE("Boosted anisotropy keeps the guest value without steps", "[nvn][sampler-aniso]") {
    CHECK(BoostedAnisotropy(4.0f, true, 0) == 4.0f);
    CHECK(BoostedAnisotropy(4.0f, true, -1) == 4.0f);
    CHECK(BoostedAnisotropy(1.0f, false, 2) == 1.0f);
}

TEST_CASE("Boosted anisotropy scales the power-of-two floor", "[nvn][sampler-aniso]") {
    CHECK(BoostedAnisotropy(1.0f, true, 2) == 4.0f);
    CHECK(BoostedAnisotropy(3.0f, false, 1) == 4.0f);
    CHECK(BoostedAnisotropy(6.0f, true, 1) == 8.0f);
    CHECK(BoostedAnisotropy(16.0f, true, 2) == 64.0f);
    CHECK(BoostedAnisotropy(0.25f, true, 1) == 2.0f);
    CHECK(BoostedAnisotropy(std::numeric_limits<f32>::quiet_NaN(), true, 1) == 2.0f);
    CHECK(BoostedAnisotropy(std::numeric_limits<f32>::infinity(), true, 1) == 2.0f);
    CHECK(BoostedAnisotropy(1.0e9f, true, 1) == 131072.0f);
}

TEST_CASE("Only full-range trilinear samplers accept added anisotropy", "[nvn][sampler-aniso]") {
    CHECK(SamplerAcceptsAddedAnisotropy(true, true, true, true, false));
    CHECK_FALSE(SamplerAcceptsAddedAnisotropy(false, true, true, true, false));
    CHECK_FALSE(SamplerAcceptsAddedAnisotropy(true, false, true, true, false));
    CHECK_FALSE(SamplerAcceptsAddedAnisotropy(true, true, false, true, false));
    CHECK_FALSE(SamplerAcceptsAddedAnisotropy(true, true, true, false, false));
    CHECK_FALSE(SamplerAcceptsAddedAnisotropy(true, true, true, true, true));

    CHECK(SamplerAnisotropy(TrilinearSampler(1.0f), 2) == 4.0f);

    auto depth = TrilinearSampler(1.0f);
    depth.compare_mode = 1;
    CHECK(SamplerAnisotropy(depth, 2) == 1.0f);

    auto nearest_mip = TrilinearSampler(1.0f);
    nearest_mip.min_filter = 2;
    CHECK(SamplerAnisotropy(nearest_mip, 2) == 1.0f);

    auto clamped_lod = TrilinearSampler(1.0f);
    clamped_lod.lod_max = 0.5f;
    CHECK(SamplerAnisotropy(clamped_lod, 2) == 1.0f);

    auto min_reduction = TrilinearSampler(1.0f);
    min_reduction.reduction = 1;
    CHECK(SamplerAnisotropy(min_reduction, 2) == 1.0f);

    auto guest_aniso_depth = TrilinearSampler(4.0f);
    guest_aniso_depth.compare_mode = 1;
    CHECK(SamplerAnisotropy(guest_aniso_depth, 1) == 8.0f);
}

TEST_CASE("Sampler anisotropy fields clamp to the device limit", "[nvn][sampler-aniso]") {
    const auto off = SamplerAnisotropyOf(TrilinearSampler(1.0f), 0, 16.0f);
    CHECK(off.enable == VK_FALSE);
    CHECK(off.max_anisotropy == 1.0f);

    const auto guest = SamplerAnisotropyOf(TrilinearSampler(32.0f), 0, 8.0f);
    CHECK(guest.enable == VK_TRUE);
    CHECK(guest.max_anisotropy == 16.0f);

    const auto boosted = SamplerAnisotropyOf(TrilinearSampler(8.0f), 2, 16.0f);
    CHECK(boosted.enable == VK_TRUE);
    CHECK(boosted.max_anisotropy == 16.0f);

    const auto small_limit = SamplerAnisotropyOf(TrilinearSampler(1.0f), 3, 4.0f);
    CHECK(small_limit.enable == VK_TRUE);
    CHECK(small_limit.max_anisotropy == 4.0f);
}

TEST_CASE("Sampler steps key changes only when the boost changes the result",
          "[nvn][sampler-aniso]") {
    CHECK(SamplerStepsKey(TrilinearSampler(1.0f), 0, 16.0f) == 0);
    CHECK(SamplerStepsKey(TrilinearSampler(1.0f), 2, 16.0f) == 2);
    CHECK(SamplerStepsKey(TrilinearSampler(16.0f), 2, 16.0f) == 0);

    auto depth = TrilinearSampler(1.0f);
    depth.compare_mode = 1;
    CHECK(SamplerStepsKey(depth, 2, 16.0f) == 0);
}

TEST_CASE("Anisotropic views exclude single-level, non-2D and listed formats",
          "[nvn][sampler-aniso]") {
    CHECK(ViewSupportsAnisotropy(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_VIEW_TYPE_2D, 4));
    CHECK(ViewSupportsAnisotropy(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 2));
    CHECK_FALSE(ViewSupportsAnisotropy(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_VIEW_TYPE_2D, 1));
    CHECK_FALSE(ViewSupportsAnisotropy(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_VIEW_TYPE_3D, 4));
    CHECK_FALSE(ViewSupportsAnisotropy(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_VIEW_TYPE_CUBE, 4));
    CHECK_FALSE(ViewSupportsAnisotropy(VK_FORMAT_R8_UNORM, VK_IMAGE_VIEW_TYPE_2D, 4));
    CHECK_FALSE(ViewSupportsAnisotropy(VK_FORMAT_BC5_UNORM_BLOCK, VK_IMAGE_VIEW_TYPE_2D, 4));
    CHECK_FALSE(ViewSupportsAnisotropy(VK_FORMAT_D32_SFLOAT, VK_IMAGE_VIEW_TYPE_2D, 4));
    CHECK_FALSE(ViewSupportsAnisotropy(VK_FORMAT_R32_UINT, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 4));
}

TEST_CASE("NVN combined samplers filter normalized views but not integer views",
          "[nvn][sampler-view]") {
    using namespace AmpereExec;
    using VC::NVNformat;
    auto rig = Rig::Create();
    constexpr std::array sample_lod{Inst{{0x08107b60, 0x2380040a, 0x019e01ff, Sched}}};
    constexpr std::array<Words, 1> inputs{{{std::bit_cast<u32>(3.75f / 8.0f),
                                          std::bit_cast<u32>(0.5f), std::bit_cast<u32>(0.25f)}}};
    Rig::SampledTexture sampled{};
    sampled.uniform_slot = 11;
    sampled.uniform_offset = 0x4000;
    SECTION("the same trilinear sampler is used for all three views") {
        sampled.sampler.serial = 201;
        sampled.sampler.min_filter = static_cast<u8>(VC::NVNminFilter::LINEAR_MIPMAP_LINEAR);
        sampled.sampler.mag_filter = static_cast<u8>(VC::NVNmagFilter::LINEAR);
        sampled.sampler.lod_max = 1.0f;
        sampled.sampler.max_anisotropy = 1.0f;
    }
    SECTION("the sampler pool entry is missing") {
        sampled.sampler.serial = 0;
    }
    sampled.texture.target = static_cast<s32>(VC::NVNtextureTarget::TARGET_2D);
    sampled.texture.width = sampled.texture.height = 8;
    sampled.texture.depth = 1;
    sampled.texture.levels = 2;
    sampled.texture.pool_serial = 1;
    sampled.texture.serial = 300;
    for (const auto format : {NVNformat::R8, NVNformat::R8UI, NVNformat::R8}) {
        const bool integer = format == NVNformat::R8UI;
        sampled.texture.format = static_cast<s32>(format);
        ++sampled.texture.serial;
        sampled.texture.pool_offset += 0x20000;
        sampled.setup.clear();
        const auto fill = [&](u32 level, s32 x, u32 value) {
            VC::ClearTexturePayload clear{};
            clear.texture = {.serial = sampled.texture.serial, .level = level};
            clear.region = {x, 0, 0, 4, 8 >> level, 1};
            clear.layer_count = 1;
            clear.is_integer = integer;
            clear.color[0] = integer ? value : std::bit_cast<u32>(value / 255.0f);
            PushRecord(sampled.setup, VC::Op::ClearTexture, clear, {}, 0xF);
        };
        fill(0, 0, 16);
        fill(0, 4, 240);
        fill(1, 0, 200);
        const auto result = rig->Run(sample_lod, inputs, &sampled);
        REQUIRE(result.error.empty());
        const u32 red = result.outputs[0][0];
        if (integer) {
            CHECK(red == 16);
        } else {
            constexpr float expected = std::lerp(std::lerp(16.0f, 240.0f, 0.25f), 200.0f, 0.25f);
            CHECK(std::abs(std::bit_cast<float>(red) * 255.0f - expected) <= 1.0f);
        }
    }
}
