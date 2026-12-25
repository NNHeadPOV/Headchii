// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <exception>
#include <memory>
#include <span>
#include <utility>

#include "common/alignment.h"
#include "common/common_types.h"
#include "common/div_ceil.h"
#include "common/thread_worker.h"
#include "common/unique_function.h"
#include "video_core/textures/decoders.h"
#include "video_core/textures/workers.h"

/// HEADCHI_LAND_PARALLEL=N (boot, default 8, 0 = off): an old image that is written back to the
/// game's memory at the frame end is converted on up to N threads at once: the caller and idle
/// texture workers. Moment, order and bytes are the same as without it, and the caller goes on
/// only after the last piece is written.
///
/// Needs the second look in ReservedPageHandler (host_memory.cpp): two threads can meet in 64 KiB
/// of the game's memory nobody committed, and without it the later one's fault ends the program.
/// video_core/CMakeLists.txt refuses to configure if it is missing.
namespace VideoCommon::LandParallel {

inline constexpr u32 MaxThreads = 8;
/// Smaller ones are converted alone: under a millisecond.
inline constexpr size_t MinBytes = 2 * 1024 * 1024;
inline constexpr size_t PieceBytes = 1024 * 1024;

[[nodiscard]] inline u32 ParseThreads(const char* value) noexcept {
    const long threads = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return threads < 2 ? 0 : static_cast<u32>((std::min)(threads, static_cast<long>(MaxThreads)));
}

[[nodiscard]] inline u32 Threads() noexcept {
    static const u32 threads = ParseThreads(std::getenv("HEADCHI_LAND_PARALLEL"));
    return threads;
}

/// What the write-backs at the frame end cost, for a line every 600 frames with the switch off as
/// well. One per texture cache, under its mutex. All bytes are bytes of pictures written, without
/// the padding of the game's block layout.
struct Counts {
    u64 images{};
    u64 bytes{};
    u64 ns{};
    u64 longest_ns{}; ///< one image
    u64 longest_bytes{};
    u64 frame_ns{}; ///< all images of one frame
    u64 frame_bytes{};
    u64 cut{};          ///< levels and layers cut into pieces
    u64 shared{};       ///< of `cut`: a worker wrote at least one piece; the caller wrote the rest
    u64 none_free{};    ///< of `cut`: no worker had room for the work
    u64 failed{};       ///< of `cut`: asking a worker threw (no memory, no pool)
    u64 asked{};        ///< workers that took the work, begun in time or not
    u64 helped{};       ///< of `asked`: wrote at least one piece
    u64 helper_bytes{}; ///< of `bytes`: written by workers
    u64 held{};         ///< frames that left entries for the next one (HEADCHI_LAND_ONE_BIG)
};

/// Writes one 2D block-linear level as SwizzleTexture does, in pieces of whole rows of blocks,
/// shared between the caller and up to `threads` - 1 workers. `try_queue` hands a task to an idle
/// worker, or returns false. Returns true once all of it is written; false, with nothing written,
/// if it is not worth dividing or cannot be: the caller then converts it itself. The caller takes
/// every piece no worker has begun, so busy workers cost no more than converting alone.
template <typename TryQueue>
[[nodiscard]] bool TrySwizzle(std::span<u8> output, std::span<const u8> input, u32 bytes_per_block,
                              u32 width, u32 height, u32 depth, u32 block_height, u32 block_depth,
                              u32 stride_alignment, bool native_tiling, u32 threads,
                              Counts& counts, TryQueue&& try_queue) {
    using namespace Tegra::Texture;
    const size_t pitch = size_t{width} * bytes_per_block;
    const size_t host_bytes = pitch * height;
    if (threads < 2 || depth != 1 || block_depth != 0 || host_bytes < MinBytes) {
        return false;
    }
    // A row of blocks is contiguous in the game's memory, so every group of whole rows of blocks
    // is an image of its own that begins at its first row's offset.
    const u32 band_rows = GOB_SIZE_Y << block_height;
    const u32 bands = Common::DivCeil(height, band_rows);
    const size_t stride = size_t{Common::AlignUpLog2(width, stride_alignment)} * bytes_per_block;
    const size_t band_bytes =
        Common::DivCeil(stride, size_t{GOB_SIZE_X}) * (size_t{GOB_SIZE} << block_height);
    const u32 bands_per_piece =
        (std::max)(static_cast<u32>(PieceBytes / (pitch * band_rows)), 1U);
    const u32 pieces = Common::DivCeil(bands, bands_per_piece);
    if (pieces < 2 || output.size() < bands * band_bytes || input.size() < host_bytes) {
        return false;
    }
    struct Job {
        std::span<u8> output;
        std::span<const u8> input;
        size_t pitch;
        size_t band_bytes;
        u32 bytes_per_block;
        u32 width;
        u32 height;
        u32 band_rows;
        u32 bands_per_piece;
        u32 block_height;
        u32 stride_alignment;
        u32 pieces;
        bool native_tiling;
        std::atomic<u32> next{};
        std::atomic<u32> done{};
        std::atomic<u32> helped{};
        std::atomic<u64> helper_bytes{};

        void Run(bool helper) noexcept {
            bool first = helper;
            for (u32 piece = next.fetch_add(1, std::memory_order_relaxed); piece < pieces;
                 piece = next.fetch_add(1, std::memory_order_relaxed)) {
                const u32 first_band = piece * bands_per_piece;
                const u32 first_row = first_band * band_rows;
                const u32 rows = (std::min)(height - first_row, bands_per_piece * band_rows);
                SwizzleTexture(output.subspan(first_band * band_bytes),
                               input.subspan(first_row * pitch, rows * pitch), bytes_per_block,
                               width, rows, 1, block_height, 0, stride_alignment, native_tiling);
                if (helper) {
                    helper_bytes.fetch_add(rows * pitch, std::memory_order_relaxed);
                    helped.fetch_add(first ? 1 : 0, std::memory_order_relaxed);
                    first = false;
                }
                if (done.fetch_add(1, std::memory_order_release) + 1 == pieces) {
                    done.notify_all();
                }
            }
        }
    };
    // Shared with the workers: one that starts after the caller is done finds no piece left and
    // touches nothing else.
    std::shared_ptr<Job> job;
    try {
        job = std::make_shared<Job>();
    } catch (const std::exception&) {
        return false; // nothing written, nobody else knows of it
    }
    job->output = output;
    job->input = input;
    job->pitch = pitch;
    job->band_bytes = band_bytes;
    job->bytes_per_block = bytes_per_block;
    job->width = width;
    job->height = height;
    job->band_rows = band_rows;
    job->bands_per_piece = bands_per_piece;
    job->block_height = block_height;
    job->stride_alignment = stride_alignment;
    job->pieces = pieces;
    job->native_tiling = native_tiling;
    const u32 wanted = (std::min)(pieces, (std::min)(threads, MaxThreads)) - 1;
    u32 asked = 0;
    bool failed = false;
    try {
        while (asked < wanted && try_queue(Common::UniqueFunction<void>{[job] { job->Run(true); }})) {
            ++asked;
        }
    } catch (const std::exception&) {
        // No memory for another task, or no pool. A worker may have the job already: whatever
        // happens here, the lines below write the rest and wait for every piece it began.
        failed = true;
    }
    job->Run(false);
    for (u32 done = job->done.load(std::memory_order_acquire); done < pieces;
         done = job->done.load(std::memory_order_acquire)) {
        job->done.wait(done, std::memory_order_acquire);
    }
    // Every worker counted its piece before it reported it done.
    const u32 helped = job->helped.load(std::memory_order_relaxed);
    ++counts.cut;
    counts.shared += helped != 0 ? 1 : 0;
    counts.none_free += asked == 0 && !failed ? 1 : 0;
    counts.failed += failed ? 1 : 0;
    counts.asked += asked;
    counts.helped += helped;
    counts.helper_bytes += job->helper_bytes.load(std::memory_order_relaxed);
    return true;
}

/// The same with the texture workers.
[[nodiscard]] inline bool TrySwizzle(std::span<u8> output, std::span<const u8> input,
                                     u32 bytes_per_block, u32 width, u32 height, u32 depth,
                                     u32 block_height, u32 block_depth, u32 stride_alignment,
                                     bool native_tiling, u32 threads, Counts& counts) {
    return TrySwizzle(output, input, bytes_per_block, width, height, depth, block_height,
                      block_depth, stride_alignment, native_tiling, threads, counts,
                      [](Common::UniqueFunction<void> task) {
                          return Tegra::Texture::GetThreadWorkers().TryQueueWork(std::move(task));
                      });
}

} // namespace VideoCommon::LandParallel
