// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <new>
#include <numeric>
#include <system_error>
#include <thread>
#include <utility>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/literals.h"
#include "common/thread_worker.h"
#include "video_core/textures/astc.h"
#include "video_core/textures/astc_transcode.h"
#include "video_core/textures/bcn.h"

namespace Tegra::Texture::ASTC {

using namespace Common::Literals;

namespace {

// Whole ASTC and BC blocks for every block size: 120 is a multiple of 4, 5, 6, 8, 10 and 12, and
// the height is a multiple of 4 and of the block height.
constexpr u32 TILE_WIDTH = 120;
constexpr u32 MAX_TILE_HEIGHT = 24;

u32 TileHeight(u32 block_height) {
    const u32 step = std::lcm(4U, block_height);
    return MAX_TILE_HEIGHT / step * step;
}

size_t MipTiles(const TranscodeJob::Mip& mip, u32 tile_height) {
    return size_t{Common::DivideUp(mip.width, TILE_WIDTH)} *
           Common::DivideUp(mip.height, tile_height) * mip.layers;
}

/// Tiles of urgent jobs that nobody has converted yet.
std::atomic<size_t> urgent_tiles{};

/// Recent average time one thread needs for a tile, in nanoseconds.
std::atomic<u64> tile_time{20'000};

/// Input buffers of finished jobs. New memory would cost the GPU thread a page fault every 4 KiB.
class SpareInputs {
public:
    Common::ScratchBuffer<u8> Take() {
        std::scoped_lock lock{mutex};
        if (count == 0) {
            return {};
        }
        --count;
        bytes -= buffers[count].capacity();
        return std::move(buffers[count]);
    }

    void Give(Common::ScratchBuffer<u8> buffer) {
        std::scoped_lock lock{mutex};
        if (count == buffers.size() || bytes + buffer.capacity() > MAX_BYTES) {
            return;
        }
        bytes += buffer.capacity();
        buffers[count++] = std::move(buffer);
    }

private:
    static constexpr size_t MAX_BYTES = 32_MiB;

    std::mutex mutex;
    std::array<Common::ScratchBuffer<u8>, 32> buffers;
    size_t count{};
    size_t bytes{};
};

SpareInputs& GetSpareInputs() {
    static SpareInputs inputs;
    return inputs;
}

size_t HelperCount() {
    static const size_t count = (std::max)(std::thread::hardware_concurrency() / 2, 2U);
    return count;
}

// GetThreadWorkers cannot take these jobs: Decompress and CompressBCN wait until it is idle.
struct HelperPool {
    SpareInputs& spare_inputs = GetSpareInputs(); // Created first, so it outlives the threads.
    Common::ThreadWorker workers{HelperCount(), "AstcTranscode"};
};

} // Anonymous namespace

TranscodeJob::TranscodeJob(Common::ScratchBuffer<u8> input_, std::span<u8> output_,
                           std::vector<Mip> mips_, u32 block_width_, u32 block_height_, bool bc1_,
                           std::vector<Fill> fills_, bool urgent_)
    : input{std::move(input_)}, output{output_}, mips{std::move(mips_)}, fills{std::move(fills_)},
      block_width{block_width_}, block_height{block_height_},
      tile_height{TileHeight(block_height_)}, bc1{bc1_}, urgent{urgent_} {
    ASSERT(!mips.empty());
    size_t tiles = 0;
    tile_ends.reserve(mips.size());
    for (const Mip& mip : mips) {
        ASSERT(mip.src + size_t{Common::DivideUp(mip.width, block_width)} *
                             Common::DivideUp(mip.height, block_height) * mip.layers * 16 <=
               input.size());
        ASSERT(mip.dst + size_t{Common::DivideUp(mip.width, 4U)} *
                             Common::DivideUp(mip.height, 4U) * mip.layers * (bc1 ? 8 : 16) <=
               output.size());
        tiles += MipTiles(mip, tile_height);
        tile_ends.push_back(tiles);
    }
    for (const Fill& fill : fills) {
        ASSERT(fill.levels == 1 || fill.levels == 2);
        ASSERT(fill.dst + size_t{Common::DivideUp(fill.width, 4U)} *
                              Common::DivideUp(fill.height, 4U) * mips[0].layers * (bc1 ? 8 : 16) <=
               output.size());
    }
    tiles_left.store(tiles, std::memory_order_relaxed);
    if (urgent) {
        urgent_tiles.fetch_add(tiles, std::memory_order_relaxed);
    }
}

TranscodeJob::~TranscodeJob() {
    if (urgent) {
        urgent_tiles.fetch_sub(tiles_left.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
    }
}

bool TranscodeJob::WouldStall(std::span<const Mip> mips, u32 block_height) {
    using namespace std::chrono_literals;
    constexpr u64 max_wait = std::chrono::nanoseconds{5ms}.count();
    u64 tiles = urgent_tiles.load(std::memory_order_relaxed);
    for (const Mip& mip : mips) {
        tiles += MipTiles(mip, TileHeight(block_height));
    }
    // The thread that waits for the job works on it as well.
    return tiles * tile_time.load(std::memory_order_relaxed) > max_wait * (HelperCount() + 1);
}

void TranscodeJob::Queue(const std::shared_ptr<TranscodeJob>& job) {
    constexpr size_t tiles_per_helper = 4;
    WakeHelpers(job, Common::DivideUp(job->tile_ends.back(), tiles_per_helper));
}

void TranscodeJob::WakeHelpers(const std::weak_ptr<TranscodeJob>& job, size_t helpers) {
    try {
        static HelperPool pool;
        helpers = (std::min)(helpers, HelperCount());
        // Waking a thread is slow, so the caller wakes one and each helper wakes the next.
        pool.workers.QueueWork([job, helpers] {
            const auto held = job.lock();
            if (!held) {
                return;
            }
            if (helpers > 1 && held->next_tile.load(std::memory_order_relaxed) <
                                   held->tile_ends.back()) {
                WakeHelpers(job, helpers - 1);
            }
            held->Work(!held->urgent);
        });
    } catch (const std::bad_alloc&) {
        // Finish converts what no helper takes.
    } catch (const std::system_error&) {
        // Likewise when the threads cannot start.
    }
}

Common::ScratchBuffer<u8> TranscodeJob::TakeSpareInput() {
    return GetSpareInputs().Take();
}

void TranscodeJob::FinishInBackground(const std::shared_ptr<TranscodeJob>& job) {
    do {
        if (job->wants_helpers.load(std::memory_order_relaxed) &&
            urgent_tiles.load(std::memory_order_relaxed) == 0) {
            job->wants_helpers.store(false, std::memory_order_relaxed);
            WakeHelpers(job, HelperCount() / 2);
        }
    } while (job->WorkOnce());
    job->Finish();
}

void TranscodeJob::Work(bool yields) {
    const auto begin = std::chrono::steady_clock::now();
    const size_t tiles = tile_ends.back();
    size_t done = 0;
    for (;;) {
        if (yields && urgent_tiles.load(std::memory_order_relaxed) != 0) {
            wants_helpers.store(true, std::memory_order_relaxed);
            break;
        }
        const size_t index = next_tile.fetch_add(1, std::memory_order_relaxed);
        if (index >= tiles) {
            break;
        }
        ConvertTile(index);
        ++done;
    }
    constexpr size_t enough_to_measure = 8;
    if (done >= enough_to_measure) {
        const auto time = std::chrono::nanoseconds{std::chrono::steady_clock::now() - begin};
        const u64 average = tile_time.load(std::memory_order_relaxed);
        tile_time.store((average * 7 + static_cast<u64>(time.count()) / done) / 8,
                        std::memory_order_relaxed);
    }
    if (done != 0) {
        CountConverted(done);
    }
}

bool TranscodeJob::WorkOnce() {
    if (next_tile.load(std::memory_order_relaxed) >= tile_ends.back()) {
        return false;
    }
    const size_t index = next_tile.fetch_add(1, std::memory_order_relaxed);
    if (index >= tile_ends.back()) {
        return false;
    }
    ConvertTile(index);
    CountConverted(1);
    return true;
}

void TranscodeJob::CountConverted(size_t tiles) {
    if (urgent) {
        urgent_tiles.fetch_sub(tiles, std::memory_order_relaxed);
    }
    if (tiles_left.fetch_sub(tiles, std::memory_order_acq_rel) == tiles) {
        tiles_left.notify_all();
        GetSpareInputs().Give(std::move(input));
    }
}

void TranscodeJob::Finish() {
    Work(false);
    for (size_t left; (left = tiles_left.load(std::memory_order_acquire)) != 0;) {
        tiles_left.wait(left, std::memory_order_acquire);
    }
}

void TranscodeJob::ConvertTile(size_t index) {
    const size_t mip_index = static_cast<size_t>(std::ranges::upper_bound(tile_ends, index) -
                                                 tile_ends.begin());
    const Mip& mip = mips[mip_index];
    index -= mip_index == 0 ? 0 : tile_ends[mip_index - 1];

    const size_t tiles_x = Common::DivideUp(mip.width, TILE_WIDTH);
    const size_t tiles_y = Common::DivideUp(mip.height, tile_height);
    const u32 x = static_cast<u32>(index % tiles_x) * TILE_WIDTH;
    const u32 y = static_cast<u32>(index / tiles_x % tiles_y) * tile_height;
    const size_t layer = index / tiles_x / tiles_y;
    const u32 width = (std::min)(TILE_WIDTH, mip.width - x);
    const u32 height = (std::min)(tile_height, mip.height - y);

    constexpr size_t texel_pitch = TILE_WIDTH * 4;
    alignas(32) std::array<u8, texel_pitch * MAX_TILE_HEIGHT> texels;
    const size_t src_pitch = size_t{Common::DivideUp(mip.width, block_width)} * 16;
    const size_t src_row = layer * Common::DivideUp(mip.height, block_height) + y / block_height;
    DecompressTile(input.data() + mip.src + src_row * src_pitch + size_t{x / block_width} * 16,
                   src_pitch, width, height, block_width, block_height, texels.data(),
                   texel_pitch);

    const size_t block_bytes = bc1 ? 8 : 16;
    const size_t dst_pitch = Common::DivideUp(mip.width, 4U) * block_bytes;
    const size_t dst_row = layer * Common::DivideUp(mip.height, 4U) + y / 4;
    const auto compress = bc1 ? BCN::CompressTileBC1 : BCN::CompressTileBC3;
    compress(texels.data(), texel_pitch, width, height,
             output.data() + mip.dst + dst_row * dst_pitch + x / 4 * block_bytes, dst_pitch);
    if (mip_index == 0) {
        for (const Fill& fill : fills) {
            FillTile(fill, texels.data(), texel_pitch, x, y, width, height, layer);
        }
    }
}

void TranscodeJob::FillTile(const Fill& fill, const u8* texels, size_t pitch, u32 x, u32 y,
                            u32 width, u32 height, size_t layer) const {
    const u32 step = 4 >> fill.levels; // Texels of this tile along one block of the larger mip
    const u32 blocks_x = Common::DivideUp(fill.width, 4U);
    const u32 blocks_y = Common::DivideUp(fill.height, 4U);
    // The last tiles also cover what the smaller mip lost by rounding down.
    const u32 end_x = x + width == mips[0].width ? blocks_x : (x + width) / step;
    const u32 end_y = y + height == mips[0].height ? blocks_y : (y + height) / step;
    const size_t block_bytes = bc1 ? 8 : 16;
    for (u32 block_y = y / step; block_y < end_y; ++block_y) {
        u8* out = output.data() + fill.dst +
                  ((layer * blocks_y + block_y) * blocks_x + x / step) * block_bytes;
        for (u32 block_x = x / step; block_x < end_x; ++block_x, out += block_bytes) {
            std::array<u32, 4> sum{};
            for (u32 i = 0; i < step * step; ++i) {
                const u32 texel_x = (std::min)(block_x * step + i % step - x, width - 1);
                const u32 texel_y = (std::min)(block_y * step + i / step - y, height - 1);
                for (u32 c = 0; c < 4; ++c) {
                    sum[c] += texels[texel_y * pitch + texel_x * 4 + c];
                }
            }
            const auto scale = [&](u32 c, u32 max) {
                const u32 full = 255 * step * step;
                return (sum[c] * max + full / 2) / full;
            };
            std::array<u8, 16> block{};
            u8* color = block.data();
            if (!bc1) {
                block[0] = block[1] = static_cast<u8>(scale(3, 255));
                color += 8;
            }
            const u32 rgb565 = scale(0, 31) << 11 | scale(1, 63) << 5 | scale(2, 31);
            color[0] = color[2] = static_cast<u8>(rgb565);
            color[1] = color[3] = static_cast<u8>(rgb565 >> 8);
            if (bc1 && scale(3, 255) < 128) {
                // Transparent, at the threshold CompressBC1 uses
                std::memset(color + 4, 0xFF, 4);
            }
            std::memcpy(out, block.data(), block_bytes);
        }
    }
}

} // namespace Tegra::Texture::ASTC
