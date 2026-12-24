// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <future>
#include <new>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/alignment.h"
#include "common/host_memory.h"
#include "common/thread_worker.h"
#include "common/unique_function.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/land_parallel.h"

namespace {

using namespace Tegra::Texture;
using namespace VideoCommon;

struct Shape {
    u32 width;
    u32 height;
    u32 bytes;
    u32 block_height;
    u32 alignment;

    size_t Guest() const {
        const size_t stride = size_t{Common::AlignUpLog2(width, alignment)} * bytes;
        return Common::DivCeil(stride, size_t{GOB_SIZE_X}) *
               Common::DivCeil(height, GOB_SIZE_Y << block_height) *
               (size_t{GOB_SIZE} << block_height);
    }
    size_t Host() const {
        return size_t{width} * height * bytes;
    }
};

std::vector<u8> Noise(size_t size) {
    std::vector<u8> bytes(size);
    u32 state = 0x12345678;
    for (u8& byte : bytes) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        byte = static_cast<u8>(state);
    }
    return bytes;
}

/// Bytes nobody writes (padding, and 32 before and behind) must stay as they were.
template <typename TryQueue>
LandParallel::Counts Compare(const Shape& s, bool native, u32 threads, TryQueue&& try_queue) {
    CAPTURE(s.width, s.height, s.bytes, s.block_height, s.alignment, native, threads);
    const std::vector<u8> input = Noise(s.Host());
    std::vector<u8> expected(s.Guest() + 64, 0xCD);
    std::vector<u8> actual(expected.size(), 0xCD);
    SwizzleTexture(std::span{expected}.subspan(32, s.Guest()), input, s.bytes, s.width, s.height, 1,
                   s.block_height, 0, s.alignment, native);
    LandParallel::Counts counts{};
    REQUIRE(LandParallel::TrySwizzle(std::span{actual}.subspan(32, s.Guest()), input, s.bytes,
                                     s.width, s.height, 1, s.block_height, 0, s.alignment, native,
                                     threads, counts, try_queue));
    REQUIRE(actual == expected);
    REQUIRE(counts.cut == 1);
    REQUIRE(counts.helped <= counts.asked);
    REQUIRE((counts.shared == 1) == (counts.helped != 0));
    REQUIRE((counts.helper_bytes != 0) == (counts.helped != 0));
    REQUIRE(counts.helper_bytes <= s.Host());
    return counts;
}

LandParallel::Counts Compare(const Shape& s, bool native, u32 threads, Common::ThreadWorker& pool) {
    return Compare(s, native, threads, [&pool](Common::UniqueFunction<void> task) {
        return pool.TryQueueWork(std::move(task));
    });
}

constexpr Shape Large{2560, 1440, 4, 4, 1};

} // namespace

TEST_CASE("LandParallel: the switch", "[video_core]") {
    REQUIRE(LandParallel::ParseThreads(nullptr) == 0);
    REQUIRE(LandParallel::ParseThreads("") == 0);
    REQUIRE(LandParallel::ParseThreads("0") == 0);
    REQUIRE(LandParallel::ParseThreads("1") == 0);
    REQUIRE(LandParallel::ParseThreads("-4") == 0);
    REQUIRE(LandParallel::ParseThreads("4") == 4);
    REQUIRE(LandParallel::ParseThreads("400") == LandParallel::MaxThreads);
}

TEST_CASE("LandParallel: same bytes for every format, odd sizes", "[video_core]") {
    // The conversion knows a format only by the bytes of one block of it.
    std::set<u32> sizes{3, 6, 12};
    for (u32 i = 0; i < static_cast<u32>(VideoCore::Surface::PixelFormat::MaxDepthStencilFormat);
         ++i) {
        sizes.insert(
            VideoCore::Surface::BytesPerBlock(static_cast<VideoCore::Surface::PixelFormat>(i)));
    }
    sizes.erase(0);
    Common::ThreadWorker pool{7, "LandParallel"};
    for (const u32 bytes : sizes) {
        for (const u32 block_height : {0U, 1U, 2U, 3U, 4U, 5U}) {
            for (const bool native : {false, true}) {
                Compare({2563 / bytes * 2 + 1, 1021, bytes, block_height, 1}, native, 8, pool);
            }
        }
        for (const u32 height : {1024U, 1025U, 1031U, 1152U}) {
            Compare({4096 / bytes + 5, height, bytes, 4, 1}, false, 3, pool);
        }
    }
}

TEST_CASE("LandParallel: sizes of the game's own images", "[video_core]") {
    Common::ThreadWorker pool{7, "LandParallel"};
    for (const u32 threads : {2U, 4U, 8U}) {
        Compare({1920, 1080, 4, 4, 1}, false, threads, pool);
        Compare({2560, 1440, 4, 4, 1}, false, threads, pool);
        Compare({2560, 1440, 8, 4, 1}, false, threads, pool);
    }
}

