// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_FRONT_TRACE (boot, read once, default 0): the front's trace compiler (m9 part 2b).
//
// A "run" is what the front decodes between two draws: the command-list headers after a draw
// macro call, up to and with the next draw macro call (0xea0, 0xe52, 0xe04 by their OoT handler).
// Its shape is the sequence of its header words (method, subchannel, count, mode), never the
// data words. A shape seen twice is compiled once into steps with every decision that depends on
// the shape made then: which registers a list word writes and whether they are plain state, which
// OoT handler a macro call runs, where every argument word is. Running a compiled run:
//   - list state words: compared 8 at a time (AVX2) with the front's registers and shadow words,
//     both stored at once, a Pairs word for each one that changed (FrontWrite's same-value test);
//   - macro calls: the OoT handler (macro_hle_oot.h) with a context whose emit makes FrontWrite's
//     decision for the method's kind (Maxwell3D::FrontState::op_kinds) inline;
//   - everything the old path would have sent goes, as the very ring words it would have written
//     (Pairs blocks, Method words, CbWords blocks, Multi, the FinishMacro calls), into one buffer,
//     sent as ONE Call entry whose thunk runs them through GpuSplit::Execute in order. The engine
//     side is Execute itself: nothing new runs there.
// Anything else (an unknown or odd shape, a puller method, another subchannel, a macro without
// handler, 0xe2c / 0xe2a, a tool, a switch that changes FrontWrite's lanes, a pending call) runs
// the old path; every reason is counted.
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
    CrossesEntry,    ///< the run continues in the next GP entry
    SlotUnknown,     ///< a macro slot whose handler lookup is not current
    // Compilation (the shape)
    ListMethod,      ///< a list word to an executable method other than constant buffer data
    ListNonIncreasing, ///< a non-increasing list run other than constant buffer data
    ListIncreaseOnce,  ///< an increase-once list run (not a macro call)
    MacroNoHandler,  ///< a macro without an OoT handler (the JIT runs it)
    MacroMemory,     ///< 0xe2c (MME DMA read) or 0xe2a (render_enable.mode)
    MacroShape,      ///< a macro call header the compiler does not take (no words, odd mode)
    NotYet,          ///< seen fewer than CompileAfter times
    HashClash,       ///< same hash, other headers
    Bad,             ///< a check found this shape differing (check mode)
    // Preconditions (the front's state at the run's start)
    Switches,        ///< a switch generation moved, or a per-call switch that changes the lanes
    Lanes,           ///< ring pairs / macro sink off, CB merge on, instance folding, CbWords verify
    Tools,           ///< profile, split verify, delay tests, split count, fast-draw count, memory stage
    Busy,            ///< a macro call's words pending, a list draw's stale registers, ops active
    // Inside a run (before the step's first effect)
    GridMarker,      ///< the list guard's data RAM marker
    Tick,            ///< a 1-in-1024 switch refresh or report tick of the old path
    Declined,        ///< the handler declined the call (the JIT runs it)
    Escape,          ///< check mode: a write that needs the old FrontWrite (live: sent the old way)
    Count,
};

[[nodiscard]] constexpr const char* ReasonName(Reason r) noexcept {
    constexpr const char* names[]{
        "none",          "other subchannel", "puller method", "old mode",      "too long",
        "crosses entry", "slot unknown",     "list method",   "list non-increasing",
        "list increase-once", "macro without handler", "macro e2c/e2a", "macro header shape",
        "not compiled yet", "hash clash",  "differed in a check", "switches",      "lanes",         "tools",
        "busy",          "grid marker",      "tick",          "declined",      "escape",
    };
    const auto index = static_cast<size_t>(r);
    return index < std::size(names) ? names[index] : "?";
}

enum class StepKind : u8 {
    State,   ///< count words to state registers method.. (Increasing), or 1 (Inline)
    Cb,      ///< count words to constant buffer data registers method.. (Increasing), or 1 (Inline)
    CbMulti, ///< a non-increasing run of count words to constant buffer data (one Multi entry)
    Macro,   ///< a macro call with count words
};

struct Step {
    StepKind kind{};
    u8 mode{};   ///< submission mode of the header
    u8 id{};     ///< macro: OotMacros::Id
    u8 draw{};   ///< macro: a draw macro (the run ends with it)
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
    u32 list_words{};         ///< list data words (state and constant buffer)
    u32 macro_calls{};
    u32 seen{};
    Reason reason{Reason::NotYet}; ///< Reason::None: compiled
    u16 reason_method{};
    bool bad{};               ///< a check found a difference: never run live again
    u64 runs{};
    u64 checked{};
};

struct Stats {
    u64 starts{};       ///< run starts looked at
    u64 runs{};         ///< runs executed compiled (mode 3) / that would be (mode 1)
    u64 draws_old{};    ///< draw macro calls the old path made
    u64 list_words{};   ///< list data words in compiled runs
    u64 macro_calls{};
    u64 old_list_words{}; ///< data words of runs recognised but not compiled (mode 1 and 3)
    u64 pairs{};        ///< Pairs words sent (mode 3)
    u64 dropped{};      ///< list and macro writes dropped as unchanged inside compiled runs
    u64 entries{};      ///< Call entries sent
    u64 escapes{};      ///< writes sent the old way inside a compiled run
    u64 clears{};       ///< cache clears
    std::array<u64, static_cast<size_t>(Reason::Count)> reasons{};
    // Check mode
    u64 checked{};
    u64 differ{};
    u64 abandoned{};
    u64 sampled_out{};
    std::chrono::steady_clock::time_point report{};
    u64 ticks{};
};

/// One note FrontWriteNotes (or FrontCallMultiMethod) makes after a constant buffer word's entry.
struct Note {
    u32 method;
    u32 value;
    u32 amount;       ///< 0: one word (`value`); else a Multi of `amount` words at `data`
    const u32* data;
    u64 cb_write;
    u64 begin;
    u64 end;
    bool method_only{}; ///< only the entry's NoteMethodWrite (a draw method that writes memory)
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
    u64 differ_total{};
    u32 rejected_method{};          ///< the last list method a shape was refused for (log)
    std::array<u64, 8> rejected_methods{}; ///< method | count << 16, most seen (log)
    // The stream being built: the ring words of the entries the old path would have sent.
    std::vector<u64> stream;
    std::vector<Note> notes;
    size_t pairs_head{~size_t{0}};
    u32 pairs_count{};
    size_t cb_head{~size_t{0}};
    u32 cb_count{};
    u8 effect{1};  ///< SplitWriteTracker::Effect::None
    int cb_block{}; ///< FRITCHII_CB_WORDS_BLOCK for the run (0 or 1)
    u32 macro_method{}; ///< the macro call running (an escaped 0x157/0x158 write's FrontDmaRead)
    /// A write of the running macro call went the old way (it may change the lanes): the call's
    /// later writes go that way too, and the run continues on the old path after the call.
    bool escaped{};
    u64 pairs_written{};
    u64 pair_blocks{};
    u64 macro_sunk{};
    // Check mode
    bool check_open{};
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
