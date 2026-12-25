// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <vulkan/vulkan_core.h>

#include "common/common_types.h"

/// Which cards the changes for small AMD cards act on. Every other card keeps its code path: all
/// other vendors, and AMD cards with 6 GB and more.
namespace VideoCore::SmallAmdCard {

/// A 6 GB card without resizable BAR shows its memory as two heaps, 5.75 GiB and 256 MiB, so a
/// limit of 6 GiB on the main heap would take it for a smaller one. 4 GB cards stay under 4 GiB.
inline constexpr u64 HeapLimitBytes = u64{5} << 30;

inline constexpr u32 AmdVendorId = 0x1002;

/// Each change has a boot switch of its own with these values.
enum class Mode : u32 {
    Off = 0,   ///< Never
    Auto = 1,  ///< Only on a small AMD card (the default)
    Force = 2, ///< On any card, to run the path on one that is not small
};

[[nodiscard]] constexpr Mode ParseMode(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0') {
        return Mode::Auto;
    }
    return value[0] == '0' ? Mode::Off : value[0] == '2' ? Mode::Force : Mode::Auto;
}

[[nodiscard]] constexpr bool IsAmdDriver(VkDriverId id) noexcept {
    return id == VK_DRIVER_ID_AMD_PROPRIETARY || id == VK_DRIVER_ID_AMD_OPEN_SOURCE ||
           id == VK_DRIVER_ID_MESA_RADV;
}

/// `heap_bytes`: the size of the card's largest device-local heap. 0 = not known, not small.
[[nodiscard]] constexpr bool Applies(Mode mode, bool amd, u64 heap_bytes) noexcept {
    if (mode != Mode::Auto) {
        return mode == Mode::Force;
    }
    return amd && heap_bytes != 0 && heap_bytes < HeapLimitBytes;
}

} // namespace VideoCore::SmallAmdCard
