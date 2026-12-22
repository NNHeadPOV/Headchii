// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>
#include <vector>

#include "common/common_types.h"

namespace Tegra {
class MemoryManager;
}

namespace VideoCommon {

/// HEADCHI_OPACITY_INPLACE=1 (boot, default 0). Off keeps the copy-then-scan path.
[[nodiscard]] bool OpacityInPlaceEnabled() noexcept;

/// True if every span has size a multiple of 16, so a scan of the spans is the same 16-byte
/// stream as a scan of their concatenation.
[[nodiscard]] bool AstcSpansAreBlockAligned(std::span<const std::span<const u8>> spans) noexcept;

/// Same opaque test as AstcDataLooksOpaque on the concatenation, when every span is 16-byte
/// aligned. Unaligned lists are not used by the GPU path.
[[nodiscard]] bool AstcSpansLookOpaque(std::span<const std::span<const u8>> spans);

/// In-place guest scan when the range is readable; otherwise today's copy into fallback_buffer
/// and AstcDataLooksOpaque. Same answer as the copy path for a stable mapping.
[[nodiscard]] bool AstcGpuDataLooksOpaque(const Tegra::MemoryManager& gpu_memory, GPUVAddr gpu_addr,
                                          size_t scan_bytes, std::vector<u8>& fallback_buffer);

} // namespace VideoCommon
