// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <type_traits>
#include <utility>

#include "common/common_types.h"
#include "common/fritchii_page_flags.h"
#include "common/nx2_uniform_keep_pages.h"
#include "common/page_table.h"
#include "core/device_memory_manager.h"
#include "core/hardware_properties.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/nx2_write_track.h"

/// HEADCHI_STORE_SHORT (read when the game's page table is set, default 0; needs
/// FRITCHII_STORE_MEMO=2, which is built in): a short way for the game's stores to pages the GPU
/// caches watch.
///
/// Such a store leaves the translated code and calls Core::Memory. The store memo there already
/// knows that a store into the same 64-byte block as the last one finds every mark set, but it
/// says so only after two page table walks, the core number, the device address and its table.
/// Here each core remembers what those looks gave for its last store: a store into the same block
/// looks only at the values that tell whether any of it changed, then stores its bytes and does
/// everything the memo's way does after the bytes.
///
/// What must be unchanged: the page table entry (host address, still watched), the memo's epoch
/// (no mark taken since), and the device map's generation (same device address). Only the store
/// into the block of this core's last marked store qualifies; every other one goes the old way.
///
/// 2 = check: nothing is taken the short way. Each store that would have been is looked up again
/// the long way (host address, device address, all three marks), and differences are counted.
namespace Headchii::StoreShort {

enum Mode : int { Off = 0, On = 1, Check = 2 };

[[nodiscard]] constexpr int ModeFrom(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0' || value[1] != '\0') {
        return Off;
    }
    return value[0] == '1' ? On : value[0] == '2' ? Check : Off;
}

inline constexpr u64 BlockBits = 6; ///< The store memo's block, a dirty manager's bit
inline constexpr u64 PageBits = 12;
inline constexpr u64 PageMask = (u64{1} << PageBits) - 1;
inline constexpr u64 NoBlock = ~u64{0}; ///< No address shifted by BlockBits gives this
/// Memory drops the upper 16 bits of a guest address (tags).
inline constexpr u64 AddressMask = 0xffffffffffffULL;

[[nodiscard]] constexpr bool InOneBlock(u64 address, std::size_t size) noexcept {
    return size != 0 && ((address ^ (address + size - 1)) >> BlockBits) == 0;
}

template <typename DeviceMemory>
class Table {
public:
    static constexpr std::size_t NumCores = Core::Hardware::NUM_CPU_CORES;
    /// The store moved past a cache taking its marks: mark again (Memory's NoteStoredWrite).
    using MarkAgain = void (*)(void* self, u64 vaddr, std::size_t size, u64 generation);
    /// Check mode: look everything up the long way and call CountCheck.
    using CheckStore = void (*)(void* self, std::size_t core, u64 vaddr, std::size_t size);

    /// Only the core's own thread touches it, but for the counter the log reads.
    struct alignas(64) Last {
        u64 block{NoBlock};
        u64 entry{};       ///< The page table entry's bits
        u64 epoch{};       ///< Common::g_store_memo_epoch the marks were set under
        u64 translation{}; ///< DeviceMemory::TranslationGeneration
        u64 host{};        ///< Host address minus guest address
        u64 device{};      ///< Device address minus guest address
        const DeviceMemory* memory{};
        std::atomic<u64> served{};
    };

    /// Before the game's first instruction. `self` goes to the two callbacks.
    void Begin(int mode_, const Common::PageTable* page_table_, void* self_, MarkAgain mark_again_,
               CheckStore check_) noexcept {
        End();
        page_table = page_table_;
        self = self_;
        mark_again = mark_again_;
        check = check_;
        for (Last& last : cores) {
            last.block = NoBlock;
        }
        mode.store(mode_, std::memory_order_release);
    }

    void SetOwner(const void* owner_) noexcept {
        owner.store(owner_, std::memory_order_release);
    }

    void End() noexcept {
        mode.store(Off, std::memory_order_relaxed);
        owner.store(nullptr, std::memory_order_relaxed);
    }

