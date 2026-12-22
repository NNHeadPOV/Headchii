// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include "video_core/textures/bcn.h"
#include "video_core/textures/astc_v2.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <exception>
#include <random>
#include <span>
#include <thread>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <memory>
#include <string>
#include "common/page_table.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/texture_cache/image_info.h"
#include "common/cityhash.h"
#include "video_core/texture_cache/prefault_pages.h"
#include "video_core/texture_cache/texture_cache_base.h"
#include "video_core/texture_cache/opacity_inplace.h"
#include "video_core/texture_cache/util.h"
#include "video_core/textures/astc.h"
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#undef LoadString
#endif
#include "astc_reference.inc"

namespace {
namespace Current = Tegra::Texture::ASTC;
namespace Reference = Tegra::Texture::ASTC::Baseline;

TEST_CASE("Endpoint quantization covers the full interpolation range", "[astc_port]") {
    for (u32 c = 0; c <= 65535; ++c) {
        const u32 original = c == 65535 ? 255 : static_cast<u32>(255.0 * (c / 65536.0) + 0.5);
        REQUIRE(original == ((c * 255 + 32768) >> 16));
    }
}

TEST_CASE("ASTC decoded bytes match 1.3 for cropped two-layer images", "[astc_port]") {
    constexpr std::array<std::array<u32, 2>, 14> sizes{{
        {4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},
        {10,5},{10,6},{10,8},{10,10},{12,10},{12,12}}};
    std::mt19937 random{703};
    for (const auto& [bw, bh] : sizes) {
        const u32 w = 32 * bw - 1, h = 32 * bh - 2;
        CAPTURE(bw, bh);
        std::vector<u8> data(2048 * 16);
        for (u32 i = 0; i < 2048; ++i) {
            u8* block = data.data() + 16 * i;
            for (u32 j = 0; j < 16; ++j) {
                block[j] = static_cast<u8>(random());
            }
            // 4x4 weight grid, 32 bits per plane. Keep multi-partition
            // endpoint counts in range and use a common mode for all partitions.
            const u32 parts = 1 + i % 4;
            const u32 mode = (i / 4) % (parts == 1 ? 16 : (parts == 2 ? 12 : 8));
            const u32 dual = (parts == 1 && i % 128 >= 64) ? 0x400 : 0;
            const u32 low = 0x42 | dual | ((parts - 1) << 11) |
                            (parts == 1 ? (mode << 13) | (random() & 0xfffe0000U)
                                        : ((random() & 1023) << 13) | (mode << 25));
            std::memcpy(block, &low, sizeof(low));
            if (i % 127 == 0) {
                std::fill_n(block, 8, u8{255});
                block[0] = 0xfc;
                block[1] = 0xfd;
            }
        }
        std::vector<u8> expected(w * h * 8, 0x35), actual(w * h * 8, 0xa3);
        Reference::Decompress(data, w, h, 2, bw, bh, expected);
        Current::DecompressV2(data, w, h, 2, bw, bh, actual);
        REQUIRE(std::equal(expected.begin(), expected.end(), actual.begin()));
        REQUIRE(std::adjacent_find(actual.begin(), actual.end(), std::not_equal_to<>{}) != actual.end());
    }
}

TEST_CASE("Alpha survives probes, tails and chunk boundaries", "[astc_port]") {
    for (size_t n : {0U, 15U, 16U, 131071U, 131072U, 131088U, 1048583U}) {
        CAPTURE(n);
        std::vector<u8> data(n, 255);
        for (size_t j = 0; j + 16 <= n; j += 16) {
            data[j] = 0xfc;
            data[j + 1] = 0xfd;
        }
        REQUIRE(Reference::IsOpaque(data));
        REQUIRE(Current::IsOpaque(data));
        for (size_t pos : {size_t{0}, size_t{16}, size_t{65520}, size_t{65536},
                           size_t{65552}, size_t{131072}, (n >= 16 ? n / 16 * 16 - 16 : n)}) {
            if (pos + 16 > n) {
                continue;
            }
            CAPTURE(pos);
            data[pos + 15] = 0;
            REQUIRE_FALSE(Reference::IsOpaque(data));
            REQUIRE_FALSE(Current::IsOpaque(data));
            data[pos + 15] = 255;
        }
    }
}

// SPDX-License-Identifier: GPL-3.0-or-later
namespace BCN = Tegra::Texture::BCN;

std::vector<u8> TestBlocks(u32 w, u32 h, u32 layers, u32 bw, u32 bh) {
    std::mt19937 rng{w * 13 + h * 23 + bw * 37 + bh * 73};
    std::vector<u8> input(((w + bw - 1) / bw) * ((h + bh - 1) / bh) * layers * 16);
    for (size_t i = 0; i < input.size(); i += 16) {
        for (size_t j = 0; j < 16; ++j) {
            input[i + j] = static_cast<u8>(rng());
        }
        // A valid 4x4 weight grid and one partition, plus solid alpha boundaries.
        const u32 mode = 0x42 | ((rng() % 16) << 13) | (rng() & 0xfffe0000U);
        std::memcpy(input.data() + i, &mode, 4);
        if ((i / 16) % 11 == 0) {
            std::fill_n(input.data() + i, 8, u8{255});
            input[i] = 0xfc;
            input[i + 1] = 0xfd;
            input[i + 14] = input[i + 15] = ((i / 16) & 1) ? 127 : 128;
        }
    }
    return input;
}

TEST_CASE("Tiled BC output matches two-pass conversion across block and edge sizes", "[astc_port]") {
    constexpr std::array<std::array<u32, 2>, 14> sizes{{
        {4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},
        {10,5},{10,6},{10,8},{10,10},{12,10},{12,12}}};
    constexpr std::array<std::array<u32, 2>, 13> extents{{
        {1,1},{2,3},{4,4},{17,1},{1,89},{119,19},{120,20},{121,21},{239,43},{481,129},
        {120,120},{240,72},{384,48}}};
    for (const auto& [bw,bh] : sizes) {
        for (const auto& [w,h] : extents) {
            constexpr u32 layers = 3;
            auto input = TestBlocks(w,h,layers,bw,bh);
            std::vector<u8> rgba(w*h*layers*4);
            Reference::Decompress(input,w,h,layers,bw,bh,rgba);
            for (bool bc1 : {true, false}) {
                CAPTURE(w,h,bw,bh,bc1);
                const size_t size = ((w+3)/4)*((h+3)/4)*layers*(bc1 ? 8 : 16);
                std::vector<u8> before(size+32,0xb5), after(size+32,0xb5);
                std::fill_n(after.begin()+16,size,u8{0x57});
                (bc1 ? BCN::CompressBC1 : BCN::CompressBC3)(
                    rgba,w,h,layers,std::span{before}.subspan(16,size));
                Current::TranscodeBC(input,w,h,layers,bw,bh,bc1,std::span{after}.subspan(16,size));
                REQUIRE(std::equal(before.begin(), before.end(), after.begin()));
            }
        }
    }
}

TEST_CASE("Converted mip layouts and bytes agree for opaque, alpha and uncompressed", "[astc_port]") {
    using Mode = Settings::AstcDecodeMode;
    const auto method = GENERATE(Mode::Cpu, Mode::Gpu, Mode::CpuAsynchronous,
                                 Mode::CpuAsynchronousV2);
    const auto previous = Settings::values.accelerate_astc.GetValue();
    Settings::values.accelerate_astc.SetValue(method);
    SCOPE_EXIT { Settings::values.accelerate_astc.SetValue(previous); };
    CAPTURE(static_cast<u32>(method));
    using namespace VideoCommon;
    SCOPE_EXIT { Settings::SetAstcRecompressionOverride(std::nullopt); };
    for (auto setting : {Settings::AstcRecompression::Bc3, Settings::AstcRecompression::Bc1,
                         Settings::AstcRecompression::Uncompressed}) {
        Settings::SetAstcRecompressionOverride(setting);
        for (bool opaque : {false,true}) {
            ImageInfo info{};
            info.format = PixelFormat::ASTC_2D_4X4_UNORM;
            info.type = ImageType::e2D;
            info.size = {246,131,1};
            info.astc_opaque = opaque;
            info.resources.levels = 8;
            std::vector<BufferImageCopy> copies;
            std::vector<u8> input, expected;
            for (u32 l=0;l<8;++l) {
                const u32 w=(std::max)(1U,info.size.width>>l), h=(std::max)(1U,info.size.height>>l);
                auto data=TestBlocks(w,h,1,4,4);
                BufferImageCopy c{};
                c.image_extent={w,h,1};
                c.image_subresource.base_level=l;
                c.image_subresource.num_layers=1;
                c.buffer_row_length=(w+3)&~3U;
                c.buffer_image_height=(h+3)&~3U;
                c.buffer_offset=input.size();
                c.buffer_size=data.size();
                copies.push_back(c);
                input.insert(input.end(),data.begin(),data.end());
                std::vector<u8> rgba(w*h*4);
                Reference::Decompress(data,w,h,1,4,4,rgba);
                if (setting==Settings::AstcRecompression::Uncompressed) {
                    expected.insert(expected.end(),rgba.begin(),rgba.end());
                } else {
                    const bool bc1=opaque || setting==Settings::AstcRecompression::Bc1;
                    const auto offset=expected.size();
                    expected.resize(offset+data.size()/(bc1?2:1));
                    (bc1?BCN::CompressBC1:BCN::CompressBC3)(rgba,w,h,1,std::span{expected}.subspan(offset));
                }
            }
            auto layout=copies;
            ConvertedLayout(info,layout);
            std::vector<u8> actual(expected.size(),0x77);
            ConvertImage(input,info,actual,copies);
            REQUIRE(std::equal(expected.begin(),expected.end(),actual.begin()));
            for (size_t i=0;i<copies.size();++i) {
                REQUIRE(copies[i].buffer_offset==layout[i].buffer_offset);
                REQUIRE(copies[i].buffer_row_length==layout[i].buffer_row_length);
                REQUIRE(copies[i].buffer_image_height==layout[i].buffer_image_height);
                if (setting!=Settings::AstcRecompression::Uncompressed) {
                    REQUIRE(copies[i].buffer_size==layout[i].buffer_size);
                }
            }
        }
    }
}

TEST_CASE("Matched transcode timings", "[.tiles_timing]") {
    using Clock = std::chrono::steady_clock;
    // The same synthetic stream on both paths, including all mip tails.
    for (bool bc1 : {false,true}) {
        for (const u32 bw : {4U,8U}) {
            std::array<std::vector<u8>,10> levels;
            for (u32 i=0;i<levels.size();++i) {
                levels[i]=TestBlocks(512U>>i,512U>>i,1,bw,bw);
            }
            std::vector<u8> rgba(512*512*4), ref(512*512*2), result(ref.size());
            auto chain=[&](bool fused){
                auto start=Clock::now();
                size_t offset=0;
                for (u32 i=0;i<levels.size();++i) {
                    const u32 w=512U>>i;
                    if (fused) {
                        Current::TranscodeBC(levels[i],w,w,1,bw,bw,bc1,std::span{result}.subspan(offset));
                    } else {
                        Current::DecompressV2(levels[i],w,w,1,bw,bw,rgba);
                        (bc1?BCN::CompressBC1:BCN::CompressBC3)(rgba,w,w,1,std::span{ref}.subspan(offset));
                    }
                    offset+=((w+3)/4)*((w+3)/4)*(bc1?8:16);
                }
                return std::chrono::duration<double,std::micro>(Clock::now()-start).count();
            };
            chain(false);
            chain(true);
            std::array<double,30> old{}, tiled{};
            for (size_t i=0;i<old.size();++i) {
                if (i%2==0) { old[i]=chain(false); tiled[i]=chain(true); }
                else { tiled[i]=chain(true); old[i]=chain(false); }
                REQUIRE(std::equal(ref.begin(),ref.end(),result.begin()));
            }
            std::sort(old.begin(),old.end());
            std::sort(tiled.begin(),tiled.end());
            std::printf("chain 512 %u BC%d %.3f %.3f p90 %.3f %.3f\n",bw,bc1?1:3,
                        (old[14]+old[15])/2,(tiled[14]+tiled[15])/2,old[26],tiled[26]);
        }
    }
    for (const u32 w : {32U,128U,512U,1024U}) {
        for (const u32 bw : {4U,8U}) {
            auto data=TestBlocks(w,w,1,bw,bw);
            for (bool bc1 : {false,true}) {
                std::vector<u8> rgba(w*w*4), ref(w*w/(bc1?2:1)), result(ref.size());
                auto measure=[&](bool fused){
                    auto start=Clock::now();
                    const int n=w<=32?32:w<=128?8:1;
                    for (int j=0;j<n;++j) {
                        if (fused) {
                            Current::TranscodeBC(data,w,w,1,bw,bw,bc1,result);
                        } else {
                            Current::DecompressV2(data,w,w,1,bw,bw,rgba);
                            (bc1?BCN::CompressBC1:BCN::CompressBC3)(rgba,w,w,1,ref);
                        }
                    }
                    return std::chrono::duration<double,std::micro>(Clock::now()-start).count()/n;
                };
                measure(false);
                measure(true);
                REQUIRE(std::equal(ref.begin(),ref.end(),result.begin()));
                std::array<double,10> old{}, tiled{};
                for (size_t i=0;i<old.size();++i) {
                    if (i%2==0) { old[i]=measure(false); tiled[i]=measure(true); }
                    else { tiled[i]=measure(true); old[i]=measure(false); }
                    REQUIRE(std::equal(ref.begin(),ref.end(),result.begin()));
                }
                std::sort(old.begin(),old.end());
                std::sort(tiled.begin(),tiled.end());
                std::printf("timing %u %u BC%d %.3f %.3f\n", w,bw,bc1?1:3,
                            (old[4]+old[5])/2,(tiled[4]+tiled[5])/2);
            }
        }
    }
}

TEST_CASE("Shared first upload drains all mips with late and concurrent callers", "[astc_port]") {
    using Upload = Current::BCUpload;
    for (const auto& [bw,bh] : std::array<std::array<u32,2>,14>{{
            {4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},{10,5},{10,6},
            {10,8},{10,10},{12,10},{12,12}}}) {
        for (bool bc1 : {true,false}) {
            CAPTURE(bw,bh,bc1);
            std::vector<Upload::Mip> levels;
            std::vector<u8> data, expected;
            for (u32 l = 0; l < 9; ++l) {
                const u32 w = (std::max)(1U, 483U >> l);
                const u32 h = (std::max)(1U, 135U >> l);
                auto mip = TestBlocks(w,h,2,bw,bh);
                const size_t bytes = ((w+3)/4)*((h+3)/4)*2*(bc1 ? 8 : 16);
                levels.push_back({data.size(),expected.size(),bytes,w,h,2});
                data.insert(data.end(),mip.begin(),mip.end());
                std::vector<u8> rgba(w*h*2*4);
                Reference::Decompress(mip,w,h,2,bw,bh,rgba);
                expected.resize(expected.size()+bytes);
                (bc1 ? BCN::CompressBC1 : BCN::CompressBC3)(
                    rgba,w,h,2,std::span{expected}.last(bytes));
            }
            auto job = std::make_shared<Upload>(data,expected.size(),levels,bw,bh,bc1);
            const auto total = job->Pending();
            REQUIRE(total > 2);
            // Background starts. The recording worker can claim unfinished strips.
            REQUIRE(job->Help(1) == 1);
            REQUIRE(job->Help() == total-1);
            REQUIRE(job->Pending() == 0);
            REQUIRE(std::ranges::equal(job->Result(),expected));
            REQUIRE(job->Help() == 0);
            auto concurrent = std::make_shared<Upload>(
                std::move(data),expected.size(),std::move(levels),bw,bh,bc1);
            Common::ThreadWorker decoder{1,"CoopDecodeTest"};
            decoder.QueueWork([concurrent] {
                Upload::Drain(concurrent);
            });
            Upload::Drain(concurrent);
            // Read the result before joining the decoder to exercise publication.
            REQUIRE(std::ranges::equal(concurrent->Result(),expected));
            REQUIRE(concurrent->Pending() == 0);
            decoder.WaitForRequests();
        }
    }
}

TEST_CASE("Shared first upload rejects invalid spans and owns abandoned work", "[astc_port]") {
    using Upload = Current::BCUpload;
    const std::vector<u8> block(16);
    const std::vector<Upload::Mip> one{{0,0,16,4,4,1}};
    REQUIRE_THROWS_AS(Upload(block,15,one,4,4,false),std::bad_alloc);
    REQUIRE_THROWS_AS(Upload(std::vector<u8>(15),16,one,4,4,false),std::bad_alloc);
    REQUIRE_THROWS_AS(Upload(block,16,one,0,4,false),std::bad_alloc);
    auto overlap = one;
    overlap.push_back(one.front());
    REQUIRE_THROWS_AS(Upload(block,32,overlap,4,4,false),std::bad_alloc);
    auto pending = std::make_shared<Upload>(TestBlocks(4,4,1,4,4),16,one,4,4,false);
    std::weak_ptr<Upload> weak = pending;
    Common::ThreadWorker decoder{1,"AbandonTest"};
    decoder.QueueWork([pending] { pending->Help(); });
    pending.reset();
    decoder.WaitForRequests();
    REQUIRE(weak.expired());
}

TEST_CASE("Early jobs and Vulkan drain produce the same compressed bytes", "[astc_port]") {
    using Upload = Current::BCUpload;
    constexpr u32 w = 257, h = 127;
    for (bool bc1 : {false,true}) {
        auto data = TestBlocks(w,h,2,6,6);
        const size_t bytes = ((w+3)/4)*((h+3)/4)*2*(bc1 ? 8 : 16);
        std::vector<u8> rgba(w*h*2*4), expected(bytes);
        Reference::Decompress(data,w,h,2,6,6,rgba);
        (bc1 ? BCN::CompressBC1 : BCN::CompressBC3)(rgba,w,h,2,expected);
        std::vector<Upload::Mip> levels{{0,0,bytes,w,h,2}};
        std::vector<std::shared_ptr<Upload>> jobs;
        for (size_t i = 0; i < 24; ++i) {
            auto job = std::make_shared<Upload>(data,bytes,levels,6,6,bc1);
            Upload::Offer(job);
            if (i % 4) {
                jobs.push_back(std::move(job));
            }
        }
        for (const auto& job : jobs) {
            Upload::Drain(job);
            REQUIRE(std::ranges::equal(job->Result(),expected));
        }
    }
}

TEST_CASE("Vector BC conversion matches the scalar decoder and encoder for every block mode", "[astc_port]") {
    constexpr std::array<std::array<u32, 2>, 14> sizes{{
        {4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},
        {10,5},{10,6},{10,8},{10,10},{12,10},{12,12}}};
    std::mt19937 rng{1221};
    for (const auto& [bw,bh] : sizes) {
        // 128 x 128 blocks: all 2048 block modes, eight times each. Half have one partition.
        const u32 w = 128*bw-1, h = 128*bh-2;
        std::vector<u8> input(128*128*16);
        for (u32 i = 0; i < 128*128; ++i) {
            u8* block = input.data()+i*16;
            for (u32 j = 0; j < 16; ++j) {
                block[j] = static_cast<u8>(rng());
            }
            u32 low;
            std::memcpy(&low,block,4);
            low = (low & ~0x7FFU) | (i & 0x7FF);
            if ((i >> 11) & 1) {
                low &= ~0x1800U;
            }
            if ((i >> 12) & 1) {
                low &= ~0x1800000U; // One endpoint mode for all partitions
            }
            std::memcpy(block,&low,4);
        }
        std::vector<u8> rgba(size_t{w}*h*4);
        Reference::Decompress(input,w,h,1,bw,bh,rgba);
        for (bool bc1 : {false,true}) {
            CAPTURE(bw,bh,bc1);
            const size_t size = size_t{(w+3)/4}*((h+3)/4)*(bc1 ? 8 : 16);
            std::vector<u8> before(size), after(size+16,0xb5);
            (bc1 ? BCN::CompressBC1 : BCN::CompressBC3)(rgba,w,h,1,before);
            Current::TranscodeBC(input,w,h,1,bw,bh,bc1,std::span{after}.first(size));
            REQUIRE(std::equal(before.begin(),before.end(),after.begin()));
            REQUIRE(std::all_of(after.begin()+size,after.end(),[](u8 v) { return v == 0xb5; }));
        }
    }
}

TEST_CASE("Solid color, HDR and reserved void extents match the scalar path", "[astc_port]") {
    constexpr std::array<std::array<u32, 2>, 14> sizes{{
        {4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},
        {10,5},{10,6},{10,8},{10,10},{12,10},{12,12}}};
    std::mt19937 rng{1222};
    for (const auto& [bw,bh] : sizes) {
        for (const u32 crop : {0U,1U}) {
            // Three of four blocks are void extents: all eight mode variants, half of them opaque.
            const u32 w = 64*bw-crop, h = 64*bh-crop;
            std::vector<u8> input(64*64*16);
            for (u32 i = 0; i < 64*64; ++i) {
                u8* block = input.data()+i*16;
                for (u32 j = 0; j < 16; ++j) {
                    block[j] = static_cast<u8>(rng());
                }
                if (i % 4 != 0) {
                    block[0] = 0xfc;
                    block[1] = static_cast<u8>((rng() & 0xf0) | (i % 4 == 1 ? (rng() & 0x0e) : 0x0c) | 1);
                    if (rng() & 1) {
                        block[14] = block[15] = 0xff;
                    }
                }
            }
            std::vector<u8> rgba(size_t{w}*h*4);
            Reference::Decompress(input,w,h,1,bw,bh,rgba);
            for (bool bc1 : {false,true}) {
                CAPTURE(bw,bh,crop,bc1);
                const size_t size = size_t{(w+3)/4}*((h+3)/4)*(bc1 ? 8 : 16);
                std::vector<u8> before(size), after(size+16,0xb5);
                (bc1 ? BCN::CompressBC1 : BCN::CompressBC3)(rgba,w,h,1,before);
                Current::TranscodeBC(input,w,h,1,bw,bh,bc1,std::span{after}.first(size));
                REQUIRE(std::equal(before.begin(),before.end(),after.begin()));
                REQUIRE(std::all_of(after.begin()+size,after.end(),[](u8 v) { return v == 0xb5; }));
            }
        }
    }
}

TEST_CASE("Backlog finishes images in command order and skips abandoned ones", "[astc_port]") {
    using Upload = Current::BCUpload;
    using Backlog = Current::BCBacklog;
    Backlog backlog;
    Backlog::Lane lane{2};
    constexpr u32 w = 480, h = 160; // 160 strips
    const auto data = TestBlocks(w,h,1,4,4);
    const auto make = [&] {
        return std::make_shared<Upload>(data,size_t{w}*h,
            std::vector<Upload::Mip>{{0,0,size_t{w}*h,w,h,1}},4,4,false);
    };
    auto first = make(), dropped = make(), second = make(), last = make();
    const size_t strips = first->Pending();
    REQUIRE(strips == 160);
    for (const auto& job : {first,dropped,second,last}) {
        backlog.Push(job);
    }
    // The list does not keep an abandoned image alive.
    std::weak_ptr<Upload> gone = dropped;
    dropped.reset();
    REQUIRE(gone.expired());
    // A pool that declines leaves the place free. A full lane takes nobody else.
    REQUIRE(backlog.Summon(lane,4,[]() noexcept { return false; }) == 0);
    REQUIRE(backlog.Summon(lane,1,[]() noexcept { return true; }) == 1);
    REQUIRE(backlog.Summon(lane,4,[]() noexcept { return true; }) == 1);
    REQUIRE(backlog.Summon(lane,4,[]() noexcept { return true; }) == 0);
    {
        std::jthread one{[&] { backlog.Work(lane); }};
        // A later image may only have progress once the earlier one has no strips left to start.
        while (last->Pending()) {
            if (last->Pending() < strips) {
                REQUIRE(second->Pending() == 0);
            }
            if (second->Pending() < strips) {
                REQUIRE(first->Pending() == 0);
            }
        }
    }
    backlog.Work(lane); // The second place finds nothing and is given back.
    REQUIRE(lane.active == 0);
    REQUIRE(first->Pending() + second->Pending() == 0);
    REQUIRE(backlog.Summon(lane,4,[]() noexcept { return true; }) == 0);
}

TEST_CASE("Backlog never strands an image when its workers are leaving", "[astc_port]") {
    using Upload = Current::BCUpload;
    using Backlog = Current::BCBacklog;
    Backlog backlog;
    Backlog::Lane lane{2};
    const auto data = TestBlocks(4,4,1,4,4);
    std::vector<u8> expected(16);
    Current::TranscodeBC(data,4,4,1,4,4,false,expected);
    Common::ThreadWorker pool{2,"BacklogTest"};
    for (int i = 0; i < 20000; ++i) {
        auto job = std::make_shared<Upload>(data,16,std::vector<Upload::Mip>{{0,0,16,4,4,1}},4,4,false);
        backlog.Push(job);
        backlog.Summon(lane,1,[&]() noexcept {
            pool.QueueWork([&] { backlog.Work(lane); });
            return true;
        });
        // Nobody else converts it. A lost wake-up would hang here.
        REQUIRE(std::ranges::equal(job->Result(),expected));
    }
    pool.WaitForRequests();
    REQUIRE(lane.active == 0);
}
} // namespace

