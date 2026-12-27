// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/nvn/nvn_compute_chain.h"
#include "video_core/renderer_vulkan/nvn/nvn_movie_network.h"
#include "video_core/upscaler.h"

namespace {

using VideoCore::Upscaler::Backend;
using VideoCore::Upscaler::ComputeChainEntry;
using VideoCore::Upscaler::DlaaRequestStage;
using VideoCore::Upscaler::GameRect;
using VideoCore::Upscaler::Rect;

template <typename T>
std::span<const u8> Bytes(const T& value) {
    return {reinterpret_cast<const u8*>(&value), sizeof(T)};
}

std::vector<u32> TensorSrgbDecodeCode() {
    return {0x0000023c, 0,           0,          0, 0x00000434, 0x292d292d, 0,
            0,          0x00000832, 0x40cc40cc, 0,          0};
}

bool RectEq(const Rect& lhs, const Rect& rhs) {
    return lhs.x == rhs.x && lhs.y == rhs.y && lhs.width == rhs.width &&
           lhs.height == rhs.height;
}

}

TEST_CASE("NVN upscale: rectangle clipping keeps the visible input and output rectangles",
          "[nvn][upscale]") {
    const auto identity = VideoCore::Upscaler::ClipUpscaleRects(
        GameRect{0, 0, 8, 8}, GameRect{0, 0, 16, 16}, 8, 8, 16, 16);
    REQUIRE(identity);
    CHECK(RectEq(identity->input, Rect{0, 0, 8, 8}));
    CHECK(RectEq(identity->output, Rect{0, 0, 16, 16}));
    CHECK_FALSE(identity->clipped);

    const auto inset = VideoCore::Upscaler::ClipUpscaleRects(
        GameRect{4, 2, 4, 4}, GameRect{8, 4, 8, 8}, 8, 8, 16, 16);
    REQUIRE(inset);
    CHECK(RectEq(inset->input, Rect{4, 2, 4, 4}));
    CHECK(RectEq(inset->output, Rect{8, 4, 8, 8}));
    CHECK_FALSE(inset->clipped);

    const auto clipped_input = VideoCore::Upscaler::ClipUpscaleRects(
        GameRect{-2, 0, 8, 8}, GameRect{0, 0, 8, 8}, 8, 8, 8, 8);
    REQUIRE(clipped_input);
    CHECK(RectEq(clipped_input->input, Rect{0, 0, 6, 8}));
    CHECK(RectEq(clipped_input->output, Rect{0, 0, 8, 8}));
    CHECK(clipped_input->clipped);

    const auto clipped_output = VideoCore::Upscaler::ClipUpscaleRects(
        GameRect{0, 0, 8, 8}, GameRect{4, 0, 8, 8}, 8, 8, 8, 8);
    REQUIRE(clipped_output);
    CHECK(RectEq(clipped_output->input, Rect{0, 0, 4, 8}));
    CHECK(RectEq(clipped_output->output, Rect{4, 0, 4, 8}));
    CHECK(clipped_output->clipped);

    CHECK_FALSE(VideoCore::Upscaler::ClipUpscaleRects(GameRect{0, 0, 0, 8},
                                                      GameRect{0, 0, 8, 8}, 8, 8, 8, 8));
    CHECK_FALSE(VideoCore::Upscaler::ClipUpscaleRects(GameRect{0, 0, -1, 8},
                                                      GameRect{0, 0, 8, 8}, 8, 8, 8, 8));
    CHECK_FALSE(VideoCore::Upscaler::ClipUpscaleRects(GameRect{0, 0, 8, 8},
                                                      GameRect{0, 0, 8, 8}, 0, 0, 8, 8));
    CHECK_FALSE(VideoCore::Upscaler::ClipUpscaleRects(
        GameRect{0, 0, std::int64_t{INT32_MAX} + 1, 8}, GameRect{0, 0, 8, 8}, 8, 8, 8, 8));
    CHECK_FALSE(VideoCore::Upscaler::ClipUpscaleRects(GameRect{8, 0, 8, 8},
                                                      GameRect{0, 0, 8, 8}, 8, 8, 8, 8));
}

