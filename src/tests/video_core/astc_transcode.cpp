// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <memory>
#include <random>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "common/div_ceil.h"
#include "common/scratch_buffer.h"
#include "video_core/textures/astc.h"
#include "video_core/textures/astc_transcode.h"
#include "video_core/textures/bcn.h"

namespace {

using Job = Tegra::Texture::ASTC::TranscodeJob;

constexpr u32 kBaseWidth = 483;
constexpr u32 kBaseHeight = 135;
constexpr u32 kLayers = 2;
constexpr u8 kGuard = 0xA5;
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

u32 MipDim(u32 size, u32 level) {
    return (std::max)(size >> level, 1U);
}

u32 MipCount(u32 width, u32 height) {
    u32 levels = 1;
    while (width > 1 || height > 1) {
        width = MipDim(width, 1);
        height = MipDim(height, 1);
        ++levels;
    }
    return levels;
}

size_t AstcLayerBytes(u32 width, u32 height, u32 block_width, u32 block_height) {
    return size_t{Common::DivCeil(width, block_width)} * Common::DivCeil(height, block_height) * 16;
}

size_t BcLayerBytes(u32 width, u32 height, bool bc1) {
    return size_t{Common::DivCeil(width, 4U)} * Common::DivCeil(height, 4U) * (bc1 ? 8 : 16);
}

void SetBits(u8* block, u32 start, u32 count, u32 value) {
    for (u32 i = 0; i < count; ++i) {
        const u32 bit = start + i;
        const u8 mask = static_cast<u8>(1U << (bit % 8));
        if (((value >> i) & 1U) != 0) {
            block[bit / 8] = static_cast<u8>(block[bit / 8] | mask);
        } else {
            block[bit / 8] = static_cast<u8>(block[bit / 8] & static_cast<u8>(~mask));
        }
    }
}

// LDR void-extent: mode 0x1FC, bits 10 and 11 set, one UNORM16 colour in bits 64-127.
void WriteVoidExtent(u8* block, std::mt19937_64& rng) {
    std::memset(block, 0xFF, 16);
    block[0] = 0xFC;
    block[1] = 0xFD;
    for (u32 i = 8; i < 16; ++i) {
        block[i] = static_cast<u8>(rng());
    }
}

// One partition, 4x4 weight grid, max weight 3, 32 weight bits, CEM 8 or 12.
void WriteValidLdr(u8* block, std::mt19937_64& rng) {
    std::memset(block, 0, 16);
    SetBits(block, 0, 11, 0x42);
    SetBits(block, 11, 2, 0);
    SetBits(block, 13, 4, (rng() & 1U) != 0 ? 12U : 8U);
    for (u32 bit = 17; bit < 128; ++bit) {
        if ((rng() & 1U) != 0) {
            SetBits(block, bit, 1, 1);
        }
    }
}

void FillBlocks(std::span<u8> data, std::mt19937_64& rng, bool allow_invalid) {
    for (size_t offset = 0; offset + 16 <= data.size(); offset += 16) {
        u8* const block = data.data() + offset;
        const u32 pick = static_cast<u32>(rng() % 4U);
        if (pick == 0) {
            WriteVoidExtent(block, rng);
        } else if (allow_invalid && pick == 1) {
            for (u32 i = 0; i < 16; ++i) {
                block[i] = static_cast<u8>(rng());
            }
        } else {
            WriteValidLdr(block, rng);
        }
    }
}

struct Chain {
    std::vector<u8> input;
    std::vector<Job::Mip> mips;
    size_t output_size{};
};

Chain MakeChain(u32 width, u32 height, u32 layers, u32 block_width, u32 block_height, bool bc1,
                u64 seed, bool allow_invalid) {
    Chain chain;
    const u32 levels = MipCount(width, height);
    chain.mips.resize(levels);
    size_t src = 0;
    size_t dst = 0;
    for (u32 level = 0; level < levels; ++level) {
        const u32 mip_width = MipDim(width, level);
        const u32 mip_height = MipDim(height, level);
        chain.mips[level] = Job::Mip{src, dst, mip_width, mip_height, layers};
        src += AstcLayerBytes(mip_width, mip_height, block_width, block_height) * layers;
        dst += BcLayerBytes(mip_width, mip_height, bc1) * layers;
    }
    chain.input.resize(src);
    chain.output_size = dst;
    std::mt19937_64 rng(seed);
    FillBlocks(chain.input, rng, allow_invalid);
    return chain;
}

std::vector<u8> Reference(std::span<const u8> input, const std::vector<Job::Mip>& mips,
                          u32 block_width, u32 block_height, bool bc1, size_t output_size) {
    std::vector<u8> output(output_size);
    std::vector<u8> rgba;
    for (const Job::Mip& mip : mips) {
        const size_t astc_bytes =
            AstcLayerBytes(mip.width, mip.height, block_width, block_height) * mip.layers;
        const size_t rgba_bytes = size_t{mip.width} * mip.height * mip.layers * 4;
        const size_t bc_bytes = BcLayerBytes(mip.width, mip.height, bc1) * mip.layers;
        rgba.resize(rgba_bytes);
        Tegra::Texture::ASTC::Decompress(input.subspan(mip.src, astc_bytes), mip.width, mip.height,
                                         mip.layers, block_width, block_height, rgba);
        const auto compress =
            bc1 ? Tegra::Texture::BCN::CompressBC1 : Tegra::Texture::BCN::CompressBC3;
        compress(rgba, mip.width, mip.height, mip.layers,
                 std::span<u8>(output).subspan(mip.dst, bc_bytes));
    }
    return output;
}

struct Running {
    std::vector<u8> output; ///< With guard bytes behind it
    std::shared_ptr<Job> job;
};

Running StartJob(const Chain& chain, u32 block_width, u32 block_height, bool bc1) {
    Common::ScratchBuffer<u8> input(chain.input.size());
    std::ranges::copy(chain.input, input.begin());
    Running run{std::vector<u8>(chain.output_size + 64, kGuard), nullptr};
    run.job = std::make_shared<Job>(std::move(input),
                                    std::span<u8>(run.output.data(), chain.output_size),
                                    chain.mips, block_width, block_height, bc1);
    return run;
}

std::vector<u8> FinishJob(Running& run) {
    run.job->Finish();
    const auto guard = run.output.end() - 64;
    CHECK(std::all_of(guard, run.output.end(), [](u8 byte) { return byte == kGuard; }));
    run.output.erase(guard, run.output.end());
    return std::move(run.output);
}

void CheckChain(u32 block_width, u32 block_height, bool bc1, u64 seed, bool allow_invalid,
                bool queue, bool extra_work_threads) {
    const Chain chain =
        MakeChain(kBaseWidth, kBaseHeight, kLayers, block_width, block_height, bc1, seed,
                  allow_invalid);
    const std::vector<u8> expected = Reference(chain.input, chain.mips, block_width, block_height,
                                               bc1, chain.output_size);
    Running run = StartJob(chain, block_width, block_height, bc1);
    const std::shared_ptr<Job>& job = run.job;
    if (queue) {
        Job::Queue(job);
    }
    if (extra_work_threads) {
        std::array<std::thread, 3> threads;
        for (std::thread& thread : threads) {
            thread = std::thread([&job] { job->Finish(); });
        }
        job->Finish();
        for (std::thread& thread : threads) {
            thread.join();
        }
    }
    INFO(block_width << "x" << block_height << " bc1=" << bc1 << " seed=" << seed);
    const std::vector<u8> got = FinishJob(run);
    CHECK(got == expected);
}

void CheckQueuedGroup(u32 first_size, u32 count, bool allow_invalid) {
    struct Pending {
        Running run;
        std::vector<u8> expected;
        u32 block_width{};
        u32 block_height{};
        bool bc1{};
    };
    std::vector<Pending> pending;
    pending.reserve(size_t{count} * 2);
    for (u32 i = 0; i < count; ++i) {
        const auto& size = kBlockSizes[first_size + i];
        for (const bool bc1 : {true, false}) {
            const u64 seed = 0x5452414E00ULL + size[0] * 32 + size[1] * 2 + (bc1 ? 1 : 0);
            const Chain chain = MakeChain(kBaseWidth, kBaseHeight, kLayers, size[0], size[1], bc1,
                                          seed, allow_invalid);
            Pending item;
            item.expected =
                Reference(chain.input, chain.mips, size[0], size[1], bc1, chain.output_size);
            item.block_width = size[0];
            item.block_height = size[1];
            item.bc1 = bc1;
            item.run = StartJob(chain, size[0], size[1], bc1);
            Job::Queue(item.run.job);
            pending.push_back(std::move(item));
        }
    }
    for (Pending& item : pending) {
        const std::vector<u8> got = FinishJob(item.run);
        INFO(item.block_width << "x" << item.block_height << " bc1=" << item.bc1);
        CHECK(got == item.expected);
    }
}

void CopyTightRgba(std::span<const u8> padded, size_t pitch, u32 width, u32 height,
                   std::span<u8> tight) {
    for (u32 y = 0; y < height; ++y) {
        std::memcpy(tight.data() + size_t{y} * width * 4, padded.data() + size_t{y} * pitch,
                    size_t{width} * 4);
    }
}

void CopyTightBc(std::span<const u8> padded, size_t pitch, u32 cols, u32 rows, u32 bytes,
                 std::span<u8> tight) {
    for (u32 row = 0; row < rows; ++row) {
        std::memcpy(tight.data() + size_t{row} * cols * bytes, padded.data() + size_t{row} * pitch,
                    size_t{cols} * bytes);
    }
}

bool GuardsHold(std::span<const u8> buffer, size_t used) {
    return std::all_of(buffer.begin() + static_cast<std::ptrdiff_t>(used), buffer.end(),
                       [](u8 byte) { return byte == kGuard; });
}

void CheckTileAgainstWhole(u32 width, u32 height, u32 block_width, u32 block_height, u32 tile_x,
                           u32 tile_y, u32 tile_w, u32 tile_h, bool padded) {
    const u32 cols = Common::DivCeil(width, block_width);
    const u32 rows = Common::DivCeil(height, block_height);
    const size_t tight_block_pitch = size_t{cols} * 16;
    const size_t block_pitch = padded ? tight_block_pitch + 16 : tight_block_pitch;
    const size_t tight_rgba_pitch = size_t{width} * 4;
    const size_t rgba_pitch = padded ? tight_rgba_pitch + 16 : tight_rgba_pitch;
    const u32 bc_cols = Common::DivCeil(width, 4U);
    const u32 bc_rows = Common::DivCeil(height, 4U);

    std::vector<u8> tight_blocks(AstcLayerBytes(width, height, block_width, block_height));
    std::mt19937_64 rng(0x54494C4500ULL + width * 16 + height + block_width + block_height);
    FillBlocks(tight_blocks, rng, false);

    std::vector<u8> blocks(block_pitch * rows, 0);
    for (u32 row = 0; row < rows; ++row) {
        std::memcpy(blocks.data() + size_t{row} * block_pitch,
                    tight_blocks.data() + size_t{row} * tight_block_pitch, tight_block_pitch);
    }

    std::vector<u8> whole_rgba(size_t{width} * height * 4);
    Tegra::Texture::ASTC::Decompress(tight_blocks, width, height, 1, block_width, block_height,
                                     whole_rgba);

    std::vector<u8> tile_rgba(rgba_pitch * height + 64, kGuard);
    Tegra::Texture::ASTC::DecompressTile(blocks.data(), block_pitch, width, height, block_width,
                                         block_height, tile_rgba.data(), rgba_pitch);
    CHECK(GuardsHold(tile_rgba, rgba_pitch * height));
    if (padded) {
        for (u32 y = 0; y < height; ++y) {
            CHECK(std::all_of(tile_rgba.begin() + static_cast<std::ptrdiff_t>(y * rgba_pitch +
                                                                              tight_rgba_pitch),
                              tile_rgba.begin() + static_cast<std::ptrdiff_t>((y + 1) * rgba_pitch),
                              [](u8 byte) { return byte == kGuard; }));
        }
    }
    std::vector<u8> packed_rgba(whole_rgba.size());
    CopyTightRgba(tile_rgba, rgba_pitch, width, height, packed_rgba);
    CHECK(packed_rgba == whole_rgba);

    REQUIRE(tile_x % block_width == 0);
    REQUIRE(tile_y % block_height == 0);
    REQUIRE(tile_x % 4 == 0);
    REQUIRE(tile_y % 4 == 0);
    REQUIRE(tile_x + tile_w <= width);
    REQUIRE(tile_y + tile_h <= height);
    const u32 block_x = tile_x / block_width;
    const u32 block_y = tile_y / block_height;
    std::vector<u8> sub_rgba(rgba_pitch * height + 64, kGuard);
    Tegra::Texture::ASTC::DecompressTile(
        blocks.data() + size_t{block_y} * block_pitch + size_t{block_x} * 16, block_pitch, tile_w,
        tile_h, block_width, block_height,
        sub_rgba.data() + size_t{tile_y} * rgba_pitch + size_t{tile_x} * 4, rgba_pitch);
    CHECK(GuardsHold(sub_rgba, rgba_pitch * height));
    for (u32 y = 0; y < tile_h; ++y) {
        const u8* const got =
            sub_rgba.data() + size_t{tile_y + y} * rgba_pitch + size_t{tile_x} * 4;
        const u8* const want = whole_rgba.data() + (size_t{tile_y + y} * width + tile_x) * 4;
        CHECK(std::memcmp(got, want, size_t{tile_w} * 4) == 0);
        if (tile_x > 0) {
            CHECK(std::all_of(sub_rgba.begin() + static_cast<std::ptrdiff_t>(
                                                    size_t{tile_y + y} * rgba_pitch),
                              sub_rgba.begin() + static_cast<std::ptrdiff_t>(
                                                    size_t{tile_y + y} * rgba_pitch + tile_x * 4),
                              [](u8 byte) { return byte == kGuard; }));
        }
        const size_t after = size_t{tile_y + y} * rgba_pitch + size_t{tile_x + tile_w} * 4;
        const size_t row_end = size_t{tile_y + y} * rgba_pitch + rgba_pitch;
        CHECK(std::all_of(sub_rgba.begin() + static_cast<std::ptrdiff_t>(after),
                          sub_rgba.begin() + static_cast<std::ptrdiff_t>(row_end),
                          [](u8 byte) { return byte == kGuard; }));
    }
    for (u32 y = 0; y < height; ++y) {
        if (y >= tile_y && y < tile_y + tile_h) {
            continue;
        }
        CHECK(std::all_of(sub_rgba.begin() + static_cast<std::ptrdiff_t>(size_t{y} * rgba_pitch),
                          sub_rgba.begin() + static_cast<std::ptrdiff_t>(size_t{y + 1} * rgba_pitch),
                          [](u8 byte) { return byte == kGuard; }));
    }

    std::vector<u8> padded_rgba(rgba_pitch * height, 0);
    for (u32 y = 0; y < height; ++y) {
        std::memcpy(padded_rgba.data() + size_t{y} * rgba_pitch,
                    whole_rgba.data() + size_t{y} * tight_rgba_pitch, tight_rgba_pitch);
    }

    for (const bool bc1 : {true, false}) {
        const u32 bytes = bc1 ? 8U : 16U;
        const size_t tight_bc_pitch = size_t{bc_cols} * bytes;
        const size_t bc_pitch = padded ? tight_bc_pitch + 16 : tight_bc_pitch;
        std::vector<u8> whole_bc(BcLayerBytes(width, height, bc1));
        if (bc1) {
            Tegra::Texture::BCN::CompressBC1(whole_rgba, width, height, 1, whole_bc);
        } else {
            Tegra::Texture::BCN::CompressBC3(whole_rgba, width, height, 1, whole_bc);
        }

        std::vector<u8> tile_bc(bc_pitch * bc_rows + 64, kGuard);
        if (bc1) {
            Tegra::Texture::BCN::CompressTileBC1(padded_rgba.data(), rgba_pitch, width, height,
                                                 tile_bc.data(), bc_pitch);
        } else {
            Tegra::Texture::BCN::CompressTileBC3(padded_rgba.data(), rgba_pitch, width, height,
                                                 tile_bc.data(), bc_pitch);
        }
        CHECK(GuardsHold(tile_bc, bc_pitch * bc_rows));
        std::vector<u8> packed_bc(whole_bc.size());
        CopyTightBc(tile_bc, bc_pitch, bc_cols, bc_rows, bytes, packed_bc);
        CHECK(packed_bc == whole_bc);

        const u32 bc_x = tile_x / 4;
        const u32 bc_y = tile_y / 4;
        const u32 bc_w = Common::DivCeil(tile_w, 4U);
        const u32 bc_h = Common::DivCeil(tile_h, 4U);
        std::vector<u8> sub_bc(bc_pitch * bc_rows + 64, kGuard);
        const u8* const rgba_tile =
            padded_rgba.data() + size_t{tile_y} * rgba_pitch + size_t{tile_x} * 4;
        u8* const bc_tile = sub_bc.data() + size_t{bc_y} * bc_pitch + size_t{bc_x} * bytes;
        if (bc1) {
            Tegra::Texture::BCN::CompressTileBC1(rgba_tile, rgba_pitch, tile_w, tile_h, bc_tile,
                                                 bc_pitch);
        } else {
            Tegra::Texture::BCN::CompressTileBC3(rgba_tile, rgba_pitch, tile_w, tile_h, bc_tile,
                                                 bc_pitch);
        }
        CHECK(GuardsHold(sub_bc, bc_pitch * bc_rows));
        for (u32 row = 0; row < bc_h; ++row) {
            const u8* const got = sub_bc.data() + size_t{bc_y + row} * bc_pitch + size_t{bc_x} * bytes;
            const u8* const want =
                whole_bc.data() + size_t{bc_y + row} * tight_bc_pitch + size_t{bc_x} * bytes;
            CHECK(std::memcmp(got, want, size_t{bc_w} * bytes) == 0);
            if (bc_x > 0) {
                CHECK(std::all_of(sub_bc.begin() + static_cast<std::ptrdiff_t>(
                                                      size_t{bc_y + row} * bc_pitch),
                                  sub_bc.begin() + static_cast<std::ptrdiff_t>(
                                                      size_t{bc_y + row} * bc_pitch + bc_x * bytes),
                                  [](u8 byte) { return byte == kGuard; }));
            }
            const size_t after = size_t{bc_y + row} * bc_pitch + size_t{bc_x + bc_w} * bytes;
            const size_t row_end = size_t{bc_y + row} * bc_pitch + bc_pitch;
            CHECK(std::all_of(sub_bc.begin() + static_cast<std::ptrdiff_t>(after),
                              sub_bc.begin() + static_cast<std::ptrdiff_t>(row_end),
                              [](u8 byte) { return byte == kGuard; }));
        }
        for (u32 row = 0; row < bc_rows; ++row) {
            if (row >= bc_y && row < bc_y + bc_h) {
                continue;
            }
            CHECK(std::all_of(sub_bc.begin() + static_cast<std::ptrdiff_t>(size_t{row} * bc_pitch),
                              sub_bc.begin() + static_cast<std::ptrdiff_t>(size_t{row + 1} * bc_pitch),
                              [](u8 byte) { return byte == kGuard; }));
        }
    }
}

} // Anonymous namespace