#include "video_core/renderer_vulkan/vk_prime_slot.h"
TEST_CASE("Only the live key and its verified record consume a prime", "[astc_port][prime]") {
    using Key = std::array<unsigned, 3>;
    const Key live{42, 64, 1};
    const int record = 5, other = 5;
    Vulkan::PrimeSlot<Key, int> slot{live, &record, std::make_unique<int>(83)};
    const auto* original = slot.ready.get();
    CHECK_FALSE(slot.Take(live, nullptr));
    CHECK_FALSE(slot.Take(live, &other));
    for (size_t i = 0; i < live.size(); ++i) {
        auto wrong = live;
        ++wrong[i];
        CHECK_FALSE(slot.Take(wrong, &record));
    }
    auto taken = slot.Take(live, &record);
    REQUIRE(taken.get() == original);
    CHECK(*taken == 83);
    CHECK_FALSE(slot.Take(live, &record));
}
TEST_CASE("Replacing a kept index drops unconsumed primes", "[astc_port][prime]") {
    int record{};
    using Owner = std::shared_ptr<int>;
    std::weak_ptr<int> observed;
    Vulkan::PrimeSlot<int, Owner> slot;
    CHECK_FALSE(slot.Take(3, &record));
    slot = {3, &record, std::make_unique<Owner>(std::make_shared<int>(42))};
    observed = *slot.ready;
    REQUIRE_FALSE(observed.expired());
    slot = {};
    CHECK(observed.expired());
    CHECK_FALSE(slot.Take(3, &record));
}