TEST_CASE("NVN upscale: DLAA request staging and promotion boundary rules", "[nvn][upscale]") {
    using VideoCore::Upscaler::PromoteNearNativeToDlaa;
    using VideoCore::Upscaler::SelectDlaaRequestStage;
    using VideoCore::Upscaler::UpscaleInputFitsOutput;
    CHECK(SelectDlaaRequestStage(1920, 1080, 1920, 1080) == DlaaRequestStage::Dlaa);
    CHECK(SelectDlaaRequestStage(1921, 1080, 1920, 1080) == DlaaRequestStage::DlaaCrop);
    CHECK(SelectDlaaRequestStage(1922, 1082, 1920, 1080) == DlaaRequestStage::DlaaCrop);
    CHECK(SelectDlaaRequestStage(1923, 1080, 1920, 1080) == DlaaRequestStage::Fsr);
    CHECK(SelectDlaaRequestStage(1922, 1083, 1920, 1080) == DlaaRequestStage::Fsr);
    CHECK(SelectDlaaRequestStage(1919, 1080, 1920, 1080) == DlaaRequestStage::Dlss);
    CHECK(SelectDlaaRequestStage(1920, 1079, 1920, 1080) == DlaaRequestStage::Dlss);

    CHECK(PromoteNearNativeToDlaa(Backend::Dlss, 1920, 1080, 1920, 1080) == Backend::Dlaa);
    CHECK(PromoteNearNativeToDlaa(Backend::Dlss, 1922, 1082, 1920, 1080) == Backend::Dlaa);
    CHECK(PromoteNearNativeToDlaa(Backend::Dlss, 1923, 1080, 1920, 1080) == Backend::Dlss);
    CHECK(PromoteNearNativeToDlaa(Backend::Dlss, 1280, 720, 1920, 1080) == Backend::Dlss);
    CHECK(PromoteNearNativeToDlaa(Backend::Fsr, 1920, 1080, 1920, 1080) == Backend::Fsr);
    CHECK(PromoteNearNativeToDlaa(Backend::Bilinear, 1920, 1080, 1920, 1080) ==
          Backend::Bilinear);

    CHECK(UpscaleInputFitsOutput(1900, 1000, 1920, 1080));
    CHECK(UpscaleInputFitsOutput(1922, 1082, 1920, 1080));
    CHECK_FALSE(UpscaleInputFitsOutput(1923, 1080, 1920, 1080));
    CHECK_FALSE(UpscaleInputFitsOutput(1920, 1083, 1920, 1080));
}

