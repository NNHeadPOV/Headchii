// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <initializer_list>
#include <memory>

#include <catch2/catch_test_macros.hpp>
#include "video_core/ocarina_early_look.h"
#include "video_core/ocarina_upscale.h"
#include "video_core/fsr.h"

TEST_CASE("The DLSS block repair is on by itself only for preset M", "[video_core][ocarina]") {
    using enum Settings::DlssPreset;
    using VideoCommon::OcarinaDlssGlowMode;
    CHECK(OcarinaDlssGlowMode(-1, M) == 3);
    for (const auto other : {Default, J, K, L, E, Auto}) {
        CHECK(OcarinaDlssGlowMode(-1, other) == 0);
        CHECK(OcarinaDlssGlowMode(3, other) == 3);
    }
    CHECK(OcarinaDlssGlowMode(0, M) == 0);
    CHECK(OcarinaDlssGlowMode(1, M) == 1);
    CHECK(OcarinaDlssGlowMode(9, M) == 3);
}

TEST_CASE("OoT temporal backend selection is opt-in and vendor neutral", "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscaleBackend;
    using VideoCommon::SelectOcarinaUpscaler;
    CHECK(SelectOcarinaUpscaler(false, false, false, "") == Native);
    CHECK(SelectOcarinaUpscaler(false, false, true, "") == Native);
    CHECK(SelectOcarinaUpscaler(true, false, false, "") == Fsr);
    CHECK(SelectOcarinaUpscaler(true, false, true, "") == Fsr);
    CHECK(SelectOcarinaUpscaler(false, true, false, "") == Native);
    CHECK(SelectOcarinaUpscaler(false, true, true, "") == Dlss);
    CHECK(SelectOcarinaUpscaler(true, true, false, "") == Fsr);
    CHECK(SelectOcarinaUpscaler(true, true, true, "") == Dlss);
    CHECK(SelectOcarinaUpscaler(true, true, true, "native") == Native);
    CHECK(SelectOcarinaUpscaler(false, true, true, "fsr") == Fsr);
    CHECK(SelectOcarinaUpscaler(false, false, false, "fsr") == Fsr);
    CHECK(SelectOcarinaUpscaler(false, false, false, "dlss") == Native);
    CHECK(SelectOcarinaUpscaler(false, false, true, "dlss") == Dlss);
    CHECK(SelectOcarinaUpscaler(false, true, true, "dlss") == Dlss);
    CHECK(SelectOcarinaUpscaler(false, false, false, "garbage") == Native);
}

TEST_CASE("OoT anti-aliasing choice picks the upscaler; DLSS keeps its setting",
          "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscaleBackend;
    using VideoCommon::SelectOcarinaUpscaler;
    using Settings::OotAntiAliasing;
    // Game and No sharpening: DLSS when its setting is on and it's available, as before.
    CHECK(SelectOcarinaUpscaler(OotAntiAliasing::Game, false, true, "") == Native);
    CHECK(SelectOcarinaUpscaler(OotAntiAliasing::Game, true, true, "") == Dlss);
    CHECK(SelectOcarinaUpscaler(OotAntiAliasing::Game, true, false, "") == Native);
    CHECK(SelectOcarinaUpscaler(OotAntiAliasing::NoSharpening, true, true, "") == Dlss);
    CHECK(SelectOcarinaUpscaler(OotAntiAliasing::NoSharpening, false, false, "") == Native);
    // An FSR choice wins over the DLSS setting.
    CHECK(SelectOcarinaUpscaler(OotAntiAliasing::Fsr3, true, true, "") == Fsr);
    CHECK(SelectOcarinaUpscaler(OotAntiAliasing::Fsr4, true, true, "") == Fsr);
    CHECK(SelectOcarinaUpscaler(OotAntiAliasing::Fsr3, false, false, "") == Fsr);
    // The environment override still decides.
    CHECK(SelectOcarinaUpscaler(OotAntiAliasing::Fsr3, false, false, "native") == Native);
    CHECK(SelectOcarinaUpscaler(OotAntiAliasing::Fsr4, false, true, "dlss") == Dlss);
}

TEST_CASE("OoT FSR texture LOD bias follows the upscaler, the console mode and failure",
          "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscaleBackend;
    using VideoCommon::KeepOcarinaFsrLodBias;
    using VideoCommon::OcarinaFsrLodBias;
    CHECK(OcarinaFsrLodBias(Fsr) == -1.58f);
    CHECK(OcarinaFsrLodBias(Dlss) == 0.0f);
    CHECK(OcarinaFsrLodBias(Native) == 0.0f);
    CHECK(KeepOcarinaFsrLodBias(true, false, false));
    CHECK_FALSE(KeepOcarinaFsrLodBias(false, false, false));
    CHECK_FALSE(KeepOcarinaFsrLodBias(true, false, true));
    CHECK_FALSE(KeepOcarinaFsrLodBias(true, true, false));
    CHECK_FALSE(KeepOcarinaFsrLodBias(true, true, true));
}

TEST_CASE("OoT DLSS jitter: the override wins over the setting", "[video_core][ocarina]") {
    using VideoCommon::OcarinaDlssJitterOn;
    CHECK(OcarinaDlssJitterOn(-1, true));
    CHECK_FALSE(OcarinaDlssJitterOn(-1, false));
    CHECK_FALSE(OcarinaDlssJitterOn(0, true));
    CHECK(OcarinaDlssJitterOn(1, false));
    CHECK(OcarinaDlssJitterOn(2, false));
}