TEST_CASE("Prefault covers every page once and a late helper reads nothing", "[astc_port]") {
    using VideoCommon::PrefaultPages;
    SECTION("A caller alone finishes the range") {
        for (const size_t pages : {0U, 1U, 15U, 16U, 17U, 257U}) {
            CAPTURE(pages);
            std::vector<u8> memory(pages * PrefaultPages::PageSize + 1);
            PrefaultPages work{memory.data(), pages};
            work.Touch();
            work.Wait();
        }
    }
    SECTION("Late helpers never dereference the range") {
        // Already unreadable when the late helper runs: any read would crash.
        constexpr size_t Bytes = 33 * PrefaultPages::PageSize;
        void* const memory = VirtualAlloc(nullptr, Bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        REQUIRE(memory != nullptr);
        const auto work = std::make_shared<PrefaultPages>(static_cast<const u8*>(memory), 33);
        work->Touch();
        work->Wait();
        REQUIRE(VirtualFree(memory, 0, MEM_RELEASE));
        std::jthread late{[work] { work->Touch(); }};
        late.join();
        work->Wait();
    }
    SECTION("Many threads finish together and nobody reads after Wait") {
        for (int round = 0; round < 300; ++round) {
            constexpr size_t Bytes = 64 * PrefaultPages::PageSize;
            void* const memory =
                VirtualAlloc(nullptr, Bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            REQUIRE(memory != nullptr);
            const auto work = std::make_shared<PrefaultPages>(static_cast<const u8*>(memory), 64);
            std::vector<std::jthread> helpers;
            for (int i = 0; i < 3; ++i) {
                helpers.emplace_back([work] { work->Touch(); });
            }
            work->Touch();
            work->Wait();
            REQUIRE(VirtualFree(memory, 0, MEM_RELEASE)); // the helpers may still be running
        }
    }
}

TEST_CASE("Prefault maps a second view's pages and leaves the bytes alone", "[astc_port]") {
    REQUIRE_FALSE(VideoCommon::TexturePrefaultEnabled()); // off unless asked for
    constexpr size_t Page = VideoCommon::PrefaultPages::PageSize;
    constexpr size_t Pages = 96;
    const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                              static_cast<DWORD>(Pages * Page), nullptr);
    REQUIRE(section != nullptr);
    auto* const written = static_cast<u8*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0));
    REQUIRE(written != nullptr);
    std::mt19937 random{2043};
    std::generate_n(written, Pages * Page, [&] { return static_cast<u8>(random()); });
    const std::vector<u8> expected(written, written + Pages * Page);
    const auto mapped = [&](const u8* view) {
        std::vector<PSAPI_WORKING_SET_EX_INFORMATION> info(Pages);
        for (size_t i = 0; i < Pages; ++i) {
            info[i].VirtualAddress = const_cast<u8*>(view) + i * Page;
        }
        REQUIRE(K32QueryWorkingSetEx(GetCurrentProcess(), info.data(),
                                     static_cast<DWORD>(info.size() * sizeof(info[0]))));
        std::vector<bool> valid(Pages);
        for (size_t i = 0; i < Pages; ++i) {
            valid[i] = info[i].VirtualAttributes.Valid != 0;
        }
        return valid;
    };
    // An unaligned range: it reads its first and last page and no page outside.
    const size_t first = 2 * Page + 1234;
    const size_t size = 70 * Page;
    size_t shared = 0;
    for (int round = 0; round < 50; ++round) {
        const auto* const view = static_cast<const u8*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0));
        REQUIRE(view != nullptr);
        const std::vector<bool> before = mapped(view);
        REQUIRE(std::count(before.begin(), before.end(), true) == 0);
        if (VideoCommon::PrefaultHostPages(view + first, size)) {
            ++shared;
            const std::vector<bool> after = mapped(view);
            for (size_t i = 0; i < Pages; ++i) {
                CAPTURE(round, i);
                REQUIRE(after[i] == (i >= 2 && i <= 72));
            }
        }
        REQUIRE(std::equal(expected.begin(), expected.end(), view));
        REQUIRE(UnmapViewOfFile(view));
    }
    CHECK(shared > 0); // false only while the helper is still leaving the last range
    REQUIRE(UnmapViewOfFile(written));
    REQUIRE(CloseHandle(section));
}

