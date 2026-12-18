// SPDX-FileCopyrightText: Copyright 2026 Fritchii
// SPDX-License-Identifier: GPL-3.0-or-later

// Host zstd (FRITCHII_HOST_ZSTD). The safe built-in value is 0. Values are documented in
// host_routines.h. The decode decisions are in host_zstd_core.cpp; this file is the sites,
// the switch and the log.

#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>

#include "common/logging.h"
#include "core/arm/dynarmic/host_routines.h"
#include "core/arm/dynarmic/host_zstd_core.h"
#include "core/core.h"
#include "core/hle/kernel/k_process.h"
#include "core/memory.h"

namespace Core::HostRoutines {
namespace {

// ------------------------------------------------------------------ sites

constexpr u64 OotProgramId = 0x0400486024DEC000ULL;
// main E0F3CCFA... (2.0.0, v131072), the build the offsets below were read from.
constexpr std::array<u8, 20> OotBuildId{0xE0, 0xF3, 0xCC, 0xFA, 0xF5, 0x00, 0x65, 0xAE, 0x4E, 0xA0,
                                        0x1E, 0xB5, 0xAE, 0xB1, 0x3B, 0x1A, 0x45, 0xDA, 0x33, 0x48};
// main is loaded right after rtld's 0x20000 bytes (the process's entry point is rtld's).
constexpr u64 MainOffset = 0x20000;

enum class Routine : u32 {
    ZstdFrames = 0,      ///< whole-buffer decode (the resource loaders, ARes_Loading threads)
    ZstdStreamEntry = 1, ///< the stream decode wrapper's entry (ParallelDecompThread)
    ZstdStreamLoop = 2,  ///< the same function's decode loop, after its own frame set-up
    ZstdStreamExit = 3,  ///< the same function's epilogue (verify mode only)
    Count = 4,
};

/// One word the hook needs to see in the game's code, relative to the site.
struct Check {
    s32 offset;
    u32 word;
};

struct Site {
    Routine routine;
    u64 main_offset;
    /// checks[0] is the word at the site itself (the one the BRK stands for).
    std::array<Check, 16> checks;
};

constexpr std::array<Check, 16> WordsFrom(const std::array<u32, 16>& words) {
    std::array<Check, 16> checks{};
    for (size_t i = 0; i < words.size(); ++i) {
        checks[i] = Check{static_cast<s32>(i * 4), words[i]};
    }
    return checks;
}

constexpr u32 CmpW23One = 0x710006FF;  // cmp w23, #1 (declining the loop site sets its flags)
constexpr u32 LdpX20X19 = 0xA9484FF4;  // ldp x20, x19, [sp, #0x80] (the exit site loads them)

// The stream function (main+0xF5C80): x0 the stream object, x1/w2 one chunk of input, x3 the
// game's DDict or 0; returns (w0) the bytes still to come. Its prologue (`sub sp, sp, #0x90`
// after the pacibsp) saves x19..x30 and keeps x19 = the object, x20 = the chunk, w23 = its
// size; a new frame (state 1) runs the game's own set-up (header, the context in the object's
// workspace, the dictionary, x22 = the DDict) and branches to the loop at +0x50; a frame under
// way loads x21 = the context at +0x4C and runs into it. Every way out, the loop's result and
// the game's own error paths, goes through the epilogue at +0x404 with w0 set.
constexpr u64 StreamFunction = 0xF5C80;
constexpr u64 StreamLoop = 0xF5CD0;
constexpr u64 StreamEpilogue = 0xF6084;
constexpr u64 StreamFrameBytes = 0x90; // the prologue's `sub sp, sp, #0x90`

constexpr std::array<Site, 4> OotSites{
    // zstd's decompressMultiFrame inlined: x0 the game's context, x1/x2 the output and its room,
    // x3/x4 the frames, x5/x6 a raw dictionary, x7 the game's DDict or 0. Its three callers set
    // up a static context in place right before each call and read only the result.
    Site{Routine::ZstdFrames, 0xEB380,
         WordsFrom({0xD503237F, 0xA9BA7BFD, 0xA9016FFC, 0xA90267FA, 0x910003FD, 0xA9035FF8,
                    0xA90457F6, 0xA9054FF4, 0xD11A43FF, 0xF9005BE2, 0xF90023E1, 0xAA0003EE,
                    0xF90037E7, 0xB5024E27, 0xF100149F, 0x5401EBC3})},
    Site{Routine::ZstdStreamEntry, StreamFunction,
         WordsFrom({0xD503237F, 0xD10243FF, 0xA9037BFD, 0xA9046FFC, 0xA90567FA, 0xA9065FF8,
                    0xA90757F6, 0xA9084FF4, 0x9100C3FD, 0x39400008, 0x2A0203F7, 0xAA0103F4,
                    0xAA0003F3, 0x7100051F, 0x54001F60, 0x71000D1F})},
    Site{Routine::ZstdStreamLoop, StreamLoop,
         {{
             {0x0, CmpW23One},    // cmp w23, #1
             {0x4, 0x54001D2B},   // b.lt +0x3A8 (no input: the bytes still to come)
             {-0x4, 0xF9401A75},  // ldr x21, [x19, #0x30] (a frame under way)
             {0x518, 0x17FFFEBA}, // b StreamLoop (the end of the game's frame set-up)
             // The epilogue at StreamEpilogue: ldp x20, x19 / x22, x21 / x24, x23 / x26, x25 /
             // x28, x27 / x29, x30 from [sp, #0x80..#0x30]; add sp, sp, #0x90; retab.
             {0x3B4, LdpX20X19},
             {0x3B8, 0xA94757F6},
             {0x3BC, 0xA9465FF8},
             {0x3C0, 0xA94567FA},
             {0x3C4, 0xA9446FFC},
             {0x3C8, 0xA9437BFD},
             {0x3CC, 0x910243FF},
             {0x3D0, 0xD65F0FFF},
         }}},
    Site{Routine::ZstdStreamExit, StreamEpilogue,
         {{
             {0x0, LdpX20X19},
             {0x4, 0xA94757F6},
             {0x8, 0xA9465FF8},
             {0xC, 0xA94567FA},
             {0x10, 0xA9446FFC},
             {0x14, 0xA9437BFD},
             {0x18, 0x910243FF}, // add sp, sp, #0x90
             {0x1C, 0xD65F0FFF}, // retab
             {-0x3B4, CmpW23One}, // the loop site of the same function
             {-0x3B8, 0xF9401A75},
         }}},
};

constexpr u32 BrkBase = 0xD4200000;
constexpr u32 BrkImmBase = 0xF7A0; // BRK #0xF7A0 + routine

constexpr u32 BrkFor(Routine routine) {
    return BrkBase | ((BrkImmBase + static_cast<u32>(routine)) << 5);
}

/// FRITCHII_HOST_ZSTD (boot, default 0). Bit 0 is ignored: whole-buffer host writes have no
/// guest-return comparison, so 1, 3, 5 and 7 do not write whole buffers. Bit 1 answers a stream
/// frame that one chunk holds whole. Bit 2 shadows those frames and compares at the return.
u32 ZstdMode() {
    static const u32 mode = [] {
        const char* text = std::getenv("FRITCHII_HOST_ZSTD");
        const u32 raw = text != nullptr ? static_cast<u32>(std::strtoul(text, nullptr, 10)) & 7 : 0;
        const u32 value = Zstd::EffectiveHostZstdMode(raw);
        if (text != nullptr) {
            LOG_INFO(Core_ARM,
                     "FRITCHII_HOST_ZSTD={}: whole-buffer decodes {} (bit 0 is ignored until a "
                     "guest-return comparison exists), stream decodes {} (the host's libzstd {}). "
                     "0 off; bit 1 (2) stream; bit 2 (4) stream verify. 3 and 5 do not write "
                     "whole buffers. Any call the host cannot answer exactly runs as the game's code",
                     raw, "as the game's code",
                     (value & 4) != 0   ? "verified (shadow decode, the game's code writes)"
                     : (value & 2) != 0 ? "on the host (frames whole in one chunk)"
                                        : "as the game's code",
                     ZSTD_versionString());
        }
        return value;
    }();
    return mode;
}

bool StreamVerify() {
    return (ZstdMode() & 4) != 0;
}

bool RoutineOn(Routine routine) {
    switch (routine) {
    case Routine::ZstdFrames:
        return (ZstdMode() & 1) != 0;
    case Routine::ZstdStreamEntry:
    case Routine::ZstdStreamLoop:
        return (ZstdMode() & 6) != 0;
    case Routine::ZstdStreamExit:
        return StreamVerify();
    case Routine::Count:
        break;
    }
    return false;
}

bool IsOot(Core::System& system, const Kernel::KProcess& process) {
    if (process.GetProgramId() != OotProgramId) {
        return false;
    }
    const auto& build_id = system.GetApplicationProcessBuildID();
    return std::equal(OotBuildId.begin(), OotBuildId.end(), build_id.begin());
}

// ------------------------------------------------------------------ per-process state

Zstd::DictCache g_dicts;

/// Stream objects whose call is in the game's frame set-up, with that call's stack pointer:
/// the loop site takes a frame only in the same call (same object, same frame).
std::mutex g_start_mutex;
std::unordered_map<u64, u64> g_stream_starts;
constexpr size_t MaxStarts = 256;

/// Verify mode: what the game's code must leave, by stream object, with the call's stack
/// pointer; compared at the epilogue of that same call.
struct Pending {
    u64 sp = 0;
    Zstd::StreamExpect expect;
};
std::mutex g_pending_mutex;
std::unordered_map<u64, Pending> g_pending;
constexpr size_t MaxPending = 64;

void ClearProcessState();

/// Per process: each site's verdict (checked once, at its first compile). Keyed by the process
/// object and its id: L650 hands process ids out again after a reset.
struct ProcessSites {
    std::mutex mutex;
    const Kernel::KProcess* process = nullptr;
    u64 process_id = ~u64{0};
    u64 main_base = 0;
    std::array<int, static_cast<size_t>(Routine::Count)> state{}; ///< 0 unchecked, 1 on, 2 off
};

ProcessSites& Verdicts() {
    static ProcessSites sites;
    return sites;
}

bool SameProcess(const ProcessSites& sites, const Kernel::KProcess& process, u64 main_base) {
    return sites.process == &process && sites.process_id == process.GetProcessId() &&
           sites.main_base == main_base;
}

// ------------------------------------------------------------------ counters and log line

enum class Group : u32 { Frames = 0, Stream = 1, Count = 2 };

struct Stats {
    std::atomic<u64> calls{};    ///< answered on the host
    std::atomic<u64> declined{}; ///< left to the game's code
    std::atomic<u64> out_bytes{};
    std::atomic<u64> host_ns{};
    std::atomic<u64> max_ns{};
    std::atomic<u64> host_errors{};  ///< damaged input: declined, the game's decoder answered
    std::atomic<u64> write_failed{}; ///< a write that did not complete: declined
    std::atomic<u64> verified{};     ///< verify mode: calls compared with what the game's code did
    std::atomic<u64> mismatches{};   ///< of them different (must be 0; never reset)
    std::atomic<u64> unchecked{};    ///< verify mode: shadows never compared (never reset)
};
std::array<Stats, static_cast<size_t>(Group::Count)> g_stats;
std::atomic<s64> g_last_log_ns{};

Stats& StatsOf(Group group) {
    return g_stats[static_cast<size_t>(group)];
}

s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void Add(std::atomic<u64>& counter, u64 value) {
    counter.fetch_add(value, std::memory_order_relaxed);
}

void NoteTime(Stats& stats, u64 ns) {
    Add(stats.host_ns, ns);
    u64 max = stats.max_ns.load(std::memory_order_relaxed);
    while (ns > max && !stats.max_ns.compare_exchange_weak(max, ns, std::memory_order_relaxed)) {
    }
}

/// "Host zstd" every 10 s at most, from whichever thread gets there, while anything ran.
void MaybeLog() {
    const s64 now = NowNs();
    s64 last = g_last_log_ns.load(std::memory_order_relaxed);
    if (now - last < 10'000'000'000LL ||
        !g_last_log_ns.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
        return;
    }
    const auto line = [](const char* name, Stats& s) {
        const u64 calls = s.calls.exchange(0, std::memory_order_relaxed);
        const u64 declined = s.declined.exchange(0, std::memory_order_relaxed);
        const u64 bytes = s.out_bytes.exchange(0, std::memory_order_relaxed);
        const u64 ns = s.host_ns.exchange(0, std::memory_order_relaxed);
        const u64 max_ns = s.max_ns.exchange(0, std::memory_order_relaxed);
        const u64 host_errors = s.host_errors.exchange(0, std::memory_order_relaxed);
        const u64 write_failed = s.write_failed.exchange(0, std::memory_order_relaxed);
        const u64 verified = s.verified.exchange(0, std::memory_order_relaxed);
        const u64 mismatches = s.mismatches.load(std::memory_order_relaxed);
        const u64 unchecked = s.unchecked.load(std::memory_order_relaxed);
        if (calls == 0 && declined == 0 && verified == 0) {
            return;
        }
        LOG_INFO(Core_ARM,
                 "Host zstd (FRITCHII_HOST_ZSTD={}) {}: {} calls on the host, {:.1f} MiB out in "
                 "{:.1f} ms (longest call {:.2f} ms), {} left to the game's code ({} damaged "
                 "input, {} unfinished writes), verify: {} calls compared, {} mismatches in all "
                 "(must be 0), {} never compared in all (since the last line)",
                 ZstdMode(), name, calls, static_cast<double>(bytes) / (1024.0 * 1024.0),
                 static_cast<double>(ns) / 1e6, static_cast<double>(max_ns) / 1e6, declined,
                 host_errors, write_failed, verified, mismatches, unchecked);
    };
    line("whole-buffer", StatsOf(Group::Frames));
    line("stream", StatsOf(Group::Stream));
}

/// Why a decode went to the game's code: each reason logged once.
void NoteDecline(Group group, const char* why) {
    Add(StatsOf(group).declined, 1);
    static std::mutex mutex;
    static std::array<const char*, 48> seen{};
    {
        std::scoped_lock lock{mutex};
        for (auto& entry : seen) {
            if (entry == why) {
                return;
            }
            if (entry == nullptr) {
                entry = why;
                break;
            }
        }
    }
    LOG_INFO(Core_ARM, "Host zstd: a {} decode runs as the game's code: {} (logged once)",
             group == Group::Frames ? "whole-buffer" : "stream", why);
}

void NoteDecision(Group group, const Zstd::Decision& decision) {
    Stats& stats = StatsOf(group);
    if (decision.host_error) {
        Add(stats.host_errors, 1);
    }
    if (decision.write_failed) {
        Add(stats.write_failed, 1);
    }
    if (!decision.answered) {
        NoteDecline(group, decision.why);
    } else {
        Add(stats.out_bytes, decision.out_bytes);
    }
}

void NoteMismatch(u64 guest, const Zstd::Mismatch& mismatch) {
    Stats& stats = StatsOf(Group::Stream);
    const u64 n = stats.mismatches.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 16) {
        LOG_WARNING(Core_ARM,
                    "Host zstd verify mismatch #{} (stream object {:#x}): {}: the game's code "
                    "{:#x}, the host {:#x}",
                    n, guest, mismatch.what, mismatch.game, mismatch.host);
    }
}

// ------------------------------------------------------------------ guest memory

class GuestMemory final : public Zstd::GuestMemory {
public:
    explicit GuestMemory(Core::Memory::Memory& memory) : m_memory{memory} {}
    bool IsMapped(u64 addr, u64 size) override {
        if (size == 0) {
            return true;
        }
        if (addr + size < addr) {
            return false;
        }
        return m_memory.IsValidVirtualAddressRange(addr, size);
    }
    bool Read(u64 addr, void* out, std::size_t size) override {
        return m_memory.ReadBlock(addr, out, size);
    }
    u64 Load64(u64 addr, bool aborts, bool* halted) override {
        if (aborts && !IsMapped(addr, sizeof(u64))) {
            *halted = true;
        }
        return m_memory.Read64(addr);
    }
    bool Commit(const Zstd::GuestMemory::Store* stores, std::size_t nstores,
                const Zstd::GuestMemory::Protect* protect, std::size_t nprotect) override {
        Core::Memory::CommitStore out[4]{};
        Core::Memory::CommitRange keep[8]{};
        if (nstores > 4 || nprotect > 8) {
            return false;
        }
        for (std::size_t i = 0; i < nstores; ++i) {
            out[i] = {stores[i].addr, stores[i].data, stores[i].size};
        }
        for (std::size_t i = 0; i < nprotect; ++i) {
            keep[i] = {protect[i].addr, protect[i].size};
        }
        return m_memory.CommitWrites(out, nstores, keep, nprotect);
    }

private:
    Core::Memory::Memory& m_memory;
};

// ------------------------------------------------------------------ the routines

void ClearProcessState() {
    g_dicts.Clear();
    {
        std::scoped_lock lock{g_start_mutex};
        g_stream_starts.clear();
    }
    std::scoped_lock lock{g_pending_mutex};
    Add(StatsOf(Group::Stream).unchecked, g_pending.size());
    g_pending.clear();
}

/// A shadow of this object that no epilogue compared: counted, dropped.
void DropPending(u64 guest) {
    std::scoped_lock lock{g_pending_mutex};
    if (g_pending.erase(guest) != 0) {
        Add(StatsOf(Group::Stream).unchecked, 1);
    }
}

/// main+0xF5C80, the entry: always the game's code (its frame set-up included). Notes a new
/// frame (state 1) with this call's frame for the loop site.
void ZstdStreamEntry(Core::Memory::Memory& memory, Registers& regs) {
    const u64 guest = regs.Get(0);
    const u64 frame_sp = regs.GetSP() - StreamFrameBytes;
    if (StreamVerify()) {
        DropPending(guest);
    }
    GuestMemory guest_memory{memory};
    u8 state = 0;
    const bool readable = guest_memory.IsMapped(guest, 1) && guest_memory.Read(guest, &state, 1);
    std::scoped_lock lock{g_start_mutex};
    if (readable && state == 1) {
        if (g_stream_starts.size() >= MaxStarts) {
            g_stream_starts.clear(); // markers of calls that never reached the loop
        }
        g_stream_starts[guest] = frame_sp;
    } else {
        g_stream_starts.erase(guest);
    }
}

/// The loop site is right after the game's frame set-up in the same call.
bool TakeStreamStart(u64 guest, u64 sp) {
    std::scoped_lock lock{g_start_mutex};
    const auto it = g_stream_starts.find(guest);
    if (it == g_stream_starts.end()) {
        return false;
    }
    const bool same_call = it->second == sp;
    g_stream_starts.erase(it);
    return same_call;
}

/// main+0xF5CD0, the loop: x19 the object, x20 the chunk, w23 its size, x21 the game's context
/// (set up by the game's code), x22 the DDict right after a frame set-up. True: answered (x0
/// set). Only a frame the game's set-up just began, whole in this chunk, is answered; every
/// other chunk is the game's code's, from its own context.
bool ZstdStreamLoop(Core::Memory::Memory& memory, Registers& regs) {
    const u64 guest = regs.Get(19);
    if (!TakeStreamStart(guest, regs.GetSP())) {
        return false; // a frame under way: the game's code has it from its start
    }
    Zstd::StreamCall call;
    call.object = guest;
    call.src = regs.Get(20);
    call.size = static_cast<s32>(regs.Get(23));
    call.context = regs.Get(21);
    call.ddict = regs.Get(22);
    GuestMemory guest_memory{memory};
    if (StreamVerify()) {
        Pending pending;
        pending.sp = regs.GetSP();
        const Zstd::Decision decision =
            Zstd::DecodeStreamFrame(guest_memory, call, g_dicts, &pending.expect);
        if (pending.expect.object != 0) {
            std::scoped_lock lock{g_pending_mutex};
            if (g_pending.size() < MaxPending || g_pending.contains(guest)) {
                if (g_pending.contains(guest)) {
                    Add(StatsOf(Group::Stream).unchecked, 1);
                }
                g_pending[guest] = std::move(pending);
            } else {
                Add(StatsOf(Group::Stream).unchecked, 1);
            }
        } else {
            NoteDecision(Group::Stream, decision);
        }
        return false;
    }
    const Zstd::Decision decision = Zstd::DecodeStreamFrame(guest_memory, call, g_dicts, nullptr);
    if (decision.answered) {
        regs.Set(0, decision.x0);
    }
    // An answered call is final: nothing after the guest writes may turn it into a decline.
    try {
        NoteDecision(Group::Stream, decision);
    } catch (...) {
    }
    return decision.answered;
}

/// Verify mode, main+0xF6084. Compares a shadow of this call and does not touch registers.
/// The caller then runs the original `ldp x20, x19, [sp, #0x80]` through the JIT's memory
/// callback, so an unmapped stack pair requests the same halt as hooks off.
void ZstdStreamExit(Core::Memory::Memory& memory, Registers& regs) {
    const u64 guest = regs.Get(19);
    const u64 sp = regs.GetSP();
    try {
        Pending pending;
        bool found = false;
        {
            std::scoped_lock lock{g_pending_mutex};
            const auto it = g_pending.find(guest);
            if (it != g_pending.end() && it->second.sp == sp) {
                pending = std::move(it->second);
                g_pending.erase(it);
                found = true;
            }
        }
        if (found) {
            GuestMemory guest_memory{memory};
            const auto mismatches = Zstd::CompareStream(
                guest_memory, static_cast<u32>(regs.Get(0)), pending.expect);
            Add(StatsOf(Group::Stream).verified, 1);
            for (const Zstd::Mismatch& mismatch : mismatches) {
                NoteMismatch(guest, mismatch);
            }
        }
    } catch (...) {
        Add(StatsOf(Group::Stream).unchecked, 1);
    }
}

/// Declining the loop site: the `cmp w23, #1` the BRK stands for, then the next instruction.
void DeclineLoop(Registers& regs, u64 pc) {
    const u32 a = static_cast<u32>(regs.Get(23));
    const u32 r = a - 1;
    const u32 n = r >> 31;
    const u32 z = r == 0 ? 1 : 0;
    const u32 c = a >= 1 ? 1 : 0;
    const u32 v = ((a ^ 1U) & (a ^ r)) >> 31;
    const u32 nzcv = (n << 3) | (z << 2) | (c << 1) | v;
    regs.SetPstate((regs.GetPstate() & 0x0FFFFFFFU) | (nzcv << 28));
    regs.SetPC(pc + 4);
}

const Site* SiteAt(u64 main_base, u64 address) {
    for (const Site& site : OotSites) {
        if (address == main_base + site.main_offset) {
            return &site;
        }
    }
    return nullptr;
}

const char* SiteName(Routine routine) {
    switch (routine) {
    case Routine::ZstdFrames:
        return "whole-buffer decode";
    case Routine::ZstdStreamEntry:
        return "stream decode entry";
    case Routine::ZstdStreamLoop:
        return "stream decode loop";
    case Routine::ZstdStreamExit:
        return "stream decode return (verify)";
    case Routine::Count:
        break;
    }
    return "?";
}

} // Anonymous namespace