TEST_CASE("OoT texture sharpness: Auto from the sizes, Sharper, Custom", "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscaleBackend;
    using VideoCommon::OcarinaTextureLodBias;
    using Settings::OotTextureSharpness;
    const auto about = [](float a, float b) { return std::abs(a - b) < 0.01f; };
    // 1440p -> 4K: NVIDIA's log2(render / output), AMD's one lower.
    CHECK(about(OcarinaTextureLodBias(Dlss, 1440, 2160, true, 1, OotTextureSharpness::Auto, 0.0f),
               -0.58f));
    CHECK(about(OcarinaTextureLodBias(Fsr, 1440, 2160, false, 1, OotTextureSharpness::Auto, 0.0f),
               -1.58f));
    // DLAA and 1080p -> 4K.
    CHECK(about(OcarinaTextureLodBias(Dlss, 1440, 1440, true, 1, OotTextureSharpness::Auto, 0.0f),
               0.0f));
    CHECK(about(OcarinaTextureLodBias(Dlss, 1080, 2160, true, 1, OotTextureSharpness::Auto, 0.0f),
               -1.0f));
    // FRITCHII_OOT_LOD_RATIO=2: FSR's formula for DLSS; 0: the fixed numbers.
    CHECK(about(OcarinaTextureLodBias(Dlss, 1440, 2160, true, 2, OotTextureSharpness::Auto, 0.0f),
               -1.58f));
    CHECK(about(OcarinaTextureLodBias(Dlss, 1080, 2160, true, 0, OotTextureSharpness::Auto, 0.0f),
               -0.58f));
    // DLSS without its jitter: no bias, Sharper neither; Custom is the player's value.
    CHECK(OcarinaTextureLodBias(Dlss, 1440, 2160, false, 1, OotTextureSharpness::Auto, 0.0f) ==
          0.0f);
    CHECK(OcarinaTextureLodBias(Dlss, 1440, 2160, false, 1, OotTextureSharpness::Sharper, 0.0f) ==
          0.0f);
    CHECK(OcarinaTextureLodBias(Dlss, 1440, 2160, false, 1, OotTextureSharpness::Custom, -1.75f) ==
          -1.75f);
    CHECK(about(
        OcarinaTextureLodBias(Dlss, 1440, 2160, true, 1, OotTextureSharpness::Sharper, 0.0f),
        -1.08f));
    CHECK(about(
        OcarinaTextureLodBias(Fsr, 1440, 2160, false, 1, OotTextureSharpness::Sharper, 0.0f),
        -2.08f));
    CHECK(OcarinaTextureLodBias(Fsr, 1440, 2160, false, 1, OotTextureSharpness::Custom, -1.52f) ==
          -1.52f);
    // The game's own upscale: nothing, whatever the choice.
    CHECK(OcarinaTextureLodBias(Native, 1440, 2160, true, 1, OotTextureSharpness::Custom, -1.75f) ==
          0.0f);
}

TEST_CASE("FSR temporal sharpness uses the existing stops slider", "[video_core][fsr][ocarina]") {
    CHECK(FSR::RcasSharpnessFromStops(0.0f) == 1.0f);
    CHECK(FSR::RcasSharpnessFromStops(0.81f) == 0.595f);
    CHECK(FSR::RcasSharpnessFromStops(1.0f) == 0.5f);
    CHECK(FSR::RcasSharpnessFromStops(2.0f) == 0.0f);
    CHECK(FSR::RcasSharpnessFromStops(3.0f) == 0.0f);
    CHECK(FSR::RcasSharpnessFromStops(-1.0f) == 1.0f);
}

TEST_CASE("OoT scaled upscale picks an output the upscaler can reach", "[video_core][ocarina]") {
    using VideoCommon::OcarinaExtent;
    using VideoCommon::SelectOcarinaScaledOutput;
    // 1x: as before (the target, the 4K output, the render size for native AA).
    auto choice = SelectOcarinaScaledOutput({1440, 810}, {1920, 1080}, false, false);
    CHECK(choice.output == OcarinaExtent{1920, 1080});
    CHECK_FALSE(choice.upscale_4k);
    choice = SelectOcarinaScaledOutput({2560, 1440}, {2560, 1440}, false, true);
    CHECK(choice.output == OcarinaExtent{3840, 2160});
    CHECK(choice.upscale_4k);
    CHECK(SelectOcarinaScaledOutput({1440, 810}, {1920, 1080}, true, false).output ==
          OcarinaExtent{1440, 810});
    // 0.5x: the target, a bigger step up.
    CHECK(SelectOcarinaScaledOutput({720, 405}, {1920, 1080}, false, false).output ==
          OcarinaExtent{1920, 1080});
    // 2x: the scene is larger than the target, so native AA at the scene's size.
    CHECK(SelectOcarinaScaledOutput({2880, 1620}, {1920, 1080}, false, false).output ==
          OcarinaExtent{2880, 1620});
    // 1440p pass: 1.5x still reaches 4K (native AA there), 2x does not.
    choice = SelectOcarinaScaledOutput({3840, 2160}, {2560, 1440}, false, true);
    CHECK(choice.output == OcarinaExtent{3840, 2160});
    CHECK(choice.upscale_4k);
    choice = SelectOcarinaScaledOutput({5120, 2880}, {2560, 1440}, false, true);
    CHECK(choice.output == OcarinaExtent{5120, 2880});
    CHECK_FALSE(choice.upscale_4k);
}

TEST_CASE("OoT FSR output size switch keeps 4K unless asked", "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaUpscaleBackend;
    using VideoCommon::OcarinaFsrOutputsGameSize;
    STATIC_REQUIRE_FALSE(OcarinaFsrOutputsGameSize(0, Fsr, 1440));
    STATIC_REQUIRE(OcarinaFsrOutputsGameSize(1, Fsr, 0));
    STATIC_REQUIRE(OcarinaFsrOutputsGameSize(1, Fsr, 2160));
    STATIC_REQUIRE(OcarinaFsrOutputsGameSize(2, Fsr, 1440));
    STATIC_REQUIRE(OcarinaFsrOutputsGameSize(2, Fsr, 1080));
    STATIC_REQUIRE_FALSE(OcarinaFsrOutputsGameSize(2, Fsr, 1600));
    STATIC_REQUIRE_FALSE(OcarinaFsrOutputsGameSize(2, Fsr, 0));
    STATIC_REQUIRE_FALSE(OcarinaFsrOutputsGameSize(1, Dlss, 1440));
    STATIC_REQUIRE_FALSE(OcarinaFsrOutputsGameSize(1, Native, 1440));
}

