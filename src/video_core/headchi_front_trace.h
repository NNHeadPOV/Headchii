// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_FRONT_TRACE (boot, read once, default 0): the front's trace compiler (m9 part 2b).
//
// A "run" is a sequence of 3D command-list headers starting after a draw macro call (or at a
// clean 3D GP entry start) up to and with the next draw macro call (0xea0, 0xe52, 0xe04 by their
// OoT handler), or cleanly to the end of a GP chunk (chunk run). Its shape is the sequence of its
// header words (method, subchannel, count, mode), never the data words. A shape seen twice is
// compiled once into steps with every decision that depends on the shape made then: which
// registers a list word writes (plain state, constant buffer data, safe executable), which OoT
// handler a macro call runs, and where every argument word is. Running a compiled run:
//   - list state words: compared 8 at a time (AVX2) with the front's registers and shadow words,
//     both stored at once, a Pairs word (or joined CbWords word under FRITCHII_CB_MERGE=3) for
//     each one that changed (FrontWrite's same-value test);
//   - list executable words (draw manager, bind_groups, clear_report_value, report_semaphore.query,
//     render_enable.mode, barriers, WFI, sync_info, RootTables): FrontTraceWrite inline;
//   - macro calls (including Inline, Increasing > 2, 0xe2a, 0xe2c): the OoT handler
//     (macro_hle_oot.h) with FrontTraceWrite as emit, supporting EDEN_NX2_FOLD_INSTANCES;
//   - everything the old path would have sent goes, as the very ring words it would have written
//     (Pairs blocks, Method words, CbWords blocks, Multi, FinishMacro / AddLoopInstances calls),
//     into one buffer, sent as ONE Call entry whose thunk runs them through GpuSplit::Execute in
//     order. The engine side is Execute itself: nothing new runs there.
// Anything else runs the old path; every reason is counted separately.
//
// Modes: 0 off (the old code, one branch per chunk); 1 dry count (shapes, share of draws, reasons;
// nothing changes); 2 check (a compiled run is executed on the front's state, its ring words and
// final registers, shadow words, data RAM and dma state kept; the state is put back and the old
// path runs the same words; both are compared: must be 0); 3 on.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <unordered_map>
#include <vector>

#include "common/common_types.h"

#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace Tegra::FrontRuns {

[[nodiscard]] inline int Mode() {
    static const int mode = [] {
        const char* value = std::getenv("HEADCHI_FRONT_TRACE");
        const int parsed = value != nullptr ? std::atoi(value) : 0;
        return parsed >= 0 && parsed <= 3 ? parsed : 0;
    }();
    return mode;
}

// Presence of the opt-in with a wrong value or mode disables trace dispatch for that boot.
enum class PilotSetting { Off, Invalid, Check };

[[nodiscard]] inline PilotSetting ParsePilot(const char* trace, const char* pilot) noexcept {
    if (pilot == nullptr) {
        return PilotSetting::Off;
    }
    return trace != nullptr && trace[0] == '2' && trace[1] == '\0' &&
                   pilot[0] == '1' && pilot[1] == '\0'
               ? PilotSetting::Check
               : PilotSetting::Invalid;
}

[[nodiscard]] inline PilotSetting Pilot() {
    static const auto setting =
        ParsePilot(std::getenv("HEADCHI_FRONT_TRACE"), std::getenv("HEADCHI_FRONT_PILOT110"));
    return setting;
}

inline constexpr u32 PilotWordLimit = 64;
inline constexpr u64 PilotCheckLimit = 2048; // per handler per Maxwell front lifetime

/// DmaPusher's SubmissionMode values (dma_pusher.h), and a header word's fields.
inline constexpr u32 ModeIncreasing = 1;
inline constexpr u32 ModeNonIncreasing = 3;
inline constexpr u32 ModeInline = 4;
inline constexpr u32 ModeIncreaseOnce = 5;
[[nodiscard]] constexpr u32 HeaderMethod(u32 h) noexcept {
    return h & 0x1fff;
}
[[nodiscard]] constexpr u32 HeaderSubchannel(u32 h) noexcept {
    return (h >> 13) & 7;
}
[[nodiscard]] constexpr u32 HeaderCount(u32 h) noexcept {
    return (h >> 16) & 0x1fff;
}
[[nodiscard]] constexpr u32 HeaderMode(u32 h) noexcept {
    return h >> 29;
}