TEST_CASE("NVN upscale: NDSR and compute chain rules pick the scene colour", "[nvn][upscale]") {
    const std::array<u32, 3> ndsr{128, 1, 1};
    CHECK(VideoCore::Upscaler::IsNdsrDispatchShape(ndsr, 1, 2, 32));
    CHECK_FALSE(VideoCore::Upscaler::IsNdsrDispatchShape({128, 1, 2}, 1, 2, 32));
    CHECK_FALSE(VideoCore::Upscaler::IsNdsrDispatchShape({64, 1, 1}, 1, 2, 32));
    CHECK_FALSE(VideoCore::Upscaler::IsNdsrDispatchShape(ndsr, 2, 2, 32));
    CHECK_FALSE(VideoCore::Upscaler::IsNdsrDispatchShape(ndsr, 1, 1, 32));
    CHECK_FALSE(VideoCore::Upscaler::IsNdsrDispatchShape(ndsr, 1, 2, 31));

    CHECK(VideoCore::Upscaler::IsUpscaleNetworkDispatch(ndsr, 1, 2, 32, true,
                                                        Rect{0, 0, 854, 480},
                                                        Rect{0, 0, 1920, 1080}));
    CHECK(VideoCore::Upscaler::IsUpscaleNetworkDispatch(ndsr, 1, 2, 32, true,
                                                        Rect{0, 0, 854, 480},
                                                        Rect{0, 0, 854, 480}));
    CHECK_FALSE(VideoCore::Upscaler::IsUpscaleNetworkDispatch(ndsr, 1, 2, 32, false,
                                                             Rect{0, 0, 854, 480},
                                                             Rect{0, 0, 1920, 1080}));
    CHECK_FALSE(VideoCore::Upscaler::IsUpscaleNetworkDispatch(ndsr, 1, 2, 32, true,
                                                             Rect{0, 0, 1920, 1080},
                                                             Rect{0, 0, 854, 480}));
    CHECK_FALSE(VideoCore::Upscaler::IsUpscaleNetworkDispatch(ndsr, 1, 2, 32, true,
                                                             Rect{0, 0, 0, 480},
                                                             Rect{0, 0, 1920, 1080}));

    Rect input{};
    Rect output{};
    CHECK(VideoCore::Upscaler::DecodeNdsrRects(
        std::array<u32, 8>{0, 0, 639, 359, 0, 0, 1279, 719}, input, output, 640, 360, 1280, 720));
    CHECK(RectEq(input, Rect{0, 0, 640, 360}));
    CHECK(RectEq(output, Rect{0, 0, 1280, 720}));
    CHECK(VideoCore::Upscaler::DecodeNdsrRects(
        std::array<u32, 8>{0, 0, 1, 1, 0, 0, 1, 1}, input, output, 640, 360, 1280, 720));
    CHECK_FALSE(VideoCore::Upscaler::DecodeNdsrRects(
        std::array<u32, 8>{0, 0, UINT32_MAX, 359, 0, 0, 1279, 719}, input, output, 640, 360, 1280,
        720));
    CHECK_FALSE(VideoCore::Upscaler::DecodeNdsrRects(
        std::array<u32, 8>{0, 0, 640, 359, 0, 0, 1279, 719}, input, output, 640, 360, 1280, 720));
    CHECK_FALSE(VideoCore::Upscaler::DecodeNdsrRects(std::array<u32, 4>{}, input, output, 640,
                                                     360, 1280, 720));

    const std::array<u32, 4> tensor{0x0000023c, 0, 0, 0};
    CHECK(VideoCore::Upscaler::CodeUsesTensorMath(Bytes(tensor)));
    const std::array<u32, 4> plain{0x0000023d, 0, 0, 0};
    CHECK_FALSE(VideoCore::Upscaler::CodeUsesTensorMath(Bytes(plain)));
    const std::array<u32, 4> short_code{0, 0, 0};
    CHECK_FALSE(VideoCore::Upscaler::CodeUsesTensorMath(Bytes(short_code)));
    const auto decode = TensorSrgbDecodeCode();
    CHECK(VideoCore::Upscaler::CodeDecodesSrgb(
        {reinterpret_cast<const u8*>(decode.data()), decode.size() * sizeof(u32)}));
    const std::array<u32, 4> threshold_only{0x00000434, 0x292d292d, 0, 0};
    CHECK_FALSE(VideoCore::Upscaler::CodeDecodesSrgb(Bytes(threshold_only)));

    CHECK(VideoCore::Upscaler::NetworkTextureSerial(42, 0) == 42);
    CHECK(VideoCore::Upscaler::NetworkTextureSerial(42, 77) == 77);

    ComputeChainEntry producer;
    producer.sampled = {5, 11, 0, 0, 0, 0, 0, 0};
    producer.written = {11, 0, 0, 0};
    ComputeChainEntry prepass;
    prepass.written = {5, 0, 0, 0};
    const auto is_colour = [](u64 serial) { return serial != 99; };
    const std::array<ComputeChainEntry, 1> chain{producer};
    CHECK(VideoCore::Upscaler::FindNetworkColour(chain, 11, is_colour) == 5);
    const std::array<ComputeChainEntry, 2> with_prepass{producer, prepass};
    CHECK(VideoCore::Upscaler::FindNetworkColour(with_prepass, 11, is_colour) == 0);
    CHECK(VideoCore::Upscaler::FindNetworkColour(chain, 12, is_colour) == 12);
    CHECK(VideoCore::Upscaler::FindNetworkColour(chain, 0, is_colour) == 0);
    ComputeChainEntry non_colour;
    non_colour.sampled = {99, 0, 0, 0, 0, 0, 0, 0};
    non_colour.written = {11, 0, 0, 0};
    const std::array<ComputeChainEntry, 1> rejected{non_colour};
    CHECK(VideoCore::Upscaler::FindNetworkColour(rejected, 11, is_colour) == 0);
}