TEST_CASE("OoT upscaler output setting keeps Auto as before", "[video_core][ocarina]") {
    using VideoCommon::OcarinaPassOutput;
    using VideoCommon::PlanOcarinaPassOutput;
    // Auto: 4K from the 1440p pass, the game's 1440p with FRITCHII_FSR_OUTPUT, the target from
    // the 3/4 pass, the scene's size with DLSS Native.
    STATIC_REQUIRE(PlanOcarinaPassOutput(0, true, 1440, false, false) == OcarinaPassOutput{false, 2160});
    STATIC_REQUIRE(PlanOcarinaPassOutput(0, true, 1440, false, true) == OcarinaPassOutput{false, 0});
    STATIC_REQUIRE(PlanOcarinaPassOutput(0, false, 1440, false, false) == OcarinaPassOutput{false, 0});
    STATIC_REQUIRE(PlanOcarinaPassOutput(0, true, 1440, true, false) == OcarinaPassOutput{true, 0});
    STATIC_REQUIRE(PlanOcarinaPassOutput(0, true, 720, false, false) == OcarinaPassOutput{false, 2160});
}

TEST_CASE("OoT upscaler output setting picks the new sizes", "[video_core][ocarina]") {
    using VideoCommon::OcarinaPassOutput;
    using VideoCommon::PlanOcarinaPassOutput;
    STATIC_REQUIRE(PlanOcarinaPassOutput(1800, true, 1440, false, false) == OcarinaPassOutput{false, 1800});
    STATIC_REQUIRE(PlanOcarinaPassOutput(2880, true, 1440, false, false) == OcarinaPassOutput{false, 2880});
    STATIC_REQUIRE(PlanOcarinaPassOutput(4320, true, 1440, false, false) == OcarinaPassOutput{false, 4320});
    // The picked size wins over FRITCHII_FSR_OUTPUT; DLSS Native over the picked size.
    STATIC_REQUIRE(PlanOcarinaPassOutput(2880, true, 1440, false, true) == OcarinaPassOutput{false, 2880});
    STATIC_REQUIRE(PlanOcarinaPassOutput(4320, true, 1440, true, false) == OcarinaPassOutput{true, 0});
    // At or below the scene: 1x at the target's size (1440p pass) or the scene's (3/4 pass).
    STATIC_REQUIRE(PlanOcarinaPassOutput(1440, true, 1440, false, false) == OcarinaPassOutput{false, 0});
    STATIC_REQUIRE(PlanOcarinaPassOutput(1080, true, 1440, false, false) == OcarinaPassOutput{false, 0});
    STATIC_REQUIRE(PlanOcarinaPassOutput(1080, false, 1440, false, false) == OcarinaPassOutput{true, 0});
    STATIC_REQUIRE(PlanOcarinaPassOutput(1440, false, 1440, false, false) == OcarinaPassOutput{false, 0});
    // Bigger outputs need the 1440p pass; at most 3x the scene a side.
    STATIC_REQUIRE(PlanOcarinaPassOutput(4320, false, 1440, false, false) == OcarinaPassOutput{false, 0});
    STATIC_REQUIRE(PlanOcarinaPassOutput(4320, true, 1080, false, false) == OcarinaPassOutput{false, 2880});
    STATIC_REQUIRE(PlanOcarinaPassOutput(4320, true, 720, false, false) == OcarinaPassOutput{false, 2160});
    // A lowered scene (oot_render_height): 720p -> 1080p at its own size, 1080p -> 1080p native
    // AA, 1440p still the game's target; DLSS Native keeps the scene's size.
    STATIC_REQUIRE(PlanOcarinaPassOutput(1080, true, 720, false, false) == OcarinaPassOutput{false, 0, 1080});
    STATIC_REQUIRE(PlanOcarinaPassOutput(1080, true, 1080, false, false) == OcarinaPassOutput{true, 0});
    STATIC_REQUIRE(PlanOcarinaPassOutput(1080, true, 810, false, true) == OcarinaPassOutput{false, 0, 1080});
    STATIC_REQUIRE(PlanOcarinaPassOutput(1440, true, 720, false, false) == OcarinaPassOutput{false, 0});
    STATIC_REQUIRE(PlanOcarinaPassOutput(1080, true, 720, true, false) == OcarinaPassOutput{true, 0});
    // Below 720p: Auto is 1080p, and nothing goes over 3x (540p tops out at the 1440p target,
    // 360p at 1080p), with FRITCHII_FSR_OUTPUT too.
    STATIC_REQUIRE(PlanOcarinaPassOutput(0, true, 540, false, false) == OcarinaPassOutput{false, 0, 1080});
    STATIC_REQUIRE(PlanOcarinaPassOutput(0, true, 360, false, true) == OcarinaPassOutput{false, 0, 1080});
    STATIC_REQUIRE(PlanOcarinaPassOutput(1080, true, 540, false, false) == OcarinaPassOutput{false, 0, 1080});
    STATIC_REQUIRE(PlanOcarinaPassOutput(1440, true, 540, false, false) == OcarinaPassOutput{false, 0});
    STATIC_REQUIRE(PlanOcarinaPassOutput(2160, true, 540, false, false) == OcarinaPassOutput{false, 0});
    STATIC_REQUIRE(PlanOcarinaPassOutput(1440, true, 360, false, false) == OcarinaPassOutput{false, 0, 1080});
    STATIC_REQUIRE(PlanOcarinaPassOutput(4320, true, 360, false, false) == OcarinaPassOutput{false, 0, 1080});
    STATIC_REQUIRE(PlanOcarinaPassOutput(1080, true, 360, true, false) == OcarinaPassOutput{true, 0});
}

