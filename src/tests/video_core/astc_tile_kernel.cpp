// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <random>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stb_dxt.h>

#include "common/common_types.h"
#include "common/div_ceil.h"
#include "video_core/textures/astc.h"
#include "video_core/textures/bcn.h"

// The tile functions convert a row of blocks at a time. The functions for a whole image and
// stb_dxt convert one block after the other. Every test here wants the same bytes from both.

namespace {

namespace ASTC = Tegra::Texture::ASTC;
namespace BCN = Tegra::Texture::BCN;

constexpr u8 kGuard = 0xA5;
// The transcode job cuts its tiles like this.
constexpr u32 kTileWidth = 120;
constexpr u32 kMaxTileHeight = 24;
// Larger than any image here: one tile for all of it. A multiple of every block size.
constexpr u32 kWhole = 120 * 1024;
constexpr size_t kSame = ~size_t{0};

constexpr std::array<std::array<u32, 2>, 14> kBlockSizes{{
    {4, 4},
    {5, 4},
    {5, 5},
    {6, 5},
    {6, 6},
    {8, 5},
    {8, 6},
    {8, 8},
    {10, 5},
    {10, 6},
    {10, 8},
    {10, 10},
    {12, 10},
    {12, 12},
}};

u32 TileHeight(u32 block_height) {
    const u32 step = std::lcm(4U, block_height);
    return kMaxTileHeight / step * step;
}

size_t FirstDifference(std::span<const u8> a, std::span<const u8> b) {
    if (a.size() != b.size()) {
        return (std::min)(a.size(), b.size());
    }
    const auto first = std::ranges::mismatch(a, b).in1;
    return first == a.end() ? kSame : static_cast<size_t>(first - a.begin());
}

bool IsGuard(std::span<const u8> bytes) {
    return std::ranges::all_of(bytes, [](u8 byte) { return byte == kGuard; });
}

void StoreBlock(u8* block, u64 low, u64 high) {
    for (u32 i = 0; i < 8; ++i) {
        block[i] = static_cast<u8>(low >> (i * 8));
        block[8 + i] = static_cast<u8>(high >> (i * 8));
    }
}

struct WeightMode {
    u32 bits; ///< The 11 block mode bits
    u32 weight_bits;
    bool dual;
};

// Bits of `count` weights from 0 to `max`, ASTC C.2.12.
u32 SequenceBits(u32 max, u32 count) {
    switch (max) {
    case 1:
        return count;
    case 2:
        return (count * 8 + 4) / 5;
    case 3:
        return 2 * count;
    case 4:
        return (count * 7 + 2) / 3;
    case 5:
        return count + (count * 8 + 4) / 5;
    case 7:
        return 3 * count;
    case 9:
        return count + (count * 7 + 2) / 3;
    case 11:
        return 2 * count + (count * 8 + 4) / 5;
    case 15:
        return 4 * count;
    case 19:
        return 2 * count + (count * 7 + 2) / 3;
    case 23:
        return 3 * count + (count * 8 + 4) / 5;
    default:
        return 5 * count;
    }
}

// The block modes whose weight grid fits the block, ASTC C.2.10. A mistake here costs coverage
// only: both sides of every comparison get the same blocks.
std::vector<WeightMode> WeightModes(u32 block_width, u32 block_height) {
    static constexpr std::array<u32, 6> low_ranges{1, 2, 3, 4, 5, 7};
    static constexpr std::array<u32, 6> high_ranges{9, 11, 15, 19, 23, 31};
    std::vector<WeightMode> modes;
    for (u32 mode = 0; mode < 2048; ++mode) {
        const u32 a = (mode >> 5) & 3;
        const u32 b = (mode >> 7) & 3;
        bool dual = (mode & 0x400) != 0;
        bool high = (mode & 0x200) != 0;
        u32 width = 0;
        u32 height = 0;
        u32 range = 0;
        if ((mode & 3) != 0) {
            range = ((mode & 3) << 1) | ((mode >> 4) & 1);
            switch ((mode >> 2) & 3) {
            case 0:
                width = b + 4;
                height = a + 2;
                break;
            case 1:
                width = b + 8;
                height = a + 2;
                break;
            case 2:
                width = a + 2;
                height = b + 8;
                break;
            default:
                if ((b & 2) != 0) {
                    width = (b & 1) + 2;
                    height = a + 2;
                } else {
                    width = a + 2;
                    height = (b & 1) + 6;
                }
                break;
            }
        } else {
            if ((mode & 0xF) == 0 || (mode & 0x1C0) == 0x1C0) {
                continue; // Reserved, or a void extent
            }
            range = ((mode >> 1) & 6) | ((mode >> 4) & 1);
            switch (b) {
            case 0:
                width = 12;
                height = a + 2;
                break;
            case 1:
                width = a + 2;
                height = 12;
                break;
            case 2:
                width = a + 6;
                height = ((mode >> 9) & 3) + 6;
                dual = false;
                high = false;
                break;
            default:
                width = (mode & 0x20) != 0 ? 10 : 6;
                height = (mode & 0x20) != 0 ? 6 : 10;
                break;
            }
        }
        const u32 count = width * height * (dual ? 2 : 1);
        const u32 bits = SequenceBits((high ? high_ranges : low_ranges)[range - 2], count);
        if (width > block_width || height > block_height || count > 64 || bits < 24 ||
            bits > 96) {
            continue;
        }
        modes.push_back({mode, bits, dual});
    }
    return modes;
}

// A block with a weight grid, one to four partitions and LDR endpoints. With `shared` every
// partition has the same endpoint mode and the endpoint values fit, as in a valid block.
// Otherwise a block of several partitions takes its modes from the random bits half the time,
// HDR and too long ones too.
void WriteWeighted(u8* block, const std::vector<WeightMode>& modes, std::mt19937_64& rng,
                   bool opaque, bool shared) {
    static constexpr std::array<u32, 10> all{0, 1, 4, 5, 6, 8, 9, 10, 12, 13};
    static constexpr std::array<u32, 5> without_alpha{0, 1, 6, 8, 9};
    const WeightMode* mode = nullptr;
    u32 parts = 1;
    u32 endpoint_mode = 0;
    for (u32 attempt = 0; attempt < 16; ++attempt) {
        mode = &modes[rng() % modes.size()];
        const u32 roll = static_cast<u32>(rng() % 100);
        parts = roll < 60 ? 1 : roll < 85 ? 2 : roll < 95 ? 3 : 4;
        if (parts == 4 && mode->dual) {
            parts = 3;
        }
        endpoint_mode =
            opaque ? without_alpha[rng() % without_alpha.size()] : all[rng() % all.size()];
        const u32 values = parts * ((endpoint_mode >> 2) + 1) * 2;
        const u32 used = mode->weight_bits + (parts == 1 ? 17 : 29) + (mode->dual ? 2 : 0);
        if (values <= 18 && used + (13 * values + 4) / 5 <= 128) {
            break;
        }
    }
    u64 low = (rng() & ~u64{0x1FFF}) | mode->bits | (u64{parts - 1} << 11);
    if (parts == 1) {
        low = (low & ~(u64{0xF} << 13)) | (u64{endpoint_mode} << 13);
    } else if (shared || (rng() & 1) != 0) {
        low = (low & ~(u64{0x3F} << 23)) | (u64{endpoint_mode} << 25);
    }
    StoreBlock(block, low, rng());
}

// A void extent block: one color. Unless `opaque`, one in eight is the HDR form and one in eight
// has a reserved bit clear. Both decode to the error color.
void WriteSolid(u8* block, std::mt19937_64& rng, bool opaque) {
    u64 low = (rng() & ~u64{0xFFF}) | 0xDFC;
    u64 high = rng();
    const u32 form = opaque ? 3 : static_cast<u32>(rng() % 8);
    if (form == 1) {
        low |= 0x200;
    } else if (form == 2) {
        low &= ~u64{0x400};
    } else if (form == 3 || form == 4) {
        high |= u64{0xFFFF} << 48;
    }
    StoreBlock(block, low, high);
}

enum class Blocks {
    EveryMode, ///< Each of the 2048 block modes in turn, the rest random
    Weighted,
    Typical, ///< Valid LDR blocks, one in 32 a void extent
    Opaque,  ///< As Typical without alpha
    Solid,
    Random, ///< 16 random bytes
    Runs,   ///< The same block one to nine times
    Mixed,
};

std::vector<u8> MakeBlocks(size_t count, u32 block_width, u32 block_height, Blocks kind,
                           u64 seed) {
    const std::vector<WeightMode> modes = WeightModes(block_width, block_height);
    REQUIRE_FALSE(modes.empty());
    std::mt19937_64 rng{seed};
    std::vector<u8> data(count * 16);
    u32 repeat = 0;
    for (size_t i = 0; i < count; ++i) {
        u8* const block = data.data() + i * 16;
        Blocks pick = kind;
        if (kind == Blocks::Runs) {
            if (repeat != 0) {
                --repeat;
                std::memcpy(block, block - 16, 16);
                continue;
            }
            repeat = static_cast<u32>(rng() % 9);
            pick = (rng() & 3) == 0 ? Blocks::Solid : Blocks::Weighted;
        } else if (kind == Blocks::Mixed) {
            const u32 roll = static_cast<u32>(rng() % 20);
            pick = roll < 12   ? Blocks::Weighted
                   : roll < 15 ? Blocks::Solid
                   : roll < 17 ? Blocks::Random
                               : Blocks::EveryMode;
        } else if (kind == Blocks::Typical || kind == Blocks::Opaque) {
            pick = rng() % 32 == 0 ? Blocks::Solid : kind;
        }
        switch (pick) {
        case Blocks::EveryMode: {
            u64 low = (rng() & ~u64{0x7FF}) | (i % 2048);
            if (i / 2048 % 2 != 0) {
                low &= ~u64{0x1800}; // One partition
            }
            StoreBlock(block, low, rng());
            break;
        }
        case Blocks::Weighted:
            WriteWeighted(block, modes, rng, false, false);
            break;
        case Blocks::Typical:
            WriteWeighted(block, modes, rng, false, true);
            break;
        case Blocks::Opaque:
            WriteWeighted(block, modes, rng, true, true);
            break;
        case Blocks::Solid:
            WriteSolid(block, rng, kind == Blocks::Opaque);
            break;
        default: {
            const u64 low = rng();
            StoreBlock(block, low, rng());
            break;
        }
        }
    }
    return data;
}

size_t BcBytes(u32 width, u32 height, bool bc1) {
    return size_t{Common::DivCeil(width, 4U)} * Common::DivCeil(height, 4U) * (bc1 ? 8 : 16);
}

std::vector<u8> DecodeWhole(std::span<const u8> blocks, u32 width, u32 height, u32 block_width,
                            u32 block_height) {
    std::vector<u8> rgba(size_t{width} * height * 4);
    ASTC::Decompress(blocks, width, height, 1, block_width, block_height, rgba);
    return rgba;
}

// The image decoded in tiles of at most tile_width x tile_height texels, whole blocks each, into
// rows with guard bytes behind them.
std::vector<u8> DecodeTiles(std::span<const u8> blocks, u32 width, u32 height, u32 block_width,
                            u32 block_height, u32 tile_width, u32 tile_height) {
    REQUIRE(tile_width % block_width == 0);
    REQUIRE(tile_height % block_height == 0);
    const size_t block_pitch = size_t{Common::DivCeil(width, block_width)} * 16;
    const size_t tight = size_t{width} * 4;
    const size_t pitch = tight + 16;
    std::vector<u8> padded(pitch * height + 64, kGuard);
    for (u32 y = 0; y < height; y += tile_height) {
        for (u32 x = 0; x < width; x += tile_width) {
            ASTC::DecompressTile(
                blocks.data() + (y / block_height) * block_pitch + size_t{x / block_width} * 16,
                block_pitch, (std::min)(tile_width, width - x), (std::min)(tile_height, height - y),
                block_width, block_height, padded.data() + y * pitch + size_t{x} * 4, pitch);
        }
    }
    std::vector<u8> rgba(tight * height);
    bool guarded = IsGuard(std::span{padded}.subspan(pitch * height));
    for (u32 y = 0; y < height; ++y) {
        const std::span<const u8> row = std::span{padded}.subspan(y * pitch, pitch);
        std::memcpy(rgba.data() + y * tight, row.data(), tight);
        guarded = guarded && IsGuard(row.subspan(tight));
    }
    CHECK(guarded);
    return rgba;
}

std::vector<u8> CompressWhole(std::span<const u8> rgba, u32 width, u32 height, bool bc1) {
    std::vector<u8> output(BcBytes(width, height, bc1));
    if (bc1) {
        BCN::CompressBC1(rgba, width, height, 1, output);
    } else {
        BCN::CompressBC3(rgba, width, height, 1, output);
    }
    return output;
}

// The image compressed in tiles of at most tile_width x tile_height texels, both multiples of
// four. Rows of texels have other bytes behind them, rows of blocks have guard bytes.
std::vector<u8> CompressTiles(std::span<const u8> rgba, u32 width, u32 height, bool bc1,
                              u32 tile_width, u32 tile_height) {
    REQUIRE(tile_width % 4 == 0);
    REQUIRE(tile_height % 4 == 0);
    const size_t tight = size_t{width} * 4;
    const size_t pitch = tight + 16;
    std::vector<u8> padded(pitch * height, u8{0x3C});
    for (u32 y = 0; y < height; ++y) {
        std::memcpy(padded.data() + y * pitch, rgba.data() + y * tight, tight);
    }
    const size_t bytes = bc1 ? 8 : 16;
    const u32 rows = Common::DivCeil(height, 4U);
    const size_t tight_blocks = Common::DivCeil(width, 4U) * bytes;
    const size_t output_pitch = tight_blocks + 16;
    std::vector<u8> output_padded(output_pitch * rows + 64, kGuard);
    const auto compress = bc1 ? BCN::CompressTileBC1 : BCN::CompressTileBC3;
    for (u32 y = 0; y < height; y += tile_height) {
        for (u32 x = 0; x < width; x += tile_width) {
            compress(padded.data() + y * pitch + size_t{x} * 4, pitch,
                     (std::min)(tile_width, width - x), (std::min)(tile_height, height - y),
                     output_padded.data() + (y / 4) * output_pitch + (x / 4) * bytes,
                     output_pitch);
        }
    }
    std::vector<u8> output(tight_blocks * rows);
    bool guarded = IsGuard(std::span{output_padded}.subspan(output_pitch * rows));
    for (u32 row = 0; row < rows; ++row) {
        const std::span<const u8> blocks =
            std::span{output_padded}.subspan(row * output_pitch, output_pitch);
        std::memcpy(output.data() + row * tight_blocks, blocks.data(), tight_blocks);
        guarded = guarded && IsGuard(blocks.subspan(tight_blocks));
    }
    CHECK(guarded);
    return output;
}

// The image through stb_dxt, block by block. Texels past the edge are zero, and BC1 drops texels
// with alpha below 128.
std::vector<u8> CompressStb(std::span<const u8> rgba, u32 width, u32 height, bool bc1) {
    const size_t bytes = bc1 ? 8 : 16;
    std::vector<u8> output(BcBytes(width, height, bc1));
    u8* dest = output.data();
    for (u32 y = 0; y < height; y += 4) {
        for (u32 x = 0; x < width; x += 4, dest += bytes) {
            std::array<u8, 64> block{};
            bool any_alpha = false;
            for (u32 j = 0; j < (std::min)(4U, height - y); ++j) {
                for (u32 i = 0; i < (std::min)(4U, width - x); ++i) {
                    const u8* const texel = &rgba[((size_t{y} + j) * width + x + i) * 4];
                    if (bc1 && texel[3] < 128) {
                        any_alpha = true;
                        continue;
                    }
                    std::memcpy(&block[(j * 4 + i) * 4], texel, 4);
                    if (bc1) {
                        block[(j * 4 + i) * 4 + 3] = 255;
                    }
                }
            }
            if (bc1) {
                stb_compress_bc1_block(dest, block.data(), any_alpha, STB_DXT_NORMAL);
            } else {
                stb_compress_bc3_block(dest, block.data(), STB_DXT_NORMAL);
            }
        }
    }
    return output;
}

// Tiles of several sizes against the whole image and, where the compiler rounds both alike,
// against stb_dxt.
void CheckCompress(std::span<const u8> rgba, u32 width, u32 height, u32 job_tile_height) {
    constexpr std::array<std::array<u32, 2>, 6> tiles{
        {{kWhole, kWhole}, {kTileWidth, 0}, {kTileWidth, 4}, {36, 8}, {8, 4}, {4, 4}}};
    for (const bool bc1 : {true, false}) {
        const std::vector<u8> whole = CompressWhole(rgba, width, height, bc1);
#ifndef __FMA__
        {
            CAPTURE(bc1);
            CHECK(FirstDifference(whole, CompressStb(rgba, width, height, bc1)) == kSame);
        }
#endif
        for (const auto& tile : tiles) {
            const u32 tile_height = tile[1] == 0 ? job_tile_height : tile[1];
            CAPTURE(bc1, tile[0], tile_height);
            CHECK(FirstDifference(CompressTiles(rgba, width, height, bc1, tile[0], tile_height),
                                  whole) == kSame);
        }
    }
}

// Decodes and compresses the image in tiles and as a whole.
[[maybe_unused]] void CheckImage(std::span<const u8> blocks, u32 width, u32 height,
                                 u32 block_width, u32 block_height, bool compress) {
    const std::vector<u8> rgba = DecodeWhole(blocks, width, height, block_width, block_height);
    const u32 tile_height = TileHeight(block_height);
    const std::array<std::array<u32, 2>, 3> tiles{
        {{kTileWidth, tile_height}, {kWhole, kWhole}, {block_width, block_height}}};
    for (const auto& tile : tiles) {
        CAPTURE(tile[0], tile[1]);
        CHECK(FirstDifference(DecodeTiles(blocks, width, height, block_width, block_height,
                                          tile[0], tile[1]),
                              rgba) == kSame);
    }
    if (compress) {
        CheckCompress(rgba, width, height, tile_height);
    }
}

// One 4x4 block of texels. Colors: noise, one color, two colors, a gradient, nearly flat, only
// the extremes. Alpha: noise, `value`, 255, 128 and above, `value` or its complement, a ramp,
// 0 or 255.
std::array<u8, 64> MakeTexels(std::mt19937& rng, u32 color, u32 alpha, u32 value) {
    std::array<u8, 64> texels;
    const u32 first = static_cast<u32>(rng());
    const u32 second = static_cast<u32>(rng());
    for (u32 i = 0; i < 16; ++i) {
        const u32 noise = static_cast<u32>(rng());
        for (u32 c = 0; c < 3; ++c) {
            const u32 a = (first >> (8 * c)) & 0xFF;
            const u32 b = (second >> (8 * c)) & 0xFF;
            const u32 n = (noise >> (8 * c)) & 0xFF;
            u32 channel = n;
            switch (color) {
            case 1:
                channel = a;
                break;
            case 2:
                channel = (noise & 1) != 0 ? a : b;
                break;
            case 3:
                channel = (a * (15 - i) + b * i) / 15;
                break;
            case 4:
                channel = (std::min)(a + n % 4, 255U);
                break;
            case 5:
                channel = (n & 1) != 0 ? 255 : 0;
                break;
            default:
                break;
            }
            texels[i * 4 + c] = static_cast<u8>(channel);
        }
        const u32 n = noise >> 24;
        u32 opacity = n;
        switch (alpha) {
        case 1:
            opacity = value;
            break;
        case 2:
            opacity = 255;
            break;
        case 3:
            opacity = 128 + n % 128;
            break;
        case 4:
            opacity = (n & 1) != 0 ? value : 255 - value;
            break;
        case 5:
            opacity = i * 17;
            break;
        case 6:
            opacity = (n & 3) == 0 ? 0 : 255;
            break;
        default:
            break;
        }
        texels[i * 4 + 3] = static_cast<u8>(opacity);
    }
    return texels;
}

struct TexelKind {
    u32 color;
    u32 alpha;
    u32 value;
};

constexpr u32 kScenes = 7;

// What block `index` of a row-major image, at column x and row y of blocks, looks like.
TexelKind SceneBlock(u32 scene, u32 x, u32 y, u32 index) {
    switch (scene) {
    case 0: // Every kind next to every other
        return {(x + y) % 6, (x + 2 * y) % 7, index & 0xFF};
    case 1: // Every alpha value as the only one of a block
        return {0, 1, index & 0xFF};
    case 2: // Every other block one color
        return {x % 2, 2, 0};
    case 3: // Every block one color
        return {1, 1, (index * 7) & 0xFF};
    case 4: // Every third block one color, no texel BC1 drops
        return {x % 3 == 0 ? 1U : 3U, 3, 0};
    case 5: // Opaque noise and gradients
        return {(x ^ y) % 2 == 0 ? 0U : 3U, 2, 0};
    default: // Texels BC1 drops in every fifth block
        return {0, x % 5 == 0 ? 6U : 3U, 0};
    }
}

std::vector<u8> MakeScene(u32 scene, u32 width, u32 height, u32 seed) {
    std::mt19937 rng{seed};
    std::vector<u8> rgba(size_t{width} * height * 4);
    const u32 across = Common::DivCeil(width, 4U);
    for (u32 y = 0; y < height; y += 4) {
        for (u32 x = 0; x < width; x += 4) {
            const TexelKind kind = SceneBlock(scene, x / 4, y / 4, y / 4 * across + x / 4);
            const std::array<u8, 64> texels = MakeTexels(rng, kind.color, kind.alpha, kind.value);
            for (u32 j = 0; j < (std::min)(4U, height - y); ++j) {
                std::memcpy(&rgba[((size_t{y} + j) * width + x) * 4], &texels[j * 16],
                            (std::min)(4U, width - x) * 4);
            }
        }
    }
    return rgba;
}

} // Anonymous namespace