TEST_CASE("ASTC transcode matches decode then compress", "[astc_transcode]") {
#ifdef NDEBUG
    constexpr bool allow_invalid = true;
#else
    constexpr bool allow_invalid = false;
#endif
    for (const auto& size : kBlockSizes) {
        for (const bool bc1 : {true, false}) {
            const u64 seed = 0x4153544300ULL + size[0] * 32 + size[1] * 2 + (bc1 ? 1 : 0);
            CheckChain(size[0], size[1], bc1, seed, allow_invalid, false, false);
        }
    }
}

TEST_CASE("ASTC transcode queue and finish matches decode then compress", "[astc_transcode]") {
#ifdef NDEBUG
    constexpr bool allow_invalid = true;
#else
    constexpr bool allow_invalid = false;
#endif
    for (u32 first = 0; first < kBlockSizes.size(); first += 3) {
        const u32 count = (std::min)(3U, static_cast<u32>(kBlockSizes.size()) - first);
        CheckQueuedGroup(first, count, allow_invalid);
    }
}

TEST_CASE("ASTC transcode work from several threads matches decode then compress",
          "[astc_transcode]") {
#ifdef NDEBUG
    constexpr bool allow_invalid = true;
#else
    constexpr bool allow_invalid = false;
#endif
    CheckChain(4, 4, true, 0x5448524401ULL, allow_invalid, true, true);
    CheckChain(8, 8, false, 0x5448524402ULL, allow_invalid, true, true);
    CheckChain(12, 12, true, 0x5448524403ULL, allow_invalid, true, true);
    CheckChain(5, 4, false, 0x5448524404ULL, allow_invalid, true, true);
}