TEST_CASE("OoT upscaler output setting checks the card", "[video_core][ocarina]") {
    using VideoCommon::ResolveOcarinaUpscaleOutput;
    constexpr unsigned long long GiB = 1ULL << 30;
    STATIC_REQUIRE(ResolveOcarinaUpscaleOutput(0, 16 * GiB, false).height == 0);
    STATIC_REQUIRE(ResolveOcarinaUpscaleOutput(1234, 16 * GiB, false).height == 0);
    STATIC_REQUIRE(ResolveOcarinaUpscaleOutput(1800, 4 * GiB, true).height == 1800);
    STATIC_REQUIRE(ResolveOcarinaUpscaleOutput(2160, 4 * GiB, true).height == 2160);
    STATIC_REQUIRE(ResolveOcarinaUpscaleOutput(4320, 16 * GiB, false).height == 4320);
    STATIC_REQUIRE(ResolveOcarinaUpscaleOutput(4320, 12 * GiB, false).height == 4320);
    STATIC_REQUIRE(ResolveOcarinaUpscaleOutput(4320, 8 * GiB, false).height == 2160);
    STATIC_REQUIRE(ResolveOcarinaUpscaleOutput(2880, 8 * GiB, false).height == 2880);
    STATIC_REQUIRE(ResolveOcarinaUpscaleOutput(2880, 4 * GiB, false).height == 2160);
    STATIC_REQUIRE(ResolveOcarinaUpscaleOutput(2880, 16 * GiB, true).height == 2160);
    STATIC_REQUIRE(ResolveOcarinaUpscaleOutput(4320, 0, false).height == 4320);
}

TEST_CASE("OoT scaled upscale takes the picked big output", "[video_core][ocarina]") {
    using VideoCommon::OcarinaExtent;
    using VideoCommon::SelectOcarinaScaledOutput;
    auto choice = SelectOcarinaScaledOutput({2560, 1440}, {2560, 1440}, false, true, {5120, 2880});
    CHECK(choice.output == OcarinaExtent{5120, 2880});
    CHECK(choice.upscale_4k);
    choice = SelectOcarinaScaledOutput({3840, 2160}, {2560, 1440}, false, true, {3200, 1800});
    CHECK(choice.output == OcarinaExtent{3840, 2160});
    CHECK_FALSE(choice.upscale_4k);
}

// The sizes are those of Lichii #3916's test (zortos293).
TEST_CASE("OoT wide scenes are taken at their target's shape", "[video_core][ocarina]") {
    using VideoCommon::OcarinaWideSizesMatch;
    CHECK(OcarinaWideSizesMatch(3440, 1440, 3440, 1440));
    CHECK(OcarinaWideSizesMatch(2560, 1080, 2560, 1080));
    CHECK(OcarinaWideSizesMatch(3416, 1440, 3416, 1440));
    CHECK(OcarinaWideSizesMatch(2580, 1080, 3440, 1440));
    CHECK_FALSE(OcarinaWideSizesMatch(1920, 1440, 3440, 1440));
    CHECK_FALSE(OcarinaWideSizesMatch(3440, 1440, 2580, 1080));
    // Ours: a 16:9 scene keeps its old route, and nothing is enlarged by more than 3x.
    CHECK_FALSE(OcarinaWideSizesMatch(2560, 1440, 3440, 1440));
    CHECK_FALSE(OcarinaWideSizesMatch(3440, 1440, 2560, 1440));
    CHECK(OcarinaWideSizesMatch(1147, 480, 3440, 1440));
    CHECK_FALSE(OcarinaWideSizesMatch(1024, 429, 3440, 1440));
    CHECK_FALSE(OcarinaWideSizesMatch(0, 0, 3440, 1440));
}

// After the test of Lichii #2039 (zortos293), for wide scenes only.
TEST_CASE("OoT's 1440p program takes a wide scene only at 1:1", "[video_core][ocarina]") {
    using VideoCommon::OcarinaWideFullSizeMatch;
    CHECK(OcarinaWideFullSizeMatch(3440, 1440, 3440, 1440));
    CHECK(OcarinaWideFullSizeMatch(2560, 1080, 2560, 1080));
    CHECK(OcarinaWideFullSizeMatch(3416, 1440, 3416, 1440));
    // Not 1:1.
    CHECK_FALSE(OcarinaWideFullSizeMatch(2580, 1080, 3440, 1440));
    CHECK_FALSE(OcarinaWideFullSizeMatch(3440, 1440, 2560, 1440));
    // 16:9 keeps its old route, at 1:1 too.
    CHECK_FALSE(OcarinaWideFullSizeMatch(2560, 1440, 2560, 1440));
    CHECK_FALSE(OcarinaWideFullSizeMatch(1920, 1080, 1920, 1080));
    CHECK_FALSE(OcarinaWideFullSizeMatch(1440, 810, 1920, 1080));
}

TEST_CASE("OoT's own scene sizes are never wide", "[video_core][ocarina]") {
    using VideoCommon::OcarinaSceneIsWide;
    unsigned wide = 0;
    for (unsigned height = 360; height <= 2160; ++height) {
        // The 16:9 width, rounded down and up.
        wide += OcarinaSceneIsWide(height * 16 / 9, height);
        wide += OcarinaSceneIsWide((height * 16 + 8) / 9, height);
    }
    CHECK(wide == 0);
    CHECK_FALSE(OcarinaSceneIsWide(854, 480));
    CHECK_FALSE(OcarinaSceneIsWide(1280, 800));
    CHECK_FALSE(OcarinaSceneIsWide(1024, 1024));
    CHECK(OcarinaSceneIsWide(2560, 1080));
}

