// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/hdr.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_vulkan/nvn/nvn_rescale.h"
#include "video_core/renderer_vulkan/nvn/nvn_screenshot.h"
#include "video_core/renderer_vulkan/nvn/nvn_viewport.h"

namespace {

using Vulkan::Nvn::ConvertFramePixel;
using Vulkan::Nvn::ConvertPicture;
using Vulkan::Nvn::FramePixelFormat;
using Vulkan::Nvn::FitPresentRect;
using Vulkan::Nvn::Picture;
using Vulkan::Nvn::PixelRect;
using Vulkan::Nvn::PresentRectOf;
using Vulkan::Nvn::ScreenRect;

std::vector<u8> Bgra(std::initializer_list<std::array<u8, 4>> pixels) {
    std::vector<u8> bytes;
    for (const auto& pixel : pixels) {
        bytes.insert(bytes.end(), pixel.begin(), pixel.end());
    }
    return bytes;
}

Picture Pic(u32 width, u32 height, FramePixelFormat format = FramePixelFormat::Bgra8) {
    Picture picture;
    picture.width = width;
    picture.height = height;
    picture.format = format;
    return picture;
}

}

TEST_CASE("NVN presents flip only lower-left windows", "[nvn][screenshot]") {
    CHECK(Vulkan::Nvn::PresentFlipsY(0));
    CHECK_FALSE(Vulkan::Nvn::PresentFlipsY(1));
}

TEST_CASE("NVN screenshot: present rectangle keeps the aspect ratio and centres", "[nvn][screenshot]") {
    CHECK(FitPresentRect(1280, 720, 1920, 1080) == PixelRect{0, 0, 1920, 1080});
    CHECK(FitPresentRect(1280, 720, 2000, 720) == PixelRect{360, 0, 1280, 720});
    CHECK(FitPresentRect(1280, 720, 1000, 1000) == PixelRect{0, 218, 1000, 563});
    CHECK(FitPresentRect(0, 720, 640, 360) == PixelRect{0, 0, 640, 360});
    CHECK(FitPresentRect(1280, 720, 0, 0) == PixelRect{0, 0, 0, 0});
    const PixelRect sliver = FitPresentRect(10000, 1, 100, 100);
    CHECK(sliver.width == 100);
    CHECK(sliver.height == 1);
    CHECK(sliver.y + sliver.height <= 100);
}

TEST_CASE("NVN present rectangle follows the window layout's screen", "[nvn][screenshot]") {
    const Common::Rectangle<u32> four_three{240, 0, 1680, 1080};
    CHECK(PresentRectOf(four_three, 1920, 1080, 1280, 720, 1920, 1080) ==
          PixelRect{240, 0, 1440, 1080});
    const Common::Rectangle<u32> stretch{0, 0, 1920, 1080};
    CHECK(PresentRectOf(stretch, 1920, 1080, 640, 480, 1920, 1080) ==
          PixelRect{0, 0, 1920, 1080});
    CHECK(PresentRectOf(Common::Rectangle<u32>{100, 50, 2500, 1200}, 1920, 1080, 1280, 720, 1920,
                        1080) == PixelRect{100, 50, 1820, 1030});
    CHECK(PresentRectOf({}, 0, 0, 1280, 720, 1000, 1000) == FitPresentRect(1280, 720, 1000, 1000));
    CHECK(PresentRectOf(four_three, 1280, 720, 1280, 720, 1920, 1080) ==
          FitPresentRect(1280, 720, 1920, 1080));
    CHECK(PresentRectOf(Common::Rectangle<u32>{500, 0, 500, 1080}, 1920, 1080, 1280, 720, 1920,
                        1080) == FitPresentRect(1280, 720, 1920, 1080));
    CHECK(PresentRectOf(Common::Rectangle<u32>{1920, 0, 2000, 1080}, 1920, 1080, 1280, 720, 1920,
                        1080) == FitPresentRect(1280, 720, 1920, 1080));
}