bool DecisionReady(Core::System& system, const Kernel::KProcess& process) {
    if (ZstdMode() == 0 || process.GetProgramId() != OotProgramId) {
        return true;
    }
    const auto& build_id = system.GetApplicationProcessBuildID();
    return !std::all_of(build_id.begin(), build_id.end(), [](u8 byte) { return byte == 0; });
}

Sites SitesFor(Core::System& system, const Kernel::KProcess& process) {
    if (ZstdMode() == 0 || !IsOot(system, process)) {
        return {};
    }
    const u64 main_base = GetInteger(process.GetEntryPoint()) + MainOffset;
    Sites sites{~u64{0}, 0};
    for (const Site& site : OotSites) {
        if (!RoutineOn(site.routine)) {
            continue;
        }
        sites.first = (std::min)(sites.first, main_base + site.main_offset);
        sites.last = (std::max)(sites.last, main_base + site.main_offset);
    }
    return sites.last != 0 ? sites : Sites{};
}

u32 InstructionFor(Core::System& system, Kernel::KProcess& process, Core::Memory::Memory& memory,
                   u64 vaddr, u32 instruction) {
    const u64 main_base = GetInteger(process.GetEntryPoint()) + MainOffset;
    const Site* const site = SiteAt(main_base, vaddr);
    if (site == nullptr || instruction != site->checks[0].word || !RoutineOn(site->routine)) {
        return instruction;
    }
    ProcessSites& verdicts = Verdicts();
    std::scoped_lock lock{verdicts.mutex};
    if (!SameProcess(verdicts, process, main_base)) {
        verdicts.process = &process;
        verdicts.process_id = process.GetProcessId();
        verdicts.main_base = main_base;
        verdicts.state.fill(0);
        // Dictionaries, frame markers and shadows of another process go with it.
        ClearProcessState();
    }
    int& state = verdicts.state[static_cast<size_t>(site->routine)];
    if (state == 0) {
        bool match = IsOot(system, process);
        for (const Check& check : site->checks) {
            if (!match || check.word == 0) {
                break;
            }
            match = memory.Read32(vaddr + static_cast<u64>(static_cast<s64>(check.offset))) ==
                    check.word;
        }
        state = match ? 1 : 2;
        LOG_INFO(Core_ARM, "Host zstd: main+{:#x} ({}) {}", site->main_offset,
                 SiteName(site->routine),
                 match ? "hooked" : "does not match this build's code: off");
    }
    return state == 1 ? BrkFor(site->routine) : instruction;
}

