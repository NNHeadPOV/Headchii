// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

struct VtxDeviceCapabilities {
    bool buffer_address{};
    bool shader_int64{};
    bool timeline{};
    bool wait_semaphores{};
    bool get_counter{};
    u32 subgroup_size{};
    bool compute_warp_control{};

    [[nodiscard]] constexpr const char* FallbackReason() const {
        if (!buffer_address || !shader_int64) {
            return "VTX-HLE requires Vulkan buffer device addresses and 64-bit shader integers.";
        }
        if (!timeline) {
            return "VTX-HLE requires Vulkan timeline semaphores.";
        }
        if (!wait_semaphores) {
            return "VTX-HLE requires the Vulkan command vkWaitSemaphores.";
        }
        if (!get_counter) {
            return "VTX-HLE requires the Vulkan command vkGetSemaphoreCounterValue.";
        }
        if (subgroup_size < GuestWarpSize && !compute_warp_control) {
            return "VTX-HLE requires compute subgroups of at least 32 lanes or support for "
                   "requesting a 32-lane compute subgroup.";
        }
        return nullptr;
    }
};

} // namespace Vulkan