TEST_CASE("CropRectOf is the part of the texture nvnWindowSetCrop shows", "[nvn][screenshot]") {
    using Vulkan::Nvn::CropRectOf;
    CHECK(CropRectOf(0, 0, 2560, 1440, 3840, 2160) == PixelRect{0, 0, 2560, 1440});
    CHECK(CropRectOf(64, 32, 100, 50, 3840, 2160) == PixelRect{64, 32, 100, 50});
    CHECK(CropRectOf(0, 0, 0, 0, 3840, 2160) == PixelRect{0, 0, 3840, 2160});
    CHECK(CropRectOf(0, 0, -5, 10, 3840, 2160) == PixelRect{0, 0, 3840, 2160});
    CHECK(CropRectOf(4000, 0, 100, 100, 3840, 2160) == PixelRect{0, 0, 3840, 2160});
    CHECK(CropRectOf(3800, 2100, 200, 200, 3840, 2160) == PixelRect{3800, 2100, 40, 60});
    CHECK(CropRectOf(-10, -10, 100, 100, 3840, 2160) == PixelRect{0, 0, 90, 90});
}

TEST_CASE("NVN presented crop follows the actual sampled image", "[nvn][screenshot]") {
    using Vulkan::Nvn::NormalizePresentCrop;
    using Vulkan::Nvn::ScalePresentCrop;
    const PixelRect crop{256, 144, 1536, 864};
    const Common::Rectangle<f32> uv{0.1f, 0.1f, 0.7f, 0.7f};
    CHECK(NormalizePresentCrop(crop, 2560, 1440) == uv);
    auto twin_crop = ScalePresentCrop(crop, {2, 0}, 5120, 2880);
    CHECK(twin_crop == PixelRect{512, 288, 3072, 1728});
    CHECK(NormalizePresentCrop(twin_crop, 5120, 2880) == uv);
    CHECK(ScalePresentCrop({1, 1, 2560, 1440}, {1, 1}, 1280, 720) ==
          PixelRect{0, 0, 1280, 720});
    CHECK(ScalePresentCrop({11, 7, 3, 5}, {3, 1}, 3840, 2160) ==
          PixelRect{16, 10, 5, 8});
}

TEST_CASE("NVN screenshot: pixel conversion", "[nvn][screenshot]") {
    u8 out[4];
    const u8 bgra[4] = {1, 2, 3, 4};
    ConvertFramePixel(bgra, FramePixelFormat::Bgra8, Common::Hdr::Encoding::Srgb, 203.0f, out);
    CHECK(std::vector<u8>(out, out + 4) == std::vector<u8>{1, 2, 3, 4});

    ConvertFramePixel(bgra, FramePixelFormat::Rgba8, Common::Hdr::Encoding::Srgb, 203.0f, out);
    CHECK(std::vector<u8>(out, out + 4) == std::vector<u8>{3, 2, 1, 4});

    const u8 half[8] = {0x00, 0x3c, 0x00, 0x38, 0x00, 0xbc, 0x00, 0x00};
    ConvertFramePixel(half, FramePixelFormat::Rgba16F, Common::Hdr::Encoding::Srgb, 203.0f, out);
    CHECK(out[0] == 0);
    CHECK(out[1] == 128);
    CHECK(out[2] == 255);
    CHECK(out[3] == 255);
}

TEST_CASE("NVN screenshot: HDR frames are tone mapped like the frame capture", "[nvn][screenshot]") {
    const u8 half[8] = {0x00, 0x3c, 0x00, 0x34, 0x00, 0x00, 0x00, 0x3c};
    const f32 paper_white = 80.0f;
    u8 out[4];
    ConvertFramePixel(half, FramePixelFormat::Rgba16F, Common::Hdr::Encoding::ScRgbLinear,
                      paper_white, out);
    const Common::Hdr::Rgb expected = Common::Hdr::ToneMapToSdr(
        {1.0f, 0.25f, 0.0f}, Common::Hdr::Encoding::ScRgbLinear, paper_white);
    const auto quantize = [](f32 value) {
        return static_cast<u8>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
    };
    CHECK(out[0] == quantize(expected.b));
    CHECK(out[1] == quantize(expected.g));
    CHECK(out[2] == quantize(expected.r));
    CHECK(out[3] == 255);
    CHECK(out[1] > 64);
}

