// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <span>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_cmd_stats.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

/// Uploads in order (Scheduler::RecordUpload) waiting to be recorded as one command: their
/// copies run between one barrier before and one after. Copies of one batch may run in any
/// order and at once, so a batch never holds two copies that write the same bytes, or one that
/// writes a buffer another reads.
///
/// Buffers are told apart by their handles, so two handles on the same memory may never come
/// here. There is one kind that shares memory: MultiRangeBufferCache's sparse buffers, which
/// are only bound as descriptors (BufferCacheRuntime::BindMultiRangeStorageBuffer). Every
/// other buffer has an allocation of its own.
class UploadBatch {
public:
    /// Copies with the same source and destination, consecutive in `copies`.
    struct Group {
        VkBuffer src;
        VkBuffer dst;
        u32 first;
        u32 count;
    };

    /// More copies than this go in a later batch. It bounds CanAdd's checks on the recording
    /// thread, at the cost of two barriers per this many uploads.
    static constexpr size_t MaxCopies = 64;

    [[nodiscard]] bool Empty() const noexcept {
        return copies.empty();
    }

    /// Whether these copies can join the batch: it has room, they read no buffer a copy in it
    /// writes and write none it reads, and they write no byte of dst that a copy in it writes.
    /// Otherwise the batch is recorded first.
    [[nodiscard]] bool CanAdd(VkBuffer src, VkBuffer dst,
                              std::span<const VkBufferCopy> new_copies) const {
        if (copies.size() + new_copies.size() > MaxCopies) {
            return false;
        }
        for (const Group& group : groups) {
            if (src == group.dst || dst == group.src) {
                return false;
            }
            if (group.dst != dst) {
                continue;
            }
            for (u32 index = group.first; index < group.first + group.count; ++index) {
                const VkBufferCopy& pending = copies[index];
                for (const VkBufferCopy& copy : new_copies) {
                    if (copy.dstOffset < pending.dstOffset + pending.size &&
                        pending.dstOffset < copy.dstOffset + copy.size) {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    /// Records a batch: the barrier before an in-order buffer copy (BufferCacheRuntime::
    /// CopyBuffer's), the copies, and the barrier after one, made to reach transfers as well.
    /// Recorded one by one, the barriers between two uploads ordered the copies before them
    /// ahead of the copies after them, which CanAdd makes needless, and ahead of all later work:
    /// graphics and compute through the barrier after a copy, transfers (in later submissions
    /// too) through the barrier before the next one. The barrier after the batch does both.
    static void Record(vk::CommandBuffer cmdbuf, std::span<const VkBufferCopy> batch_copies,
                       std::span<const Group> batch_groups) {
        static constexpr VkMemoryBarrier READ_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        };
        static constexpr VkMemoryBarrier WRITE_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, READ_BARRIER);
        for (const Group& group : batch_groups) {
            cmdbuf.CopyBuffer(
                group.src, group.dst,
                vk::Span<VkBufferCopy>(batch_copies.data() + group.first, group.count));
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, 0, WRITE_BARRIER);
        vk::NoteCopyBarrierPairEnd(); // HEADCHI_CARD_DISPATCH
    }

    /// HEADCHI_CARD_COPIES=3: the batch with each copy's own barriers, as the in-order copies
    /// had them before (MemPlayer::PlayCopy: the barrier before, the copy, the barrier after;
    /// the same masks as Record's). Only the batching is tested, the card sees today's barriers.
    static void RecordEach(vk::CommandBuffer cmdbuf, std::span<const VkBufferCopy> batch_copies,
                           std::span<const Group> batch_groups) {
        for (const Group& group : batch_groups) {
            for (u32 index = group.first; index < group.first + group.count; ++index) {
                Record(cmdbuf, batch_copies.subspan(index, 1),
                       std::array{Group{group.src, group.dst, 0, 1}});
            }
        }
    }

    /// HEADCHI_CARD_COPIES (2 and 3): an independent check of a batch, byte by byte. Counts the
    /// pairs of its copies that a barrier between them would have ordered: the same bytes
    /// written twice (write after write), bytes one copy writes and a later one reads (read
    /// after write) or bytes one reads and a later one writes (write after read). Must be 0:
    /// CanAdd keeps every such pair in different batches.
    [[nodiscard]] static u32 CountHazards(std::span<const VkBufferCopy> batch_copies,
                                          std::span<const Group> batch_groups) {
        const auto overlap = [](VkDeviceSize a, VkDeviceSize a_size, VkDeviceSize b,
                                VkDeviceSize b_size) { return a < b + b_size && b < a + a_size; };
        u32 hazards = 0;
        for (size_t gi = 0; gi < batch_groups.size(); ++gi) {
            const Group& g = batch_groups[gi];
            for (u32 i = g.first; i < g.first + g.count; ++i) {
                const VkBufferCopy& a = batch_copies[i];
                for (size_t gj = gi; gj < batch_groups.size(); ++gj) {
                    const Group& h = batch_groups[gj];
                    for (u32 j = gj == gi ? i + 1 : h.first; j < h.first + h.count; ++j) {
                        const VkBufferCopy& b = batch_copies[j];
                        const bool waw = g.dst == h.dst &&
                                         overlap(a.dstOffset, a.size, b.dstOffset, b.size);
                        const bool raw = g.dst == h.src &&
                                         overlap(a.dstOffset, a.size, b.srcOffset, b.size);
                        const bool war = g.src == h.dst &&
                                         overlap(a.srcOffset, a.size, b.dstOffset, b.size);
                        hazards += (waw || raw || war) ? 1 : 0;
                    }
                }
            }
        }
        return hazards;
    }

    void Add(VkBuffer src, VkBuffer dst, std::span<const VkBufferCopy> new_copies) {
        const u32 first = static_cast<u32>(copies.size());
        const u32 count = static_cast<u32>(new_copies.size());
        copies.insert(copies.end(), new_copies.begin(), new_copies.end());
        if (!groups.empty() && groups.back().src == src && groups.back().dst == dst) {
            groups.back().count += count;
        } else {
            groups.push_back({src, dst, first, count});
        }
    }

    std::vector<VkBufferCopy> copies;
    std::vector<Group> groups;
};

} // namespace Vulkan
