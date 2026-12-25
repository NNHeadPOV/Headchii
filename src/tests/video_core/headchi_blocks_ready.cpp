// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "video_core/vulkan_common/vulkan_kept_blocks.h"

using Vulkan::KeptBlocks;

namespace {
constexpr VkDeviceSize MiB = VkDeviceSize{1} << 20;
constexpr VkDeviceSize Size = 32 * MiB;
constexpr VkMemoryAllocateFlags Flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;

std::atomic<u64> g_next{1};
std::atomic<u32> g_allocated{0};
std::atomic<u32> g_freed{0};
std::atomic<bool> g_fail{false};

VKAPI_ATTR VkResult VKAPI_CALL FakeAllocate(VkDevice, const VkMemoryAllocateInfo*,
                                            const VkAllocationCallbacks*, VkDeviceMemory* memory) {
    if (g_fail) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    ++g_allocated;
    *memory = (VkDeviceMemory)(g_next++);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL FakeFree(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {
    ++g_freed;
}

VkPhysicalDeviceMemoryProperties Properties() {
    VkPhysicalDeviceMemoryProperties properties{};
    properties.memoryHeapCount = 1;
    properties.memoryTypeCount = 1;
    properties.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    return properties;
}

/// What the allocator asks the driver for.
struct Request {
    explicit Request(VkDeviceSize size) {
        flags.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
        flags.flags = Flags;
        info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        info.pNext = &flags;
        info.allocationSize = size;
    }
    VkMemoryAllocateFlagsInfo flags{};
    VkMemoryAllocateInfo info{};
};

struct Fixture {
    Fixture() : kept{(VkDevice)(u64{1}), FakeAllocate, FakeFree, Properties()} {
        g_allocated = 0;
        g_freed = 0;
        g_fail = false;
    }
    /// Frames until `blocks` blocks are ready (5 s at most).
    bool Fill(u64 blocks) {
        for (int i = 0; i < 5000 && kept.KeptBytes() != blocks * Size; ++i) {
            kept.Tick();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return kept.KeptBytes() == blocks * Size;
    }
    /// Some frames, with time for the worker to do what it must not do.
    void Frames() {
        for (int i = 0; i < 30; ++i) {
            kept.Tick();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }
    KeptBlocks kept;
};
} // namespace

TEST_CASE("HeadchiBlocksReady: the switch", "[video_core]") {
    REQUIRE(KeptBlocks::ParseReady(nullptr) == 0);
    REQUIRE(KeptBlocks::ParseReady("") == 0);
    REQUIRE(KeptBlocks::ParseReady("0") == 0);
    REQUIRE(KeptBlocks::ParseReady("-3") == 0);
    REQUIRE(KeptBlocks::ParseReady("1") == KeptBlocks::DefaultReady);
    REQUIRE(KeptBlocks::ParseReady("4") == 4);
    REQUIRE(KeptBlocks::ParseReady("400") == KeptBlocks::MaxReady);
}

TEST_CASE("HeadchiBlocksReady: off does nothing", "[video_core]") {
    REQUIRE(KeptBlocks::SwitchCap() == 0);
    Fixture f;
    f.kept.SetLimit(4096 * MiB);
    f.Frames();
    REQUIRE(g_allocated == 0);
    const Request request{Size};
    VkDeviceMemory memory{};
    REQUIRE_FALSE(f.kept.Take(request.info, memory));
    f.kept.Track(request.info, (VkDeviceMemory)(u64{77}));
    REQUIRE_FALSE(f.kept.Keep((VkDeviceMemory)(u64{77})));
}

TEST_CASE("HeadchiBlocksReady: filled, handed out and filled again", "[video_core]") {
    Fixture f;
    REQUIRE(f.kept.StartReady(0, Size, 3, Flags));
    // Nothing before the budget is known.
    f.Frames();
    REQUIRE(g_allocated == 0);
    f.kept.SetLimit(4096 * MiB);
    REQUIRE(f.Fill(3));
    f.Frames();
    REQUIRE(g_allocated == 3);

    const Request request{Size};
    VkDeviceMemory memory{};
    REQUIRE(f.kept.Take(request.info, memory));
    REQUIRE(g_allocated == 3);
    REQUIRE(f.kept.KeptBytes() == 2 * Size);
    // Another size, or other flags, is the driver's.
    const Request other{Size * 2};
    VkDeviceMemory unused{};
    REQUIRE_FALSE(f.kept.Take(other.info, unused));
    VkMemoryAllocateInfo plain = request.info;
    plain.pNext = nullptr;
    REQUIRE_FALSE(f.kept.Take(plain, unused));

    REQUIRE(f.Fill(3));
    REQUIRE(g_allocated == 4);
    // The stock is full: a freed block goes back to the driver. With room it is kept.
    REQUIRE_FALSE(f.kept.Keep(memory));
    REQUIRE(f.kept.Take(request.info, memory));
    REQUIRE(f.kept.Keep(memory));
    REQUIRE(f.kept.KeptBytes() == 3 * Size);
    // Never a block of another size.
    f.kept.Track(other.info, (VkDeviceMemory)(u64{9999}));
    REQUIRE(f.kept.Take(request.info, memory));
    REQUIRE_FALSE(f.kept.Keep((VkDeviceMemory)(u64{9999})));

    f.kept.Close();
    REQUIRE(f.kept.KeptBytes() == 0);
    // Everything the worker made and nobody holds was given back.
    REQUIRE(g_allocated == g_freed + 2);
}

TEST_CASE("HeadchiBlocksReady: the budget and a shortage stop it", "[video_core]") {
    Fixture f;
    REQUIRE(f.kept.StartReady(0, Size, 8, Flags));
    // One block of the limit stays free, so filling and trimming do not take turns.
    f.kept.SetLimit(4 * Size);
    REQUIRE(f.Fill(3));
    f.Frames();
    REQUIRE(f.kept.KeptBytes() == 3 * Size);
    REQUIRE(g_freed == 0);
    f.kept.SetLimit(Size);
    REQUIRE(f.Fill(1));
    // Given back for a shortage: nothing new for a while, whatever the limit says.
    f.kept.SetLimit(4096 * MiB);
    REQUIRE(f.kept.Release() >= Size);
    const u32 made = g_allocated;
    f.Frames();
    REQUIRE(g_allocated <= made + 1); // one may have been on its way
    REQUIRE(f.kept.KeptBytes() <= Size);
}

TEST_CASE("HeadchiBlocksReady: a refusal of the driver pauses the worker", "[video_core]") {
    Fixture f;
    REQUIRE(f.kept.StartReady(0, Size, 4, Flags));
    g_fail = true;
    f.kept.SetLimit(4096 * MiB);
    f.Frames();
    g_fail = false;
    f.Frames();
    REQUIRE(g_allocated == 0);
    REQUIRE(f.kept.KeptBytes() == 0);
}

TEST_CASE("HeadchiBlocksReady: sizes that cannot be kept are refused", "[video_core]") {
    Fixture f;
    REQUIRE_FALSE(f.kept.StartReady(0, 24 * MiB, 4, Flags));
    REQUIRE_FALSE(f.kept.StartReady(0, 128 * MiB, 4, Flags));
    REQUIRE_FALSE(f.kept.StartReady(0, Size, 0, Flags));
}
