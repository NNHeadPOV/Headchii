// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <optional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/buffer_cache/virtual_range_cache.h"

namespace {

using VideoCommon::VirtualRangeCache;

constexpr GPUVAddr BASE = 0x100000;
constexpr GPUVAddr HOLE = 0x10000;
constexpr GPUVAddr OTHER = 0x400000;

/// GPU memory that is contiguous, except for a device address jump HOLE into a split range.
struct FakeMemory {
    bool split{};
    mutable int walks{};

    size_t GetID() const {
        return 1;
    }

    std::vector<std::pair<GPUVAddr, size_t>> GetSubmappedRange(GPUVAddr gpu_addr,
                                                               size_t size) const {
        ++walks;
        if (split && gpu_addr < BASE + HOLE && gpu_addr + size > BASE + HOLE) {
            const size_t first = BASE + HOLE - gpu_addr;
            return {{gpu_addr, first}, {BASE + HOLE, size - first}};
        }
        return {{gpu_addr, size}};
    }

    std::optional<DAddr> GpuToCpuAddress(GPUVAddr gpu_addr) const {
        return DAddr{gpu_addr + 0x1000};
    }
};

} // Anonymous namespace

TEST_CASE("VirtualRangeCache walks a contiguous address once for its longest size",
          "[video_core][virtual_range_cache]") {
    FakeMemory memory;
    VirtualRangeCache cache;
    REQUIRE(cache.Query(memory, BASE, 0x4000)->size() == 1);
    REQUIRE(memory.walks == 1);
    // Longer: walked again, and kept.
    REQUIRE(cache.Query(memory, BASE, 0x200000)->size() == 1);
    REQUIRE(memory.walks == 2);
    // Alternating sizes up to the longest walk nothing.
    for (int i = 0; i < 16; ++i) {
        REQUIRE(cache.Query(memory, BASE, 0x4000)->size() == 1);
        REQUIRE(cache.Query(memory, BASE, 0x200000)->size() == 1);
        REQUIRE(cache.Query(memory, BASE, 0x1000)->size() == 1);
    }
    REQUIRE(memory.walks == 2);
}

TEST_CASE("VirtualRangeCache walks again for ranges of a split address",
          "[video_core][virtual_range_cache]") {
    FakeMemory memory{.split = true};
    VirtualRangeCache cache;
    REQUIRE(cache.Query(memory, BASE, HOLE * 2)->size() == 2);
    // A prefix of a split range may be whole: the list of the longer range doesn't answer it.
    REQUIRE(cache.Query(memory, BASE, HOLE / 2)->size() == 1);
    REQUIRE(memory.walks == 2);
    REQUIRE(cache.Query(memory, BASE, HOLE * 2)->size() == 2);
    REQUIRE(memory.walks == 3);
}

TEST_CASE("VirtualRangeCache forgets a kept range when its tail is unmapped",
          "[video_core][virtual_range_cache]") {
    FakeMemory memory;
    VirtualRangeCache cache;
    REQUIRE(cache.Query(memory, BASE, 0x200000)->size() == 1);
    cache.Unmap(memory.GetID(), BASE + 0x100000, 0x1000);
    memory.split = true;
    REQUIRE(cache.Query(memory, BASE, HOLE * 2)->size() == 2);
    REQUIRE(memory.walks == 2);
}

TEST_CASE("VirtualRangeCache keeps an unrelated range when another range is unmapped",
          "[video_core][virtual_range_cache]") {
    FakeMemory memory;
    VirtualRangeCache cache;
    REQUIRE(cache.Query(memory, BASE, 0x200000)->size() == 1);
    REQUIRE(cache.Query(memory, OTHER, 0x4000)->size() == 1);
    REQUIRE(memory.walks == 2);
    cache.Unmap(memory.GetID(), BASE, 0x1000);
    REQUIRE(cache.Query(memory, OTHER, 0x4000)->size() == 1);
    REQUIRE(memory.walks == 2);
    REQUIRE(cache.Query(memory, BASE, 0x200000)->size() == 1);
    REQUIRE(memory.walks == 3);
}

TEST_CASE("VirtualRangeCache rewalks a split range after a partial overlapping unmap",
          "[video_core][virtual_range_cache]") {
    FakeMemory memory{.split = true};
    VirtualRangeCache cache;
    const auto* first = cache.Query(memory, BASE, HOLE * 2);
    REQUIRE(first->size() == 2);
    REQUIRE(first->front().device_addr == BASE + 0x1000);
    REQUIRE(memory.walks == 1);

    // A Mapped-to-Mapped remap of one tile queues Unmap of that GPU page only. The overlapping
    // split entry must drop; a later query walks the new backing.
    cache.Unmap(memory.GetID(), BASE + HOLE, 0x1000);
    const auto* second = cache.Query(memory, BASE, HOLE * 2);
    REQUIRE(memory.walks == 2);
    REQUIRE(second->size() == 2);
}
