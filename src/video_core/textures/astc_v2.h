// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>
#include "common/common_types.h"

namespace Tegra::Texture::ASTC {

// The same bytes as Decompress in astc.h.
void DecompressV2(std::span<const u8> data, u32 width, u32 height, u32 depth, u32 block_width,
                  u32 block_height, std::span<u8> output);

// Source and destination must not overlap. Input contains tightly packed ASTC blocks.
void TranscodeBC(std::span<const u8> input, u32 width, u32 height, u32 depth,
                 u32 block_width, u32 block_height, bool bc1, std::span<u8> output);

// First uploads own the snapshot and packed BC output. A delayed helper
// may outlive submission but never owns a mapped staging pointer.
class BCUpload {
public:
    struct Mip {
        size_t src, dst, bytes;
        u32 width, height, layers;
    };

    BCUpload(std::vector<u8> data, size_t bytes, std::vector<Mip> levels,
             u32 block_width, u32 block_height, bool opaque_or_bc1);
    // Let idle workers convert the image before its Vulkan command runs.
    static void Offer(const std::shared_ptr<BCUpload>& job);
    // Convert what is left on this thread, with idle workers. Returns the strips done here.
    static size_t Drain(const std::shared_ptr<BCUpload>& job);
    size_t Help(size_t budget = ~size_t{0});
    void Wait() const;
    size_t Pending() const {
        return remaining.load(std::memory_order_acquire);
    }
    std::span<const u8> Result() const {
        Wait();
        return output;
    }

private:
    const std::vector<u8> input;
    std::vector<u8> output;
    const std::vector<Mip> mips;
    const u32 bw, bh;
    const bool bc1;
    std::unique_ptr<std::atomic_size_t[]> cursors;
    std::atomic_size_t remaining{};
};

// Images waiting for conversion, in the order of their Vulkan commands. Every worker takes small
// batches from the front, so the image needed next is always the one that finishes first.
// Entries do not keep an image alive.
class BCBacklog {
public:
    static constexpr size_t Batch = 16;

    // The workers one pool may lend. The backlog's mutex guards the count.
    struct Lane {
        size_t limit;
        size_t active = 0;
    };

    void Push(const std::shared_ptr<BCUpload>& job) {
        std::scoped_lock lock{mutex};
        images.emplace_back(job.get(), job);
    }

    // submit() asks a pool to run Work(lane) and returns whether it will. Returns the workers added.
    template <typename Submit>
    size_t Summon(Lane& lane, size_t wanted, Submit submit) {
        static_assert(noexcept(submit()));
        for (size_t added = 0;; ++added) {
            {
                std::scoped_lock lock{mutex};
                if (added == wanted || images.empty() || lane.active >= lane.limit) {
                    return added;
                }
                ++lane.active;
            }
            if (!submit()) {
                std::scoped_lock lock{mutex};
                --lane.active;
                return added;
            }
        }
    }

    // Leaving and finding the list empty are one step, so a later Push always sees a free place.
    void Work(Lane& lane) {
        std::shared_ptr<BCUpload> image;
        bool claimed = false;
        for (;;) {
            std::shared_ptr<BCUpload> next;
            {
                std::scoped_lock lock{mutex};
                if (claimed && !images.empty() && images.front().first == image.get()) {
                    images.pop_front();
                }
                while (!images.empty() && !(next = images.front().second.lock())) {
                    images.pop_front();
                }
                if (!next) {
                    --lane.active;
                    return;
                }
            }
            // A last reference frees its buffers here, outside the lock.
            image = std::move(next);
            claimed = image->Help(Batch) < Batch;
        }
    }

private:
    std::mutex mutex;
    std::deque<std::pair<const BCUpload*, std::weak_ptr<BCUpload>>> images;
};

} // namespace Tegra::Texture::ASTC
