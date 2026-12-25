// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// HEADCHI_BC7 in the texture cache: the switches, which pictures stay RGBA8, the sizes, the
// two-channel test on ASTC blocks, the card-time allowance of textures made ahead, the cap of a
// frame and the bookkeeping of the measured card time. No graphics card needed.

#include <array>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "common/settings.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/headchi_bc7.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/textures/astc.h"

namespace {

using namespace VideoCommon::HeadchiBc7;
using Tegra::Texture::ASTC::BlockLumaAlpha;
using Tegra::Texture::ASTC::LumaAlpha;
using VideoCommon::ImageInfo;
using VideoCommon::ImageType;
using VideoCore::Surface::PixelFormat;

ImageInfo Picture(u32 width, u32 height, s32 levels = 1, s32 layers = 1) {
    ImageInfo info{};
    info.format = PixelFormat::ASTC_2D_8X8_UNORM;
    info.type = ImageType::e2D;
    info.size = {width, height, 1};
    info.resources.levels = levels;
    info.resources.layers = layers;
    return info;
}

// One ASTC block of one part, 4x4 weights: block mode 0x13, the endpoint mode in bits 13-16, and
// endpoint bits set so that the block decodes to something other than black. With the tree's
// decoder: mode 4 (luminance+alpha) gives 248, 248, 248, 255 for every texel, mode 8 (RGB) gives
// colour.
std::array<u8, 16> OnePart(u32 endpoint_mode) {
    std::array<u8, 16> block{};
    const u32 low = 0x13U | (endpoint_mode << 13);
    std::memcpy(block.data(), &low, sizeof(low));
    block[2] |= 0xF0;
    block[3] = 0xFF;
    block[4] = 0xFF;
    block[5] = 0x3F;
    return block;
}

// A flat block (LDR void extent): R, G, B, A as 16 bits each, of which a texel gets the high
// byte.
std::array<u8, 16> Flat(u8 r, u8 g, u8 b, u8 a) {
    return {0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x34, r, 0x34, g, 0x34, b, 0x00, a};
}

std::vector<u8> Join(std::initializer_list<std::array<u8, 16>> blocks) {
    std::vector<u8> data;
    for (const auto& block : blocks) {
        data.insert(data.end(), block.begin(), block.end());
    }
    return data;
}

std::vector<u8> Repeat(const std::array<u8, 16>& block, size_t count) {
    std::vector<u8> data;
    for (size_t i = 0; i < count; ++i) {
        data.insert(data.end(), block.begin(), block.end());
    }
    return data;
}

} // Anonymous namespace

