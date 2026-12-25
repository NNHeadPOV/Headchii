// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/alignment.h"
#include "common/div_ceil.h"
#include "common/thread_worker.h"
#include "common/unique_function.h"
#include "video_core/headchi_zero_share.h"
#include "video_core/textures/decoders.h"

namespace {

using namespace Headchii;

constexpr u64 KiB = 1024;
constexpr u64 MiB = 1024 * KiB;

struct Answer {
    bool zero{};
    u64 looked{};
    bool one_stretch{};
    CopyShare::Counts counts{};
};

/// The look at `memory`: in place, or through copies as for scattered memory.
template <typename TryQueue>
Answer Look(const std::vector<u8>& memory, ZeroShare::Runs runs, u32 threads, bool in_place,
            TryQueue&& try_queue) {
    std::atomic<bool> outside{};
    const auto read = [&memory, &outside](u64 at, u8* to, u64 size) noexcept {
        if (size > ZeroShare::UnitBytes || at + size > memory.size()) {
            outside.store(true);
            return;
        }
        std::memcpy(to, memory.data() + at, size);
    };
    Answer out;
    out.zero = ZeroShare::AllZero(
        memory.size(), runs, threads, read,
        [&]() -> const u8* { return in_place ? memory.data() : nullptr; }, out.looked,
        out.one_stretch, out.counts, try_queue);
    REQUIRE_FALSE(outside.load());
    return out;
}

Answer Look(const std::vector<u8>& memory, ZeroShare::Runs runs, u32 threads, bool in_place,
            Common::ThreadWorker& pool) {
    return Look(memory, runs, threads, in_place, [&pool](Common::UniqueFunction<void> task) {
        return pool.TryQueueWork(std::move(task));
    });
}

} // namespace

TEST_CASE("ZeroShare: the switch", "[video_core]") {
    REQUIRE(ZeroShare::ParseMode(nullptr) == 0);
    REQUIRE(ZeroShare::ParseMode("") == 0);
    REQUIRE(ZeroShare::ParseMode("0") == 0);
    REQUIRE(ZeroShare::ParseMode("1") == 1);
    REQUIRE(ZeroShare::ParseMode("2") == 2);
    REQUIRE(ZeroShare::ParseMode("3") == 0);
    REQUIRE(ZeroShare::ParseMode("10") == 0);
    REQUIRE(ZeroShare::ParseMode("on") == 0);
}

TEST_CASE("ZeroShare: zero memory is looked at once, all of it", "[video_core]") {
    Common::ThreadWorker pool{7, "ZeroShare"};
    for (const u64 size : {u64{1}, 256 * KiB, 256 * KiB + 1, MiB, 5 * MiB + 12345, 33 * MiB}) {
        const std::vector<u8> memory(size);
        for (const u32 threads : {0U, 2U, 8U}) {
            for (const bool in_place : {false, true}) {
                CAPTURE(size, threads, in_place);
                const Answer got =
                    Look(memory, ZeroShare::Everything, threads, in_place, pool);
                REQUIRE(got.zero);
                REQUIRE(got.looked == size);
                REQUIRE(got.one_stretch == (in_place && size > ZeroShare::FirstBytes));
                REQUIRE(got.counts.failed == 0);
            }
        }
    }
}

TEST_CASE("ZeroShare: one byte anywhere is found", "[video_core]") {
    Common::ThreadWorker pool{7, "ZeroShare"};
    const u64 size = 9 * MiB + 4097;
    std::vector<u8> memory(size);
    for (const u64 at : {u64{0}, u64{4095}, 16 * KiB, 256 * KiB - 1, 256 * KiB, 256 * KiB + 1,
                         512 * KiB - 1, 3 * MiB + 77, size - 4097, size - 2, size - 1}) {
        memory[at] = 1;
        for (const u32 threads : {0U, 2U, 8U}) {
            for (const bool in_place : {false, true}) {
                CAPTURE(at, threads, in_place);
                const Answer got =
                    Look(memory, ZeroShare::Everything, threads, in_place, pool);
                REQUIRE_FALSE(got.zero);
                REQUIRE(got.looked <= size);
                // Data at the start: nobody is asked, nothing else is read.
                if (at < ZeroShare::FirstBytes) {
                    REQUIRE(got.counts.cut == 0);
                    REQUIRE(got.looked <= at + ZeroShare::UnitBytes);
                }
            }
        }
        memory[at] = 0;
    }
}

