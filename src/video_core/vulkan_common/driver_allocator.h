// SPDX-FileCopyrightText: Copyright 2026 Lichii
// SPDX-License-Identifier: GPL-3.0-or-later

// Lichii #3886 by Zortos: the callbacks and PipelineBuildMemory. Headchii uses them only when the
// game runs on a small AMD card.

#pragma once

#include <vulkan/vulkan_core.h>

#include "common/common_types.h"

namespace Vulkan::vk {

/// When one allocation of a pipeline build fails and a later one succeeds, AMD's compiler goes on
/// without its result and reads through a bad pointer (amdvlk64.dll 2.0.279 on Polaris). With
/// host memory callbacks on the instance the rest of that build's allocations fail too, and the
/// driver returns an error. The driver takes them from the instance only, not from the device.
///
/// HEADCHI_AMD_DRIVER_ALLOC (boot): 1 or unset = when the game runs on a small AMD card
/// (small_amd_card.h), 0 = never, 2 = on any card. Windows only.
[[nodiscard]] bool WantsDriverAllocator(u32 vendor_id, u64 heap_bytes) noexcept;

/// Whether WantsDriverAllocator can say yes at all: the card need not be looked up otherwise.
[[nodiscard]] bool MayWantDriverAllocator() noexcept;

/// The instance made while this is held gets the callbacks. One at a time.
class DriverAllocatorScope {
public:
    DriverAllocatorScope() noexcept;
    ~DriverAllocatorScope();

    DriverAllocatorScope(const DriverAllocatorScope&) = delete;
    DriverAllocatorScope& operator=(const DriverAllocatorScope&) = delete;
};

/// What to make an instance with: the callbacks inside a DriverAllocatorScope, else null.
[[nodiscard]] const VkAllocationCallbacks* DriverAllocator() noexcept;

/// Remembers an instance made with DriverAllocator's callbacks...
void NoteDriverAllocatorInstance(VkInstance instance) noexcept;

/// ...which must be destroyed with them too: returns them for that instance and forgets it. Null
/// for every other instance.
[[nodiscard]] const VkAllocationCallbacks* TakeDriverAllocatorOf(VkInstance instance) noexcept;

/// Held around a driver pipeline build. Once an allocation of DriverAllocator's fails on this
/// thread, the rest of the build's fail too, and the driver returns VK_ERROR_OUT_OF_HOST_MEMORY.
class PipelineBuildMemory {
public:
    PipelineBuildMemory() noexcept;
    ~PipelineBuildMemory();

    PipelineBuildMemory(const PipelineBuildMemory&) = delete;
    PipelineBuildMemory& operator=(const PipelineBuildMemory&) = delete;

    /// Whether an allocation of the build this thread is in has failed.
    [[nodiscard]] static bool Exhausted() noexcept;

    /// Records a failed allocation. Does nothing outside a pipeline build.
    static void MarkExhausted() noexcept;

private:
    bool outer_building;
    bool outer_exhausted;
};

} // namespace Vulkan::vk