BreakResult OnBreakpoint([[maybe_unused]] Core::System& system, Kernel::KProcess& process,
                         Core::Memory::Memory& memory, Registers& regs, u64 pc) {
    const u64 main_base = GetInteger(process.GetEntryPoint()) + MainOffset;
    const Site* const site = SiteAt(main_base, pc);
    if (site == nullptr) {
        return BreakResult::NotMine;
    }
    {
        // Only a BRK this file put there (the guest's own word is the checked one).
        ProcessSites& verdicts = Verdicts();
        std::scoped_lock lock{verdicts.mutex};
        if (!SameProcess(verdicts, process, main_base) ||
            verdicts.state[static_cast<size_t>(site->routine)] != 1) {
            return BreakResult::NotMine;
        }
    }
    const s64 start = NowNs();
    switch (site->routine) {
    case Routine::ZstdFrames: {
        Stats& stats = StatsOf(Group::Frames);
        const u64 return_address = regs.Get(30);
        bool answered = false;
        try {
            Zstd::FramesCall call;
            call.dctx = regs.Get(0);
            call.dst = regs.Get(1);
            call.room = regs.Get(2);
            call.src = regs.Get(3);
            call.size = regs.Get(4);
            call.raw_dict = regs.Get(5);
            call.raw_dict_size = regs.Get(6);
            call.ddict = regs.Get(7);
            GuestMemory guest_memory{memory};
            const Zstd::Decision decision = Zstd::DecodeFrames(guest_memory, call, g_dicts);
            // Answered: the output is all written and x0 is the only register changed.
            if (decision.answered) {
                regs.Set(0, decision.x0);
                answered = true;
            }
            NoteDecision(Group::Frames, decision);
        } catch (...) {
            // Before the output write (nothing after it allocates): the game's code does the
            // call, from guest memory as it was.
            if (!answered) {
                Add(stats.declined, 1);
            }
        }
        if (answered) {
            regs.SetPC(return_address);
            Add(stats.calls, 1);
            NoteTime(stats, static_cast<u64>(NowNs() - start));
        } else {
            // The pacibsp the BRK stands for is a no-op here: the game's code goes on after it.
            regs.SetPC(pc + 4);
        }
        break;
    }
    case Routine::ZstdStreamEntry:
        try {
            ZstdStreamEntry(memory, regs);
        } catch (...) {
            // No marker: the loop leaves this call to the game's code.
            std::scoped_lock lock{g_start_mutex};
            g_stream_starts.erase(regs.Get(0));
        }
        regs.SetPC(pc + 4); // (the pacibsp)
        break;
    case Routine::ZstdStreamLoop: {
        Stats& stats = StatsOf(Group::Stream);
        bool answered = false;
        try {
            answered = ZstdStreamLoop(memory, regs);
        } catch (...) {
            // Nothing was written before the output, and nothing after it throws: the game's
            // code runs this chunk.
            Add(stats.declined, 1);
        }
        if (answered) {
            // The function's own epilogue: restores x19..x30 and the stack, returns w0.
            regs.SetPC(main_base + StreamEpilogue);
            Add(stats.calls, 1);
            NoteTime(stats, static_cast<u64>(NowNs() - start));
        } else {
            DeclineLoop(regs, pc);
        }
        break;
    }
    case Routine::ZstdStreamExit:
        ZstdStreamExit(memory, regs);
        try {
            MaybeLog();
        } catch (...) {
        }
        return BreakResult::EpilogueLoad;
    case Routine::Count:
        return BreakResult::NotMine;
    }
    try {
        MaybeLog();
    } catch (...) {
    }
    return BreakResult::Done;
}

u64 StreamVerifyMismatches() {
    return StatsOf(Group::Stream).mismatches.load(std::memory_order_relaxed);
}

} // namespace Core::HostRoutines