#ifdef NDEBUG
// Invalid blocks hit assert(false) in the decoder, so these run in release builds only.
TEST_CASE("ASTC tiles decode every block mode as the whole image does", "[astc_tile]") {
    for (const auto& size : kBlockSizes) {
        CAPTURE(size[0], size[1]);
        // 64 blocks each way with a cropped right and bottom edge: every mode with any number
        // of partitions, then every mode with one.
        const u32 width = 64 * size[0] - 3;
        const u32 height = 64 * size[1] - 2;
        const std::vector<u8> blocks = MakeBlocks(4096, size[0], size[1], Blocks::EveryMode,
                                                  0x4D4F444500ULL + size[0] * 16 + size[1]);
        CheckImage(blocks, width, height, size[0], size[1], false);
    }
}

TEST_CASE("ASTC tiles convert to the bytes of the whole image", "[astc_tile]") {
    constexpr u32 width = 483;
    constexpr u32 height = 135;
    constexpr std::array kinds{Blocks::Weighted, Blocks::Typical, Blocks::Opaque, Blocks::Solid,
                               Blocks::Random,   Blocks::Runs,    Blocks::Mixed};
    for (const auto& size : kBlockSizes) {
        const size_t count =
            size_t{Common::DivCeil(width, size[0])} * Common::DivCeil(height, size[1]);
        for (const Blocks kind : kinds) {
            CAPTURE(size[0], size[1], static_cast<int>(kind));
            const u64 seed =
                0x54494C4500ULL + size[0] * 256 + size[1] * 16 + static_cast<u64>(kind);
            const std::vector<u8> blocks = MakeBlocks(count, size[0], size[1], kind, seed);
            CheckImage(blocks, width, height, size[0], size[1], true);
        }
    }
}