TEST_CASE("ASTC transcode one tile at a time matches decode then compress", "[astc_transcode]") {
    const Chain chain = MakeChain(kBaseWidth, kBaseHeight, kLayers, 5, 5, false, 0x4F4E4501ULL,
                                  false);
    Running run = StartJob(chain, 5, 5, false);
    size_t tiles = 0;
    CHECK_FALSE(run.job->Done());
    while (run.job->WorkOnce()) {
        ++tiles;
    }
    CHECK(tiles > 1);
    CHECK(run.job->Done());
    CHECK(FinishJob(run) ==
          Reference(chain.input, chain.mips, 5, 5, false, chain.output_size));
}

TEST_CASE("ASTC transcode helpers convert a queued job on their own", "[astc_transcode]") {
    const Chain chain = MakeChain(kBaseWidth, kBaseHeight, kLayers, 5, 5, false, 0x48454C5001ULL,
                                  false);
    Running run = StartJob(chain, 5, 5, false);
    Job::Queue(run.job);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!run.job->Done() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(run.job->Done());
    CHECK(FinishJob(run) ==
          Reference(chain.input, chain.mips, 5, 5, false, chain.output_size));
}

TEST_CASE("ASTC transcode fills larger mips from the first one", "[astc_transcode]") {
    constexpr u32 levels = 2;
    // Odd sizes: the last blocks of the larger mips lie outside the smaller one.
    constexpr std::array<std::array<u32, 2>, 3> sizes{{{1027, 259}, {512, 512}, {21, 5}}};
    std::mt19937_64 rng{0x46494C4C01ULL};
    for (const auto [width, height] : sizes) {
        for (const bool bc1 : {true, false}) {
            CAPTURE(width, height, bc1);
            const u32 small_width = MipDim(width, levels);
            const u32 small_height = MipDim(height, levels);
            const u32 blocks_x = Common::DivCeil(small_width, 4U);
            const u32 blocks_y = Common::DivCeil(small_height, 4U);
            Common::ScratchBuffer<u8> input(size_t{blocks_x} * blocks_y * kLayers * 16);
            for (size_t i = 0; i < input.size(); i += 16) {
                WriteVoidExtent(input.data() + i, rng);
            }
            const std::vector<u8> source(input.begin(), input.end());
            const size_t block_bytes = bc1 ? 8 : 16;
            std::array<size_t, levels + 1> offsets{};
            for (u32 level = 0; level < levels; ++level) {
                offsets[level + 1] =
                    offsets[level] +
                    BcLayerBytes(MipDim(width, level), MipDim(height, level), bc1) * kLayers;
            }
            const size_t size =
                offsets[levels] + BcLayerBytes(small_width, small_height, bc1) * kLayers;
            Running run{std::vector<u8>(size + 64, kGuard), nullptr};
            run.job = std::make_shared<Job>(
                std::move(input), std::span<u8>(run.output.data(), size),
                std::vector<Job::Mip>{{0, offsets[levels], small_width, small_height, kLayers}}, 4,
                4, bc1,
                std::vector<Job::Fill>{{offsets[0], width, height, 2},
                                       {offsets[1], MipDim(width, 1), MipDim(height, 1), 1}});
            Job::Queue(run.job);
            const std::vector<u8> output = FinishJob(run);

            size_t wrong = 0;
            for (u32 level = 0; level < levels; ++level) {
                const u32 fill_x = Common::DivCeil(MipDim(width, level), 4U);
                const u32 fill_y = Common::DivCeil(MipDim(height, level), 4U);
                for (u32 i = 0; i < fill_x * fill_y * kLayers; ++i) {
                    const u32 x = (std::min)((i % fill_x) >> (levels - level), blocks_x - 1);
                    const u32 y =
                        (std::min)((i / fill_x % fill_y) >> (levels - level), blocks_y - 1);
                    const u32 layer = i / fill_x / fill_y;
                    const u8* color =
                        source.data() + ((size_t{layer} * blocks_y + y) * blocks_x + x) * 16 + 8;
                    const u8* block = output.data() + offsets[level] + i * block_bytes;
                    const u8* rgb = bc1 ? block : block + 8;
                    const u32 c0 = rgb[0] | u32{rgb[1]} << 8;
                    const auto near = [](u32 value, u32 max, u32 expected) {
                        const int error = static_cast<int>(value * 255 / max) -
                                          static_cast<int>(expected);
                        return error >= -9 && error <= 9;
                    };
                    const bool right =
                        near(c0 >> 11, 31, color[1]) && near(c0 >> 5 & 63, 63, color[3]) &&
                        near(c0 & 31, 31, color[5]) && std::memcmp(rgb, rgb + 2, 2) == 0 &&
                        std::all_of(rgb + 4, rgb + 8,
                                    [&](u8 byte) {
                                        // BC1 has no alpha but a transparent selector.
                                        const bool clear = bc1 && color[7] < 128;
                                        return byte == (clear ? 0xFF : 0);
                                    }) &&
                        (bc1 || (near(block[0], 255, color[7]) && block[0] == block[1] &&
                                 std::all_of(block + 2, block + 8,
                                             [](u8 byte) { return byte == 0; })));
                    wrong += right ? 0 : 1;
                }
            }
            CHECK(wrong == 0);
        }
    }
}