TEST_CASE("Prefault timings on a second view", "[.prefault_timing]") {
    // First read of a texture through a fresh view: the plain copy against the prefault, then the
    // copy. Alternating, medians, with a pause for other work between textures.
    constexpr size_t Section = 64 * 1024 * 1024;
    const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                              static_cast<DWORD>(Section), nullptr);
    REQUIRE(section != nullptr);
    auto* const written = static_cast<u8*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0));
    REQUIRE(written != nullptr);
    std::memset(written, 0x5a, Section);
    std::vector<u8> copy(4 * 1024 * 1024, 1);
    using Clock = std::chrono::steady_clock;
    for (const size_t size : {64U << 10, 128U << 10, 256U << 10, 512U << 10, 1U << 20, 4U << 20}) {
        std::array<std::vector<double>, 2> times;
        size_t busy = 0;
        for (int round = 0; round < 24; ++round) {
            const auto* const view =
                static_cast<const u8*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0));
            REQUIRE(view != nullptr);
            const size_t count = (std::min)(Section / size, size_t{32});
            for (size_t i = 0; i < count; ++i) {
                const bool prefault = ((i + static_cast<size_t>(round)) & 1) != 0;
                const auto start = Clock::now();
                if (prefault) {
                    busy += !VideoCommon::PrefaultHostPages(view + i * size, size);
                }
                std::memcpy(copy.data(), view + i * size, size);
                const auto end = Clock::now();
                times[prefault].push_back(
                    std::chrono::duration<double, std::micro>(end - start).count());
                while (Clock::now() - end < std::chrono::microseconds{150}) {
                }
            }
            REQUIRE(UnmapViewOfFile(view));
        }
        for (auto& list : times) {
            std::sort(list.begin(), list.end());
        }
        std::printf("%5zu KiB: plain %.0f us (p90 %.0f), prefault %.0f us (p90 %.0f), busy %zu/%zu\n",
                    size >> 10, times[0][times[0].size() / 2], times[0][times[0].size() * 9 / 10],
                    times[1][times[1].size() / 2], times[1][times[1].size() * 9 / 10], busy,
                    times[1].size());
    }
    REQUIRE(UnmapViewOfFile(written));
    REQUIRE(CloseHandle(section));
}

