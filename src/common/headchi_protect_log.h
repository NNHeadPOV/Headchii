// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"
#include "common/nx2_hitch.h"

/// HEADCHI_PROTECT_LOG=<ms> (boot, default 0 = off, 1 to 100): what held up a page protection of
/// guest memory (HostMemory::Protect) that took that long. Each emulator thread notes the memory
/// calls it is in at a place of its own (Slot: no lock, only its thread writes it). A watching
/// thread looks at the places about every millisecond. While a protection is held up it reads the
/// state of every thread of the process and the stacks of the ones that run or wait for something
/// unusual, as whatever holds the address space can be a call nobody notes here (the graphics
/// driver, the loader, the heap). When the protection is through it writes the "Protect log:"
/// lines. Off, a noted call costs one relaxed load.
namespace Common::HeadchiProtectLog {

enum class Call : u8 {
    None,
    Map,             ///< HostMemory::Map
    Unmap,           ///< HostMemory::Unmap
    Protect,         ///< HostMemory::Protect
    Commit,          ///< VirtualAlloc of guest pages (CommitPagesWaiting)
    ZeroPages,       ///< AllocateZeroPages
    FreePages,       ///< FreeZeroPages
    ColdUnlock,      ///< VirtualUnlock of a cold hint
    TrimUnlock,      ///< VirtualUnlock of a zero-page pass
    WarmBatch,       ///< one batch of WarmBacking: working set questions, VirtualLock
    WorkingSetQuery, ///< K32QueryWorkingSet(Ex) of a sample or a zero-page pass
    DriverAllocate,  ///< vkAllocateMemory
    DriverFree,      ///< vkFreeMemory
    Count,
};

enum class Stage : u8 {
    InCall,          ///< in the host's call (and our bookkeeping around it)
    WaitsForOurLock, ///< before the lock of the guest memory's views (placeholder_mutex)
};

/// How a Protect went (CallInfo::detail, above the new protection's low byte).
inline constexpr u32 PathUnlocked = 0;
inline constexpr u32 PathFallback = 1 << 8; ///< the host refused the range: again under our lock
inline constexpr u32 PathRedo = 2 << 8;     ///< a split Unmap ran alongside: again under our lock

struct CallInfo {
    Call call{};
    Stage stage{};
    u32 detail{}; ///< Protect: the new protection's flags | the path
    u64 address{};
    u64 bytes{};
    u64 begin{};       ///< NowNs
    u64 stage_begin{}; ///< of the stage it is in
    u64 lock_ns{};     ///< spent waiting for our lock, finished waits only
    u64 end{};         ///< 0 while it is open

    bool operator==(const CallInfo&) const = default;
};

/// One CallInfo that its thread writes and the watching thread reads whole or not at all.
class Cell {
public:
    void Store(const CallInfo& info) noexcept;
    /// Empty when nothing is stored, or when it was written each time this looked.
    [[nodiscard]] std::optional<CallInfo> Load() const noexcept;

private:
    static constexpr size_t Words = 7;
    std::atomic<u32> sequence{}; ///< odd while it is written
    std::array<std::atomic<u64>, Words> words{};
};

/// Calls this long are kept after they end, the newest Kept of each thread.
inline constexpr u64 KeepNs = 50'000;
inline constexpr size_t Kept = 8;

/// A thread's place. Everything but Open and Finished is for that thread alone.
class Slot {
public:
    /// False inside another noted call: the outer one stands for both.
    [[nodiscard]] bool Begin(Call call, u64 address, u64 bytes, Stage first, u64 now) noexcept;
    void SetStage(Stage stage, u64 now) noexcept;
    void SetDetail(u32 detail) noexcept;
    /// The call as it would end now; it stays open.
    [[nodiscard]] CallInfo Ending(u64 now) const noexcept;
    void End(u64 now) noexcept;