TEST_CASE("ASTC transcode finishes a job in the background", "[astc_transcode]") {
    const Chain chain = MakeChain(kBaseWidth, kBaseHeight, kLayers, 5, 5, false, 0x4241434BULL,
                                  false);
    const auto make = [&](std::vector<u8>& output) {
        Common::ScratchBuffer<u8> input(chain.input.size());
        std::ranges::copy(chain.input, input.begin());
        return std::make_shared<Job>(std::move(input), std::span<u8>(output), chain.mips, 5, 5,
                                     false, std::vector<Job::Fill>{}, false);
    };
    const std::vector<u8> expected =
        Reference(chain.input, chain.mips, 5, 5, false, chain.output_size);
    std::vector<u8> output(chain.output_size);
    {
        // Helpers stay away from it while an urgent job is unfinished.
        Running urgent = StartJob(chain, 5, 5, false);
        const auto job = make(output);
        Job::FinishInBackground(job);
        CHECK(job->Done());
        CHECK_FALSE(urgent.job->Done());
        CHECK(output == expected);
    }
    std::ranges::fill(output, u8{});
    const auto job = make(output);
    Job::FinishInBackground(job);
    CHECK(job->Done());
    CHECK(output == expected);
}

TEST_CASE("ASTC transcode counts the tiles of unfinished jobs", "[astc_transcode]") {
    const Chain chain = MakeChain(kBaseWidth, kBaseHeight, kLayers, 5, 5, false, 0x434F554EULL,
                                  false);
    const std::vector<Job::Mip> none;
    const std::vector<Job::Mip> huge{{0, 0, 16384, 16384, 64}};
    CHECK_FALSE(Job::WouldStall(none, 5));
    CHECK(Job::WouldStall(huge, 5));
    {
        std::vector<Running> runs;
        for (u32 i = 0; i < 4096 && !Job::WouldStall(none, 5); ++i) {
            runs.push_back(StartJob(chain, 5, 5, false));
        }
        CHECK(Job::WouldStall(none, 5));
        runs.pop_back(); // Never finished
        CHECK_FALSE(Job::WouldStall(none, 5));
        for (Running& run : runs) {
            run.job->Finish();
        }
        CHECK_FALSE(Job::WouldStall(none, 5));
    }
    CHECK_FALSE(Job::WouldStall(none, 5));
}