TEST_CASE("CPU Asynchronous V2 is the last ASTC decoding method", "[astc_port]") {
    using Mode = Settings::AstcDecodeMode;
    using Meta = Settings::EnumMetadata<Mode>;
    // Saved settings hold these numbers.
    STATIC_REQUIRE(static_cast<u32>(Mode::Cpu) == 0);
    STATIC_REQUIRE(static_cast<u32>(Mode::Gpu) == 1);
    STATIC_REQUIRE(static_cast<u32>(Mode::CpuAsynchronous) == 2);
    STATIC_REQUIRE(static_cast<u32>(Mode::CpuAsynchronousV2) == 3);
    REQUIRE(Meta::GetFirst() == Mode::Cpu);
    REQUIRE(Meta::GetLast() == Mode::CpuAsynchronousV2);
    REQUIRE(Meta::Canonicalizations().size() == 4);

    // The program's own settings object, reached as the menu and the config file reach it.
    Settings::BasicSetting& setting = Settings::values.accelerate_astc;
    REQUIRE(setting.DefaultToString() == "1");
    const std::string previous = setting.ToString();
    SCOPE_EXIT { setting.LoadString(previous); };
    for (u32 i = 0; i < 4; ++i) {
        setting.LoadString(std::to_string(i));
        CHECK(setting.ToString() == std::to_string(i));
        CHECK(Settings::values.accelerate_astc.GetValue() == static_cast<Mode>(i));
    }
    setting.LoadString("4");
    CHECK(setting.ToString() == "3");

    // Per-game settings.
    auto values = std::make_unique<Settings::Values>();
    values->accelerate_astc.SetGlobal(false);
    values->accelerate_astc.SetValue(Mode::CpuAsynchronousV2);
    CHECK(values->accelerate_astc.GetValue() == Mode::CpuAsynchronousV2);
    CHECK(values->accelerate_astc.GetValue(true) == Mode::Gpu);
}

TEST_CASE("A slow compute dispatch selects a full key including workgroup size", "[astc_port][prime]") {
    struct Key {
        u64 program;
        u32 shared;
        std::array<u32, 3> group;
    };
    static_assert(sizeof(Key) == 24);
    Key key{0x120d944e008c60d0ULL, 1536, {128, 1, 1}};
    const auto listed = [&] {
        const auto hash = Common::CityHash64(reinterpret_cast<const char*>(&key), sizeof(key));
        return std::count(Vulkan::PrimeCompute.begin(), Vulkan::PrimeCompute.end(), hash);
    };
    CHECK(listed() == 1);
    key.group[0] = 64;
    CHECK(listed() == 0);
}

TEST_CASE("Prepared compute variants stay separate and one-shot", "[astc_port][prime]") {
    using Group = Vulkan::PrimeVariants<int, int>;
    CHECK_FALSE(Group::Eligible(0, false));
    CHECK_FALSE(Group::Eligible(1, true));
    CHECK(Group::Eligible(1, false));
    CHECK(Group::Eligible(2, true));
    CHECK(Group::Eligible(3, false));
    CHECK(Group::Eligible(3, true));
    CHECK_FALSE(Group::Eligible(4, false));
    Group group;
    int records[]{66, 67, 68, 68};
    for (size_t i = 0; i < 3; ++i) {
        group.slots[i] = {7, &records[i], std::make_unique<int>(records[i])};
    }
    CHECK_FALSE(group.Take(8, &records[2]));
    CHECK_FALSE(group.Take(7, &records[3]));
    CHECK_FALSE(group.Take(7, nullptr));
    for (const auto i : {2, 0, 1}) {
        auto got = group.Take(7, &records[i]);
        REQUIRE(got);
        CHECK(*got == records[i]);
        CHECK_FALSE(group.Take(7, &records[i]));
    }
    group.slots[2] = {7, &records[2], std::make_unique<int>(68)};
    CHECK_FALSE(group.Take(7, &records[1]));
    group = {};
    CHECK_FALSE(group.Take(7, &records[2]));
}