inline constexpr u32 MacroStart = 0xe00;
inline constexpr u32 MaxRunHeaders = 512;
inline constexpr u32 MaxRunWords = 8192;
inline constexpr size_t MaxPrograms = 16384;
/// A shape is compiled the second time it is seen (half of the 2,060 shapes are rare).
inline constexpr u32 CompileAfter = 2;
/// Minimum work (list words + macro calls) for a chunk run (no draw macro) to compile.
inline constexpr u32 MinChunkWork = 4;
/// The stream goes out in pieces past this many words (the ring takes entries of any size up to
/// its 1M words; a piece is still one Call entry).
inline constexpr size_t FlushWords = 4096;

/// Why a run went the old way. Counted per run start (and per bail inside a run).
enum class Reason : u8 {
    None,
    // Recognition (the run's headers)
    OtherSubchannel, ///< a header for another engine before the draw
    Puller,          ///< a puller method (semaphores, ...) before the draw
    OldMode,         ///< a header in the old submission modes 0 or 2
    TooLong,         ///< over MaxRunHeaders headers or MaxRunWords words
    CrossesEntry,    ///< the run continues in the next GP entry (too short for a chunk run)
    SlotUnknown,     ///< a macro slot whose handler lookup is not current
    // Compilation (the shape)
    ListMethod,        ///< a list word to an unsupported executable/special method
    ListNonIncreasing, ///< a non-increasing list run to an unsupported method
    ListIncreaseOnce,  ///< an increase-once list run to an unsupported method
    MacroNoHandler,    ///< a macro without an OoT handler (the JIT runs it)
    MacroMemory,       ///< reserved (0xe2c/0xe2a are now compiled)
    MacroShape,        ///< a macro call header the compiler does not take (e.g. Inline with !is_last)
    NotYet,            ///< seen fewer than CompileAfter times
    HashClash,         ///< same hash, other headers
    Bad,               ///< a check found this shape differing (check mode)
    // Preconditions (the front's state at the run's start)
    Switches,          ///< a switch generation moved, or a per-call switch that changes the lanes
    LaneExp22,         ///< EDEN_NX2_EXP22 != 0
    LaneExp2,          ///< EDEN_NX2_EXP2 != 0
    LaneNoSkipSame,    ///< EDEN_NX2_SKIP_SAME or EDEN_NX2_SPLIT_SKIP off
    LaneShadowControl, ///< shadow_ram_control not Track / TrackWithFilter
    LaneNoRingPairs,   ///< EDEN_NX2_RING_PAIRS off
    LaneNoMacroSink,   ///< EDEN_NX2_MACRO_SINK off
    LaneCbMerge,       ///< FRITCHII_CB_MERGE not 0 or 3 (1 = dry, 2 = verify)
    LaneCbBlock,       ///< FRITCHII_CB_WORDS_BLOCK not 0 or 1 (2 = verify)
    Tools,             ///< profile, split verify, delay tests, split count, fast-draw count, memory stage
    Busy,              ///< pending macro words / flush, stale list draw, ops active, e2c state
    // Inside a run (before the step's first effect)
    GridMarker,        ///< the list guard's data RAM marker
    Tick,              ///< a 1-in-1024 switch refresh or report tick of the old path
    Declined,          ///< the handler declined the call (the JIT runs it)
    Escape,            ///< check mode: a write that needs the old path (live: sent the old way)
    CheckE2cOrder,     ///< prior work can still affect the DMA read
    CheckE2cSnapshot,  ///< cannot prove a clean, ordinary DMA snapshot hit
    CheckE2cReport,    ///< a cached report makes the old path flush the query cache
    Count,
};

[[nodiscard]] constexpr const char* ReasonName(Reason r) noexcept {
    constexpr const char* names[]{
        "none",
        "other subchannel",
        "puller method",
        "old mode",
        "too long",
        "crosses entry",
        "slot unknown",
        "list method",
        "list non-increasing",
        "list increase-once",
        "macro without handler",
        "macro e2c/e2a",
        "macro header shape",
        "not compiled yet",
        "hash clash",
        "differed in a check",
        "switches",
        "lane exp22",
        "lane exp2",
        "lane skip_same off",
        "lane shadow_ram_control",
        "lane ring_pairs off",
        "lane macro_sink off",
        "lane cb_merge",
        "lane cb_words_block",
        "tools",
        "busy",
        "grid marker",
        "tick",
        "declined",
        "escape",
        "check e2c order",
        "check e2c snapshot",
        "check e2c cached report",
    };
    static_assert(std::size(names) == static_cast<size_t>(Reason::Count));
    const auto index = static_cast<size_t>(r);
    return index < std::size(names) ? names[index] : "?";
}