TEST_CASE("ASTC transcode drops a queued job without a finish", "[astc_transcode]") {
    const Chain chain = MakeChain(kBaseWidth, kBaseHeight, kLayers, 4, 4, true, 0x44524F5001ULL,
                                  false);
    Running run = StartJob(chain, 4, 4, true);
    const std::weak_ptr<Job> weak = run.job;
    Job::Queue(run.job);
    run.job.reset();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!weak.expired() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    // Preserve the timeout result, but finish any writes before the assertion can free
    // the output buffer borrowed by the helpers.
    const auto timed_out = weak.lock();
    if (timed_out) {
        timed_out->Finish();
    }
    REQUIRE_FALSE(timed_out);
}

TEST_CASE("ASTC transcode hands out the input buffer of a finished job", "[astc_transcode]") {
    while (Job::TakeSpareInput().capacity() != 0) {
    }
    const Chain chain = MakeChain(64, 64, 1, 4, 4, true, 0x5350415245ULL, false);
    Running run = StartJob(chain, 4, 4, true);
    run.job->Finish();
    // Helpers of earlier tests may still hand in theirs.
    bool found = false;
    for (size_t capacity; (capacity = Job::TakeSpareInput().capacity()) != 0;) {
        found |= capacity == chain.input.size();
    }
    CHECK(found);
}

