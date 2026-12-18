// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// HEADCHI_PAR_DRAW: part of per-draw preparation done by worker
// threads in batches. E (GPUBack) keeps the order and the state: for each unlent draw it captures
// what the part needs by value into a numbered slot, in draw order, and goes on. Workers (and R,
// or E itself, whoever reaches a slot first) prepare the slot; R takes a draw's packet only after
// its slot is done, so R still sees the draws in order.
//
// Part 1 (this file): the draw's raw handle values (FillGraphicsHandleValues; R's Configure reads
// them from ring B's packet). Its inputs are the pipeline's shader infos (constant for the
// pipeline's life, which outlives the packet), the stages' constant buffer bindings (copied by
// value here) and the handle words in game memory. The words are the hazard: E may write them
// again (constant buffer uploads, inline uploads, reports) for a later draw before a worker read
// them. Every game memory write on E is checked against the pages of the words the slots still
// in flight read; a hit makes E finish those slots first (a flush, counted).
//
//   HEADCHI_PAR_DRAW (boot): 0 off (today's code; every hook is one load and a branch).
//     1 dry count: no worker, nothing changes; batch sizes, batch ends by reason, game memory
//       writes over a batch's pages, and the time E spends on the fill and push and on the part
//       that would leave E (sampled 1 in 16 draws).
//     2 check: E computes the values as today and puts them in the packet; workers compute them
//       too from the slot and compare ("must be 0").
//     3 on: E does not compute them; the packet holds room for them and a worker fills it.
//   HEADCHI_PAR_DRAW_THREADS (boot): workers, default 3, 1 to 8.
//   HEADCHI_PAR_DRAW_BATCH (boot): draws a batch holds before it is handed to the workers,
//     default 32, 4 to 256 (one hand-over per batch: about 163,000 draws a second / 32 = 5,100).

#pragma once

#include <array>
#include <atomic>
#include <span>
#include <vector>

#include "common/common_types.h"

namespace Shader {
struct Info;
}
namespace Tegra {
class MemoryManager;
}
namespace Tegra::Engines {
struct ConstBufferInfo;
}

namespace Headchii::ParDraw {

/// The switch as read at the first call (boot): 0 off, 1 dry, 2 check, 3 on.
inline std::atomic<int> g_mode{-1};
int InitSlow() noexcept;
[[nodiscard]] inline int Mode() noexcept {
    const int mode = g_mode.load(std::memory_order_relaxed);
    return mode >= 0 ? mode : InitSlow();
}

/// Why a batch ended (the counters' order; names in headchi_par_draw.cpp).
enum class End : u8 {
    Full,          ///< HEADCHI_PAR_DRAW_BATCH draws
    RenderTarget,  ///< the first colour target or the depth target moved (a pass boundary)
    GuestWrite,    ///< E wrote game memory over a page the batch's draws read (E finished them)
    SlotsFull,     ///< the slot ring was full (E finished the oldest)
    OpFirst,       ///< + OneFollower::LentOp: a lent call (E parks; R plays the batch first)
    PostedFirst = OpFirst + 11, ///< + LentOp: a posted op (R plays it after the batch)
    Count = PostedFirst + 11,
};

/// Why an unlent draw's part stayed on E (counted, no batch end).
enum class Kept : u8 {
    HandleProgram, ///< a handle program reads game memory the capture cannot bound
    TooMany,       ///< more values than a slot holds
    OtherPath,     ///< ESPLIT, the handle program keep, the price timers, no pipeline of E's
    NoValues,      ///< the draw reads no handles (nothing to do; counted as kept)
    Count,
};

/// What CaptureDraw made: `serial` 0 when nothing was captured (mode 1, or kept).
struct Capture {
    u64 serial{};
    u32 count{};
};

/// E, FillRing, before the handle values: counts the draw into the open batch and, in modes 2
/// and 3, captures its inputs into the next slot. `const_buffers[stage]` is the stage's bound
/// constant buffers (Maxwell3D's state) by reference; they are copied. False: kept on E (`kept`
/// says why), nothing captured.
bool CaptureDraw(Tegra::MemoryManager& memory, std::span<const Shader::Info> infos,
                 const std::array<const Tegra::Engines::ConstBufferInfo*, 5>& const_buffers,
                 u64 storage_alignment, bool null_pointer_handles, Capture& out);
/// E: a draw whose part stays on E for another path (Kept::OtherPath).
void NoteKeptOther();
/// E, mode 2: the values E computed (the packet's); the slot is published for the workers.
void PublishExpected(const Capture& capture, const std::vector<u32>& values);
/// E, mode 3, PushRingDraw: the slot's values go to `dest` (in ring B, room for count values);
/// published for the workers. Called before the packet is visible to R.
void PublishTo(u64 serial, u32* dest);
/// E: a captured slot whose packet was not pushed (the draw was lent after all).
void Cancel(u64 serial);
/// R (or whoever takes the packet), before it reads the values of a packet whose
/// RingHeader::value_flags has 4: the slot done (claimed and run here when no one has).
void Await(u32 serial_low);
/// RingHeader::value_flags bit: the values come from a slot (RingHeader::reserved = its serial's
/// low 32 bits).
inline constexpr u32 SlotValuesFlag = 4;
/// OneFollower::Stop, after R and E joined: the workers stop and are joined (safe
/// condition A). Slots are run by whoever needs them afterwards (R's Await, E's FinishAll).
void Shutdown();

/// E, RouteDraw at each draw (lent or not): the render target test and the log.
void NoteDraw(GPUVAddr color0, GPUVAddr zeta);
/// E, OneFollower::Lend / PushOp (op = LentOp).
void NoteOp(u8 op, bool lent);
/// Any thread, a game memory write by the GPU side (MemoryManager writes, constant buffer words).
/// Only E's writes are checked: R's come in packet order after the slots before them are done.
void NoteGuestWriteSlow(GPUVAddr address, u64 size);
inline void NoteGuestWrite(GPUVAddr address, u64 size) {
    if (g_mode.load(std::memory_order_relaxed) > 0) [[unlikely]] {
        NoteGuestWriteSlow(address, size);
    }
}

/// Mode 1 and up, E: time FillAndPush 1 in 16 unlent draws (whole), and the part (inside it).
struct FillTimer {
    /// On the thread that fills: off on E1 outside a join under FRITCHII_ESPLIT (E2 fills there).
    FillTimer() noexcept;
    explicit FillTimer(bool here) noexcept;
    ~FillTimer();
    u64 start;
};
struct PartTimer {
    PartTimer() noexcept;
    ~PartTimer();
    u64 start;
};

} // namespace Headchii::ParDraw
