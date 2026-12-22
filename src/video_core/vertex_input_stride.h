// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdlib>

#include "common/common_types.h"

namespace VideoCommon {

/// HEADCHI_VERTEX_STRIDE=1: record dynamic vertex input again when only a stride changed.
/// Off by default.
[[nodiscard]] inline bool HeadchiVertexStrideOn() noexcept {
    static const bool on = [] {
        const char* const value = std::getenv("HEADCHI_VERTEX_STRIDE");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}

/// HEADCHI_VERTEX_STRIDE_COUNT=1: count draws whose only vertex-input change is a stride,
/// after the buffer cache has already cleared VertexBuffers. Off by default.
[[nodiscard]] inline bool HeadchiVertexStrideCountOn() noexcept {
    static const bool on = [] {
        const char* const value = std::getenv("HEADCHI_VERTEX_STRIDE_COUNT");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}

[[nodiscard]] inline u32 EffectiveVertexStride(u32 raw_stride, u32 binding,
                                               u32 repack_mask) noexcept {
    return ((repack_mask >> binding) & 1U) != 0 ? 72U : raw_stride;
}

/// True when any of the first `count` streams has a different effective stride from the last
/// vkCmdSetVertexInputEXT. Dynamic vertex input pipelines omit
/// VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE_EXT, so that call is the host stride.
template <typename GetStride>
[[nodiscard]] inline bool VertexInputStrideChanged(const std::array<u32, 32>& recorded_strides,
                                                   u32 count, GetStride&& current_stride) noexcept {
    for (u32 stream = 0; stream < count; ++stream) {
        if (current_stride(stream) != recorded_strides[stream]) {
            return true;
        }
    }
    return false;
}

} // namespace VideoCommon
