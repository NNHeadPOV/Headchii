// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// After Lichii #3761 (danieljesus), "vulkan: Don't ask for storage usage on opaque ASTC kept as BC1".

#pragma once

#include <cstdlib>

#include <vulkan/vulkan_core.h>

namespace Vulkan::HeadchiBc1Storage {

/// HEADCHI_BC1_NO_STORAGE (boot, 0 = as before): the pictures re-compressed to BC1 are made without
/// storage usage. Vulkan does not allow asking for a usage the format lacks, and drivers generally
/// have none for BC1.
[[nodiscard]] inline bool LeaveOut() noexcept {
    static const bool on = [] {
        const char* const value = std::getenv("HEADCHI_BC1_NO_STORAGE");
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }();
    return on;
}

/// Whether a picture kept in another format than the game's needs storage usage. The GPU decoder
/// writes RGBA8 as storage; BC1 is only copied to.
[[nodiscard]] constexpr bool Needed(VkFormat replacement, bool leave_out) noexcept {
    return !leave_out || replacement == VK_FORMAT_A8B8G8R8_UNORM_PACK32 ||
           replacement == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

} // namespace Vulkan::HeadchiBc1Storage