enum class PilotReject : u8 {
    None, Source, History26, History25, E2c, NonDraw, Width, DrawHandler, DrawPacket,
    DrawArguments, Prefix, Busy, Grid, Tick, OpenBlock, Budget, Count,
};

struct PilotStats {
    struct Draw {
        u64 eligible{};
        u64 attempted{};
        u64 simulated{};
        u64 compared{};
        u64 same{};
    };

    u64 id{};
    u64 starts{};
    u64 warm{};
    u64 warm_draw{};
    u64 ordinary_draw_headers{};
    u64 e2c{};
    u64 simulated_e2c{};
    u64 simulation_stopped{};
    u64 simulation_dirty{};
    u64 simulation_stream{};
    u64 ordinary_abandoned{};
    u64 ordinary_failed{};
    std::array<Draw, 2> draws{}; // E04, E52
    std::array<u64, static_cast<size_t>(PilotReject::Count)> rejects{};
    std::array<u64, static_cast<size_t>(Reason::Count)> unavailable{};
    size_t check_draw{};
    u64 check_native{};
    u64 check_macros{};
    u32 check_generation{};
    u64 check_code_generation{};
    u64 check_descriptor{};
    size_t check_offset{};
    int check_channel{};
    u8 check_mode{};
    std::vector<u64> finish; // flattened FinishMacro for this front, with its exact payload

    void Reject(PilotReject reason) {
        ++rejects[static_cast<size_t>(reason)];
    }
};

enum class StepKind : u8 {
    State,   ///< count words to state registers method.. (Increasing), or 1 (Inline)
    Cb,      ///< count words to constant buffer data registers method.. (Increasing), or 1 (Inline)
    CbMulti, ///< a non-increasing run of count words to constant buffer data (one Multi entry)
    Exec,    ///< count words to safe executable methods method.. (Increasing), or 1 (Inline)
    Multi,   ///< a non-increasing run of count words to a safe non-CB method (one Multi entry)
    Macro,   ///< a macro call with count words (Inline: 1 immediate word in the header)
};

struct Step {
    StepKind kind{};
    u8 mode{};    ///< submission mode of the header
    u8 id{};      ///< macro: OotMacros::Id
    u8 draw{};    ///< macro: a draw macro (the run ends with it)
    u16 method{}; ///< the first word's method
    u16 count{};  ///< data words (Inline: 1, the header's immediate)
    u16 slot{};   ///< macro: slot
    u8 last{};    ///< the step's last word is its header's last word (DmaPusher's is_last_call)
    u8 pad{};
    u32 header{}; ///< offset of the step's header word from the run's first word
    u32 data{};   ///< offset of its first data word (Inline: of the header)
};

struct Program {
    std::vector<u32> headers; ///< the shape: every header word, for the exact match
    std::vector<Step> steps;
    std::vector<u16> slots;   ///< macro slots the run calls (validated at each run's start)
    std::vector<u8> ids;      ///< their handlers as compiled
    u32 words{};              ///< headers and data words of the run
    u32 list_words{};         ///< list data words (state, constant buffer, exec, multi)
    u32 macro_calls{};
    u32 seen{};
    Reason reason{Reason::NotYet}; ///< Reason::None: compiled
    u16 reason_method{};
    bool ends_with_draw{};    ///< true: ended on a draw macro; false: ended at chunk boundary
    bool bad{};               ///< a check found a difference: never run live again
    u64 runs{};
    u64 checked{};
};

struct Stats {
    u64 starts{};         ///< run starts looked at
    u64 runs{};           ///< draw runs executed compiled (mode 3) / that would be (mode 1/2)
    u64 chunk_runs{};     ///< chunk runs (no draw macro) compiled / that would be
    u64 draws_old{};      ///< draw macro calls the old path made
    u64 list_words{};     ///< list data words in compiled runs
    u64 macro_calls{};
    u64 old_list_words{}; ///< data words of runs recognised but not compiled (mode 1 and 3)
    u64 pairs{};          ///< Pairs words sent (mode 3)
    u64 dropped{};        ///< list and macro writes dropped as unchanged inside compiled runs
    u64 entries{};        ///< Call entries sent
    u64 escapes{};        ///< writes sent the old way inside a compiled run
    u64 clears{};         ///< cache clears
    std::array<u64, static_cast<size_t>(Reason::Count)> reasons{};
    // Check mode
    u64 checked{};
    u64 differ{};
    u64 e2c_checked{};
    u64 e2c_differ{};
    u64 abandoned{};
    u64 sampled_out{};
    std::chrono::steady_clock::time_point report{};
    u64 ticks{};
};

