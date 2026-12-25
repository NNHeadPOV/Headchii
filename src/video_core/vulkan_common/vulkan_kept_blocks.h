// SPDX-FileCopyrightText: Copyright 2026 Fritchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan {

/// FRITCHII_KEEP_BLOCKS (live, MiB, default 0 = off; 1 = 256 MiB; at most 512 MiB): VMA's
/// device-local memory blocks are kept when VMA frees them and handed back, without a driver
/// call, when VMA next asks the driver for a block of the same memory type, size and flags.
/// Area loads evict images (their blocks empty and go back to the driver) and then make new
/// ones (new blocks from the driver): vkAllocateMemory took 29-50% of the GPU back thread in
/// OoT's transition frames on Blitchii (DahBard/Blitchii r64). Only plain blocks are kept (a
/// power-of-two size from 1 to 64 MiB, no chain but the device address flags), never memory
/// dedicated to an image or a buffer, never host-visible memory.
///
/// How much it keeps: the switch's cap, and at most what the device budget leaves above the
/// live usage (SetLimit, from the texture cache's budget check). It gives everything back when
/// an allocation fails, when an image does not fit the budget, when images stop fitting
/// (memory pressure), and when the switch goes to 0. The caches count kept blocks as free.
///
/// FRITCHII_KEEP_BLOCKS_PREMAKE=1 (boot, default 0): the cap's worth of blocks is made at boot
/// (VMA's default block size, in the memory type images take), so the first area loads find
/// them too.
///
/// HEADCHI_BLOCKS_READY (boot, default 0 = off; 1 = 8 blocks; 2 to 16 = that many): so many blocks
/// of the allocator's default size, in the memory type images take, are kept ready by a thread of
/// its own. A new block is mostly 0.1 to 0.3 ms in the driver, but sometimes 7 to 30 ms, on the
/// thread that draws. The thread makes at most one block a frame, asked for at the frame's end,
/// and only while the device budget leaves room for one more besides. After memory ran short it
/// makes none for 30 s. Works without FRITCHII_KEEP_BLOCKS; with it both amounts add up.
class KeptBlocks {
public:
    struct Totals {
        u64 reused{};
        u64 reused_bytes{};
        u64 kept{};
        u64 kept_bytes{};
        u64 released{};
        u64 released_bytes{};
        u64 refused{}; ///< Freed blocks not kept: over the cap or the limit
    };

    static constexpr u32 DefaultReady = 8; ///< HEADCHI_BLOCKS_READY=1
    static constexpr u32 MaxReady = 16;

    explicit KeptBlocks(VkDevice device, PFN_vkAllocateMemory allocate, PFN_vkFreeMemory free,
                        const VkPhysicalDeviceMemoryProperties& properties);
    ~KeptBlocks();

    KeptBlocks(const KeptBlocks&) = delete;
    KeptBlocks& operator=(const KeptBlocks&) = delete;

    /// The kept blocks VMA's memory calls for `device` go through, or null.
    [[nodiscard]] static KeptBlocks* Active(VkDevice device) noexcept;

    /// FRITCHII_KEEP_BLOCKS's cap in bytes (0 = off).
    [[nodiscard]] static u64 SwitchCap();

    /// HEADCHI_BLOCKS_READY's number of blocks (0 = off).
    [[nodiscard]] static u32 ReadyCount();
    [[nodiscard]] static u32 ParseReady(const char* value);

    /// Starts the thread that keeps `count` blocks ready. Once, before Activate. False (and
    /// nothing started) when such a block cannot be kept.
    bool StartReady(u32 memory_type, VkDeviceSize size, u32 count, VkMemoryAllocateFlags flags);

    /// VMA's memory calls go through these kept blocks until Close.
    void Activate() noexcept;

    /// Whether blocks of this memory type can be kept (device-local, not host-visible).
    [[nodiscard]] bool Keeps(u32 memory_type) const noexcept;

    /// Makes up to `count` blocks of `size` bytes in `memory_type` now, with the flags VMA gives
    /// its blocks, and keeps them; returns how many it made.
    u32 Make(u32 memory_type, VkDeviceSize size, u32 count, VkMemoryAllocateFlags flags);

    /// A kept block for `info` (true, `memory` set): the driver is not called.
    bool Take(const VkMemoryAllocateInfo& info, VkDeviceMemory& memory);

