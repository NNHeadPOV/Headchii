// SPDX-FileCopyrightText: Copyright 2026 Lichii
// SPDX-License-Identifier: GPL-3.0-or-later

// Lichii #3886 by Zortos: the callbacks and PipelineBuildMemory. Headchii uses them only when the
// game runs on a small AMD card.

#ifdef _WIN32
#include <algorithm>
#include <cstddef>
#include <malloc.h>
#endif

#include <atomic>
#include <cstdlib>

#include "video_core/small_amd_card.h"
#include "video_core/vulkan_common/driver_allocator.h"

namespace Vulkan::vk {
namespace {

thread_local bool building{};
thread_local bool exhausted{};

// Not thread-local: CreateInstance makes the instance on a thread of its own.
std::atomic<bool> in_scope{};
std::atomic<VkInstance> noted{};

#ifdef _WIN32
constexpr size_t MinAlignment = 16; // What HeapAlloc gives

void* VKAPI_PTR Allocate(void*, size_t size, size_t alignment, VkSystemAllocationScope) {
    if (PipelineBuildMemory::Exhausted()) {
        return nullptr;
    }
    void* const memory =
        _aligned_malloc((std::max)(size, size_t{1}), (std::max)(alignment, MinAlignment));
    if (memory == nullptr) {
        PipelineBuildMemory::MarkExhausted();
    }
    return memory;
}

void VKAPI_PTR Free(void*, void* memory) {
    _aligned_free(memory);
}

void* VKAPI_PTR Reallocate(void* user_data, void* original, size_t size, size_t alignment,
                           VkSystemAllocationScope scope) {
    if (original == nullptr) {
        return Allocate(user_data, size, alignment, scope);
    }
    if (size == 0) {
        Free(user_data, original);
        return nullptr;
    }
    if (PipelineBuildMemory::Exhausted()) {
        return nullptr;
    }
    void* const memory = _aligned_realloc(original, size, (std::max)(alignment, MinAlignment));
    if (memory == nullptr) {
        PipelineBuildMemory::MarkExhausted();
    }
    return memory;
}

constexpr VkAllocationCallbacks callbacks{
    .pUserData = nullptr,
    .pfnAllocation = Allocate,
    .pfnReallocation = Reallocate,
    .pfnFree = Free,
    .pfnInternalAllocation = nullptr,
    .pfnInternalFree = nullptr,
};
constexpr const VkAllocationCallbacks* Callbacks = &callbacks;
#else
constexpr const VkAllocationCallbacks* Callbacks = nullptr;
#endif

VideoCore::SmallAmdCard::Mode SwitchMode() noexcept {
    static const auto mode =
        VideoCore::SmallAmdCard::ParseMode(std::getenv("HEADCHI_AMD_DRIVER_ALLOC"));
    return mode;
}

} // Anonymous namespace

bool MayWantDriverAllocator() noexcept {
    return Callbacks != nullptr && SwitchMode() != VideoCore::SmallAmdCard::Mode::Off;
}

bool WantsDriverAllocator(u32 vendor_id, u64 heap_bytes) noexcept {
    return MayWantDriverAllocator() &&
           VideoCore::SmallAmdCard::Applies(
               SwitchMode(), vendor_id == VideoCore::SmallAmdCard::AmdVendorId, heap_bytes);
}

DriverAllocatorScope::DriverAllocatorScope() noexcept {
    in_scope.store(true);
}

DriverAllocatorScope::~DriverAllocatorScope() {
    in_scope.store(false);
}

const VkAllocationCallbacks* DriverAllocator() noexcept {
    return in_scope.load() && noted.load() == VK_NULL_HANDLE ? Callbacks : nullptr;
}

void NoteDriverAllocatorInstance(VkInstance instance) noexcept {
    noted.store(instance);
}

const VkAllocationCallbacks* TakeDriverAllocatorOf(VkInstance instance) noexcept {
    VkInstance expected = instance;
    return instance != VK_NULL_HANDLE && noted.compare_exchange_strong(expected, VK_NULL_HANDLE)
               ? Callbacks
               : nullptr;
}

PipelineBuildMemory::PipelineBuildMemory() noexcept
    : outer_building{building}, outer_exhausted{exhausted} {
    building = true;
    exhausted = false;
}

PipelineBuildMemory::~PipelineBuildMemory() {
    building = outer_building;
    exhausted = outer_exhausted;
}

bool PipelineBuildMemory::Exhausted() noexcept {
    return exhausted;
}

void PipelineBuildMemory::MarkExhausted() noexcept {
    exhausted = building;
}

} // namespace Vulkan::vk