TEST_CASE("NVN upscale: DLSS reads a replaced network's colour as HDR", "[nvn][upscale]") {
    using VideoCore::Upscaler::DescribeDlssColour;
    const auto standard =
        DescribeDlssColour(VideoCore::Upscaler::REPLACEMENT_DLSS_COLOUR, false, false, false);
    CHECK(standard.hdr);
    CHECK(standard.auto_exposure);
    const auto off = DescribeDlssColour(0, false, false, false);
    CHECK_FALSE(off.hdr);
    CHECK_FALSE(off.auto_exposure);
    const auto fixed_exposure = DescribeDlssColour(2, false, false, false);
    CHECK(fixed_exposure.hdr);
    CHECK_FALSE(fixed_exposure.auto_exposure);
    CHECK_FALSE(DescribeDlssColour(0, true, false, true).auto_exposure);
    CHECK(DescribeDlssColour(0, true, false, false).auto_exposure);
}

TEST_CASE("NVN upscale: the compute chain ignores handles left by earlier programs",
          "[nvn][upscale]") {
    using namespace VideoCommon::Nvn;
    constexpr u64 Scene = 5;
    constexpr u64 Packed = 11;
    constexpr u64 Weights = 7;
    std::array<u64, 8> textures{21, 22, 23, Scene, 24, Weights, 25, 26};
    std::array<u64, 8> images{31, Weights, Packed, Scene, 0, 0, 0, 0};
    const auto binding = [](DescriptorKind kind, HandleSource source, u32 slot, bool written) {
        DescriptorBinding result;
        result.kind = kind;
        result.texture.source = source;
        result.texture.slot = slot;
        result.is_written = written;
        return result;
    };
    const auto entry_of = [&](const std::vector<DescriptorBinding>& bindings) {
        return Vulkan::Nvn::ComputeChainEntryOf(
            bindings, [&](const DescriptorBinding& used, u32) {
                return used.kind == DescriptorKind::StorageImage ? images[used.texture.slot]
                                                                 : textures[used.texture.slot];
            });
    };
    const auto pack = entry_of({
        binding(DescriptorKind::CombinedImageSampler, HandleSource::ComputeTexture, 3, false),
        binding(DescriptorKind::CombinedImageSampler, HandleSource::ComputeTexture, 5, false),
        binding(DescriptorKind::StorageImage, HandleSource::ComputeImage, 2, true),
    });
    CHECK(pack.sampled == std::array<u64, 8>{Scene, Weights});
    CHECK(pack.written == std::array<u64, 8>{Packed});
    const auto weights = entry_of({
        binding(DescriptorKind::CombinedImageSampler, HandleSource::ComputeTexture, 4, false),
        binding(DescriptorKind::StorageImage, HandleSource::ComputeImage, 1, true),
        binding(DescriptorKind::StorageImage, HandleSource::ComputeImage, 3, false),
    });
    CHECK(weights.sampled == std::array<u64, 8>{24, Scene});
    CHECK(weights.written == std::array<u64, 8>{Weights});
    images[4] = 41;
    const auto by_memory =
        entry_of({binding(DescriptorKind::StorageImage, HandleSource::Program, 4, true)});
    CHECK(by_memory.written == std::array<u64, 8>{41});
    const std::array<VideoCore::Upscaler::ComputeChainEntry, 2> chain{pack, weights};
    CHECK(VideoCore::Upscaler::FindNetworkColour(chain, Packed, [](u64) { return true; }) == Scene);
}

TEST_CASE("NVN upscale: a movie uses native compute only when every program is ready",
          "[nvn][upscale]") {
    using Vulkan::Nvn::MovieNetwork;
    MovieNetwork movie;
    movie.Begin(1, true);
    movie.Note(2, false);
    CHECK_FALSE(movie.Finish(3, true));
    CHECK_FALSE(movie.Runs(1));
    CHECK_FALSE(movie.Runs(3));

    movie.Begin(1, true);
    movie.Note(2, true);
    REQUIRE(movie.Finish(3, true));
    CHECK(movie.Starts(1));
    CHECK(movie.Runs(2));
    CHECK(movie.Ends(3));
    CHECK_FALSE(movie.Runs(4));

    for (size_t i = 0; i < MovieNetwork::GPU_SAMPLES; ++i) {
        static_cast<void>(movie.NoteGpuTime(i == 0 ? 12'000'000 : MovieNetwork::GPU_BUDGET_NS));
    }
    CHECK(movie.Runs(2));
    for (size_t i = 0; i < MovieNetwork::GPU_SAMPLES; ++i) {
        static_cast<void>(movie.NoteGpuTime(MovieNetwork::GPU_BUDGET_NS + 1));
    }
    CHECK(movie.TooSlow());
    CHECK_FALSE(movie.Runs(2));
}