TEST_CASE("OoT guest keys identify DLSS passes without a translated shader hash",
          "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaDlssPass;
    using VideoCommon::OcarinaDlssPassByGuestKey;
    CHECK(OcarinaDlssPassByGuestKey(0x20ab4117f4db5bdbULL) == DepthReader);
    CHECK(OcarinaDlssPassByGuestKey(0x6f9367bd41dc0b58ULL) == ThreeQuarter);
    CHECK(OcarinaDlssPassByGuestKey(0xda6df3e54c716df2ULL) == Native1440p);
    CHECK(OcarinaDlssPassByGuestKey(0xe4cda162ff6009e2ULL) == Scaled1440p);
    CHECK(OcarinaDlssPassByGuestKey(0xd8efd9f0c95abd80ULL) == HandheldScaled);
    CHECK(OcarinaDlssPassByGuestKey(0x6bd913e1f34e83ebULL) == Unrecognized);
    CHECK(OcarinaDlssPassByGuestKey(0) == Unrecognized);
}

TEST_CASE("OoT DLSS guest fallback respects known, learned and scaled routes",
          "[video_core][ocarina]") {
    using enum VideoCommon::OcarinaDlssPass;
    using VideoCommon::OcarinaDlssGuestFallback;
    CHECK(OcarinaDlssGuestFallback(FullSize, Native1440p, false, false) == Unrecognized);
    CHECK(OcarinaDlssGuestFallback(DepthReader, Unrecognized, false, false) == Unrecognized);
    CHECK(OcarinaDlssGuestFallback(Scaled1440p, DepthReader, false, false) == Unrecognized);
    CHECK(OcarinaDlssGuestFallback(Unrecognized, Native1440p, true, true) == Unrecognized);
    CHECK(OcarinaDlssGuestFallback(Unrecognized, DepthReader, false, false) == DepthReader);
    CHECK(OcarinaDlssGuestFallback(Unrecognized, Native1440p, false, false) == Native1440p);
    CHECK(OcarinaDlssGuestFallback(Unrecognized, ThreeQuarter, false, false) == ThreeQuarter);
    CHECK(OcarinaDlssGuestFallback(Unrecognized, Scaled1440p, false, true) == Scaled1440p);
    CHECK(OcarinaDlssGuestFallback(Unrecognized, Scaled1440p, false, false) == Unrecognized);
    CHECK(OcarinaDlssGuestFallback(Unrecognized, HandheldScaled, false, true) == Unrecognized);
    CHECK(OcarinaDlssGuestFallback(Unrecognized, FullSize, false, false) == Unrecognized);
    CHECK(OcarinaDlssGuestFallback(Unrecognized, Unrecognized, false, false) == Unrecognized);
}

namespace EarlyLookTest {
using Look = VideoCommon::OcarinaEarlyLook;
using Pass = VideoCommon::OcarinaLookPass;
using Picture = VideoCommon::OcarinaLookPicture;
using Role = VideoCommon::OcarinaLookRole;
using VideoCore::Surface::PixelFormat;
using Why = Look::Why;

enum Image : u32 { Scene = 1, Depth, Toned, TonedAlias, Upscaled, UpscaledAlias, Final, Other, Images };

struct Options {
    u32 fogs{1};
    bool fog_elsewhere{};
    bool fog_writes_depth{};
    bool fog_without_depth{};
    bool second_camera{};
    bool camera_after{};
    bool camera_view{};   ///< today's camera again, the image in another view
    bool camera_unread{}; ///< a camera nobody could look at
    bool opaque{};
    bool opaque_sheet{}; ///< a full-size quad without blending over the scene
    bool depth_draw{};
    u32 unseen{};       ///< this image is written between two passes after the fog
    u32 cleared{};      ///< this one is cleared there
    u32 gone{};         ///< the view of this one goes there
    u32 tones{1};
    bool tone_other{};  ///< tone mapping reads something else
    bool tone_twice{};  ///< it has the scene bound at two places
    u32 lates{1};
    bool declined{};
    bool fsr{};
    VideoCommon::OcarinaLookOutcome outcome{VideoCommon::OcarinaLookOutcome::Done};
    u32 late_colour{Toned};
    bool alias_old{}; ///< the other image of the memory did not get the last write
    u32 late_depth{Depth};
    u32 depth_generation{1};
    u32 depth_view{Depth};
    bool over_tone{};
    bool cover_tone{};
    u32 finals{1};
    u32 final_reads{Upscaled};
    bool menu_box{};    ///< a small opaque draw over the final image
    bool menu_covers{}; ///< an opaque one that can reach all of it
    bool final_written{}; ///< somebody writes the final image before it is handed over
    bool shown_twice{};
    u32 other_layer{};  ///< who takes this image takes another layer of it
    u32 shown_after{0}; ///< frames until the final image is handed over, 9 = never
    bool camera{true};
};

/// The frames of a made-up game: the emulator's side of the hooks.
struct Game {
    Look look;
    std::array<u64, Images> ticks{};
    std::array<u64, 4> final_ticks{};
    u64 tick{};
    u64 frame{};
    u32 gone{};
    u32 other_layer{};
    bool alias_old{};

    constexpr u64& Ticks(u32 image) {
        return image == Final ? final_ticks[frame % 4] : ticks[image];
    }
    constexpr u64 Written(u32 image) const {
        return image == Final ? final_ticks[frame % 4] : ticks[image];
    }
    /// A read of the other image of a memory: the texture cache first copies the newer one over.
    constexpr void Sync(u32 image) {
        const u32 source = image == TonedAlias ? Toned : image == UpscaledAlias ? Upscaled : image;
        if (!alias_old) {
            ticks[image] = ticks[source];
        }
    }

