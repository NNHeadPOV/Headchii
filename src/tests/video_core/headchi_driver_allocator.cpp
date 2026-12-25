// SPDX-FileCopyrightText: Copyright 2026 Lichii
// SPDX-License-Identifier: GPL-3.0-or-later

// Lichii #3886 by Zortos: the callbacks and PipelineBuildMemory.

#include <limits>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/vulkan_common/driver_allocator.h"
#include "video_core/vulkan_common/vulkan_device.h"

using namespace Vulkan;
using Vulkan::vk::PipelineBuildMemory;

namespace {
constexpr u64 MiB = u64{1} << 20;
constexpr u32 Amd = 0x1002;
constexpr u32 Nvidia = 0x10DE;

struct Card {
    PhysicalDeviceSummary summary;
    u32 vendor;
};

// As CreateGameInstance: the card CreateDevice picks decides, no other one in the PC.
bool GetsCallbacks(const std::vector<Card>& cards, u32 saved_index, std::string_view saved_name) {
    std::vector<PhysicalDeviceSummary> summaries;
    for (const Card& card : cards) {
        summaries.push_back(card.summary);
    }
    const size_t index = PickPhysicalDevice(summaries, saved_index, saved_name).index;
    return vk::WantsDriverAllocator(cards[index].vendor, summaries[index].local_memory);
}

const Card Rtx5090{{"NVIDIA GeForce RTX 5090", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 32607 * MiB},
                   Nvidia};
const Card AmdInCpu{{"AMD Radeon(TM) Graphics", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 512 * MiB},
                    Amd};
const Card Rx570{{"Radeon RX 570 Series", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 3840 * MiB}, Amd};
const Card Rx590{{"Radeon RX 590 Series", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 7936 * MiB}, Amd};
} // namespace

// These run with HEADCHI_AMD_DRIVER_ALLOC unset.
TEST_CASE("Driver allocator: the card the game runs on decides, not another one in the PC",
          "[video_core][headchi_driver_allocator]") {
    REQUIRE_FALSE(GetsCallbacks({Rtx5090}, 0, ""));
    REQUIRE_FALSE(GetsCallbacks({Rtx5090, AmdInCpu}, 0, ""));
    REQUIRE_FALSE(GetsCallbacks({AmdInCpu, Rtx5090}, 0, ""));
    REQUIRE_FALSE(GetsCallbacks({Rx570, Rtx5090}, 0, ""));
    REQUIRE_FALSE(GetsCallbacks({Rx570, Rtx5090}, 1, Rtx5090.summary.name));
    REQUIRE_FALSE(GetsCallbacks({Rx590}, 0, ""));
    REQUIRE_FALSE(GetsCallbacks({Rx590, AmdInCpu}, 0, ""));
#ifdef _WIN32
    REQUIRE(GetsCallbacks({Rx570}, 0, ""));
    REQUIRE(GetsCallbacks({Rtx5090, Rx570}, 1, Rx570.summary.name));
#endif
}

TEST_CASE("Driver allocator: only the instance made in the scope is destroyed with the callbacks",
          "[video_core][headchi_driver_allocator]") {
    int a{};
    int b{};
    const auto first = reinterpret_cast<VkInstance>(&a);
    const auto second = reinterpret_cast<VkInstance>(&b);
    REQUIRE(vk::DriverAllocator() == nullptr);
    REQUIRE(vk::TakeDriverAllocatorOf(first) == nullptr);
    const VkAllocationCallbacks* made{};
    {
        const vk::DriverAllocatorScope scope;
        made = vk::DriverAllocator();
        vk::NoteDriverAllocatorInstance(first);
        // One at a time: the next instance is made without
        REQUIRE(vk::DriverAllocator() == nullptr);
    }
    REQUIRE(vk::DriverAllocator() == nullptr);
    REQUIRE(vk::TakeDriverAllocatorOf(second) == nullptr);
    REQUIRE(vk::TakeDriverAllocatorOf(first) == made);
    REQUIRE(vk::TakeDriverAllocatorOf(first) == nullptr);
}

#ifdef _WIN32
TEST_CASE("Driver allocator: after one failed allocation the rest of the build's fail too",
          "[video_core][headchi_driver_allocator]") {
    const vk::DriverAllocatorScope scope;
    const VkAllocationCallbacks* const c = vk::DriverAllocator();
    REQUIRE(c != nullptr);
    constexpr auto Scope = VK_SYSTEM_ALLOCATION_SCOPE_COMMAND;
    constexpr size_t TooMuch = (std::numeric_limits<size_t>::max)() / 4;
    void* const before = c->pfnAllocation(nullptr, 64, 8, Scope);
    REQUIRE(before != nullptr);
    {
        const PipelineBuildMemory build;
        REQUIRE(c->pfnAllocation(nullptr, TooMuch, 16, Scope) == nullptr);
        REQUIRE(c->pfnAllocation(nullptr, 64, 16, Scope) == nullptr);
        // A refused reallocation leaves the old block to its owner
        REQUIRE(c->pfnReallocation(nullptr, before, 128, 8, Scope) == nullptr);
    }
    void* const after = c->pfnReallocation(nullptr, before, 128, 8, Scope);
    REQUIRE(after != nullptr);
    c->pfnFree(nullptr, after);
    c->pfnFree(nullptr, nullptr);
}
#endif

TEST_CASE("A failed allocation lasts until its pipeline build ends",
          "[video_core][headchi_driver_allocator]") {
    {
        const PipelineBuildMemory build;
        REQUIRE_FALSE(PipelineBuildMemory::Exhausted());
        PipelineBuildMemory::MarkExhausted();
        REQUIRE(PipelineBuildMemory::Exhausted());
        {
            const PipelineBuildMemory nested;
            REQUIRE_FALSE(PipelineBuildMemory::Exhausted());
        }
        REQUIRE(PipelineBuildMemory::Exhausted());
    }
    REQUIRE_FALSE(PipelineBuildMemory::Exhausted());
    const PipelineBuildMemory next;
    REQUIRE_FALSE(PipelineBuildMemory::Exhausted());
}

TEST_CASE("A failed allocation outside a pipeline build is not kept",
          "[video_core][headchi_driver_allocator]") {
    PipelineBuildMemory::MarkExhausted();
    REQUIRE_FALSE(PipelineBuildMemory::Exhausted());
}

TEST_CASE("A failed allocation does not reach another thread's pipeline build",
          "[video_core][headchi_driver_allocator]") {
    const PipelineBuildMemory build;
    PipelineBuildMemory::MarkExhausted();
    bool other = true;
    std::thread{[&other] {
        const PipelineBuildMemory other_build;
        other = PipelineBuildMemory::Exhausted();
    }}.join();
    REQUIRE_FALSE(other);
}