#endif

TEST_CASE("BC tiles compress texels to the bytes of the whole image", "[astc_tile]") {
    // Up to 260 blocks in a row, rows of an odd number of blocks, cropped blocks.
    constexpr std::array<std::array<u32, 2>, 20> sizes{{
        {1040, 4}, {483, 28}, {131, 5}, {124, 4}, {121, 9}, {120, 24}, {68, 8},
        {67, 3},   {36, 12},  {17, 4},  {16, 4},  {13, 7},  {12, 4},   {9, 4},
        {8, 4},    {7, 8},    {5, 5},   {4, 4},   {3, 3},   {1, 1},
    }};
    for (u32 scene = 0; scene < kScenes; ++scene) {
        for (const auto& size : sizes) {
            CAPTURE(scene, size[0], size[1]);
            const std::vector<u8> rgba =
                MakeScene(scene, size[0], size[1], scene * 4099 + size[0] * 31 + size[1]);
            CheckCompress(rgba, size[0], size[1], 20);
        }
    }
}

// Hidden: run it with "[astc_tile_bench]". The same functions convert the same tiles twice: a
// tile with each call, and one ASTC block or one pair of BC blocks with each call, which is the
// order of work without the runs. The second way also pays for a call per block, so it shows the
// earlier code a little slower than it was.
TEST_CASE("ASTC tile conversion time", "[.][astc_tile_bench]") {
    constexpr u32 tiles = 64;
    constexpr u32 repeats = 40;
    constexpr std::array<std::array<u32, 2>, 7> sizes{
        {{4, 4}, {5, 5}, {6, 6}, {8, 5}, {8, 8}, {10, 10}, {12, 12}}};
    using Clock = std::chrono::steady_clock;
    // Nanoseconds for one tile, the fastest of the repeats.
    const auto fastest = [&](const auto& work) {
        work();
        Clock::duration best = Clock::duration::max();
        for (u32 i = 0; i < repeats; ++i) {
            const Clock::time_point begin = Clock::now();
            work();
            best = (std::min)(best, Clock::now() - begin);
        }
        return std::chrono::duration<double, std::nano>(best).count() / tiles;
    };
    std::printf("ns for a tile of 120 texels across, fastest of %u\n"
                "              one block with each call |   one tile with each call |\n"
                "block  to       decode   encode    both |   decode   encode    both | ratio\n",
                repeats);
    for (const auto& size : sizes) {
        const u32 block_width = size[0];
        const u32 block_height = size[1];
        const u32 height = TileHeight(block_height);
        const u32 across = kTileWidth / block_width;
        const u32 down = height / block_height;
        const size_t pitch = size_t{kTileWidth} * 4;
        const size_t tile_bytes = pitch * height;
        for (const bool bc1 : {false, true}) {
            const std::vector<u8> blocks =
                MakeBlocks(size_t{tiles} * across * down, block_width, block_height,
                           bc1 ? Blocks::Opaque : Blocks::Typical, 0x42454E4348ULL + block_width);
            const size_t bytes = bc1 ? 8 : 16;
            const size_t output_pitch = kTileWidth / 4 * bytes;
            const size_t output_bytes = output_pitch * (height / 4);
            std::vector<u8> texels_blocks(tiles * tile_bytes);
            std::vector<u8> texels_tiles(tiles * tile_bytes);
            std::vector<u8> output_blocks(tiles * output_bytes);
            std::vector<u8> output_tiles(tiles * output_bytes);
            const auto compress = bc1 ? BCN::CompressTileBC1 : BCN::CompressTileBC3;
            const double decode_blocks = fastest([&] {
                for (u32 tile = 0; tile < tiles; ++tile) {
                    for (u32 j = 0; j < down; ++j) {
                        for (u32 i = 0; i < across; ++i) {
                            ASTC::DecompressTile(
                                blocks.data() + ((size_t{tile} * down + j) * across + i) * 16, 16,
                                block_width, block_height, block_width, block_height,
                                texels_blocks.data() + tile * tile_bytes +
                                    j * block_height * pitch + size_t{i} * block_width * 4,
                                pitch);
                        }
                    }
                }
            });
            const double decode_tiles = fastest([&] {
                for (u32 tile = 0; tile < tiles; ++tile) {
                    ASTC::DecompressTile(blocks.data() + size_t{tile} * down * across * 16,
                                         size_t{across} * 16, kTileWidth, height, block_width,
                                         block_height, texels_tiles.data() + tile * tile_bytes,
                                         pitch);
                }
            });
            const double encode_blocks = fastest([&] {
                for (u32 tile = 0; tile < tiles; ++tile) {
                    for (u32 y = 0; y < height; y += 4) {
                        for (u32 x = 0; x < kTileWidth; x += 8) {
                            compress(texels_blocks.data() + tile * tile_bytes + y * pitch +
                                         size_t{x} * 4,
                                     pitch, 8, 4,
                                     output_blocks.data() + tile * output_bytes +
                                         (y / 4) * output_pitch + (x / 4) * bytes,
                                     output_pitch);
                        }
                    }
                }
            });
            const double encode_tiles = fastest([&] {
                for (u32 tile = 0; tile < tiles; ++tile) {
                    compress(texels_tiles.data() + tile * tile_bytes, pitch, kTileWidth, height,
                             output_tiles.data() + tile * output_bytes, output_pitch);
                }
            });
            CHECK(FirstDifference(texels_tiles, texels_blocks) == kSame);
            CHECK(FirstDifference(output_tiles, output_blocks) == kSame);
            const double both_blocks = decode_blocks + encode_blocks;
            const double both_tiles = decode_tiles + encode_tiles;
            std::printf("%2ux%-2u  BC%d   %8.0f %8.0f %8.0f | %8.0f %8.0f %8.0f | %5.2f\n",
                        block_width, block_height, bc1 ? 1 : 3, decode_blocks, encode_blocks,
                        both_blocks, decode_tiles, encode_tiles, both_tiles,
                        both_blocks / both_tiles);
        }
    }
    std::fflush(stdout);
}
