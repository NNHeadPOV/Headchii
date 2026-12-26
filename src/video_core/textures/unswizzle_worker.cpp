// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>
#include <latch>
#include <new>
#include <vector>

#include "common/alignment.h"
#include "common/div_ceil.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "video_core/textures/decoders.h"
#include "video_core/textures/unswizzle_worker.h"
#include "video_core/textures/workers.h"

namespace Tegra::Texture {

bool UnswizzleWorker::TryUnswizzle(std::span<u8> output, std::span<const u8> input,
                                   u32 bytes_per_pixel, u32 width, u32 height, u32 depth,
                                   u32 block_height, u32 block_depth, u32 stride_alignment,
                                   bool native_tiling, bool verify, Common::ThreadWorker* workers) {
    const size_t pitch = size_t{width} * bytes_per_pixel;
    const size_t host_bytes = pitch * height;
    if (!native_tiling || depth != 1 || block_depth != 0 ||
        host_bytes < ParallelUnswizzleMinBytes || (pitch & 3) == 0) {
        return false;
    }
    const u32 band_rows = GOB_SIZE_Y << block_height;
    const u32 first_rows = height / 2 / band_rows * band_rows;
    if (first_rows == 0) {
        return false;
    }
    const size_t stride = size_t{Common::AlignUpLog2(width, stride_alignment)} * bytes_per_pixel;
    const size_t band_bytes =
        Common::DivCeil(stride, size_t{GOB_SIZE_X}) * (size_t{GOB_SIZE} << block_height);
    const size_t guest_bytes = Common::DivCeil(height, band_rows) * band_bytes;
    if (guest_bytes > 32 * 1024 * 1024 || guest_bytes > 2 * host_bytes ||
        input.size() < guest_bytes || output.size() < host_bytes) {
        return false;
    }
    owned.resize_destructive(guest_bytes);
    std::memcpy(owned.data(), input.data(), guest_bytes);
    const std::span<const u8> snapshot{owned};
    const size_t guest_split = first_rows / band_rows * band_bytes;
    const size_t host_split = first_rows * pitch;
    std::latch completed{1};
    auto& pool = workers ? *workers : GetThreadWorkers();
    if (!pool.TryQueueWork([=, &completed] {
            SCOPE_EXIT {
                completed.count_down();
            };
            UnswizzleTexture(output.first(host_split), snapshot.first(guest_split), bytes_per_pixel,
                             width, first_rows, 1, block_height, 0, stride_alignment,
                             native_tiling);
        })) {
        return false;
    }
    {
        SCOPE_EXIT {
            completed.wait();
        };
        UnswizzleTexture(output.subspan(host_split, host_bytes - host_split),
                         snapshot.subspan(guest_split), bytes_per_pixel, width, height - first_rows,
                         1, block_height, 0, stride_alignment, native_tiling);
    }
    if (verify) {
        std::vector<u8> reference(host_bytes);
        UnswizzleTexture(reference, snapshot, bytes_per_pixel, width, height, depth, block_height,
                         block_depth, stride_alignment, native_tiling);
        if (std::memcmp(reference.data(), output.data(), host_bytes) != 0) {
            LOG_ERROR(HW_GPU,
                      "Nx2Perf unswizzle_workers: output differs for {}x{} bpp={} native={}", width,
                      height, bytes_per_pixel, native_tiling);
        }
        std::memcpy(output.data(), reference.data(), host_bytes);
    }
    return true;
}

bool TryParallelSwizzle(std::span<u8> output, std::span<const u8> input, u32 bytes_per_pixel,
                        u32 width, u32 height, u32 depth, u32 block_height, u32 block_depth,
                        u32 stride_alignment, bool native_tiling, Common::ThreadWorker* workers,
                        void (*before_queue_for_test)(size_t queued)) {
    const size_t pitch = size_t{width} * bytes_per_pixel;
    const size_t host_bytes = pitch * height;
    if (depth != 1 || block_depth != 0 || host_bytes < ParallelSwizzleMinBytes) {
        return false;
    }
    // A row of blocks is contiguous in guest memory, so no two tasks write the same bytes.
    const u32 band_rows = GOB_SIZE_Y << block_height;
    const u32 num_bands = Common::DivCeil(height, band_rows);
    const size_t stride = size_t{Common::AlignUpLog2(width, stride_alignment)} * bytes_per_pixel;
    const size_t band_bytes =
        Common::DivCeil(stride, size_t{GOB_SIZE_X}) * (size_t{GOB_SIZE} << block_height);
    if (num_bands < 2 || output.size() < num_bands * band_bytes || input.size() < host_bytes) {
        return false;
    }
    constexpr size_t MaxHelpers = 7;
    const u32 bands_per_task = (std::max)(1U, num_bands / 16U);
    const u32 num_tasks = Common::DivCeil(num_bands, bands_per_task);
    std::atomic<u32> next_task{0};
    const auto run = [&] {
        for (;;) {
            const u32 task = next_task.fetch_add(1, std::memory_order_relaxed);
            if (task >= num_tasks) {
                return;
            }
            const u32 first_band = task * bands_per_task;
            const u32 bands = (std::min)(bands_per_task, num_bands - first_band);
            const u32 first_row = first_band * band_rows;
            const u32 rows = (std::min)(height - first_row, bands * band_rows);
            SwizzleTexture(output.subspan(first_band * band_bytes, bands * band_bytes),
                           input.subspan(first_row * pitch, rows * pitch), bytes_per_pixel, width,
                           rows, 1, block_height, 0, stride_alignment, native_tiling);
        }
    };
    std::latch helpers{static_cast<std::ptrdiff_t>(MaxHelpers)};
    size_t queued = 0;
    SCOPE_EXIT {
        if (queued < MaxHelpers) {
            helpers.count_down(static_cast<std::ptrdiff_t>(MaxHelpers - queued));
        }
        next_task.store(num_tasks, std::memory_order_relaxed);
        helpers.wait();
    };
    try {
        auto& pool = workers ? *workers : GetThreadWorkers();
        while (queued < MaxHelpers && queued + 1 < num_tasks) {
            if (before_queue_for_test) {
                before_queue_for_test(queued);
            }
            if (!pool.TryQueueWork([&] {
                    SCOPE_EXIT {
                        helpers.count_down();
                    };
                    run();
                })) {
                break;
            }
            ++queued;
        }
    } catch (const std::bad_alloc&) {
        // A helper can already be using the caller's buffers. Finish with the workers we have.
    }
    run();
    return true;
}

} // namespace Tegra::Texture