TEST_CASE("HEADCHI_BC7 switches", "[video_core][bc7]") {
    REQUIRE(ParseMode(nullptr) == 0);
    REQUIRE(ParseMode("") == 0);
    REQUIRE(ParseMode("0") == 0);
    REQUIRE(ParseMode("1") == 1);
    REQUIRE(ParseMode("2") == 2);
    REQUIRE(ParseMode("3") == 0);
    REQUIRE(ParseMode("10") == 0);
    REQUIRE(ParseMode("on") == 0);

    REQUIRE_FALSE(ParseTwoChannelThrough(nullptr));
    REQUIRE_FALSE(ParseTwoChannelThrough("0"));
    REQUIRE(ParseTwoChannelThrough("1"));
    REQUIRE_FALSE(ParseTwoChannelThrough("11"));

    // Milliseconds; 1.0 unless a number from 0 on is given; 0 is no limit; 16 at most.
    REQUIRE(ParseAheadNs(nullptr) == 1'000'000);
    REQUIRE(ParseAheadNs("") == 1'000'000);
    REQUIRE(ParseAheadNs("x") == 1'000'000);
    REQUIRE(ParseAheadNs("-1") == 1'000'000);
    REQUIRE(ParseAheadNs("1.5ms") == 1'000'000);
    REQUIRE(ParseAheadNs("0") == 0);
    REQUIRE(ParseAheadNs("0.25") == 250'000);
    REQUIRE(ParseAheadNs("2") == 2'000'000);
    REQUIRE(ParseAheadNs("16") == 16'000'000);
    REQUIRE(ParseAheadNs("1000") == 16'000'000);
}

TEST_CASE("HEADCHI_BC7 the list's BC7 entry acts as BC3 unless allowed",
          "[video_core][bc7]") {
    using Settings::AstcRecompression;
    using Settings::EffectiveAstcRecompression;
    for (const bool allowed : {false, true}) {
        REQUIRE(EffectiveAstcRecompression(AstcRecompression::Uncompressed, allowed) ==
                AstcRecompression::Uncompressed);
        REQUIRE(EffectiveAstcRecompression(AstcRecompression::Bc1, allowed) ==
                AstcRecompression::Bc1);
        REQUIRE(EffectiveAstcRecompression(AstcRecompression::Bc3, allowed) ==
                AstcRecompression::Bc3);
    }
    REQUIRE(EffectiveAstcRecompression(AstcRecompression::Bc7, false) ==
            AstcRecompression::Bc3);
    REQUIRE(EffectiveAstcRecompression(AstcRecompression::Bc7, true) == AstcRecompression::Bc7);
    // Stored configurations keep their meaning: the new entry is the last one.
    REQUIRE(static_cast<u32>(AstcRecompression::Uncompressed) == 0);
    REQUIRE(static_cast<u32>(AstcRecompression::Bc1) == 1);
    REQUIRE(static_cast<u32>(AstcRecompression::Bc3) == 2);
    REQUIRE(static_cast<u32>(AstcRecompression::Bc7) == 3);
}

TEST_CASE("HEADCHI_BC7 the setting in effect and the size it gives", "[video_core][bc7]") {
    using Settings::AstcRecompression;
    constexpr auto Format = PixelFormat::ASTC_2D_6X6_UNORM;
    constexpr u64 Decoded = 2048 * 36 * 4; // 32768 bytes are 2048 blocks of 6x6 texels
    // SetAstcRecompressionOverride(nullopt) is what the core calls on load: it takes the
    // permission back too.
    Settings::SetAstcRecompressionOverride(AstcRecompression::Bc7);
    Settings::AllowAstcBc7(false);
    REQUIRE(Settings::GetAstcRecompression() == AstcRecompression::Bc3);
    REQUIRE(VideoCore::Surface::TranscodedAstcSize(32768, Format) == Decoded / 4);
    Settings::AllowAstcBc7(true);
    REQUIRE(Settings::GetAstcRecompression() == AstcRecompression::Bc7);
    REQUIRE(VideoCore::Surface::TranscodedAstcSize(32768, Format) == Decoded / 4);
    // The permission is for the BC7 entry alone.
    Settings::SetAstcRecompressionOverride(AstcRecompression::Bc1);
    Settings::AllowAstcBc7(true);
    REQUIRE(Settings::GetAstcRecompression() == AstcRecompression::Bc1);
    REQUIRE(VideoCore::Surface::TranscodedAstcSize(32768, Format) == Decoded / 8);
    Settings::SetAstcRecompressionOverride(AstcRecompression::Bc3);
    REQUIRE(VideoCore::Surface::TranscodedAstcSize(32768, Format) == Decoded / 4);
    // The next program starts without it.
    Settings::SetAstcRecompressionOverride(AstcRecompression::Bc7);
    Settings::AllowAstcBc7(true);
    Settings::SetAstcRecompressionOverride(std::nullopt);
    Settings::SetAstcRecompressionOverride(AstcRecompression::Bc7);
    REQUIRE(Settings::GetAstcRecompression() == AstcRecompression::Bc3);
    Settings::SetAstcRecompressionOverride(std::nullopt);
}

TEST_CASE("HEADCHI_BC7 which pictures stay RGBA8", "[video_core][bc7]") {
    // Plain 2D pictures and arrays with both sides of 32 texels or more are encoded.
    REQUIRE(KeepByShape(Picture(32, 32)) == Keep::No);
    REQUIRE(KeepByShape(Picture(2048, 2048, 12)) == Keep::No);
    REQUIRE(KeepByShape(Picture(4096, 32, 1)) == Keep::No);
    REQUIRE(KeepByShape(Picture(256, 256, 9, 6)) == Keep::No);
    // The shorter side decides, and only level 0's.
    REQUIRE(KeepByShape(Picture(31, 31)) == Keep::Small);
    REQUIRE(KeepByShape(Picture(31, 4096)) == Keep::Small);
    REQUIRE(KeepByShape(Picture(4096, 31)) == Keep::Small);
    REQUIRE(KeepByShape(Picture(256, 1)) == Keep::Small);
    REQUIRE(KeepByShape(Picture(4, 4)) == Keep::Small);
    REQUIRE(KeepByShape(Picture(32, 32, 6)) == Keep::No); // its small levels go with it
    // Anything but a 2D picture of depth 1.
    ImageInfo volume = Picture(64, 64);
    volume.type = ImageType::e3D;
    volume.size.depth = 16;
    REQUIRE(KeepByShape(volume) == Keep::NotPlain2D);
    volume.size.depth = 1;
    REQUIRE(KeepByShape(volume) == Keep::NotPlain2D);
    ImageInfo line = Picture(64, 1);
    line.type = ImageType::e1D;
    REQUIRE(KeepByShape(line) == Keep::NotPlain2D);
    ImageInfo deep = Picture(64, 64);
    deep.size.depth = 2;
    REQUIRE(KeepByShape(deep) == Keep::NotPlain2D);

    // The data's flag counts where the shape lets the picture through, and the shape comes first.
    ImageInfo two_channel = Picture(512, 512, 10);
    REQUIRE(KeepOf(two_channel) == Keep::No);
    two_channel.astc_rgba8 = true;
    REQUIRE(KeepOf(two_channel) == Keep::TwoChannel);
    ImageInfo small = Picture(16, 16);
    small.astc_rgba8 = true;
    REQUIRE(KeepOf(small) == Keep::Small);
    // The opaque flag of BC1/BC3 has no say.
    ImageInfo opaque = Picture(512, 512);
    opaque.astc_opaque = true;
    REQUIRE(KeepOf(opaque) == Keep::No);
}

TEST_CASE("HEADCHI_BC7 sizes", "[video_core][bc7]") {
    // One level: 16 bytes a 4x4 block, a quarter of RGBA8.
    REQUIRE(Blocks(Picture(64, 64)) == 256);
    REQUIRE(Bc7Bytes(Picture(64, 64)) == 4096);
    REQUIRE(Rgba8Bytes(Picture(64, 64)) == 16384);
    // Partial blocks count whole.
    REQUIRE(Blocks(Picture(61, 35)) == 16 * 9);
    REQUIRE(Blocks(Picture(33, 33)) == 81);
    // Every level down to 1x1: 64, 32, 16, 8, 4, 2, 1.
    REQUIRE(Blocks(Picture(64, 64, 7)) == 256 + 64 + 16 + 4 + 1 + 1 + 1);
    REQUIRE(Rgba8Bytes(Picture(64, 64, 7)) == 4 * (4096 + 1024 + 256 + 64 + 16 + 4 + 1));
    // A side that reaches 1 stays 1.
    REQUIRE(Blocks(Picture(256, 32, 9)) == 64 * 8 + 32 * 4 + 16 * 2 + 8 * 1 + 4 + 2 + 1 + 1 + 1);
    // Layers.
    REQUIRE(Blocks(Picture(128, 128, 1, 6)) == 6 * 1024);
    REQUIRE(Bc7Bytes(Picture(128, 128, 8, 6)) == 6 * 16 * (1024 + 256 + 64 + 16 + 4 + 1 + 1 + 1));
    // The same numbers the copy list of the upload gives level by level (BC3's).
    const ImageInfo info = Picture(341, 170, 9, 3);
    u64 bytes = 0;
    for (u32 level = 0; level < 9; ++level) {
        const u32 width = (std::max)(341U >> level, 1U);
        const u32 height = (std::max)(170U >> level, 1U);
        bytes += u64{(width + 3) / 4} * ((height + 3) / 4) * 3 * 16;
    }
    REQUIRE(Bc7Bytes(info) == bytes);

    // ASTC data decoded: 16 bytes hold one block of the format's size, 4 bytes a texel.
    REQUIRE(VideoCore::Surface::DecodedAstcSize(16, PixelFormat::ASTC_2D_4X4_UNORM) == 64);
    REQUIRE(VideoCore::Surface::DecodedAstcSize(32768, PixelFormat::ASTC_2D_6X6_UNORM) ==
            2048 * 36 * 4);
    REQUIRE(VideoCore::Surface::DecodedAstcSize(32768, PixelFormat::ASTC_2D_8X8_SRGB) ==
            2048 * 64 * 4);
}

TEST_CASE("HEADCHI_BC7 two-channel data: one block", "[video_core][bc7]") {
    // Luminance and alpha.
    REQUIRE(BlockLumaAlpha(OnePart(4)) == LumaAlpha::Both);
    REQUIRE(BlockLumaAlpha(OnePart(5)) == LumaAlpha::Both);
    // Luminance alone says nothing.
    REQUIRE(BlockLumaAlpha(OnePart(0)) == LumaAlpha::Luma);
    REQUIRE(BlockLumaAlpha(OnePart(1)) == LumaAlpha::Luma);
    // HDR luminance, RGB, RGBA and their HDR kinds.
    for (const u32 mode : {2U, 3U, 6U, 7U, 8U, 9U, 10U, 11U, 12U, 13U, 14U, 15U}) {
        REQUIRE(BlockLumaAlpha(OnePart(mode)) == LumaAlpha::Neither);
    }
    // Flat blocks: grey with alpha, grey without, colour. A texel gets the high bytes.
    REQUIRE(BlockLumaAlpha(Flat(0x12, 0x12, 0x12, 0x80)) == LumaAlpha::Both);
    REQUIRE(BlockLumaAlpha(Flat(0x12, 0x12, 0x12, 0xFF)) == LumaAlpha::Luma);
    REQUIRE(BlockLumaAlpha(Flat(0x12, 0x13, 0x12, 0x80)) == LumaAlpha::Neither);
    REQUIRE(BlockLumaAlpha(Flat(0x12, 0x12, 0x13, 0xFF)) == LumaAlpha::Neither);
    // All zero bytes (memory nobody wrote) is no valid block: nothing is said.
    REQUIRE(BlockLumaAlpha(std::array<u8, 16>{}) == LumaAlpha::Luma);

    // Two weight planes. Luminance+alpha endpoints with the second plane on blue: the tree's
    // decoder gives 199, 199, 175, 113 for the first texel, so this is colour.
    REQUIRE(BlockLumaAlpha(std::array<u8, 16>{0x5E, 0x85, 0x8E, 0x2F, 0xE3, 0x22, 0xAB, 0xD4, 0x97,
                                              0x79, 0x7E, 0x4A, 0xD3, 0x2B, 0x1B, 0x6E}) ==
            LumaAlpha::Neither);
    // The second plane on alpha, which is how a two-channel picture is usually stored: the
    // decoder gives 98, 98, 98, 225.
    REQUIRE(BlockLumaAlpha(std::array<u8, 16>{0x8E, 0x85, 0xD8, 0x9C, 0x8C, 0xC3, 0xEF, 0x08, 0x2E,
                                              0x14, 0x14, 0x4D, 0xDE, 0x03, 0xBC, 0xB1}) ==
            LumaAlpha::Both);
    // Two parts, each luminance+alpha (219, 219, 219, 111), and two parts of which one holds
    // colour (221, 193, 193, 193).
    REQUIRE(BlockLumaAlpha(std::array<u8, 16>{0x5E, 0xAB, 0x5D, 0xC8, 0xBF, 0x40, 0x0C, 0x18, 0x2D,
                                              0x5A, 0x06, 0xC1, 0xD9, 0xA2, 0x48, 0x35}) ==
            LumaAlpha::Both);
    REQUIRE(BlockLumaAlpha(std::array<u8, 16>{0xCF, 0x0D, 0x75, 0x88, 0x0F, 0x7E, 0xDB, 0x61, 0xD8,
                                              0xF9, 0x28, 0x69, 0x54, 0xFE, 0x21, 0x51}) ==
            LumaAlpha::Neither);
}

TEST_CASE("HEADCHI_BC7 two-channel data: a picture", "[video_core][bc7]") {
    // Luminance and alpha in every block.
    REQUIRE(DataLooksTwoChannel(Repeat(OnePart(4), 64), TwoChannelSamples));
    // Luminance-only blocks among them still fit (alpha is 255 there).
    REQUIRE(DataLooksTwoChannel(Join({OnePart(0), OnePart(4), OnePart(0), Flat(9, 9, 9, 255)}),
                                TwoChannelSamples));
    // Luminance alone is a grey opaque picture, not two-channel data.
    REQUIRE_FALSE(DataLooksTwoChannel(Repeat(OnePart(0), 64), TwoChannelSamples));
    // One colour block is enough, wherever it stands, when every block is read.
    REQUIRE_FALSE(DataLooksTwoChannel(Repeat(OnePart(8), 64), TwoChannelSamples));
    for (const size_t at : {size_t{0}, size_t{17}, size_t{63}}) {
        std::vector<u8> data = Repeat(OnePart(4), 64);
        const auto colour = OnePart(8);
        std::memcpy(data.data() + at * 16, colour.data(), 16);
        REQUIRE_FALSE(DataLooksTwoChannel(data, TwoChannelSamples));
    }
    // Nothing to read.
    REQUIRE_FALSE(DataLooksTwoChannel({}, TwoChannelSamples));
    REQUIRE_FALSE(DataLooksTwoChannel(Repeat(OnePart(4), 64), 0));
    REQUIRE_FALSE(DataLooksTwoChannel(Repeat(std::array<u8, 16>{}, 64), TwoChannelSamples));

    // A large picture is sampled: 1024 blocks with 256 samples reads every fourth block. A
    // colour block that is read settles it; one that is not read does not, and the picture then
    // stays RGBA8, which is the safe side.
    std::vector<u8> large = Repeat(OnePart(4), 1024);
    const auto colour = OnePart(8);
    std::memcpy(large.data() + 8 * 16, colour.data(), 16);
    REQUIRE_FALSE(DataLooksTwoChannel(large, 256));
    large = Repeat(OnePart(4), 1024);
    std::memcpy(large.data() + 9 * 16, colour.data(), 16);
    REQUIRE(DataLooksTwoChannel(large, 256));
    // The number of blocks read is bounded.
    u32 reads = 0;
    const std::vector<u8> huge = Repeat(OnePart(4), 100'000);
    REQUIRE(LooksTwoChannel(huge.size(), TwoChannelSamples,
                            [&](size_t offset, std::array<u8, 16>& block) {
                                ++reads;
                                std::memcpy(block.data(), huge.data() + offset, 16);
                            }));
    REQUIRE(reads <= TwoChannelSamples + 1);
    // A colour texture is settled by its first block.
    reads = 0;
    const std::vector<u8> colours = Repeat(OnePart(8), 100'000);
    REQUIRE_FALSE(LooksTwoChannel(colours.size(), TwoChannelSamples,
                                  [&](size_t offset, std::array<u8, 16>& block) {
                                      ++reads;
                                      std::memcpy(block.data(), colours.data() + offset, 16);
                                  }));
    REQUIRE(reads == 1);
}

TEST_CASE("HEADCHI_BC7_AHEAD_MS: the allowance of textures made ahead", "[video_core][bc7]") {
    // 1 ms a frame at the assumed 5 ns a block: 200,000 blocks.
    AheadBudget budget{1'000'000};
    REQUIRE(budget.Limited());
    REQUIRE(budget.PsPerBlock() == BlockPrice::StartPs);
    REQUIRE(budget.BlocksAFrame() == 200'000);
    REQUIRE_FALSE(budget.Spent());

    // A picture may start while anything is left, even if it is larger than what is left.
    budget.Charge(150'000);
    REQUIRE_FALSE(budget.Spent());
    budget.Charge(150'000);
    REQUIRE(budget.Spent());
    REQUIRE(budget.BalanceNs() == -500'000);
    // The next frame pays the debt first.
    budget.NextFrame();
    REQUIRE_FALSE(budget.Spent());
    REQUIRE(budget.BalanceNs() == 500'000);
    budget.NextFrame();
    // Unused allowance is not saved up.
    REQUIRE(budget.BalanceNs() == 1'000'000);
    budget.NextFrame();
    budget.NextFrame();
    REQUIRE(budget.BalanceNs() == 1'000'000);

    // Over many frames the blocks let through are what the allowance buys: a 100,000-block
    // picture is taken whenever the balance is above 0.
    u64 made = 0;
    for (int frame = 0; frame < 1000; ++frame) {
        while (!budget.Spent()) {
            budget.Charge(100'000);
            made += 100'000;
        }
        budget.NextFrame();
    }
    REQUIRE(made >= 1000 * 200'000 - 200'000);
    REQUIRE(made <= 1000 * 200'000 + 200'000);

    // A long frame of textures draws waited for (they are charged, never held back) holds the
    // ones made ahead back, but for MaxDebtFrames at most.
    AheadBudget hitch{1'000'000};
    hitch.Charge(10'000'000); // 50 ms at 5 ns a block
    REQUIRE(hitch.Spent());
    int frames = 0;
    while (hitch.Spent()) {
        hitch.NextFrame();
        ++frames;
    }
    REQUIRE(frames == 50);
    hitch.Charge(1'000'000'000);
    frames = 0;
    while (hitch.Spent()) {
        hitch.NextFrame();
        ++frames;
    }
    REQUIRE(frames == AheadBudget::MaxDebtFrames + 1);

    // 0 is no limit.
    AheadBudget none{0};
    REQUIRE_FALSE(none.Limited());
    none.Charge(1'000'000'000);
    REQUIRE_FALSE(none.Spent());
    REQUIRE_FALSE(none.HoldBack());
    REQUIRE(none.BlocksAFrame() == 0);
}

TEST_CASE("HEADCHI_BC7_AHEAD_MS: the cost of a block is the measured one", "[video_core][bc7]") {
    // A slow card: 100 ns a block, 10,000 blocks a frame.
    AheadBudget slow{1'000'000};
    for (u64 frame = 1; frame <= BlockPrice::Votes; ++frame) {
        slow.Price().Add(frame, 100'000'000, 1'000'000);
    }
    slow.Price().FramesDoneBefore(BlockPrice::Votes + 1);
    REQUIRE(slow.PsPerBlock() == 100'000);
    REQUIRE(slow.BlocksAFrame() == 10'000);
    slow.Charge(10'000);
    REQUIRE(slow.Spent());

    // Frames that held a texture back are counted once each.
    AheadBudget held{1'000'000};
    REQUIRE_FALSE(held.HoldBack());
    held.Charge(500'000);
    REQUIRE(held.HoldBack());
    REQUIRE(held.HoldBack());
    held.NextFrame();
    REQUIRE(held.HoldBack());
    held.NextFrame();
    held.NextFrame();
    REQUIRE_FALSE(held.HoldBack());
    REQUIRE(held.TakeHeldBackFrames() == 2);
    REQUIRE(held.TakeHeldBackFrames() == 0);
}

TEST_CASE("HEADCHI_BC7 price: one bad frame does not move it", "[video_core][bc7]") {
    // The launch of 25 December, 06:29. Eight frames before the load at 4.03 ns a block, then the
    // loading frame, whose first 26 encodes took 36.18.
    BlockPrice price;
    REQUIRE(price.PsPerBlock() == BlockPrice::StartPs);
    u64 frame = 100;
    for (int i = 0; i < 8; ++i) {
        price.Add(++frame, 226'688, 56'250);
    }
    ++frame;
    for (int i = 0; i < 26; ++i) {
        price.Add(frame, 65'849'000 / 26, 70'000);
    }
    // Not before the frame is whole.
    price.FramesDoneBefore(frame);
    REQUIRE(price.HighestPs() == BlockPrice::StartPs);
    price.FramesDoneBefore(frame + 1);
    REQUIRE(price.HighestPs() == 36'180);
    REQUIRE(price.MiddlePs() == 4'030);
    REQUIRE(price.PsPerBlock() == BlockPrice::StartPs);
    PriceCounts counts = price.Take();
    REQUIRE(counts.frames == 9);
    REQUIRE(counts.dearest_ps == 36'180);
    REQUIRE_FALSE(price.Take().Any());
    // The mean of the blocks was 29.77, so that the cap of 2 ms took a picture of 70,000 blocks
    // for one that is over it alone.
    FrameCap cap{2'000'000};
    REQUIRE(cap.MakeRaw(70'000, 29'770, Beside::Free, false, true));
    REQUIRE_FALSE(cap.MakeRaw(70'000, price.PsPerBlock(), Beside::Free, false, true));
    // The frames after it: the bad one stays one vote of nine until it drops out.
    price.Add(++frame, 15'172'000, 3'760'000);
    for (int i = 0; i < 7; ++i) {
        price.Add(++frame, 316'500, 107'000);
        REQUIRE(price.PsPerBlock() == BlockPrice::StartPs);
        REQUIRE(price.HighestPs() == 36'180);
    }
    price.Add(++frame, 316'500, 107'000);
    price.FramesDoneBefore(frame + 1);
    REQUIRE(price.HighestPs() == 4'035);

    // Also as the very first frame, and four of them.
    BlockPrice first;
    for (frame = 1; frame <= 4; ++frame) {
        first.Add(frame, 65'849'000, 1'820'000);
        first.FramesDoneBefore(frame + 1);
        REQUIRE(first.PsPerBlock() == BlockPrice::StartPs);
    }
}

TEST_CASE("HEADCHI_BC7 price: a slow card has its own", "[video_core][bc7]") {
    // 36 ns a block in every frame. Five frames, and the cap of 2 ms holds: 55,555 blocks.
    BlockPrice price;
    FrameCap cap{2'000'000};
    for (u64 frame = 1; frame <= 5; ++frame) {
        REQUIRE(price.PsPerBlock() == BlockPrice::StartPs);
        price.Add(frame, 36 * 60'000, 60'000);
        price.FramesDoneBefore(frame + 1);
    }
    REQUIRE(price.PsPerBlock() == 36'000);
    REQUIRE_FALSE(cap.MakeRaw(55'000, price.PsPerBlock(), Beside::Free, false, true));
    REQUIRE(cap.MakeRaw(56'000, price.PsPerBlock(), Beside::Free, false, true));
    // Frames as dear as on a fast card, up to four of the last nine, do not take it away.
    for (u64 frame = 6; frame <= 9; ++frame) {
        price.Add(frame, 36 * 60'000, 60'000);
    }
    for (u64 frame = 10; frame <= 13; ++frame) {
        price.Add(frame, 4 * 60'000, 60'000);
        price.FramesDoneBefore(frame + 1);
        REQUIRE(price.PsPerBlock() == 36'000);
    }
    // The fifth does, down to the least price.
    price.Add(14, 4 * 60'000, 60'000);
    price.FramesDoneBefore(15);
    REQUIRE(price.MiddlePs() == 4'000);
    REQUIRE(price.PsPerBlock() == BlockPrice::StartPs);
}

TEST_CASE("HEADCHI_BC7 price: frames that say nothing are left out", "[video_core][bc7]") {
    BlockPrice price;
    u64 frame = 0;
    for (int i = 0; i < 100; ++i) {
        price.Add(++frame, 100'000, 1'000'000);                     // one colour: 0.1 ns
        price.Add(++frame, 36 * 16'383, BlockPrice::FewBlocks - 1); // few blocks
        price.Add(++frame, 5, 0);                                   // none
    }
    price.FramesDoneBefore(frame + 1);
    REQUIRE(price.PsPerBlock() == BlockPrice::StartPs);
    REQUIRE(price.LowestPs() == BlockPrice::StartPs);
    REQUIRE(price.HighestPs() == BlockPrice::StartPs);
    PriceCounts counts = price.Take();
    REQUIRE(counts.frames == 0);
    REQUIRE(counts.flat == 100);
    REQUIRE(counts.few == 100);
    // The encodes of a frame count together: two halves are enough blocks.
    price.Add(++frame, 32'768, 8'192);
    price.Add(frame, 32'768, 8'192);
    price.FramesDoneBefore(frame + 1);
    REQUIRE(price.LowestPs() == 4'000);
    REQUIRE(price.Take().frames == 1);
    // A card that reports no time at all, or nonsense: never 0, and nothing overflows.
    AheadBudget budget{1'000'000};
    budget.Price().Add(1, 0, 1'000'000);
    budget.Price().FramesDoneBefore(2);
    REQUIRE(budget.PsPerBlock() == BlockPrice::StartPs);
    for (frame = 2; frame <= 10; ++frame) {
        budget.Price().Add(frame, ~u64{0}, 20'000);
    }
    budget.Price().FramesDoneBefore(11);
    REQUIRE(budget.PsPerBlock() == BlockPrice::MaxPs);
    budget.Charge(~u64{0});
    REQUIRE(budget.BalanceNs() == -AheadBudget::MaxDebtFrames * 1'000'000);
    REQUIRE(FrameCap::CostNs(~u64{0}, budget.PsPerBlock()) == (u64{1} << 63) / 1000);
}

TEST_CASE("HEADCHI_BC7 card time by frame", "[video_core][bc7]") {
    CardTime time;
    // Frame 10: two pictures. Frame 11: one. Frame 14: one, still open.
    time.Add(10, 300'000, 100'000);
    time.Add(10, 200'000, 50'000);
    time.Add(11, 2'000'000, 400'000);
    time.Add(14, 100'000, 10'000);
    REQUIRE(time.frames == 2);
    REQUIRE(time.total_ns == 2'500'000);
    REQUIRE(time.longest_ns == 2'000'000);
    REQUIRE(time.blocks == 550'000);
    REQUIRE(time.encodes == 3);
    REQUIRE(time.MsAFrame() == 1.25);
    // ns a block is ms per million blocks.
    REQUIRE(time.MsPerMillionBlocks() == 2'500'000.0 / 550'000.0);

    // The open frame is not in the window taken, and stays.
    CardTime window = time.Take();
    REQUIRE(window.frames == 2);
    REQUIRE(window.longest_ns == 2'000'000);
    REQUIRE(time.frames == 0);
    REQUIRE(time.open_encodes == 1);
    // Frame 14 is whole once every encode recorded before frame 15 has come back.
    time.FramesDoneBefore(14);
    REQUIRE(time.frames == 0);
    time.FramesDoneBefore(15);
    REQUIRE(time.frames == 1);
    REQUIRE(time.longest_ns == 100'000);
    window = time.Take();
    REQUIRE(window.MsAFrame() == 0.1);
    REQUIRE(window.MsPerMillionBlocks() == 10.0);
    // Nothing: no division by 0.
    window = time.Take();
    REQUIRE(window.frames == 0);
    REQUIRE(window.MsAFrame() == 0.0);
    REQUIRE(window.MsPerMillionBlocks() == 0.0);
}

TEST_CASE("HEADCHI_BC7 timestamps on their way back", "[video_core][bc7]") {
    using Queue = TimedQueue<4>;
    using Read = Queue::Read;
    // The card: ticks up to `done` are free; `missing` says which slots have no stamps yet.
    u64 done = 0;
    std::array<bool, 4> missing{};
    bool broken = false;
    u32 reads = 0;
    const auto is_free = [&](u64 tick) { return tick <= done; };
    const auto read_pair = [&](u32 slot, u64& ns) {
        ++reads;
        if (broken) {
            return Read::Failed;
        }
        if (missing[slot]) {
            return Read::NotYet;
        }
        ns = 100 + slot;
        return Read::Ready;
    };
    Queue queue;
    TimedEncode out{};
    REQUIRE_FALSE(queue.Any());
    REQUIRE_FALSE(queue.Poll(out, is_free, read_pair));

    // An encode given up before its second stamp takes no slot.
    REQUIRE(queue.Open(1, 10) == 0);
    REQUIRE_FALSE(queue.Any());

    for (u64 i = 0; i < 4; ++i) {
        REQUIRE_FALSE(queue.Full());
        REQUIRE(queue.Open(5 + i, 1000 * (i + 1)) == i);
        REQUIRE(queue.NextSlot() == i);
        queue.Close(i + 1);
    }
    REQUIRE(queue.Full());
    // Nothing is read before the card is done.
    REQUIRE_FALSE(queue.Poll(out, is_free, read_pair));
    REQUIRE(reads == 0);
    done = 1;
    REQUIRE(queue.Poll(out, is_free, read_pair));
    REQUIRE(out.frame == 5);
    REQUIRE(out.ns == 100);
    REQUIRE(out.blocks == 1000);
    REQUIRE_FALSE(queue.Full());
    REQUIRE_FALSE(queue.Poll(out, is_free, read_pair));
    REQUIRE(reads == 1);

    // Finished, but the stamps are late: looked at again, and nothing is lost if they arrive.
    done = 4;
    missing[1] = true;
    for (u32 i = 0; i < Queue::MaxMisses; ++i) {
        REQUIRE_FALSE(queue.Poll(out, is_free, read_pair));
    }
    REQUIRE(queue.TakeLost() == 0);
    missing[1] = false;
    REQUIRE(queue.Poll(out, is_free, read_pair));
    REQUIRE(out.frame == 6);

    // They never arrive: given up after the same number of polls, and the ones behind are read.
    missing[2] = true;
    for (u32 i = 0; i < Queue::MaxMisses; ++i) {
        REQUIRE_FALSE(queue.Poll(out, is_free, read_pair));
    }
    REQUIRE(queue.Poll(out, is_free, read_pair));
    REQUIRE(out.frame == 8);
    REQUIRE(out.blocks == 4000);
    REQUIRE(queue.TakeLost() == 1);
    REQUIRE(queue.TakeLost() == 0);
    REQUIRE_FALSE(queue.Any());

    // All slots taken by pairs that never arrive: every one comes back, each counted once.
    missing.fill(true);
    for (u64 i = 0; i < 4; ++i) {
        static_cast<void>(queue.Open(20 + i, 1));
        queue.Close(4);
    }
    REQUIRE(queue.Full());
    for (u32 i = 0; i <= Queue::MaxMisses; ++i) {
        REQUIRE_FALSE(queue.Poll(out, is_free, read_pair));
    }
    REQUIRE_FALSE(queue.Any());
    REQUIRE(queue.TakeLost() == 4);
    REQUIRE_FALSE(queue.HasFailed());

    // The query fails: every pair on its way counts as lost, the unfinished ones too, and nothing
    // is read any more.
    missing.fill(false);
    broken = true;
    for (u64 i = 0; i < 3; ++i) {
        static_cast<void>(queue.Open(30 + i, 1));
        queue.Close(4 + i);
    }
    reads = 0;
    REQUIRE_FALSE(queue.Poll(out, is_free, read_pair));
    REQUIRE(queue.HasFailed());
    REQUIRE_FALSE(queue.Any());
    REQUIRE(queue.TakeLost() == 3);
    REQUIRE_FALSE(queue.Poll(out, is_free, read_pair));
    REQUIRE(reads == 1);
}

TEST_CASE("HEADCHI_BC7 an upload in batches counts once", "[video_core][bc7]") {
    Counts counts;
    counts.Encoded(1000, true); // the first batch of the picture's first upload
    counts.EncodedMore(1000);
    counts.EncodedMore(400);
    REQUIRE(counts.encodes == 1);
    REQUIRE(counts.again == 0);
    REQUIRE(counts.encoded_blocks == 2400);
}

TEST_CASE("HEADCHI_BC7 the 10-second counts", "[video_core][bc7]") {
    Counts counts;
    REQUIRE_FALSE(counts.Any());
    counts.Made(Picture(1024, 1024), Keep::No);
    counts.Made(Picture(64, 64), Keep::No);
    counts.Made(Picture(16, 256), Keep::Small);
    counts.Made(Picture(512, 512), Keep::TwoChannel);
    counts.Made(Picture(512, 512), Keep::TwoChannel);
    REQUIRE(counts.Any());
    REQUIRE(counts.pictures == 2);
    REQUIRE(counts.bc7_bytes == 1024 * 1024 + 64 * 64);
    REQUIRE(counts.rgba8_bytes == 4 * (1024 * 1024 + 64 * 64));
    REQUIRE(counts.kept[static_cast<size_t>(Keep::Small)].pictures == 1);
    REQUIRE(counts.kept[static_cast<size_t>(Keep::Small)].bytes == 16 * 256 * 4);
    REQUIRE(counts.kept[static_cast<size_t>(Keep::TwoChannel)].pictures == 2);
    REQUIRE(counts.kept[static_cast<size_t>(Keep::TwoChannel)].bytes == 2 * 512 * 512 * 4);
    REQUIRE(counts.KeptBytes() == 16 * 256 * 4 + 2 * 512 * 512 * 4);

    counts.Encoded(65536, true);
    counts.Encoded(65536, false);
    counts.Encoded(256, true);
    REQUIRE(counts.encodes == 3);
    REQUIRE(counts.again == 1);
    REQUIRE(counts.encoded_blocks == 2 * 65536 + 256);

    Counts total;
    total.Add(counts);
    total.Add(counts);
    REQUIRE(total.pictures == 4);
    REQUIRE(total.rgba8_bytes == 2 * counts.rgba8_bytes);
    REQUIRE(total.KeptBytes() == 2 * counts.KeptBytes());
    REQUIRE(total.again == 2);
}

TEST_CASE("HEADCHI_BC7_FRAME_MS: the switch and the picture's flag", "[video_core][bc7]") {
    // Milliseconds; no cap unless a number above 0 is given; 1000 at most.
    REQUIRE(ParseFrameNs(nullptr) == 0);
    REQUIRE(ParseFrameNs("") == 0);
    REQUIRE(ParseFrameNs("0") == 0);
    REQUIRE(ParseFrameNs("x") == 0);
    REQUIRE(ParseFrameNs("-2") == 0);
    REQUIRE(ParseFrameNs("nan") == 0);
    REQUIRE(ParseFrameNs("2ms") == 0);
    REQUIRE(ParseFrameNs("2") == 2'000'000);
    REQUIRE(ParseFrameNs("0.5") == 500'000);
    REQUIRE(ParseFrameNs("1000") == 1'000'000'000);
    REQUIRE(ParseFrameNs("1e30") == 1'000'000'000);

    // RGBA8 by the flag two-channel data has, but told from it.
    ImageInfo info = Picture(512, 512, 10);
    REQUIRE_FALSE(info.astc_rgba8_cap);
    MarkCapped(info);
    REQUIRE(info.astc_rgba8);
    REQUIRE(KeepOf(info) == Keep::Capped);
    // The shape comes first, and the reason alone does nothing.
    ImageInfo small = Picture(16, 16);
    MarkCapped(small);
    REQUIRE(KeepOf(small) == Keep::Small);
    ImageInfo reason = Picture(512, 512);
    reason.astc_rgba8_cap = true;
    REQUIRE(KeepOf(reason) == Keep::No);

    Counts counts;
    counts.Made(info, KeepOf(info));
    REQUIRE(counts.Any());
    REQUIRE(counts.pictures == 0);
    REQUIRE(counts.kept[static_cast<size_t>(Keep::Capped)].pictures == 1);
    REQUIRE(counts.kept[static_cast<size_t>(Keep::Capped)].bytes == Rgba8Bytes(info));
    REQUIRE(counts.kept[static_cast<size_t>(Keep::TwoChannel)].pictures == 0);
}

TEST_CASE("HEADCHI_BC7_FRAME_MS: 0 is no cap", "[video_core][bc7]") {
    FrameCap cap{0};
    REQUIRE_FALSE(cap.Limited());
    for (const Beside beside : {Beside::Free, Beside::Bc7, Beside::Capped}) {
        REQUIRE_FALSE(cap.MakeRaw(1'000'000'000, 5'000, beside, false, true));
    }
    cap.Charge(1'000'000'000, 5'000);
    REQUIRE(cap.SpentNs() == 0);
    REQUIRE_FALSE(cap.HoldAhead(1'000'000, 5'000, false));
    REQUIRE_FALSE(cap.Take().Any());
}

TEST_CASE("HEADCHI_BC7_FRAME_MS: over the cap a new picture is RGBA8", "[video_core][bc7]") {
    // 2 ms at 5 ns a block: 400,000 blocks a frame.
    constexpr u64 Price = 5'000;
    FrameCap cap{2'000'000};
    REQUIRE(FrameCap::CostNs(400'000, Price) == 2'000'000);
    const auto raw = [&](u64 blocks) {
        const bool made_raw = cap.MakeRaw(blocks, Price, Beside::Free, false, true);
        if (!made_raw) {
            cap.Charge(blocks, Price);
        }
        return made_raw;
    };
    REQUIRE_FALSE(raw(300'000));
    REQUIRE(raw(100'001));       // would go over
    REQUIRE_FALSE(raw(100'000)); // a smaller one still fits, exactly
    REQUIRE(cap.SpentNs() == cap.LimitNs());
    REQUIRE(raw(1));
    // The next frame has the whole cap again, and no debt or savings.
    cap.NextFrame();
    REQUIRE(cap.SpentNs() == 0);
    // Alone over the cap: RGBA8 as the first of its frame too.
    REQUIRE(raw(400'001));
    REQUIRE(cap.SpentNs() == 0);
    REQUIRE_FALSE(raw(400'000));
    CapCounts counts = cap.Take();
    REQUIRE(counts.raw == 3);
    REQUIRE(counts.raw_alone == 1);
    REQUIRE(counts.raw_beside == 0);
    REQUIRE_FALSE(cap.Take().Any());

    // By the measured cost: on a card ten times slower a tenth of the blocks fits.
    cap.NextFrame();
    REQUIRE(cap.MakeRaw(40'001, 50'000, Beside::Free, false, true));
    REQUIRE_FALSE(cap.MakeRaw(40'000, 50'000, Beside::Free, false, true));

    // Whatever comes in, what a frame of new pictures is charged stays within the cap.
    for (int frame = 0; frame < 50; ++frame) {
        cap.NextFrame();
        for (u64 i = 1; i < 60; ++i) {
            static_cast<void>(raw((i * 7'919 + static_cast<u64>(frame) * 104'729) % 500'000));
        }
        REQUIRE(cap.SpentNs() <= cap.LimitNs());
    }

    // An upload of a BC7 picture already there is charged without being asked: it can go over,
    // and new pictures of that frame are RGBA8.
    cap.NextFrame();
    cap.Charge(1'000'000, Price);
    REQUIRE(cap.SpentNs() == 5'000'000);
    REQUIRE(raw(1));
    // No overflow at any size or price: 2^32 blocks at 2^31 ps at most, and 2^62 ns in all.
    constexpr u64 Most = (u64{1} << 63) / 1000;
    REQUIRE(FrameCap::CostNs(~u64{0}, ~u64{0}) == Most);
    cap.Charge(~u64{0}, ~u64{0});
    REQUIRE(cap.SpentNs() == 5'000'000 + Most);
    for (int i = 0; i < 1000; ++i) {
        cap.Charge(~u64{0}, ~u64{0});
    }
    REQUIRE(cap.SpentNs() == (u64{1} << 62));
    REQUIRE(raw(~u64{0}));
}

TEST_CASE("HEADCHI_BC7_FRAME_MS: what goes over the cap all the same", "[video_core][bc7]") {
    constexpr u64 Price = 5'000;
    FrameCap cap{2'000'000};
    cap.Charge(400'000, Price);
    // While loading, whatever its size; joined with a BC7 picture; without memory for RGBA8.
    REQUIRE_FALSE(cap.MakeRaw(10'000'000, Price, Beside::Free, true, true));
    REQUIRE_FALSE(cap.MakeRaw(1'000, Price, Beside::Bc7, false, true));
    REQUIRE_FALSE(cap.MakeRaw(1'000, Price, Beside::Free, false, false));
    CapCounts counts = cap.Take();
    REQUIRE(counts.raw == 0);
    REQUIRE(counts.through_load == 1);
    REQUIRE(counts.through_join == 1);
    REQUIRE(counts.through_room == 1);
    // Nothing of that is counted while the picture fits.
    cap.NextFrame();
    REQUIRE_FALSE(cap.MakeRaw(1'000, Price, Beside::Free, true, true));
    REQUIRE_FALSE(cap.MakeRaw(1'000, Price, Beside::Bc7, false, true));
    REQUIRE_FALSE(cap.MakeRaw(1'000, Price, Beside::Free, false, false));
    REQUIRE_FALSE(cap.Take().Any());
    // Joined with a picture made RGBA8 for the cap: RGBA8, fitting or not, loading or not.
    REQUIRE(cap.MakeRaw(1'000, Price, Beside::Capped, false, true));
    REQUIRE(cap.MakeRaw(1'000, Price, Beside::Capped, true, false));
    counts = cap.Take();
    REQUIRE(counts.raw == 2);
    REQUIRE(counts.raw_beside == 2);

    CapCounts total;
    total.Add(counts);
    total.Add(counts);
    REQUIRE(total.raw == 4);
    REQUIRE(total.raw_beside == 4);
}

TEST_CASE("HEADCHI_BC7_GIANTS: the switch and what a giant is", "[video_core][bc7]") {
    REQUIRE_FALSE(ParseGiants(nullptr));
    REQUIRE_FALSE(ParseGiants(""));
    REQUIRE_FALSE(ParseGiants("0"));
    REQUIRE_FALSE(ParseGiants("2"));
    REQUIRE_FALSE(ParseGiants("11"));
    REQUIRE(ParseGiants("1"));
    // 4096 x 4096 without mips is the smallest square one; 2048 x 2048 with all of them is none.
    REQUIRE(Blocks(Picture(4096, 4096)) == GiantBlocks);
    REQUIRE(Rgba8Bytes(Picture(4096, 4096)) == u64{64} << 20);
    REQUIRE(Blocks(Picture(2048, 2048, 12)) < GiantBlocks);

    GiantCounts counts;
    counts.Made(false, true, 100);
    counts.Made(false, true, 100);
    REQUIRE(counts.raw_bytes == 0);
    counts.Made(true, false, 10);
    REQUIRE(counts.bc7 == 2);
    REQUIRE(counts.raw == 1);
    REQUIRE(counts.raw_loading == 0);
    REQUIRE(counts.bc7_play == 0);
    REQUIRE(counts.raw_bytes == 10);
    REQUIRE(counts.raw_loading_bytes == 0);
    counts.Made(true, true, 7);
    counts.Made(false, false, 100);
    REQUIRE(counts.raw_bytes == 17);
    REQUIRE(counts.raw_loading_bytes == 7);
    REQUIRE(counts.bc7 == 3);
    REQUIRE(counts.raw == 2);
    REQUIRE(counts.raw_loading == 1);
    REQUIRE(counts.bc7_play == 1);
}

TEST_CASE("HEADCHI_BC7_GIANTS: a loading screen is told by its draws", "[video_core][bc7]") {
    constexpr u64 Ms = 1'000'000;
    constexpr u32 Play = 2'000;
    constexpr u32 Black = 48;
    LoadingScreen screen;
    const auto frames = [&screen](int count, u32 draws, u64 ns) {
        for (int i = 0; i < count; ++i) {
            screen.NextFrame(draws, ns);
        }
    };
    // The start of the game is one, and it ends in play.
    REQUIRE(screen.On());
    frames(99, Play, 10 * Ms);
    REQUIRE(screen.On());
    frames(1, Play, 10 * Ms);
    REQUIRE_FALSE(screen.On());

    // Play: frames with nothing in them, short and long ones, and hitches do not make one.
    for (int i = 0; i < 100; ++i) {
        frames(9, 0, 10 * Ms);
        REQUIRE_FALSE(screen.On());
        frames(1, LoadingScreen::FewDraws, 400 * Ms);
        REQUIRE_FALSE(screen.On());
    }

    // The town of 25 December: the giant comes in the first 100 ms of the first loading frame.
    // Known as soon as the frame begins.
    frames(9, Black, Ms);
    REQUIRE_FALSE(screen.On());
    frames(1, Black, Ms);
    REQUIRE(screen.On());
    frames(6'000, Black, Ms);
    REQUIRE(screen.On());
    // The fight: it comes 0.3 s after the first loading frame, in a frame of its own.
    frames(1, Play, 402 * Ms);
    REQUIRE(screen.On());
    frames(6, Play, 50 * Ms);
    REQUIRE(screen.On());
    // Long frames go on being loading, and 1 s after the last one it is play.
    frames(1, Play, 338 * Ms);
    frames(1, Play, 175 * Ms);
    frames(99, Play, 10 * Ms);
    REQUIRE(screen.On());
    frames(1, Play, 10 * Ms);
    REQUIRE_FALSE(screen.On());
    // A hitch after that does not bring it back.
    frames(3, Play, 300 * Ms);
    REQUIRE_FALSE(screen.On());
    // A slow machine: 1.5 s for the first loading frame, 99 ms for the next ones.
    frames(10, Black, 33 * Ms);
    frames(1, Play, 1'500 * Ms);
    frames(10, Play, 99 * Ms);
    REQUIRE(screen.On());
    frames(1, Play, 99 * Ms);
    REQUIRE_FALSE(screen.On());
}

TEST_CASE("HEADCHI_BC7_GIANTS: the screen decides, not the age of the frame",
          "[video_core][bc7]") {
    // As Bc7MakeRaw asks: a giant with the switch on takes the screen for `loading`.
    constexpr u64 Giant = 14'050'000;
    constexpr u64 Price = 4'060;
    FrameCap cap{2'000'000};
    LoadingScreen screen;
    REQUIRE_FALSE(cap.MakeRaw(Giant, Price, Beside::Free, screen.On(), true));
    cap.Charge(Giant, Price);
    // A second one in the same frame too.
    REQUIRE_FALSE(cap.MakeRaw(Giant, Price, Beside::Free, screen.On(), true));
    screen.NextFrame(2'000, LoadingScreen::HoldNs - 1);
    screen.NextFrame(2'000, 10'000'000);
    cap.NextFrame();
    // A long frame, then a short one: still loading. After 1 s of short ones it is play.
    REQUIRE(screen.On());
    for (int i = 0; i < 100; ++i) {
        screen.NextFrame(2'000, 10'000'000);
    }
    REQUIRE_FALSE(screen.On());
    REQUIRE(cap.MakeRaw(Giant, Price, Beside::Free, screen.On(), true));
    REQUIRE(cap.SpentNs() == 0);
    const CapCounts counts = cap.Take();
    REQUIRE(counts.through_load == 2);
    REQUIRE(counts.raw_alone == 1);
    // What it shares memory with comes first, loading or not: no copy between the two kinds.
    REQUIRE(cap.MakeRaw(Giant, Price, Beside::Written, true, true));
    REQUIRE(cap.MakeRaw(Giant, Price, Beside::Capped, true, true));
    REQUIRE_FALSE(cap.MakeRaw(Giant, Price, Beside::Bc7, false, true));
}

TEST_CASE("HEADCHI_BC7_FRAME_MS: joined pictures are of one kind", "[video_core][bc7]") {
    using Kind = JoinedKinds::Kind;
    struct Joined {
        Kind kind;
        bool written;
    };
    const auto ask = [](std::initializer_list<Joined> pictures) {
        JoinedKinds joined;
        for (const Joined& picture : pictures) {
            joined.Add(picture.kind, picture.written);
        }
        return joined.Ask();
    };
    REQUIRE(ask({}) == Beside::Free);
    REQUIRE(ask({{Kind::Other, false}}) == Beside::Free);
    REQUIRE(ask({{Kind::Bc7, false}}) == Beside::Bc7);
    REQUIRE(ask({{Kind::Capped, false}}) == Beside::Capped);
    REQUIRE(ask({{Kind::Other, false}, {Kind::Capped, false}}) == Beside::Capped);
    REQUIRE(ask({{Kind::Raw, false}}) == Beside::Free);
    // The card wrote it: its texels are copied, so the new picture is of its kind, whatever the
    // reason an RGBA8 one is RGBA8.
    REQUIRE(ask({{Kind::Bc7, true}}) == Beside::Bc7);
    REQUIRE(ask({{Kind::Capped, true}}) == Beside::Written);
    REQUIRE(ask({{Kind::Raw, true}}) == Beside::Written);
    // Of both kinds: the one the card wrote decides, else BC7.
    REQUIRE(ask({{Kind::Bc7, false}, {Kind::Capped, false}}) == Beside::Bc7);
    REQUIRE(ask({{Kind::Bc7, false}, {Kind::Capped, true}}) == Beside::Written);
    REQUIRE(ask({{Kind::Bc7, false}, {Kind::Raw, true}}) == Beside::Written);
    REQUIRE(ask({{Kind::Capped, false}, {Kind::Bc7, true}}) == Beside::Bc7);
    // Two the card wrote, RGBA8 for different reasons (it was BC7, and neither could be copied).
    REQUIRE(ask({{Kind::Capped, true}, {Kind::Raw, true}}) == Beside::Written);
    REQUIRE(ask({{Kind::Raw, true}, {Kind::Capped, true}, {Kind::Bc7, false}}) == Beside::Written);
    // The texels of one that is no ASTC picture fit neither kind, so it decides nothing.
    REQUIRE(ask({{Kind::Other, true}}) == Beside::Free);
    REQUIRE(ask({{Kind::Other, true}, {Kind::Bc7, false}}) == Beside::Bc7);
    REQUIRE(ask({{Kind::Other, true}, {Kind::Capped, true}}) == Beside::Written);
    // One of each kind written: BC7, and the copy of the RGBA8 one is refused and counted.
    REQUIRE(ask({{Kind::Capped, true}, {Kind::Bc7, true}}) == Beside::Bc7);
    REQUIRE(ask({{Kind::Bc7, true}, {Kind::Raw, true}}) == Beside::Bc7);

    // By all of 4 kinds, written or not, and every pair: an RGBA8 picture the card wrote is only
    // left out where it wrote a BC7 one too.
    constexpr std::array kinds{Kind::Bc7, Kind::Capped, Kind::Raw, Kind::Other};
    for (u32 pair = 0; pair < 64; ++pair) {
        const Joined a{kinds[pair & 3], (pair & 4) != 0};
        const Joined b{kinds[(pair >> 3) & 3], (pair & 32) != 0};
        const auto wrote = [&](Kind kind) {
            return (a.written && a.kind == kind) || (b.written && b.kind == kind);
        };
        const bool raw = wrote(Kind::Capped) || wrote(Kind::Raw);
        REQUIRE((ask({a, b}) == Beside::Written) == (raw && !wrote(Kind::Bc7)));
        REQUIRE(ask({a, b}) == ask({b, a}));
    }
}

TEST_CASE("HEADCHI_BC7 which copies between two pictures are refused", "[video_core][bc7]") {
    struct Held {
        ImageInfo info;
        bool bc7;
    };
    const auto held = [](u32 width, PixelFormat format, bool two_channel, bool capped, bool bc7) {
        Held picture{Picture(width, width), bc7};
        picture.info.format = format;
        picture.info.astc_rgba8 = two_channel;
        if (capped) {
            MarkCapped(picture.info);
        }
        return picture;
    };
    constexpr PixelFormat Astc = PixelFormat::ASTC_2D_4X4_UNORM;
    const Held encoded = held(512, Astc, false, false, true);
    const Held cap = held(512, Astc, false, true, false);
    // What there was before the cap and is not BC7: small, two-channel data, both, no ASTC picture
    // (RGBA8 on the card like the others, and with texels as large as an ASTC block).
    const std::array before{
        held(16, Astc, false, false, false),
        held(512, Astc, true, false, false),
        held(16, Astc, true, false, false),
        held(512, PixelFormat::A8B8G8R8_UNORM, false, false, false),
        held(512, PixelFormat::R32G32B32A32_UINT, false, false, false),
    };
    const auto refused = [](const Held& dst, const Held& src, bool by_flag) {
        return RefusesCopy(dst.info, dst.bc7, src.info, src.bc7, by_flag);
    };
    for (const Held& a : before) {
        for (const Held& b : before) {
            // No BC7 picture: the old rule. The cache's own copies compared the flag, a join did
            // not ask.
            const bool old_rule = a.info.astc_rgba8 != b.info.astc_rgba8;
            REQUIRE(refused(a, b, true) == old_rule);
            REQUIRE_FALSE(refused(a, b, false));
        }
        for (const bool by_flag : {false, true}) {
            // BC7 and anything else: never, either way.
            REQUIRE(refused(encoded, a, by_flag));
            REQUIRE(refused(a, encoded, by_flag));
            // One made RGBA8 for the cap: as with Uncompressed, where no picture has the flag.
            REQUIRE_FALSE(refused(cap, a, by_flag));
            REQUIRE_FALSE(refused(a, cap, by_flag));
        }
    }
    for (const bool by_flag : {false, true}) {
        REQUIRE_FALSE(refused(encoded, encoded, by_flag));
        REQUIRE_FALSE(refused(cap, cap, by_flag));
        REQUIRE(refused(encoded, cap, by_flag));
        REQUIRE(refused(cap, encoded, by_flag));
    }
}

TEST_CASE("HEADCHI_BC7 an RGBA8 picture the card wrote is taken over as RGBA8, cap or not",
          "[video_core][bc7]") {
    // Fitting or not, loading or not, room or not.
    for (const u64 limit : {u64{0}, u64{2'000'000}}) {
        FrameCap cap{limit};
        for (u32 bits = 0; bits < 8; ++bits) {
            const u64 blocks = (bits & 1) != 0 ? u64{1'000} : u64{10'000'000};
            REQUIRE(cap.MakeRaw(blocks, 5'000, Beside::Written, (bits & 2) != 0, (bits & 4) != 0));
        }
        const CapCounts counts = cap.Take();
        // The cap's own counts, only with a cap.
        REQUIRE(counts.raw == (limit != 0 ? u64{8} : u64{0}));
        REQUIRE(counts.raw_beside == counts.raw);
        REQUIRE(counts.raw_alone == 0);
    }

    WrittenCounts window;
    REQUIRE_FALSE(window.Any());
    window.refused = 1;
    REQUIRE(window.Any());
    WrittenCounts total{.raw = 2, .refused = 3};
    REQUIRE(total.Any());
    total.Add(window);
    REQUIRE(total.raw == 2);
    REQUIRE(total.refused == 4);
}

TEST_CASE("HEADCHI_BC7_FRAME_MS: textures made ahead wait for a frame with room",
          "[video_core][bc7]") {
    constexpr u64 Price = 5'000;
    FrameCap cap{2'000'000};
    REQUIRE_FALSE(cap.HoldAhead(400'000, Price, false));
    cap.Charge(100'000, Price);
    REQUIRE(cap.HoldAhead(400'000, Price, false));
    REQUIRE(cap.HoldAhead(300'001, Price, false));
    REQUIRE_FALSE(cap.HoldAhead(300'000, Price, false)); // fits
    REQUIRE_FALSE(cap.HoldAhead(400'001, Price, false)); // never fits: made at once, RGBA8
    REQUIRE_FALSE(cap.HoldAhead(400'000, Price, true));  // loading
    cap.NextFrame();
    REQUIRE_FALSE(cap.HoldAhead(400'000, Price, false));
    cap.Charge(400'000, Price);
    REQUIRE(cap.HoldAhead(1, Price, false));
    // Frames, once each, and no picture is counted.
    const CapCounts counts = cap.Take();
    REQUIRE(counts.ahead_frames == 2);
    REQUIRE(counts.raw == 0);
}

TEST_CASE("HEADCHI_BC7 the longest frame, loading and in play", "[video_core][bc7]") {
    CardTime time;
    time.Add(1, 1'000'000, 200'000);
    time.Add(1, 2'000'000, 400'000);
    // One encode while loading makes the frame one of loading, whichever it is.
    time.Add(2, 4'000'000, 800'000);
    time.Add(2, 5'000'000, 1'000'000, true);
    time.Add(3, 3'500'000, 700'000);
    time.Add(4, 500'000, 100'000);
    time.FramesDoneBefore(5);
    CardTime window = time.Take();
    REQUIRE(window.frames == 4);
    REQUIRE(window.load_frames == 1);
    REQUIRE(window.longest_ns == 9'000'000);
    REQUIRE(window.longest.ns == 9'000'000);
    REQUIRE(window.longest.blocks == 1'800'000);
    REQUIRE(window.longest.encodes == 2);
    REQUIRE(window.longest_play.ns == 3'500'000);
    REQUIRE(window.longest_play.blocks == 700'000);
    REQUIRE(window.longest_play.encodes == 1);
    // The next window starts anew, and the frame after a loading one is in play.
    time.Add(6, 100, 10);
    time.FramesDoneBefore(7);
    window = time.Take();
    REQUIRE(window.load_frames == 0);
    REQUIRE(window.longest.ns == 100);
    REQUIRE(window.longest_play.ns == 100);

    // The mark comes back with the time.
    TimedQueue<2> queue;
    static_cast<void>(queue.Open(1, 10, true));
    queue.Close(1);
    static_cast<void>(queue.Open(2, 20));
    queue.Close(2);
    TimedEncode out{};
    const auto is_free = [](u64) { return true; };
    const auto read_pair = [](u32, u64& ns) {
        ns = 7;
        return TimedQueue<2>::Read::Ready;
    };
    REQUIRE(queue.Poll(out, is_free, read_pair));
    REQUIRE(out.loading);
    REQUIRE(queue.Poll(out, is_free, read_pair));
    REQUIRE_FALSE(out.loading);
    REQUIRE(out.blocks == 20);
}