TEST_CASE("ASTC transcode finish without queue matches decode then compress", "[astc_transcode]") {
#ifdef NDEBUG
    constexpr bool allow_invalid = true;
#else
    constexpr bool allow_invalid = false;
#endif
    CheckChain(6, 5, true, 0x46494E4901ULL, allow_invalid, false, false);
    CheckChain(10, 8, false, 0x46494E4902ULL, allow_invalid, false, false);
    CheckChain(4, 4, false, 0x46494E4903ULL, allow_invalid, false, false);
}

TEST_CASE("ASTC and BC tile functions match the whole image", "[astc_transcode]") {
    CheckTileAgainstWhole(483, 135, 4, 4, 16, 8, 32, 16, false);
    CheckTileAgainstWhole(483, 135, 5, 4, 20, 8, 20, 16, true);
    CheckTileAgainstWhole(483, 135, 8, 8, 16, 16, 40, 24, false);
    CheckTileAgainstWhole(483, 135, 12, 12, 24, 12, 36, 24, true);
    CheckTileAgainstWhole(483, 135, 4, 4, 480, 132, 3, 3, false);
    CheckTileAgainstWhole(483, 135, 5, 4, 480, 132, 3, 3, true);
    CheckTileAgainstWhole(64, 64, 4, 4, 0, 0, 64, 64, true);
    CheckTileAgainstWhole(1, 1, 4, 4, 0, 0, 1, 1, false);
}
