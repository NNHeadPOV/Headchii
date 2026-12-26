// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>

#include "common/common_types.h"
#include "common/scratch_buffer.h"
#include "common/thread_worker.h"

namespace Tegra::Texture {

inline constexpr size_t ParallelUnswizzleMinBytes = 2 * 1024 * 1024;
inline constexpr size_t ParallelSwizzleMinBytes = 2 * 1024 * 1024;

class UnswizzleWorker {
public:
    bool TryUnswizzle(std::span<u8> output, std::span<const u8> input, u32 bytes_per_pixel,
                      u32 width, u32 height, u32 depth, u32 block_height, u32 block_depth,
                      u32 stride_alignment, bool native_tiling, bool verify,
                      Common::ThreadWorker* workers = nullptr);

private:
    Common::ScratchBuffer<u8> owned;
};

/// SwizzleTexture for a large 2D level, shared between the caller and idle texture workers. All of
/// it is written on return. Returns false with nothing written when it is not worth dividing.
[[nodiscard]] bool TryParallelSwizzle(std::span<u8> output, std::span<const u8> input,
                                      u32 bytes_per_pixel, u32 width, u32 height, u32 depth,
                                      u32 block_height, u32 block_depth, u32 stride_alignment,
                                      bool native_tiling, Common::ThreadWorker* workers = nullptr,
                                      void (*before_queue_for_test)(size_t queued) = nullptr);

} // namespace Tegra::Texture