    [[nodiscard]] std::optional<CallInfo> Open() const noexcept {
        return open.Load();
    }
    void Finished(std::vector<CallInfo>& out) const;

private:
    CallInfo mine{};
    size_t next{};
    Cell open;
    std::array<Cell, Kept> kept;
};

struct Place {
    Slot slot;
    std::array<char, 16> name{};      ///< written before thread_id
    std::atomic<u32> thread_id{};     ///< 0 = not taken yet
};

struct Table {
    std::array<Place, 96> places;
    std::atomic<u32> taken{};
    std::atomic<u32> without{}; ///< threads that found no place
};

inline std::atomic<u64> g_threshold_ns{0}; ///< 0 = off

[[nodiscard]] inline bool On() noexcept {
    return g_threshold_ns.load(std::memory_order_relaxed) != 0;
}

/// Out of line: only with the log on. Null inside another noted call or without a place.
[[nodiscard]] Slot* Enter(Call call, u64 address, u64 bytes, Stage first) noexcept;
void Leave(Slot& slot) noexcept;

/// Notes the call for its scope.
class Scope {
public:
    explicit Scope(Call call, u64 address, u64 bytes, Stage first = Stage::InCall) noexcept
        : slot{On() ? Enter(call, address, bytes, first) : nullptr} {}
    explicit Scope(Call call, const void* address, u64 bytes, Stage first = Stage::InCall) noexcept
        : Scope{call, static_cast<u64>(reinterpret_cast<uintptr_t>(address)), bytes, first} {}
    ~Scope() {
        if (slot != nullptr) [[unlikely]] {
            Leave(*slot);
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    void To(Stage stage) noexcept {
        if (slot != nullptr) [[unlikely]] {
            slot->SetStage(stage, Nx2Hitch::NowNs());
        }
    }
    void Detail(u32 detail) noexcept {
        if (slot != nullptr) [[unlikely]] {
            slot->SetDetail(detail);
        }
    }

private:
    Slot* slot;
};

[[nodiscard]] u64 ParseThresholdNs(const char* value) noexcept;

/// From the game's present, once: reads the switch and starts the watching thread. False = off.
bool Start();

// The parts below are the watching thread's; here for the tests.

struct Other {
    std::string thread;
    u32 thread_id{};
    CallInfo info;
};
/// The noted calls that ran at any time in [begin, end], the open ones included, oldest first.
[[nodiscard]] std::vector<Other> CallsIn(const Table& table, u64 begin, u64 end);
/// The places of this process's threads, for the test that nothing is noted while this is off.
[[nodiscard]] const Table& Places() noexcept;

/// "unlock (cold hint) 4096 KiB at 0x1000, began 0.8 ms before, took 7.1 ms (0.0 ms before our
/// lock)"; `from` is the start of the time looked at, `now` for a call still open.
[[nodiscard]] std::string CallText(const CallInfo& info, u64 from, u64 now);

/// The process's memory at a moment.
struct Memory {
    u64 at{};
    u64 page_faults{};
    u64 working_set{};
    u64 commit{};
};
/// The newest samples; one thread.
class MemoryRing {
public:
    void Note(const Memory& memory) noexcept {
        entries[count++ % entries.size()] = memory;
    }
    /// The last one taken at or before `time`, else the oldest there is.
    [[nodiscard]] Memory Before(u64 time) const noexcept;

private:
    std::array<Memory, 256> entries{};
    size_t count{};
};

/// Whose stack to read, lowest first. Windows' thread state and wait reason numbers.
enum class Rank : u8 {
    Runs,       ///< running, or ready to
    WaitsOddly, ///< for a page, the memory manager, a device: could hold the address space
    WaitsLock,  ///< for a lock inside Windows: more likely held up itself, so read last
    Usual,      ///< asleep or waiting in the usual ways: not read
};
[[nodiscard]] Rank RankOf(u32 state, u32 reason) noexcept;
/// "running", "waits: page in (9)"
[[nodiscard]] std::string StateText(u32 state, u32 reason);

} // namespace Common::HeadchiProtectLog