enum class NoteKind : u8 {
    MethodOnly, ///< NoteMethodWrite only (e.g. wait_for_idle, sync_info, Multi on memory_write_mask)
    CbWord,     ///< constant buffer single word (NoteMethodWrite, NoteWrite, RangeLastWrite)
    CbMulti,    ///< constant buffer multi upload (NoteMethodWrite, RangeLastWrite, NoteWrite)
    Report,     ///< report_semaphore.query (NoteMethodWrite, NoteWrite, RangeLastWrite, Release, MemoryWrite)
};

/// One note FrontWriteNotes (or FrontCallMultiMethod) makes after a word/entry.
struct Note {
    NoteKind kind{NoteKind::MethodOnly};
    u32 method{};
    u32 value{};    ///< single word value, or query word for Report
    u32 payload{};  ///< Report: report_semaphore.payload captured at write time
    u32 amount{};   ///< CbMulti: word count
    const u32* data{};
    u64 cb_write{}; ///< CbWord/CbMulti: CB write address; Report: ReportAddress(fs.regs)
    u64 begin{};
    u64 end{};
};

struct State {
    explicit State(size_t num_regs) {
        check_regs.resize(num_regs);
        check_shadow.resize(num_regs);
        compiled_regs.resize(num_regs);
        compiled_shadow.resize(num_regs);
        stream.reserve(FlushWords + 1024);
        notes.reserve(256);
    }
    std::unordered_map<u64, std::unique_ptr<Program>> cache;
    Stats stats{};
    std::unique_ptr<PilotStats> pilot;
    u64 differ_total{};
    u32 rejected_method{};                 ///< the last list method a shape was refused for (log)
    std::array<u64, 8> rejected_methods{}; ///< method | count << 16, most seen (log)
    // The stream being built: the ring words of the entries the old path would have sent.
    std::vector<u64> stream;
    std::vector<Note> notes;
    size_t pairs_head{~size_t{0}};
    u32 pairs_count{};
    size_t cb_head{~size_t{0}};
    u32 cb_count{};
    u8 effect{1};         ///< SplitWriteTracker::Effect::None
    int cb_block{};       ///< FRITCHII_CB_WORDS_BLOCK for the run (0 or 1)
    int cb_merge{};       ///< FRITCHII_CB_MERGE for the run (0 or 3)
    u32 folded_instances{}; ///< EDEN_NX2_FOLD_INSTANCES: pending folded instances in stream
    u32 macro_method{};   ///< the macro call running (an escaped 0x157/0x158 write's FrontDmaRead)
    /// A write of the running macro call went the old way (it may change the lanes): the call's
    /// later writes go that way too, and the run continues on the old path after the call.
    bool escaped{};
    u64 pairs_written{};
    u64 pair_blocks{};
    u64 macro_sunk{};
    // Check mode
    bool check_open{};
    bool check_e2c{};        ///< the candidate simulated an E2C read
    u64 check_tick{};
    u64 check_position{};
    Program* check_program{};
    std::vector<u32> check_regs;     ///< the state before the run
    std::vector<u32> check_shadow;
    std::vector<u32> compiled_regs;  ///< the compiled run's final state
    std::vector<u32> compiled_shadow;
    std::array<u32, 0xc00> dram{};   ///< the compiled run's data RAM (check: a copy)
    std::array<u32, 0xc00> check_dram{};
    struct Small {
        bool draw_pending;
        bool sink_pending;
        bool instance_loop;
        bool other_index_draw;
        u32 executing_macro;
        bool operator==(const Small&) const = default;
    };
    Small check_small{};
    Small compiled_small{};
    std::vector<u64> mine;   ///< flattened compiled stream
    std::vector<u64> theirs; ///< flattened ring words of the old path
    std::vector<u64> ring;
    u32 logged{};
};

/// Hash of a run's header words.
[[nodiscard]] inline u64 HashStep(u64 hash, u32 header) noexcept {
    hash ^= header;
    hash *= 0x100000001b3ULL;
    hash ^= hash >> 29;
    return hash;
}

} // namespace Tegra::FrontRuns