    /// `memory`, just made by the driver for `info`, is remembered if it could be kept.
    void Track(const VkMemoryAllocateInfo& info, VkDeviceMemory memory);

    /// True when `memory`, which VMA frees, is kept instead of given back to the driver.
    bool Keep(VkDeviceMemory memory);

    /// The most the blocks may hold from now on, besides the switch's cap.
    void SetLimit(u64 bytes) noexcept;

    /// Once a frame: gives one block back while they hold more than allowed (all of them when
    /// the switch is 0), and logs the last 10 s.
    void Tick();

    /// Gives every kept block back to the driver now; returns how many bytes.
    u64 Release();

    /// Gives every kept block back and keeps nothing more (device teardown).
    void Close();

    [[nodiscard]] u64 KeptBytes() const noexcept {
        return kept_total.load(std::memory_order_relaxed);
    }
    [[nodiscard]] u64 KeptBytes(u32 heap) const noexcept {
        return heap < VK_MAX_MEMORY_HEAPS ? kept_by_heap[heap].load(std::memory_order_relaxed)
                                          : 0;
    }

    /// The driver's calls under VMA, for the 10 s line.
    void CountDriverAllocation(u64 bytes, u64 ns) noexcept;
    void CountDriverFree(u64 ns) noexcept;
    /// With HEADCHI_BLOCKS_READY: a driver allocation one of the emulator's threads waited for.
    void NoteDriverCall(const VkMemoryAllocateInfo& info, u64 ns);

private:
    struct Key {
        u32 memory_type{};
        VkMemoryAllocateFlags flags{};
        VkDeviceSize size{};
        bool operator==(const Key&) const = default;
    };
    struct Block {
        VkDeviceMemory memory;
        Key key;
    };

    [[nodiscard]] std::optional<Key> KeyOf(const VkMemoryAllocateInfo& info) const noexcept;
    /// The most all blocks may hold; for a block that is not a ready one, 0 with the switch off.
    [[nodiscard]] u64 Allowed(bool ready) const;
    [[nodiscard]] u32 ReadyStock() const; ///< With the mutex held
    void AskForReady();
    void ReadyThread(std::stop_token token);
    void LogReady(double seconds);
    void AddKept(const Key& key);
    void RemoveKept(const Key& key);
    void FreeTimed(VkDeviceMemory memory);
    void Log(u64 cap);

    VkDevice device;
    PFN_vkAllocateMemory allocate;
    PFN_vkFreeMemory free_memory;
    u32 keep_types{};
    std::array<u32, VK_MAX_MEMORY_TYPES> heap_of_type{};
    std::atomic<u64> limit{~u64{0}};
    std::atomic<u64> kept_total{0};
    std::atomic<u64> kept_blocks{0};
    std::array<std::atomic<u64>, VK_MAX_MEMORY_HEAPS> kept_by_heap{};
    std::mutex mutex;
    std::vector<Block> blocks; ///< Kept, oldest first
    std::unordered_map<VkDeviceMemory, Key> tracked; ///< In VMA's hands, kept when freed
    Totals totals;
    bool closed{};

    // The 10 s line.
    std::atomic<u64> driver_allocations{0};
    std::atomic<u64> driver_allocation_bytes{0};
    std::atomic<u64> driver_allocation_ns{0};
    std::atomic<u64> driver_longest_ns{0};
    std::atomic<u64> driver_frees{0};
    std::atomic<u64> driver_free_ns{0};
    s64 last_log_ns{};

    // HEADCHI_BLOCKS_READY. The first three are set once, before the thread starts.
    struct ReadyTotals {
        u64 handed{};      ///< Ready blocks handed out
        u64 missed{};      ///< Driver calls for this size on the emulator's threads
        u64 missed_ns{};
        u64 missed_longest_ns{};
        u64 made{};        ///< Made by the thread
        u64 made_ns{};
        u64 made_longest_ns{};
        u64 failed{};
        u32 lowest{~u32{0}}; ///< The fewest ready
    };
    Key ready_key;
    u32 ready_count{};
    u64 ready_bytes{};
    bool ready_asked{};        ///< The thread has a block to make
    s64 ready_pause_until_ns{};
    ReadyTotals ready_totals;
    std::condition_variable_any ready_wake;
    std::jthread ready_thread;
};

} // namespace Vulkan