    constexpr Picture Of(u32 image, u32 generation = 1) const {
        // The final image alternates between four, as the game's do.
        const u32 slot = image == Final ? 100 + static_cast<u32>(frame % 4) : image;
        const u64 memory = image == TonedAlias ? Toned : image == UpscaledAlias ? Upscaled : slot;
        const PixelFormat format = image == Depth        ? PixelFormat::D32_FLOAT
                                   : image == TonedAlias ? PixelFormat::E5B9G9R9_FLOAT
                                   : image == Final      ? PixelFormat::A8B8G8R8_SRGB
                                                         : PixelFormat::B10G11R11_FLOAT;
        return {.known = true,
                .image = slot,
                .address = memory * 0x1000,
                .written = Written(image),
                .view = image,
                .generation = generation,
                .format = format,
                .image_format = format,
                .width = 2560,
                .height = 1440};
    }
    constexpr Picture Taken(u32 image) const {
        Picture picture = Of(image);
        picture.range.base.layer = image == other_layer ? 1 : 0;
        return picture;
    }

    constexpr void Before() {
        look.Before([this](const Picture& picture) -> std::optional<u64> {
            return picture.view == gone ? std::nullopt : std::optional{Written(picture.view)};
        });
    }

    constexpr void Draw(Role role, std::initializer_list<u32> reads, u32 target, bool blends = false,
                        u32 depth = 0, bool writes_depth = false, u64 program = 7, u32 elements = 300,
                        bool covers = true) {
        Before();
        std::array<Pass::Read, 4> bound{};
        size_t count = 0;
        for (const u32 read : reads) {
            Sync(read);
            bound[count] = {.picture = Taken(read), .stage = 4, .place = static_cast<u32>(count)};
            ++count;
        }
        Ticks(target) = ++tick; // a bind as target raises it, before the draw is told
        if (depth != 0) {
            Ticks(depth) = ++tick;
        }
        const std::array targets{Pass::Target{Of(target), true, blends, 1, 1}};
        look.Tell({.kind = Pass::Kind::Draw,
                   .role = role,
                   .vertex = 3,
                   .program = program,
                   .reads = std::span{bound}.first(count),
                   .targets = targets,
                   .depth = depth != 0 ? Of(depth) : Picture{},
                   .tests_depth = depth != 0,
                   .writes_depth = writes_depth,
                   .elements = elements,
                   .viewport = {0, 0, 2560, 1440},
                   .covers = covers});
    }

    constexpr void Camera(u32 image, f32 value, bool taken) {
        const std::array<f32, 16> matrix{value};
        look.Camera(Of(image), matrix, matrix, taken);
    }

    /// The upscale pass of the game with DLSS in its place.
    constexpr void Upscale(const Options& o) {
        Before();
        Sync(o.late_colour);
        const std::array reads{Pass::Read{Taken(o.late_colour), 5, 0}};
        Ticks(Upscaled) = ++tick;
        const std::array targets{Pass::Target{Of(Upscaled), true, false, 0, 0}};
        look.Tell({.kind = Pass::Kind::Dispatch, .program = 9, .reads = reads, .targets = targets});
        Picture depth = Of(o.late_depth, o.depth_generation);
        if (o.late_depth == Depth) {
            depth.view = o.depth_view;
        }
        look.Late(Taken(o.late_colour), depth, Of(Upscaled), !o.declined, !o.fsr, tick);
    }

    constexpr std::vector<std::string> Frame(const Options& o) {
        gone = 0;
        alias_old = o.alias_old;
        other_layer = o.other_layer;
        Draw(Role::None, {}, Scene, false, Depth, true);
        if (o.camera) {
            Camera(Scene, 1.0f, true);
        }
        Draw(Role::None, {}, Scene, false, Depth, true);
        if (o.second_camera) {
            Camera(Scene, 2.0f, false);
        }
        if (o.camera_view) {
            Picture again = Of(Scene);
            again.view = 50;
            const std::array<f32, 16> matrix{1.0f};
            look.Camera(again, matrix, matrix, false);
        }
        if (o.camera_unread) {
            look.CameraUnread();
        }
        if (o.fog_elsewhere) {
            Draw(Role::Fog, {}, Other, true);
        }
        for (u32 i = 0; i < o.fogs; ++i) {
            Draw(Role::Fog, {Other}, Scene, true, o.fog_without_depth ? 0 : Depth, o.fog_writes_depth);
        }
        if (o.camera_after) {
            Camera(Scene, 1.0f, true);
        }
        // Glows: they bind the depth, but write none.
        Draw(Role::None, {Other}, Scene, true, Depth, false);
        Draw(Role::None, {Other}, Scene, true, Depth, false);
        if (o.opaque) {
            Draw(Role::None, {Other}, Scene, false, Depth, false);
        }
        if (o.opaque_sheet) {
            Draw(Role::None, {Other}, Scene, false, 0, false, 7, 3);
        }
        if (o.depth_draw) {
            Draw(Role::None, {Other}, Scene, true, Depth, true);
        }
        if (o.unseen != 0) {
            Ticks(o.unseen) = ++tick;
        }
        if (o.cleared != 0) {
            Before();
            Ticks(o.cleared) = ++tick;
            const std::array targets{Pass::Target{Of(o.cleared), true, false, 0, 0}};
            look.Tell({.kind = Pass::Kind::Clear, .targets = targets});
        }
        gone = o.gone;
        for (u32 i = 0; i < o.tones; ++i) {
            Draw(Role::Tone, {o.tone_twice ? Scene : Other, o.tone_other ? Other : Scene}, Toned);
        }
        if (o.over_tone || o.cover_tone) {
            Draw(Role::None, {Other}, Toned, !o.cover_tone);
        }
        for (u32 i = 0; i < o.lates; ++i) {
            Upscale(o);
        }
        for (u32 i = 0; i < o.finals; ++i) {
            Draw(Role::Final, {o.final_reads}, Final, false, 0, false, 8);
        }
        for (u32 i = 0; i < 6; ++i) {
            Draw(Role::None, {Other}, Final, true, 0, false, i + 20); // the interface
        }
        if (o.menu_box || o.menu_covers) {
            Draw(Role::None, {Other}, Final, false, 0, false, 30, 6, o.menu_covers);
        }
        if (o.final_written) {
            Ticks(Final) = ++tick;
        }
        for (u32 i = 0; o.shown_after != 9 && frame >= o.shown_after && i <= u32{o.shown_twice}; ++i) {
            const u64 now = frame;
            frame -= o.shown_after;
            const Picture shown = Taken(Final);
            frame = now;
            look.Shown(shown);
        }
        auto lines = look.EndFrame(frame, frame + 1000, [&](u64) { return o.outcome; });
        ++frame;
        return lines;
    }
};

/// Frames of `o` until three are judged: every one gives exactly these reasons. With a break it is
/// neither unbroken nor whole, with an open link only not whole.
constexpr bool Says(const Options& o, std::initializer_list<Why> reasons) {
    Game game;
    for (u32 i = 0; i < Look::JudgeAfter + 3; ++i) {
        static_cast<void>(game.Frame(o));
    }
    bool unbroken = true;
    bool whole = true;
    for (const Why why : reasons) {
        unbroken &= why >= Why::FirstOpen;
        whole &= why >= Why::FirstNote;
    }
    if (game.look.Judged() != 3 || game.look.Unbroken() != (unbroken ? 3U : 0U) ||
        game.look.Whole() != (whole ? 3U : 0U) ||
        game.look.Rewritten() != (o.final_written ? game.frame : 0U) ||
        game.look.Again() != (o.shown_twice ? game.frame : 0U) ||
        // Every handover of another layer, or without a final image, is one of another image.
        game.look.OtherImages() !=
            (o.other_layer == Final || o.finals == 0 ? game.frame - o.shown_after : 0U)) {
        return false;
    }
    for (u32 i = 0; i < static_cast<u32>(Why::Count); ++i) {
        const Why why = static_cast<Why>(i);
        const bool wanted = std::ranges::find(reasons, why) != reasons.end();
        if (game.look.Frames(why) != (wanted ? 3U : 0U)) {
            return false;
        }
    }
    return true;
}
} // namespace EarlyLookTest