TEST_CASE("LandParallel: what is not divided is left untouched", "[video_core]") {
    Common::ThreadWorker pool{2, "LandParallel"};
    const std::vector<u8> input = Noise(8 << 20);
    std::vector<u8> output(16 << 20, 0xCD);
    LandParallel::Counts counts{};
    const auto refused = [&](u32 width, u32 height, u32 depth, u32 block_height, u32 block_depth,
                             u32 threads, size_t out_bytes, size_t in_bytes) {
        return !LandParallel::TrySwizzle(std::span{output}.first(out_bytes),
                                         std::span{input}.first(in_bytes), 4, width, height, depth,
                                         block_height, block_depth, 1, false, threads, counts,
                                         [&pool](Common::UniqueFunction<void> task) {
                                             return pool.TryQueueWork(std::move(task));
                                         });
    };
    const size_t out = output.size();
    const size_t in = input.size();
    REQUIRE(refused(1024, 1024, 1, 4, 0, 0, out, in));
    REQUIRE(refused(1024, 1024, 1, 4, 0, 1, out, in));
    REQUIRE(refused(256, 256, 1, 4, 0, 8, out, in));   // small
    REQUIRE(refused(1024, 512, 2, 4, 0, 8, out, in));  // 3D
    REQUIRE(refused(1024, 1024, 1, 4, 1, 8, out, in)); // blocks with depth
    REQUIRE(refused(8192, 64, 1, 4, 0, 8, out, in));   // one row of blocks
    REQUIRE(refused(1024, 1024, 1, 4, 0, 8, (4 << 20) - 1, in));
    REQUIRE(refused(1024, 1024, 1, 4, 0, 8, out, (4 << 20) - 1));
    REQUIRE(std::ranges::all_of(output, [](u8 byte) { return byte == 0xCD; }));
    REQUIRE(counts.cut == 0);
}

TEST_CASE("LandParallel: finishes alone behind busy workers", "[video_core]") {
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future();
    Common::ThreadWorker pool{1, "LandParallel"};
    pool.QueueWork([&] {
        entered.set_value();
        // Not for ever: a conversion that waits for this worker must fail the test, not hang it.
        gate.wait_for(std::chrono::seconds{10});
    });
    entered.get_future().wait();
    const auto begin = std::chrono::steady_clock::now();
    const LandParallel::Counts counts = Compare(Large, false, 8, pool);
    const auto waited = std::chrono::steady_clock::now() - begin;
    release.set_value();
    pool.WaitForRequests();
    REQUIRE(waited < std::chrono::seconds{10});
    REQUIRE(counts.none_free == 1);
    REQUIRE(counts.failed == 0);
    REQUIRE(counts.asked == 0);
    REQUIRE(counts.helped == 0);
}

TEST_CASE("LandParallel: a worker that starts too late writes and counts nothing", "[video_core]") {
    std::vector<Common::UniqueFunction<void>> late;
    const LandParallel::Counts counts =
        Compare(Large, false, 4, [&late](Common::UniqueFunction<void> task) {
            late.push_back(std::move(task));
            return true;
        });
    REQUIRE(counts.asked == 3);
    REQUIRE(counts.helped == 0);
    REQUIRE(counts.shared == 0);
    REQUIRE(counts.none_free == 0);
    // Both buffers are gone by now.
    for (const auto& task : late) {
        task();
    }
}

TEST_CASE("LandParallel: no memory to ask another worker", "[video_core]") {
    for (const u32 before : {0U, 1U, 3U}) {
        // Each worker holds its piece until the refusal, so it is still at it when the caller,
        // had it left by the exception, would have freed the buffers.
        Common::ThreadWorker pool{4, "LandParallel"};
        std::promise<void> refused;
        const std::shared_future<void> gate = refused.get_future().share();
        u32 taken = 0;
        const LandParallel::Counts counts =
            Compare(Large, false, 8, [&](Common::UniqueFunction<void> task) -> bool {
                if (taken == before) {
                    refused.set_value();
                    throw std::bad_alloc{};
                }
                ++taken;
                pool.QueueWork([gate, work = std::move(task)] {
                    gate.wait();
                    work();
                });
                return true;
            });
        REQUIRE(counts.asked == before);
        REQUIRE(counts.failed == 1);
        REQUIRE(counts.none_free == 0);
        pool.WaitForRequests();
    }
}

#ifdef _WIN32
TEST_CASE("LandParallel: into pages of the game's memory nobody committed", "[video_core]") {
    // 1921 texels: the borders of the pieces lie within 64 KiB of memory that is committed at once.
    constexpr Shape shape{1921, 1080, 4, 4, 1};
    const size_t step = Common::AlignUp(shape.Guest(), size_t{0x10000}) + 0x13000;
    constexpr size_t Times = 24;
    Common::HostMemory memory{Common::AlignUp(step * Times, size_t{0x200000}), size_t{1} << 39};
    REQUIRE(memory.BackingBasePointer() != nullptr);
    if (!Common::HostMemory::GetCommitStats().reserved) {
        return; // EDEN_NX2_SEC_RESERVE=0: all of it is committed
    }
    Common::ThreadWorker pool{7, "LandParallel"};
    const std::vector<u8> input = Noise(shape.Host());
    std::vector<u8> expected(shape.Guest(), 0);
    SwizzleTexture(expected, input, shape.bytes, shape.width, shape.height, 1, shape.block_height,
                   0, 1, false);
    const u64 before = Common::HostMemory::GetCommitStats().net_commits;
    for (size_t time = 0; time < Times; ++time) {
        const std::span<u8> output{memory.BackingBasePointer() + time * step, shape.Guest()};
        LandParallel::Counts counts{};
        REQUIRE(LandParallel::TrySwizzle(output, input, shape.bytes, shape.width, shape.height, 1,
                                         shape.block_height, 0, 1, false, 8, counts,
                                         [&pool](Common::UniqueFunction<void> task) {
                                             return pool.TryQueueWork(std::move(task));
                                         }));
        REQUIRE(std::ranges::equal(output, expected));
    }
    REQUIRE(Common::HostMemory::GetCommitStats().net_commits > before);
}
#endif
