// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <span>
#include <vector>

#include "common/common_types.h"
#include "common/scratch_buffer.h"

namespace Tegra::Texture::ASTC {

/// Converts the mips of one ASTC image to BC1 or BC3 in small tiles that several threads share.
class TranscodeJob {
public:
    struct Mip {
        size_t src; ///< Offset of tightly packed ASTC blocks in the input
        size_t dst; ///< Offset of tightly packed BC blocks in the output
        u32 width;
        u32 height;
        u32 layers;
    };

    /// A larger mip than the first of the job. It gets blocks of one color made from that one.
    struct Fill {
        size_t dst; ///< As Mip::dst
        u32 width;
        u32 height;
        u32 levels; ///< How many levels above the first mip of the job: 1 or 2
    };

    /// Threads write to `output` until Finish returns. Helpers leave jobs that are not urgent
    /// while urgent ones are unfinished.
    explicit TranscodeJob(Common::ScratchBuffer<u8> input, std::span<u8> output,
                          std::vector<Mip> mips, u32 block_width, u32 block_height, bool bc1,
                          std::vector<Fill> fills = {}, bool urgent = true);
    ~TranscodeJob();

    TranscodeJob(const TranscodeJob&) = delete;
    TranscodeJob& operator=(const TranscodeJob&) = delete;

    /// Whether these mips on top of the unfinished urgent jobs would hold up a frame.
    [[nodiscard]] static bool WouldStall(std::span<const Mip> mips, u32 block_height);

    /// Lets spare threads start on the job. They skip jobs nobody holds any more.
    static void Queue(const std::shared_ptr<TranscodeJob>& job);

    /// The input buffer of a finished job, or an empty one. Its pages are already in memory.
    static Common::ScratchBuffer<u8> TakeSpareInput();

    /// Finishes a job that is not urgent. Helpers join while they have nothing urgent to do.
    static void FinishInBackground(const std::shared_ptr<TranscodeJob>& job);

    /// Converts one tile. False when none is left to take.
    bool WorkOnce();

    /// Whether every tile is converted. Finish returns at once then.
    [[nodiscard]] bool Done() const {
        return tiles_left.load(std::memory_order_acquire) == 0;
    }

    /// Converts the tiles no thread took and waits for the rest.
    void Finish();

private:
    static void WakeHelpers(const std::weak_ptr<TranscodeJob>& job, size_t helpers);
    void Work(bool yields);
    void ConvertTile(size_t index);
    void FillTile(const Fill& fill, const u8* texels, size_t pitch, u32 x, u32 y, u32 width,
                  u32 height, size_t layer) const;
    void CountConverted(size_t tiles);

    Common::ScratchBuffer<u8> input;
    const std::span<u8> output;
    const std::vector<Mip> mips;
    const std::vector<Fill> fills;
    std::vector<size_t> tile_ends; ///< Tiles up to and including each mip
    const u32 block_width;
    const u32 block_height;
    const u32 tile_height;
    const bool bc1;
    const bool urgent;
    std::atomic<bool> wants_helpers{true};
    std::atomic<size_t> next_tile{};
    std::atomic<size_t> tiles_left{};
};

} // namespace Tegra::Texture::ASTC