TEST_CASE("ConvertImage keeps every 3D slice of every mip", "[astc_port]") {
    using Mode = Settings::AstcDecodeMode;
    using namespace VideoCommon;
    const auto make_copies = [](const ImageInfo& info, std::span<const u8> input, u32 tile_w,
                                u32 tile_h, u32 bytes_per_block) {
        std::vector<BufferImageCopy> copies(info.resources.levels);
        u32 offset = 0;
        for (s32 level = 0; level < info.resources.levels; ++level) {
            const Extent3D mip = MipSize(info.size, static_cast<u32>(level));
            const u32 row = (mip.width + tile_w - 1) / tile_w;
            const u32 col = (mip.height + tile_h - 1) / tile_h;
            const u32 size = row * col * mip.depth * info.resources.layers * bytes_per_block;
            copies[level] = BufferImageCopy{
                .buffer_offset = offset,
                .buffer_size = size,
                .buffer_row_length = row * tile_w,
                .buffer_image_height = col * tile_h,
                .image_subresource = {.base_level = level, .base_layer = 0,
                                      .num_layers = info.resources.layers},
                .image_offset = {0, 0, 0},
                .image_extent = mip,
            };
            offset += size;
        }
        REQUIRE(offset == input.size());
        return copies;
    };
    const auto convert = [](const ImageInfo& info, std::vector<BufferImageCopy> copies,
                            std::span<const u8> input) {
        auto layout = copies;
        ConvertedLayout(info, layout);
        std::vector<u8> output(CalculateConvertedSizeBytes(info), 0x5a);
        ConvertImage(input, info, output, copies);
        for (size_t i = 0; i < copies.size(); ++i) {
            REQUIRE(copies[i].buffer_offset == layout[i].buffer_offset);
        }
        return std::pair{std::move(output), std::move(layout)};
    };
    const auto check_slices = [&](const ImageInfo& info, std::span<const u8> input,
                                  std::span<const u8> converted,
                                  std::span<const BufferImageCopy> layout, u32 tile_w, u32 tile_h,
                                  u32 bytes_per_block, u32 out_bpp) {
        u32 in_off = 0;
        for (s32 level = 0; level < info.resources.levels; ++level) {
            const Extent3D mip = MipSize(info.size, static_cast<u32>(level));
            const u32 row = (mip.width + tile_w - 1) / tile_w;
            const u32 col = (mip.height + tile_h - 1) / tile_h;
            const u32 slice_in = row * col * bytes_per_block;
            const u32 slice_out = mip.width * mip.height * out_bpp;
            for (u32 z = 0; z < mip.depth; ++z) {
                ImageInfo slice = info;
                slice.size = {mip.width, mip.height, 1};
                slice.resources.levels = 1;
                const auto slice_input = input.subspan(in_off + z * slice_in, slice_in);
                auto slice_copies = make_copies(slice, slice_input, tile_w, tile_h, bytes_per_block);
                const auto [slice_bytes, slice_layout] = convert(slice, slice_copies, slice_input);
                const u32 out_off = static_cast<u32>(layout[level].buffer_offset) + z * slice_out;
                REQUIRE(slice_bytes.size() == slice_out);
                REQUIRE(std::equal(slice_bytes.begin(), slice_bytes.end(),
                                   converted.begin() + out_off));
            }
            in_off += slice_in * mip.depth;
        }
    };

    const auto previous_method = Settings::values.accelerate_astc.GetValue();
    SCOPE_EXIT {
        Settings::values.accelerate_astc.SetValue(previous_method);
        Settings::SetAstcRecompressionOverride(std::nullopt);
    };
    Settings::SetAstcRecompressionOverride(Settings::AstcRecompression::Uncompressed);
    for (auto method : {Mode::Cpu, Mode::CpuAsynchronousV2}) {
        Settings::values.accelerate_astc.SetValue(method);
        CAPTURE(static_cast<u32>(method));
        ImageInfo info{};
        info.format = PixelFormat::ASTC_2D_4X4_UNORM;
        info.type = ImageType::e3D;
        info.size = {8, 8, 4};
        info.resources.levels = 3;
        info.resources.layers = 1;
        std::vector<u8> input;
        for (s32 level = 0; level < info.resources.levels; ++level) {
            const Extent3D mip = MipSize(info.size, static_cast<u32>(level));
            auto data = TestBlocks(mip.width, mip.height, mip.depth, 4, 4);
            const u32 slice_blocks = ((mip.width + 3) / 4) * ((mip.height + 3) / 4);
            for (u32 z = 0; z < mip.depth; ++z) {
                data[z * slice_blocks * 16 + 8] ^= static_cast<u8>(0x11 * (level + 1) + z);
            }
            input.insert(input.end(), data.begin(), data.end());
        }
        auto copies = make_copies(info, input, 4, 4, 16);
        const auto [converted, layout] = convert(info, copies, input);
        REQUIRE(converted.size() == CalculateConvertedSizeBytes(info));
        check_slices(info, input, converted, layout, 4, 4, 16, 4);
    }

    ImageInfo bc{};
    bc.format = PixelFormat::BC4_UNORM;
    bc.type = ImageType::e3D;
    bc.size = {8, 8, 4};
    bc.resources.levels = 3;
    bc.resources.layers = 1;
    std::vector<u8> bc_input;
    for (s32 level = 0; level < bc.resources.levels; ++level) {
        const Extent3D mip = MipSize(bc.size, static_cast<u32>(level));
        const u32 blocks = ((mip.width + 3) / 4) * ((mip.height + 3) / 4) * mip.depth;
        std::vector<u8> data(blocks * 8);
        for (u32 i = 0; i < data.size(); ++i) {
            data[i] = static_cast<u8>(0x20 + level * 17 + i);
        }
        bc_input.insert(bc_input.end(), data.begin(), data.end());
    }
    auto bc_copies = make_copies(bc, bc_input, 4, 4, 8);
    const auto [bc_converted, bc_layout] = convert(bc, bc_copies, bc_input);
    REQUIRE(bc_converted.size() == CalculateConvertedSizeBytes(bc));
    check_slices(bc, bc_input, bc_converted, bc_layout, 4, 4, 8, 1);
}

namespace {

using VideoCommon::AstcDataLooksOpaque;
using VideoCommon::AstcSpansAreBlockAligned;
using VideoCommon::AstcSpansLookOpaque;

void FillOpaqueAstc(std::span<u8> data) {
    for (size_t offset = 0; offset + 16 <= data.size(); offset += 16) {
        std::fill_n(data.data() + offset, 16, u8{0});
        data[offset] = 0xfc;
        data[offset + 1] = 0xfd;
        data[offset + 14] = 0xff;
        data[offset + 15] = 0xff;
    }
}

void MakeAstcBlockTransparent(std::span<u8> data, size_t block_index) {
    data[block_index * 16 + 15] = 0;
}

std::vector<std::span<const u8>> SplitAstcSpans(std::span<const u8> data, size_t parts) {
    std::vector<std::span<const u8>> spans;
    const size_t blocks = data.size() / 16;
    size_t begin = 0;
    for (size_t part = 0; part < parts; ++part) {
        const size_t end_block = (blocks * (part + 1)) / parts;
        const size_t end = end_block * 16;
        spans.emplace_back(data.data() + begin, end - begin);
        begin = end;
    }
    return spans;
}

} // namespace

TEST_CASE("In-place opacity matches the copy scan for opaque ASTC", "[astc_port]") {
    for (size_t bytes : {size_t{16}, size_t{256}, size_t{4096}, size_t{131072}, size_t{262144}}) {
        CAPTURE(bytes);
        std::vector<u8> data(bytes);
        FillOpaqueAstc(data);
        REQUIRE(AstcDataLooksOpaque(data));
        const std::array<std::span<const u8>, 1> one{data};
        REQUIRE(AstcSpansLookOpaque(one));
        const auto spans = SplitAstcSpans(data, 4);
        REQUIRE(AstcSpansAreBlockAligned(spans));
        REQUIRE(AstcSpansLookOpaque(spans) == AstcDataLooksOpaque(data));
    }
}

TEST_CASE("In-place opacity finds one transparent block at the first, middle and last position",
          "[astc_port]") {
    for (size_t bytes : {size_t{16}, size_t{4096}, size_t{131072}, size_t{262144}}) {
        CAPTURE(bytes);
        std::vector<u8> data(bytes);
        const size_t blocks = bytes / 16;
        for (size_t block : {size_t{0}, blocks / 2, blocks - 1}) {
            CAPTURE(block);
            FillOpaqueAstc(data);
            MakeAstcBlockTransparent(data, block);
            REQUIRE_FALSE(AstcDataLooksOpaque(data));
            const std::array<std::span<const u8>, 1> one{data};
            REQUIRE_FALSE(AstcSpansLookOpaque(one));
            const auto spans = SplitAstcSpans(data, 3);
            REQUIRE(AstcSpansAreBlockAligned(spans));
            REQUIRE(AstcSpansLookOpaque(spans) == AstcDataLooksOpaque(data));
        }
    }
}