// STATIC_CHECK: the compiler plays these frames, so a wrong answer does not even build.
TEST_CASE("OoT early look finds a whole way from the fog to the screen", "[video_core][ocarina]") {
    using namespace EarlyLookTest;
    STATIC_CHECK(Says({}, {}));
    STATIC_CHECK(Says({.shown_after = 1}, {}));
    STATIC_CHECK(Says({.shown_after = 2}, {}));
    // Told, but the way stays whole.
    STATIC_CHECK(Says({.fog_elsewhere = true}, {Why::FogBeside}));
    STATIC_CHECK(Says({.fog_writes_depth = true}, {Why::FogWritesDepth}));
    STATIC_CHECK(Says({.second_camera = true}, {Why::SecondCamera}));
    STATIC_CHECK(Says({.camera_view = true}, {Why::CameraView}));
    STATIC_CHECK(Says({.camera_unread = true}, {Why::CameraUnread}));
    STATIC_CHECK(Says({.opaque = true}, {Why::OpaqueAfterFog}));
    STATIC_CHECK(Says({.depth_draw = true}, {Why::DepthWritten}));
    STATIC_CHECK(Says({.depth_view = 50}, {Why::LateDepthView}));
    STATIC_CHECK(Says({.late_colour = TonedAlias}, {Why::AliasLate}));
    STATIC_CHECK(Says({.final_reads = UpscaledAlias}, {Why::AliasFinal}));
    STATIC_CHECK(Says({.over_tone = true}, {Why::DrawnOver}));
    STATIC_CHECK(Says({.menu_box = true}, {}));
    STATIC_CHECK(Says({.shown_twice = true}, {}));
}

TEST_CASE("OoT early look calls no frame whole that has an open link", "[video_core][ocarina]") {
    using namespace EarlyLookTest;
    using VideoCommon::OcarinaLookOutcome;
    // The final image can have been replaced, or was, after its draw.
    STATIC_CHECK(Says({.menu_covers = true}, {Why::Covered}));
    STATIC_CHECK(Pass{}.covers); // so does a draw whose reach nobody checked (the surface clip's)
    STATIC_CHECK(Says({.final_written = true}, {Why::NotShown}));
    STATIC_CHECK(Says({.shown_after = 9}, {Why::NotShown}));
    // The same on the way to it.
    STATIC_CHECK(Says({.opaque_sheet = true}, {Why::OpaqueAfterFog, Why::Covered}));
    STATIC_CHECK(Says({.cover_tone = true}, {Why::DrawnOver, Why::Covered}));
    // Queued is not done.
    STATIC_CHECK(Says({.outcome = OcarinaLookOutcome::Pending}, {Why::LatePending}));
    // Another image of the memory that did not get the last write; two places.
    STATIC_CHECK(Says({.late_colour = TonedAlias, .alias_old = true},
                      {Why::AliasLate, Why::ContentOther}));
    STATIC_CHECK(Says({.alias_old = true, .final_reads = UpscaledAlias},
                      {Why::AliasFinal, Why::ContentOther}));
    // Another layer of the right image, with the right write: each link, and the handover.
    STATIC_CHECK(Says({.other_layer = Scene}, {Why::ContentOther}));
    STATIC_CHECK(Says({.other_layer = Toned}, {Why::ContentOther}));
    STATIC_CHECK(Says({.other_layer = Upscaled}, {Why::ContentOther}));
    STATIC_CHECK(Says({.other_layer = Final}, {Why::NotShown, Why::ContentOther}));
    STATIC_CHECK(Says({.other_layer = Final, .shown_after = 2}, {Why::NotShown, Why::ContentOther}));
    STATIC_CHECK(Says({.tone_twice = true}, {Why::PlaceUnsure}));
    STATIC_CHECK(Says({.fog_without_depth = true}, {Why::FogNoDepth, Why::LateDepthOther}));
    STATIC_CHECK(Says({.unseen = Depth}, {Why::DepthUnseen}));
    STATIC_CHECK(Says({.depth_generation = 2}, {Why::LateDepthStale}));
    STATIC_CHECK(Says({.late_depth = Other}, {Why::LateDepthOther}));
    STATIC_CHECK(Says({.gone = Scene}, {Why::Lost}));
}