    [[nodiscard]] int CurrentMode() const noexcept {
        return mode.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool Enabled() const noexcept {
        return CurrentMode() != Off;
    }
    [[nodiscard]] const void* Owner() const noexcept {
        return owner.load(std::memory_order_relaxed);
    }
    [[nodiscard]] const void* Self() const noexcept {
        return self;
    }
    [[nodiscard]] const Common::PageTable* PageTable() const noexcept {
        return page_table;
    }
    [[nodiscard]] const Last& Of(std::size_t core) const noexcept {
        return cores[core];
    }

    void Drop(std::size_t core) noexcept {
        cores[core].block = NoBlock;
    }

    /// On `core`'s own thread, after a store's marks were set (or found set) under `epoch`:
    /// `host` and `device` are where it goes, `translation` was read before `device` was.
    void Keep(std::size_t core, u64 vaddr, std::size_t size, const u8* host, u64 device, u64 epoch,
              u64 translation, const DeviceMemory* memory) noexcept {
        Last& last = cores[core];
        last.block = NoBlock;
        if (host == nullptr || !InOneBlock(vaddr, size) || ((vaddr ^ device) & PageMask) != 0 ||
            (epoch & Common::StoreMemoActiveMask) != 0) {
            return;
        }
        const auto raw = Entry(vaddr);
        if (static_cast<Common::PageType>(raw.type) != Common::PageType::RasterizerCachedMemory ||
            Common::PageTable::PageEntryData::ExtractPointer(raw, true) + (vaddr & AddressMask) !=
                reinterpret_cast<uintptr_t>(host)) {
            return;
        }
        last.entry = std::bit_cast<u64>(raw);
        last.epoch = epoch;
        last.translation = translation;
        last.host = reinterpret_cast<uintptr_t>(host) - vaddr;
        last.device = device - vaddr;
        last.memory = memory;
        last.block = vaddr >> BlockBits;
    }

    /// Whether nothing the marks and addresses of `last` rest on has moved.
    [[nodiscard]] bool Holds(const Last& last, u64 vaddr) const noexcept {
        return Common::g_store_memo_epoch.load(std::memory_order_seq_cst) == last.epoch &&
               std::bit_cast<u64>(Entry(vaddr)) == last.entry &&
               last.memory->TranslationGeneration() == last.translation &&
               !VideoCommon::WriteTrack::g_armed.load(std::memory_order_relaxed);
    }

    /// The game's store on `core`'s own thread, `memory` its process's Core::Memory. False: not
    /// stored, the old way has to do it.
    template <typename T>
    [[nodiscard]] bool Store(const void* memory, std::size_t core, u64 vaddr,
                             const T& data) noexcept {
        static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= (1 << BlockBits));
        if (core >= NumCores || Owner() != memory) {
            return false;
        }
        Last& last = cores[core];
        if (last.block != vaddr >> BlockBits || !InOneBlock(vaddr, sizeof(T))) {
            return false;
        }
        // As Memory's Write: the generation before the marks are looked at.
        const u64 generation = Core::g_pages_tracked_generation.load(std::memory_order_acquire);
        if (!Holds(last, vaddr)) {
            return false;
        }
        if (CurrentMode() == Check) [[unlikely]] {
            check(self, core, vaddr, sizeof(T));
            return false;
        }
        const u64 device = last.device + vaddr; // `last` can change in mark_again
        last.served.store(last.served.load(std::memory_order_relaxed) + 1,
                          std::memory_order_relaxed);
        std::memcpy(reinterpret_cast<u8*>(last.host + vaddr), &data, sizeof(T));
        // FRITCHII_WRITE_REMARK (NoteStoredWrite): this store is in a cache's read, or the move
        // of the generation is seen here.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (Core::g_pages_tracked_generation.load(std::memory_order_relaxed) != generation)
            [[unlikely]] {
            mark_again(self, vaddr, sizeof(T), generation);
        }
        VideoCommon::WriteTrack::CloseIfArmed();
        // UniformKeepPages::AfterGuestStore for this one range, without recording it first: both
        // gates are read after the store, as there.
        if (Common::BankMarks()) {
            Common::g_collected_write_pages.Mark(device, sizeof(T));
        }
        if (Common::UniformKeepPages::AnyKept()) [[unlikely]] {
            Common::UniformKeepPages::RecordGuestStore(device, sizeof(T));
        }
        Common::UniformKeepPages::AfterGuestStore(); // also what mark_again recorded
        return true;
    }

    void CountCheck(bool same) noexcept {
        checked.fetch_add(1, std::memory_order_relaxed);
        if (!same) {
            differ.fetch_add(1, std::memory_order_relaxed);
        }
    }
    [[nodiscard]] u64 Served() const noexcept {
        u64 sum = 0;
        for (const Last& last : cores) {
            sum += last.served.load(std::memory_order_relaxed);
        }
        return sum;
    }
    [[nodiscard]] u64 Checked() const noexcept {
        return checked.load(std::memory_order_relaxed);
    }
    [[nodiscard]] u64 Differ() const noexcept {
        return differ.load(std::memory_order_relaxed);
    }

private:
    [[nodiscard]] Common::PageTable::PageEntryData::Data Entry(u64 vaddr) const noexcept {
        // Through the committed bits: an unmap may have given the table's page back.
        return std::as_const(page_table->entries)[(vaddr & AddressMask) >> PageBits].Raw();
    }

    std::atomic<int> mode{Off};
    std::atomic<const void*> owner{};
    const Common::PageTable* page_table{};
    void* self{};
    MarkAgain mark_again{};
    CheckStore check{};
    std::array<Last, NumCores> cores{};
    std::atomic<u64> checked{};
    std::atomic<u64> differ{};
};

/// The running game's (one application process at a time).
inline Table<Tegra::MaxwellDeviceMemoryManager> g_table;

} // namespace Headchii::StoreShort
