// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// After Lichii #2634 (3b9dd83337d0), "vulkan: recover the present path from a stalled acquire or a
// changed surface": its bounded acquire. Written for this tree; GPL-3.0-or-later.

#pragma once

#include <algorithm>
#include <cstdlib>
#include <limits>

#include <vulkan/vulkan_core.h>

#include "common/common_types.h"

namespace Vulkan::HeadchiAcquire {

/// The wait for a window image, from HEADCHI_ACQUIRE_TIMEOUT_MS' value. Unset, 0 or no number:
/// without limit, as before. Else at least 250 ms, so a slow display is never taken for a lost one.
[[nodiscard]] inline u64 ParseTimeout(const char* value) noexcept {
    const long parsed = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    if (parsed <= 0) {
        return (std::numeric_limits<u64>::max)();
    }
    return static_cast<u64>(std::clamp(parsed, 250L, 60'000L)) * 1'000'000ULL;
}

/// A display that went away (a virtual display removed, a streamed session ended) can leave the
/// wait for its next image without an end, and the game with it.
[[nodiscard]] inline u64 TimeoutNs() noexcept {
    static const u64 timeout = ParseTimeout(std::getenv("HEADCHI_ACQUIRE_TIMEOUT_MS"));
    return timeout;
}

/// No image within the limit. The semaphore was not signaled and no image is held: the swapchain
/// is made again and asked once more, as after VK_ERROR_OUT_OF_DATE_KHR.
[[nodiscard]] constexpr bool GaveNoImage(VkResult result) noexcept {
    return result == VK_TIMEOUT || result == VK_NOT_READY;
}

} // namespace Vulkan::HeadchiAcquire