TEST_CASE("In-place opacity ignores a tail shorter than one ASTC block", "[astc_port]") {
    for (size_t extra : {size_t{1}, size_t{15}}) {
        std::vector<u8> data(64 + extra, 0xff);
        FillOpaqueAstc(data);
        REQUIRE(AstcDataLooksOpaque(data));
        const std::array<std::span<const u8>, 1> one{data};
        REQUIRE(AstcSpansLookOpaque(one));
        MakeAstcBlockTransparent(data, 0);
        REQUIRE_FALSE(AstcDataLooksOpaque(data));
        REQUIRE_FALSE(AstcSpansLookOpaque(one));
    }
}

TEST_CASE("Unaligned span lists are not read as one ASTC stream", "[astc_port]") {
    std::vector<u8> data(64);
    FillOpaqueAstc(data);
    MakeAstcBlockTransparent(data, 2);
    const std::span<const u8> whole{data};
    const std::array<std::span<const u8>, 2> broken{
        whole.first(24),
        whole.subspan(24),
    };
    REQUIRE_FALSE(AstcSpansAreBlockAligned(broken));
    REQUIRE_FALSE(AstcDataLooksOpaque(data));
    // Today's path scans the copied bytes as one stream. The GPU path refuses this split and
    // falls back to that copy.
    REQUIRE(AstcDataLooksOpaque(broken[0]));
}

TEST_CASE("A range that cannot be read in place keeps the copy-scan answer", "[astc_port]") {
    std::vector<u8> copied(96);
    FillOpaqueAstc(copied);
    REQUIRE(AstcDataLooksOpaque(copied));
    MakeAstcBlockTransparent(copied, 5);
    REQUIRE_FALSE(AstcDataLooksOpaque(copied));
    // The GPU path uses this copy scan when GetSpan and the span walk cannot read the range.
    const std::vector<u8> fallback = copied;
    REQUIRE(AstcDataLooksOpaque(fallback) == AstcDataLooksOpaque(copied));
    REQUIRE_FALSE(AstcDataLooksOpaque(fallback));
}

namespace {

using VideoCommon::AstcGpuDataLooksOpaque;

class OpacityNullRasterizer final : public VideoCore::RasterizerInterface {
public:
    void Draw(bool, u32) override {}
    void DrawTexture() override {}
    void Clear(u32) override {}
    void DispatchCompute() override {}
    void ResetCounter(VideoCommon::QueryType) override {}
    void Query(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32,
               u32) override {}
    void BindGraphicsUniformBuffer(size_t, u32, GPUVAddr, u32) override {}
    void DisableGraphicsUniformBuffer(size_t, u32) override {}
    void SignalFence(std::function<void()>&&) override {}
    void SyncOperation(std::function<void()>&&) override {}
    void SignalSyncPoint(u32) override {}
    void SignalReference() override {}
    void ReleaseFences(bool) override {}
    void FlushAll() override {}
    void FlushRegion(DAddr, u64, VideoCommon::CacheType) override {}
    bool MustFlushRegion(DAddr, u64, VideoCommon::CacheType) override {
        return false;
    }
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override {
        return {addr, addr + size, false};
    }
    void InvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void OnCacheInvalidation(DAddr, u64) override {}
    bool OnCPUWrite(DAddr, u64) override {
        return false;
    }
    void InvalidateGPUCache() override {}
    void UnmapMemory(DAddr, u64) override {}
    void ModifyGPUMemory(size_t, GPUVAddr, u64) override {}
    void FlushAndInvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void WaitForIdle() override {}
    void FragmentBarrier() override {}
    void TiledCacheBarrier() override {}
    void FlushCommands() override {}
    void TickFrame() override {}
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override {
        std::terminate();
    }
    void AccelerateInlineToMemory(GPUVAddr, size_t, std::span<const u8>) override {}
};

void FillOpaqueAstcBytes(std::span<u8> data) {
    for (size_t offset = 0; offset + 16 <= data.size(); offset += 16) {
        std::fill_n(data.data() + offset, 16, u8{0});
        data[offset] = 0xfc;
        data[offset + 1] = 0xfd;
        data[offset + 14] = 0xff;
        data[offset + 15] = 0xff;
    }
}

void MakeAstcBlockTransparentAt(std::span<u8> data, size_t block_index) {
    data[block_index * 16 + 15] = 0;
}

struct OpacityGpuFixture {
    static constexpr size_t Page = 4096;
    static constexpr size_t GuestBytes = 2 * 1024 * 1024;
    static constexpr size_t HalfBytes = GuestBytes / 2;
    static constexpr size_t DeviceBytes = 4 * 1024 * 1024;
    static constexpr VAddr GuestBase = 0x10000;
    static constexpr PAddr PhysBase = 0x10000;
    static constexpr GPUVAddr GpuBase = 0x4000'0000;

    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    OpacityNullRasterizer rasterizer;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    DAddr device_base{};

    OpacityGpuFixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        u8* const backing = physical.GetPointerFromRaw<u8>(PhysBase);
        REQUIRE(backing != nullptr);
        physical.buffer.Commit(PhysBase, GuestBytes); // Windows reserves guest memory without committing it.
        std::memset(backing, 0, GuestBytes);
        for (u64 page = 0; page < GuestBytes / Page; ++page) {
            const VAddr guest = GuestBase + page * Page;
            table.entries.GetAndFault(guest >> 12)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(backing + page * Page) - guest);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device_memory.RegisterProcess(&process->GetMemory());
        device_memory.BindInterface(&rasterizer);
        memory.BindRasterizer(&rasterizer);
        device_base = device_memory.Allocate(DeviceBytes);
        REQUIRE(device_base != 0);
        device_memory.Map(device_base, GuestBase, GuestBytes, asid, true);
    }

    ~OpacityGpuFixture() {
        memory.Unmap(GpuBase, DeviceBytes);
        device_memory.Unmap(device_base, GuestBytes);
        device_memory.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    OpacityGpuFixture(const OpacityGpuFixture&) = delete;
    OpacityGpuFixture& operator=(const OpacityGpuFixture&) = delete;

    void UnmapGpuWindow() {
        memory.Unmap(GpuBase, DeviceBytes);
    }

    void MapContiguous(size_t bytes, DAddr device = 0) {
        UnmapGpuWindow();
        memory.Map(GpuBase, device == 0 ? device_base : device, bytes, Tegra::PTEKind::PITCH, false);
        REQUIRE(memory.GetPointer(GpuBase) != nullptr);
    }

    void MapSplitPages(size_t bytes) {
        UnmapGpuWindow();
        const size_t pages = (bytes + Page - 1) / Page;
        for (size_t page = 0; page < pages; ++page) {
            memory.Map(GpuBase + page * Page, device_base + page * 2 * Page, Page,
                       Tegra::PTEKind::PITCH, false);
            REQUIRE(memory.GetPointer(GpuBase + page * Page) != nullptr);
        }
        if (pages > 1) {
            REQUIRE(memory.GetSpan(GpuBase, pages * Page) == nullptr);
        }
    }

    void MapWithUnmappedHole(size_t bytes) {
        MapContiguous(bytes);
        REQUIRE(bytes >= 3 * Page);
        memory.Unmap(GpuBase + Page, Page);
        REQUIRE_FALSE(memory.GpuToCpuAddress(GpuBase + Page).has_value());
        REQUIRE(memory.GetPointer(GpuBase) != nullptr);
        REQUIRE(memory.GetPointer(GpuBase + 2 * Page) != nullptr);
    }

    void MapWithSparseHole(size_t bytes) {
        MapContiguous(bytes);
        REQUIRE(bytes >= 3 * Page);
        memory.MapSparse(GpuBase + Page, Page, false);
        REQUIRE_FALSE(memory.GpuToCpuAddress(GpuBase + Page).has_value());
        REQUIRE(memory.GetPointer(GpuBase) != nullptr);
        REQUIRE(memory.GetPointer(GpuBase + 2 * Page) != nullptr);
    }

    void WriteGpu(GPUVAddr addr, std::span<const u8> data) {
        memory.WriteBlockUnsafe(addr, data.data(), data.size());
    }

    void FillOpaqueGpu(GPUVAddr addr, size_t bytes) {
        std::vector<u8> data(bytes);
        FillOpaqueAstcBytes(data);
        if (bytes != 0) {
            WriteGpu(addr, data);
        }
    }

    bool CopyLooksOpaque(GPUVAddr addr, size_t bytes) const {
        std::vector<u8> copy((std::max)(bytes, size_t{1}));
        if (bytes != 0) {
            memory.ReadBlockUnsafe(addr, copy.data(), bytes);
        }
        return AstcDataLooksOpaque(std::span<const u8>{copy.data(), bytes});
    }

    bool GpuLooksOpaque(GPUVAddr addr, size_t bytes) const {
        std::vector<u8> fallback;
        return AstcGpuDataLooksOpaque(memory, addr, bytes, fallback);
    }

    void RequireMatchesCopy(GPUVAddr addr, size_t bytes) const {
        CAPTURE(addr, bytes);
        REQUIRE(GpuLooksOpaque(addr, bytes) == CopyLooksOpaque(addr, bytes));
    }
};

void CheckTransparentPositions(OpacityGpuFixture& gpu, GPUVAddr addr, size_t bytes) {
    gpu.FillOpaqueGpu(addr, bytes);
    REQUIRE(gpu.CopyLooksOpaque(addr, bytes));
    gpu.RequireMatchesCopy(addr, bytes);
    if (bytes < 16) {
        return;
    }
    const size_t blocks = bytes / 16;
    for (size_t block : {size_t{0}, blocks / 2, blocks - 1}) {
        CAPTURE(block);
        gpu.FillOpaqueGpu(addr, bytes);
        std::vector<u8> data(bytes);
        gpu.memory.ReadBlockUnsafe(addr, data.data(), bytes);
        MakeAstcBlockTransparentAt(data, block);
        gpu.WriteGpu(addr, data);
        REQUIRE_FALSE(gpu.CopyLooksOpaque(addr, bytes));
        gpu.RequireMatchesCopy(addr, bytes);
    }
}

} // namespace