TEST_CASE("OoT early look names every break of the way", "[video_core][ocarina]") {
    using namespace EarlyLookTest;
    STATIC_CHECK(Says({.fogs = 0}, {Why::NoFog}));
    STATIC_CHECK(Says({.fogs = 0, .fog_elsewhere = true}, {Why::FogElsewhere}));
    STATIC_CHECK(Says({.fogs = 2}, {Why::ManyFogs}));
    STATIC_CHECK(Says({.camera_after = true}, {Why::CameraMoved}));
    STATIC_CHECK(Says({.unseen = Scene}, {Why::Changed}));
    STATIC_CHECK(Says({.cleared = Scene}, {Why::Changed}));
    STATIC_CHECK(Says({.tones = 0}, {Why::NoTone, Why::LateOther}));
    STATIC_CHECK(Says({.tones = 2}, {Why::ManyTones, Why::ToneOther}));
    STATIC_CHECK(Says({.tone_other = true}, {Why::ToneOther}));
    STATIC_CHECK(Says({.lates = 0}, {Why::NoLate, Why::FinalOther}));
    STATIC_CHECK(Says({.declined = true}, {Why::NoLate, Why::FinalOther}));
    STATIC_CHECK(Says({.lates = 2}, {Why::ManyLates, Why::LateOther, Why::Changed}));
    STATIC_CHECK(Says({.late_colour = Other}, {Why::LateOther}));
    STATIC_CHECK(Says({.finals = 0}, {Why::NoFinal, Why::NotShown}));
    STATIC_CHECK(Says({.final_reads = Other}, {Why::FinalOther}));
    STATIC_CHECK(Says({.fsr = true}, {Why::NotDlss}));
    STATIC_CHECK(Says({.outcome = VideoCommon::OcarinaLookOutcome::Failed}, {Why::LateFailed}));
}

TEST_CASE("OoT early look tells passes by their programs", "[video_core][ocarina]") {
    using VideoCommon::OcarinaLookRole;
    using VideoCommon::OcarinaLookRoleOf;
    constexpr std::array<u64, 6> final_draw{0, 0x16aff33d999f993fULL, 0, 0, 0, 0x52402d8e8ab55263ULL};
    constexpr std::array<u64, 6> other{};
    STATIC_CHECK(OcarinaLookRoleOf(final_draw, final_draw[5]) == OcarinaLookRole::Final);
    STATIC_CHECK(OcarinaLookRoleOf(other, final_draw[5]) == OcarinaLookRole::None);
    STATIC_CHECK(OcarinaLookRoleOf(other, 0x3ddfb1d7a854c849ULL) == OcarinaLookRole::Fog);
    STATIC_CHECK(OcarinaLookRoleOf(other, 0xbded5ce917183214ULL) == OcarinaLookRole::Tone);
    STATIC_CHECK(OcarinaLookRoleOf(other, 0) == OcarinaLookRole::None);
}

TEST_CASE("OoT early look writes little and only at its moments", "[video_core][ocarina]") {
    using namespace EarlyLookTest;
    const auto has = [](const std::string& text, const char* part) {
        return text.find(part) != std::string::npos;
    };
    const auto game = std::make_unique<Game>();
    std::vector<u64> listed;
    std::vector<std::string> summary;
    const auto play = [&](const Options& options, u32 frames) {
        for (u32 i = 0; i < frames; ++i) {
            const u64 frame = game->frame;
            const auto lines = game->Frame(options);
            if (lines.empty()) {
                continue;
            }
            if (has(lines.front(), "Early look, frames ")) {
                summary = lines;
            } else {
                listed.push_back(frame);
                // The frame, its cameras, passes and the present: the interface is not in it.
                CHECK(lines.size() < 16);
            }
        }
    };
    const Options alias{.late_colour = TonedAlias};
    play(alias, 600);
    CHECK(listed == std::vector<u64>{300, 301, 302});
    REQUIRE(summary.size() == 2);
    CHECK(has(summary[0], "frames 0 to 599, presents 1000 to 1599, present minus frame 1000 to 1000: 0 "
                          "without a scene camera, 600 with exactly one fog on the camera's image. "
                          "Judged: frames 0 to 591, presents 1000 to 1591, 592 with a camera, 592 "
                          "without a break, 592 whole from fog to handover; breaks: none"));
    CHECK(has(summary[1], "open: none. Notes: 592 the late upscale reads another image of the same memory."));
    CHECK(has(summary[1], "600 x another image of the memory written by 0000000000000007 (E5B9G9R9_FLOAT)"));
    CHECK(has(summary[1], "600 x 0000000000000007 at 4:1, 600 x 0000000000000008 at 4:0"));
    CHECK(has(summary[1], "Handed over 600: 600 this frame's final image"));

    // A break not seen before is listed once; a frame after a menu too, once it settled.
    listed.clear();
    play({.fogs = 2}, 10);
    CHECK(listed == std::vector<u64>{600});
    listed.clear();
    play({.camera = false}, 40);
    play(alias, 100);
    CHECK(listed == std::vector<u64>{709});
    play(alias, 450);
    CHECK(has(summary[0], "40 without a scene camera, "));
    CHECK(has(summary[0], "breaks: 10 several fogs on the camera's image"));

    // The end: the frames since the last summary, and how many had no verdict yet.
    play(alias, 20);
    const auto end = game->look.Finish();
    REQUIRE(end.size() == 3);
    CHECK(has(end[0], "frames 1200 to 1219, "));
    CHECK(has(end[0], "Judged: frames 1192 to 1211, "));
    CHECK(has(end[2], "Early look, END after frame 1219: 1220 frames seen, the last 8 not judged"));
}