TEST_CASE("ZeroShare: alone when no worker is free", "[video_core]") {
    std::vector<u8> memory(8 * MiB);
    const auto busy = [](Common::UniqueFunction<void>) { return false; };
    Answer got = Look(memory, ZeroShare::Everything, 8, false, busy);
    REQUIRE(got.zero);
    REQUIRE(got.looked == memory.size());
    REQUIRE(got.counts.none_free == 1);
    memory.back() = 1;
    got = Look(memory, ZeroShare::Everything, 8, false, busy);
    REQUIRE_FALSE(got.zero);
}

TEST_CASE("ZeroShare: a worker that starts too late touches nothing", "[video_core]") {
    std::vector<Common::UniqueFunction<void>> late;
    {
        const std::vector<u8> memory(8 * MiB);
        REQUIRE(Look(memory, ZeroShare::Everything, 8, true, [&late](auto task) {
                    late.push_back(std::move(task));
                    return true;
                }).zero);
    }
    REQUIRE(late.size() == 7);
    for (const auto& task : late) {
        task();
    }
}

TEST_CASE("ZeroShare: which blocks a slice has", "[video_core]") {
    REQUIRE_FALSE(ZeroShare::SliceRuns(4, 0).has_value());
    REQUIRE_FALSE(ZeroShare::SliceRuns(6, 1).has_value());
    REQUIRE_FALSE(ZeroShare::SliceRuns(4, 6).has_value());
    // The 512x512 slices of the volume in Zelda: 8 KiB of every 128 KiB.
    const auto runs = ZeroShare::SliceRuns(4, 4);
    REQUIRE(runs.has_value());
    REQUIRE(runs->run == 8 * KiB);
    REQUIRE(runs->block == 128 * KiB);
}

TEST_CASE("ZeroShare: a slice's runs are all the untiling reads", "[video_core]") {
    Common::ThreadWorker pool{3, "ZeroShare"};
    struct Size {
        u32 width;
        u32 height;
    };
    for (const Size size : {Size{256, 256}, Size{100, 60}, Size{65, 129}, Size{16, 300}}) {
        for (const u32 bytes : {1U, 2U, 4U, 8U, 16U}) {
            for (const u32 high : {0U, 1U, 4U, 5U}) {
                for (const u32 deep : {1U, 2U, 4U, 5U}) {
                    for (const u32 alignment : {1U, 6U}) {
                        for (const bool native : {false, true}) {
                            CAPTURE(size.width, size.height, bytes, high, deep, alignment, native);
                            const auto runs = ZeroShare::SliceRuns(high, deep);
                            REQUIRE(runs.has_value());
                            const u64 across = Common::DivCeil(
                                Common::AlignUpLog2(size.width, alignment) * bytes,
                                Tegra::Texture::GOB_SIZE_X);
                            const u64 down =
                                Common::DivCeil(size.height, Tegra::Texture::GOB_SIZE_Y << high);
                            const u64 total = across * down * runs->block;
                            // Other slices hold data, this one none.
                            std::vector<u8> memory(total, 0xFF);
                            for (u64 block = 0; block < total; block += runs->block) {
                                std::memset(memory.data() + block, 0, runs->run);
                            }
                            std::vector<u8> texels(u64{size.width} * size.height * bytes, 0xCD);
                            Tegra::Texture::UnswizzleTexture(texels, memory, bytes, size.width,
                                                             size.height, 1, high, deep, alignment,
                                                             native);
                            REQUIRE(ZeroShare::IsZero(texels.data(), texels.size()));
                            const Answer got =
                                Look(memory, *runs, ZeroShare::SliceThreads, false, pool);
                            REQUIRE(got.zero);
                            REQUIRE(got.looked == total >> deep);

                            // Its last texel, tiled as the game does it.
                            std::vector<u8> one(texels.size());
                            one.back() = 1;
                            std::fill(memory.begin(), memory.end(), u8{});
                            Tegra::Texture::SwizzleTexture(memory, one, bytes, size.width,
                                                           size.height, 1, high, deep, alignment,
                                                           native);
                            REQUIRE_FALSE(
                                Look(memory, *runs, ZeroShare::SliceThreads, false, pool).zero);
                        }
                    }
                }
            }
        }
    }
}
