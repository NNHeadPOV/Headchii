// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

/// Whether a 32-bit float atomic add to a storage buffer is emitted as the instruction of
/// `VK_EXT_shader_atomic_float` instead of a compare-exchange loop.
/// - The device must offer `shaderBufferFloat32AtomicAdd`.
/// - The shader reaches the word through a second, float view of the buffer, so descriptor
///   aliasing must work (it does not on Qualcomm's driver).
/// - Only NVIDIA's proprietary driver for now: it is the one this ran on. Other drivers that offer
///   the feature keep the loop until they are tested.
constexpr bool ShouldUseFloat32AtomicAdd(VkDriverId driver_id, bool buffer_add_supported,
                                         bool descriptor_aliasing_supported) noexcept {
    return driver_id == VK_DRIVER_ID_NVIDIA_PROPRIETARY && buffer_add_supported &&
           descriptor_aliasing_supported;
}

} // namespace Vulkan