TEST_CASE("GPU opacity matches the copy path on a contiguous range", "[astc_port]") {
    OpacityGpuFixture gpu;
    gpu.MapContiguous(OpacityGpuFixture::GuestBytes);
    REQUIRE(gpu.memory.GetSpan(OpacityGpuFixture::GpuBase, 1 << 20) != nullptr);
    for (size_t bytes : {size_t{0}, size_t{15}, size_t{16}, size_t{4096 + 8}, size_t{128 * 1024},
                         size_t{1 << 20}}) {
        CAPTURE(bytes);
        CheckTransparentPositions(gpu, OpacityGpuFixture::GpuBase, bytes);
    }
}

TEST_CASE("GPU opacity matches the copy path when pages are not contiguous", "[astc_port]") {
    OpacityGpuFixture gpu;
    gpu.MapSplitPages(1 << 20);
    for (size_t bytes : {size_t{16}, size_t{4096 + 8}, size_t{128 * 1024}, size_t{1 << 20}}) {
        CAPTURE(bytes);
        CheckTransparentPositions(gpu, OpacityGpuFixture::GpuBase, bytes);
    }
}

TEST_CASE("GPU opacity matches the copy path when a 16-byte block crosses a page split",
          "[astc_port]") {
    OpacityGpuFixture gpu;
    gpu.MapSplitPages(2 * OpacityGpuFixture::Page);
    const GPUVAddr addr = OpacityGpuFixture::GpuBase + OpacityGpuFixture::Page - 8;
    constexpr size_t bytes = 16;
    std::vector<u8> data(bytes, 0);
    FillOpaqueAstcBytes(data);
    gpu.WriteGpu(addr, data);
    REQUIRE(gpu.CopyLooksOpaque(addr, bytes));
    gpu.RequireMatchesCopy(addr, bytes);
    MakeAstcBlockTransparentAt(data, 0);
    gpu.WriteGpu(addr, data);
    REQUIRE_FALSE(gpu.CopyLooksOpaque(addr, bytes));
    gpu.RequireMatchesCopy(addr, bytes);
}

TEST_CASE("GPU opacity matches the copy path across unmapped and sparse holes", "[astc_port]") {
    OpacityGpuFixture gpu;
    constexpr size_t bytes = 128 * 1024;
    gpu.MapWithUnmappedHole(bytes);
    CheckTransparentPositions(gpu, OpacityGpuFixture::GpuBase, bytes);
    gpu.FillOpaqueGpu(OpacityGpuFixture::GpuBase, bytes);
    gpu.RequireMatchesCopy(OpacityGpuFixture::GpuBase, bytes);
    gpu.MapWithSparseHole(bytes);
    CheckTransparentPositions(gpu, OpacityGpuFixture::GpuBase, bytes);
    gpu.UnmapGpuWindow();
    gpu.RequireMatchesCopy(OpacityGpuFixture::GpuBase, 64);
    REQUIRE(gpu.CopyLooksOpaque(OpacityGpuFixture::GpuBase, 64));
}

TEST_CASE("GPU opacity matches the copy path when the mapping changes during a scan",
          "[astc_port]") {
    OpacityGpuFixture gpu;
    constexpr size_t bytes = 1 << 20;
    const DAddr first = gpu.device_base;
    const DAddr second = gpu.device_base + OpacityGpuFixture::HalfBytes;

    gpu.MapContiguous(bytes, first);
    gpu.FillOpaqueGpu(OpacityGpuFixture::GpuBase, bytes);
    REQUIRE(gpu.CopyLooksOpaque(OpacityGpuFixture::GpuBase, bytes));

    gpu.MapContiguous(bytes, second);
    gpu.FillOpaqueGpu(OpacityGpuFixture::GpuBase, bytes);
    std::vector<u8> transparent(bytes);
    gpu.memory.ReadBlockUnsafe(OpacityGpuFixture::GpuBase, transparent.data(), bytes);
    MakeAstcBlockTransparentAt(transparent, 0);
    gpu.WriteGpu(OpacityGpuFixture::GpuBase, transparent);
    REQUIRE_FALSE(gpu.CopyLooksOpaque(OpacityGpuFixture::GpuBase, bytes));

    gpu.MapContiguous(bytes, first);
    REQUIRE(gpu.CopyLooksOpaque(OpacityGpuFixture::GpuBase, bytes));

    std::atomic<bool> scan_running{false};
    std::jthread remapper([&] {
        while (!scan_running.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        gpu.memory.Map(OpacityGpuFixture::GpuBase, second, bytes, Tegra::PTEKind::PITCH, false);
    });
    scan_running.store(true, std::memory_order_release);
    // Either answer is right while the mapping changes: the change can land after the last check.
    static_cast<void>(gpu.GpuLooksOpaque(OpacityGpuFixture::GpuBase, bytes));
    remapper.join();
    gpu.RequireMatchesCopy(OpacityGpuFixture::GpuBase, bytes);

    for (int round = 0; round < 20; ++round) {
        CAPTURE(round);
        gpu.MapContiguous(bytes, first);
        gpu.FillOpaqueGpu(OpacityGpuFixture::GpuBase, bytes);
        std::atomic<bool> go{false};
        std::jthread flip([&] {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            gpu.memory.Map(OpacityGpuFixture::GpuBase, (round & 1) == 0 ? second : first, bytes,
                           Tegra::PTEKind::PITCH, false);
        });
        go.store(true, std::memory_order_release);
        static_cast<void>(gpu.GpuLooksOpaque(OpacityGpuFixture::GpuBase, bytes));
        flip.join();
        gpu.RequireMatchesCopy(OpacityGpuFixture::GpuBase, bytes);
    }
}