TEST_CASE("NVN screenshot: the readback draws the picture into the layout's screen rectangle",
          "[nvn][screenshot]") {
    CHECK(ScreenRect({0, 0, 1280, 720}, 1280, 720) == PixelRect{0, 0, 1280, 720});
    CHECK(ScreenRect({160, 0, 1120, 720}, 1280, 720) == PixelRect{160, 0, 960, 720});
    CHECK(ScreenRect({100, 50, 5000, 5000}, 640, 360) == PixelRect{100, 50, 540, 310});
    CHECK(ScreenRect({}, 640, 360) == PixelRect{0, 0, 640, 360});
    CHECK(ScreenRect({700, 0, 800, 360}, 640, 360) == PixelRect{0, 0, 640, 360});
}

TEST_CASE("NVN screenshot: a picture is converted pixel by pixel", "[nvn][screenshot]") {
    const std::vector<u8> pixels = Bgra({{10, 20, 30, 0}, {40, 50, 60, 7}, {70, 80, 90, 0}, {1, 2, 3, 0}});
    std::vector<u8> kept(16, 0x55);
    REQUIRE(ConvertPicture(pixels, Pic(2, 2), false, kept));
    CHECK(kept == pixels);
    std::vector<u8> opaque(16, 0x55);
    REQUIRE(ConvertPicture(pixels, Pic(2, 2), true, opaque));
    CHECK(opaque == Bgra({{10, 20, 30, 255}, {40, 50, 60, 255}, {70, 80, 90, 255}, {1, 2, 3, 255}}));
    std::vector<u8> swapped(4);
    REQUIRE(ConvertPicture(Bgra({{1, 2, 3, 255}}), Pic(1, 1, FramePixelFormat::Rgba8), true, swapped));
    CHECK(swapped == Bgra({{3, 2, 1, 255}}));
}

TEST_CASE("NVN screenshot: HDR pictures are tone mapped with their encoding", "[nvn][screenshot]") {
    const std::vector<u8> half{0x00, 0x3c, 0x00, 0x34, 0x00, 0x00, 0x00, 0x3c,
                               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3c};
    Picture picture = Pic(2, 1, FramePixelFormat::Rgba16F);
    picture.encoding = Common::Hdr::Encoding::ScRgbLinear;
    picture.paper_white_nits = 80.0f;
    std::vector<u8> out(8);
    REQUIRE(ConvertPicture(half, picture, false, out));
    u8 first[4];
    ConvertFramePixel(half.data(), FramePixelFormat::Rgba16F, Common::Hdr::Encoding::ScRgbLinear,
                      80.0f, first);
    CHECK(std::vector<u8>(out.begin(), out.begin() + 4) == std::vector<u8>(first, first + 4));
    CHECK(out[1] > 64);
    CHECK(std::vector<u8>(out.begin() + 4, out.end()) == std::vector<u8>{0, 0, 0, 255});
}

TEST_CASE("NVN screenshot: a picture that does not fit fails and leaves black", "[nvn][screenshot]") {
    const std::vector<u8> pixels(3 * 4, 0xff);
    std::vector<u8> out(2 * 2 * 4, 0x55);
    CHECK_FALSE(ConvertPicture(pixels, Pic(2, 2), true, out));
    CHECK(out == Bgra({{0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}}));

    std::vector<u8> undersized_output(4);
    const std::vector<u8> picture_pixels(2 * 2 * 4, 0x80);
    CHECK_FALSE(ConvertPicture(picture_pixels, Pic(2, 2), true, undersized_output));
    CHECK(undersized_output == Bgra({{0, 0, 0, 255}}));
    CHECK_FALSE(ConvertPicture(picture_pixels, Pic(0, 0), true, out));
}

TEST_CASE("NVN screenshot: a request is claimed by exactly one renderer", "[nvn][screenshot]") {
    VideoCore::RendererSettings settings;
    CHECK_FALSE(settings.ClaimScreenshot());
    settings.screenshot_requested = true;
    CHECK(settings.ClaimScreenshot());
    CHECK_FALSE(settings.ClaimScreenshot());
    settings.ReleaseScreenshotClaim();
    CHECK(settings.screenshot_requested);
    CHECK(settings.ClaimScreenshot());
    settings.FinishScreenshot();
    CHECK_FALSE(settings.screenshot_requested);
    CHECK_FALSE(settings.ClaimScreenshot());
    settings.screenshot_requested = true;
    CHECK(settings.ClaimScreenshot());
}
