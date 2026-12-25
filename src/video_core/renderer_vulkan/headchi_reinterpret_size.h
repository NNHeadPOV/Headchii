// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <span>

#include "common/common_types.h"
#include "video_core/texture_cache/types.h"

namespace Vulkan {

/// The bytes of the buffer ReinterpretImage copies through. A copy writes all of its layers there
/// one after the other; without them in the size, a copy of several layers wrote past its end.
/// After zortos293/Lichii#3946.
[[nodiscard]] constexpr size_t ReinterpretBufferSize(std::span<const VideoCommon::ImageCopy> copies,
                                                     u32 bytes_per_texel) noexcept {
    size_t size = 0;
    for (const VideoCommon::ImageCopy& copy : copies) {
        const s32 layers =
            (std::max)({copy.src_subresource.num_layers, copy.dst_subresource.num_layers, 1});
        size += size_t{copy.extent.width} * copy.extent.height * copy.extent.depth *
                static_cast<size_t>(layers) * bytes_per_texel;
    }
    return size;
}

} // namespace Vulkan
