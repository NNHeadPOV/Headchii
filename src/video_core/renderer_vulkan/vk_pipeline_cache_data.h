// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// After Lichii #3025 (9be47e582429) and #2725 (c6ae335b6ad4): keep the driver pipeline cache file
// when a save reads or writes nothing usable. GPL-3.0-or-later.

#pragma once

#include <algorithm>
#include <cstddef>
#include <ios>
#include <new>
#include <ostream>
#include <span>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan {

/// Reads a driver pipeline cache of `size` bytes (as its size query gave) through `read`
/// (vkGetPipelineCacheData) into `bytes`; `size` is then the byte count read, 0 after an error.
/// VK_ERROR_OUT_OF_HOST_MEMORY when the buffer cannot be allocated. VK_INCOMPLETE when pipelines
/// were built into the cache after the query: what was read is a smaller valid cache.
template <typename Read, typename Allocator>
[[nodiscard]] VkResult ReadPipelineCacheData(Read&& read, size_t& size,
                                             std::vector<char, Allocator>& bytes) {
    try {
        bytes.resize(size);
    } catch (const std::bad_alloc&) {
        size = 0;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const VkResult result = read(&size, bytes.data());
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        size = 0;
        return result;
    }
    size = (std::min)(size, bytes.size());
    return result;
}

/// Whether what was read is worth replacing the file with: at least the header every driver cache
/// starts with, and after VK_INCOMPLETE more than that (a header alone then stands for an empty
/// cache in place of a full one).
[[nodiscard]] constexpr bool UsablePipelineCacheData(VkResult result, size_t size) noexcept {
    constexpr size_t header = sizeof(VkPipelineCacheHeaderVersionOne);
    return (result == VK_SUCCESS && size >= header) || (result == VK_INCOMPLETE && size > header);
}

/// Writes the file's contents: `magic`, `version`, then `data` in pieces of `chunk` bytes, calling
/// `progress` after each. Throws std::ios_base::failure when the stream takes only part of a
/// write. Such a write sets badbit alone, so badbit must be armed along with failbit: a piece cut
/// short by a full disk threw nothing, and the cut file was renamed over the good one.
template <typename Progress>
void WritePipelineCacheFile(std::ostream& out, std::span<const char> magic, u32 version,
                            std::span<const char> data, size_t chunk, Progress&& progress) {
    chunk = (std::max)(chunk, size_t{1});
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.write(magic.data(), static_cast<std::streamsize>(magic.size()))
        .write(reinterpret_cast<const char*>(&version), sizeof(version));
    for (size_t offset = 0; offset < data.size(); offset += chunk) {
        out.write(data.data() + offset,
                  static_cast<std::streamsize>((std::min)(chunk, data.size() - offset)));
        progress();
    }
}

} // namespace Vulkan
