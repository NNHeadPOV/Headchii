// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// HEADCHI_FRONT_CALL: a 3D macro call without its set-up on the front.
//
// The front runs some 35,000 macro calls a frame in Ocarina of Time. Two costs come with each call
// whatever the macro does:
//   words  The pusher takes an IncreaseOnce call in three turns of its loop (header, first word,
//          the rest) and copies its words into the parameter vector. The words already lie side by
//          side in the submitted list, so the call goes over whole and they are read there.
//   body   FrontRunMacroFeaturesT tests for each call the tools and experiments that could be on.
//          With all of them off none of those tests can change anything; the front finds that out
//          when a switch moves, and the call goes straight to its handler (RunShort).
// The handlers, the order of their writes and FrontWrite itself are the same.
//
// 0 (default): the old path. 1: both of the above.
// 2: the old path runs and is used. What it does is recorded; then RunShort, the same code 1 runs,
//    works on a copy of the state from before the call (Trial) and the two are compared:
//      - whether the call was taken or declined;
//      - every write handed to FrontWrite, in order. FrontWrite is one function for both paths, so
//        the same writes from the same state send the back the same entries;
//      - the front's registers, their shadow copies and the macros' data RAM after the call;
//      - the end of the call: the deferred FinishMacro when a draw is pending.
//    The trial sends nothing, reads no guest memory and changes nothing the front uses. Calls it
//    cannot follow are counted as not checked, by reason. The words path is compared too: the
//    call the front runs (method and all words) and the pusher's state and place after it.
//    Not covered by 2: what only 1 does, the live front of RunShort (maxwell_3d.cpp, LiveCall)
//    and reading the words where they are.
// The words part needs FRITCHII_FRONT_CALL_LEAN=1 and FRITCHII_FRONT_LIST_LANE bit 1 (else the
// call is copied or taken the old way), the body part FRITCHII_FRONT_CALL_LEAN=1 and bit 2.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"

namespace Headchii::FrontCall {

inline constexpr int Off = 0;
inline constexpr int On = 1;
inline constexpr int Check = 2;

/// The first macro method (each macro has two: its call, and its further parameters).
inline constexpr u32 FirstMacroMethod = 0xe00;

/// Exactly "1" and "2" are settings, anything else is off.
[[nodiscard]] constexpr int ParseMode(std::string_view value) noexcept {
    return value == "1" ? On : value == "2" ? Check : Off;
}

namespace Detail {
/// Mode() + 1; 0 until the first use.
inline std::atomic<int> g_mode_word{0};
} // namespace Detail

/// Boot switch HEADCHI_FRONT_CALL.
[[nodiscard]] inline int Mode() noexcept {
    int word = Detail::g_mode_word.load(std::memory_order_relaxed);
    if (word == 0) [[unlikely]] {
        const char* const value = std::getenv("HEADCHI_FRONT_CALL");
        word = (value != nullptr ? ParseMode(value) : Off) + 1;
        Detail::g_mode_word.store(word, std::memory_order_relaxed);
    }
    return word - 1;
}

// ---- Counters ---------------------------------------------------------------------------------

/// Why a call that reached the choice did not take the short body.
enum class Old : u32 {
    E2c,       ///< 0xe2c: its memory read grows its words
    NoHandler, ///< no handler, or the slot's code or start moved: identified again
    Report,    ///< its turn to print one of the old body's lines
    Tool,      ///< a sequence recording is still open
    Declined,  ///< the handler declined it: the JIT runs it
    Count,
};

/// What a compared call differed in (a set of bits).
enum Difference : u32 {
    DiffAccept = 1,    ///< taken by one path, declined by the other
    DiffWrites = 2,    ///< the writes handed to FrontWrite, or how many the lane dropped
    DiffRegisters = 4, ///< the front's registers or their shadow copies
    DiffDataRam = 8,   ///< the macros' data RAM
    DiffEnd = 16,      ///< the end of the call: FinishMacro, or the call left open
    DiffSwitches = 32, ///< a test of the old body that would have mattered
    DifferenceKinds = 6,
};

/// Since the last line. The front thread only. A call and all that is counted about it fall
/// between the same two lines.
struct Stats {
    u64 calls{};      ///< every 3D macro call the front ran
    u64 short_body{}; ///< of them, through the short body (mode 1)
    std::array<u64, static_cast<size_t>(Old::Count)> old_body{}; ///< of them, by reason
    u64 borrowed{};   ///< mode 1: calls handed over whole, their words read in the list
    u64 appended{};   ///< mode 1: calls handed over whole whose words were copied at once
    u64 copied{};     ///< mode 1: of the borrowed ones, copied later (0xe2c, the JIT)
    // Mode 2, the body.
    u64 body_seen{};     ///< calls mode 1 would have given to the short body
    u64 body_compared{}; ///< of them, run on the copy and compared
    u64 body_memory{};   ///< of them, not checked: the call read guest memory
    u64 body_unknown{};  ///< of them, not checked: a register waits for its value from the back
    std::array<u64, DifferenceKinds> body_differ{};
    // Mode 2, the words.
    u64 words_seen{};     ///< calls mode 1 would have handed over whole
    u64 words_compared{}; ///< of them, compared
    u64 words_differ{};   ///< the call the front ran: its method or words, or it ran none
    u64 state_differ{};   ///< the pusher's state or place after it
};
inline Stats g_stats;
/// Every difference since boot.
inline u64 g_differences{};

/// The line for `s`. A category without a comparison says NOT CHECKED, never 0.
[[nodiscard]] inline std::string Line(int mode, double seconds, const Stats& s, u64 since_boot) {
    const auto old = [&s](Old reason) { return s.old_body[static_cast<size_t>(reason)]; };
    u64 named = 0;
    for (const u64 count : s.old_body) {
        named += count;
    }
    // Calls that never reached the choice: the list guard, the plain body, a switch or tool.
    const u64 taken = mode == Check ? s.body_seen : s.short_body;
    const u64 other = s.calls - std::min(s.calls, taken + named);
    std::string text = fmt::format(
        "Front calls (HEADCHI_FRONT_CALL={}), last {:.0f} s: {} macro calls, {} {} the short "
        "body, {} through the old one (0xe2c {}, no handler {}, report turn {}, tool {}, declined "
        "{}, guard, plain body or a switch {})",
        mode, seconds, s.calls, taken, mode == Check ? "fit for" : "through", named + other,
        old(Old::E2c), old(Old::NoHandler), old(Old::Report), old(Old::Tool), old(Old::Declined),
        other);
    if (mode != Check) {
        text += fmt::format("; handed over whole: {} read in the list ({} copied later), {} "
                            "copied at once; differences: NOT CHECKED (only with 2)",
                            s.borrowed, s.copied, s.appended);
        return text;
    }
    text += fmt::format("; bodies: {} compared, {} not checked (guest memory read {}, register "
                        "unknown {}), differences ",
                        s.body_compared, s.body_seen - std::min(s.body_seen, s.body_compared),
                        s.body_memory, s.body_unknown);
    if (s.body_compared == 0) {
        text += "NOT CHECKED";
    } else {
        text += fmt::format("(must be 0): taken {}, writes {}, registers {}, data RAM {}, end {}, "
                            "switches {}",
                            s.body_differ[0], s.body_differ[1], s.body_differ[2], s.body_differ[3],
                            s.body_differ[4], s.body_differ[5]);
    }
    text += fmt::format("; whole calls: {} compared, {} not checked, differences ",
                        s.words_compared, s.words_seen - std::min(s.words_seen, s.words_compared));
    if (s.words_compared == 0) {
        text += "NOT CHECKED";
    } else {
        text += fmt::format("(must be 0): call {}, pusher {}", s.words_differ, s.state_differ);
    }
    text += fmt::format("; since boot {}", since_boot);
    return text;
}

// ---- Words: the pusher ------------------------------------------------------------------------

/// Whether `method` starts a macro call.
[[nodiscard]] constexpr bool IsCall(u32 method) noexcept {
    return method >= FirstMacroMethod && (method & 1) == 0;
}

/// Whether an IncreaseOnce header's call has all of its `count` words in the `left` after it.
[[nodiscard]] constexpr bool IsWhole(u32 method, u32 count, std::size_t left) noexcept {
    return IsCall(method) && count != 0 && count <= left;
}

/// The pusher's state once its loop has taken a whole IncreaseOnce call, `state` being as its
/// header left it (SetState) and `header_word` the header's place in the entry. The last turn
/// starts at the second word, or at the first of a one-word call.
template <typename State>
constexpr void FinishWhole(State& state, u64 header_word, u32 count) noexcept {
    state.dma_word_offset = (header_word + (count > 1 ? 2 : 1)) * sizeof(u32);
    ++state.method;
    state.method_count = 0;
    state.non_incrementing = true;
    state.is_last_call = true;
}

/// Mode 1: the pusher hands the next call over whole. Taken by the front when it counts the call.
inline bool g_whole{};
/// Mode 1: the running call's words were handed over whole and are read in the list.
inline bool g_borrowed{};

/// Mode 2: the call the front should run next, from the header to the end of its words.
struct Expected {
    bool open{};      ///< the pusher is inside the call
    bool known{};     ///< what the front held before it is known (else: not checked)
    bool ran{};       ///< the front ran a call since
    bool same{};      ///< and it was this one
    u32 method{};     ///< the method the front runs: an unfinished call's, or the header's
    std::vector<u32> words; ///< an unfinished call's words, then the call's

    /// At the header. Then Maxwell3D::FrontLaneReady says what the front holds (Holds), if it can.
    constexpr void Open(u32 header_method) {
        open = true;
        known = ran = same = false;
        method = header_method;
        words.clear();
    }
    /// The front's unfinished call: `executing` 0 for none.
    constexpr void Holds(u32 executing, std::span<const u32> held) {
        known = true;
        if (executing != 0) {
            method = executing;
        }
        words.assign(held.begin(), held.end());
    }
    constexpr void Add(std::span<const u32> call) {
        words.insert(words.end(), call.begin(), call.end());
    }
    /// The front runs a call. A second one before the pusher is done is a difference.
    constexpr void Runs(u32 executing, std::span<const u32> call) {
        same = !ran && executing == method && std::ranges::equal(call, words);
        ran = true;
    }
    /// The pusher is past the call; `state_same`: and stands where 1 would have left it.
    constexpr void Close(Stats& stats, u64& since_boot, bool state_same) {
        ++stats.words_seen;
        if (known) {
            ++stats.words_compared;
            stats.words_differ += ran && same ? 0 : 1;
            stats.state_differ += state_same ? 0 : 1;
            since_boot += (ran && same ? 0 : 1) + (state_same ? 0 : 1);
        }
        open = false;
    }
};
inline Expected g_expected;

// ---- Body -------------------------------------------------------------------------------------

/// Whether the per-call switches leave a call of a macro with a handler (0xe2c aside) nothing to
/// do but run the handler, with its unchanged register writes dropped where they start.
template <typename Switches>
[[nodiscard]] constexpr bool ShortBody(const Switches& sw) noexcept {
    return sw.exp53 == 0 && sw.oot_mode == 1 && sw.fold_instance == 0 && sw.draw_packet == 0 &&
           sw.same_dry == 0 && sw.seq_dry == 0 && sw.front_ops == 0 && sw.dead_stores == 0 &&
           sw.traced == 0 && (sw.list_lane & 2) != 0 && (sw.list_lane & 4) == 0;
}

/// The handlers' context (macro_hle_oot.h) of the short body: OotFrontContext with its lane, less
/// the tools. `Front`: LiveCall in maxwell_3d.cpp, or Trial.
template <typename Front>
struct ShortContext {
    std::span<const u32> parameters;
    std::span<const u32> regs;
    u32* dram;
    Front& front;
    const char* error{};
    u32 dropped{};

    [[nodiscard]] constexpr u32 Count() const {
        return static_cast<u32>(parameters.size());
    }
    [[nodiscard]] constexpr u32 Param(u32 index) const {
        return parameters[index];
    }
    [[nodiscard]] constexpr u32* Dram() {
        return dram;
    }
    [[nodiscard]] constexpr u32 Read(u32 method) const {
        return method < regs.size() ? regs[method] : 0U;
    }
    [[nodiscard]] constexpr bool OcclusionHle() const {
        return false;
    }
    constexpr void FoldFirstInstance() {}
    constexpr void Emit(u32 method, u32 value) {
        if (front.Drops(method, value)) {
            ++dropped;
            return;
        }
        if (!front.Write(method, value)) [[unlikely]] {
            Fail("method past the macro range");
        }
    }
    constexpr void EmitRepeated(const std::array<u32, 2>* writes, u32 count, u32 times) {
        for (u32 time = 0; time < times; ++time) {
            for (u32 i = 0; i < count; ++i) {
                Emit(writes[i][0], writes[i][1]);
            }
        }
    }
    constexpr void Fail(const char* text) {
        if (error == nullptr) {
            error = text;
        }
    }
};

/// The short body, the same code for mode 1 (live) and mode 2 (on a copy). False: the handler
/// declined the call before any effect (macro_hle_oot.h), the caller gives it to the old body.
/// `Front`:
///   std::span<const u32> Regs(); u32* Dram();
///   bool Drops(u32 method, u32 value)  whether a write changes nothing (Maxwell3D's lane)
///   bool Write(u32 method, u32 value)  sends one; false past the registers
///   void Done(const char* error, u32 dropped)  the call is over: its words and counts
///   bool TakeDrawPending()             whether the end has to issue a deferred draw
///   void Finish()                      issues it
template <typename Front, typename Id>
[[nodiscard]] constexpr bool RunShort(Front& front, Id id, std::span<const u32> words) {
    ShortContext<Front> context{words, front.Regs(), front.Dram(), front};
    if (!Run(id, context)) [[unlikely]] { // Tegra::OotMacros::Run, found by its id
        return false;
    }
    front.Done(context.error, context.dropped);
    if (front.TakeDrawPending()) {
        front.Finish();
    }
    return true;
}

// ---- Body: the check --------------------------------------------------------------------------

/// Registers a FrontWrite may change besides the one written.
inline constexpr size_t SideRegisters = 3;

/// Mode 2: what the old body did with the running call.
struct Record {
    /// One write it handed to FrontWrite, and what FrontWrite made of the front's state.
    struct Write {
        u32 method;
        u32 value;
        bool known;        ///< a register (else past the registers: nothing happened)
        bool draw_pending; ///< after it
        u32 block;         ///< the lane's, after it
        u32 reg;
        u32 shadow;
        std::array<u32, SideRegisters> side;
    };
    std::vector<Write> writes;
    bool handler{};      ///< it gave the call to the handler
    bool ran{};          ///< which took it
    bool reads_memory{}; ///< a write started a read of guest memory
    u32 dropped{};       ///< writes its lane dropped
    u64 position{};      ///< the ring after its last write: beyond it only the end's entry

    constexpr void Begin(u64 ring_position) {
        writes.clear();
        handler = ran = reads_memory = false;
        dropped = 0;
        position = ring_position;
    }
};

/// Mode 2: RunShort's front on a copy of the state from before the call. What FrontWrite does to
/// the registers is taken from the record, for a write that is the recorded one; from the first
/// that is not, nothing is taken any more (the call differs already).
template <size_t Registers, size_t DataRam>
struct Trial {
    std::array<u32, Registers> regs;
    std::array<u32, Registers> shadow;
    std::array<u32, DataRam> dram;
    std::array<u32, DataRam> dram_before;
    std::vector<u32> words;
    std::span<const u8> lane_methods; ///< Maxwell3D::front_lane_methods
    std::array<u32, SideRegisters> side_methods{};
    const Record* record{};
    u32 block{};
    bool draw_pending{};
    // What the short body did.
    size_t next{};
    bool writes_differ{};
    u32 dropped{};
    bool done{};
    bool finished{};

    constexpr void Begin(std::span<const u32, Registers> front_regs,
               std::span<const u32, Registers> front_shadow, std::span<const u32, DataRam> front_dram,
               std::span<const u32> call_words, u32 lane_block, bool pending) {
        std::ranges::copy(front_regs, regs.begin());
        std::ranges::copy(front_shadow, shadow.begin());
        std::ranges::copy(front_dram, dram.begin());
        words.assign(call_words.begin(), call_words.end());
        block = lane_block;
        draw_pending = pending;
        next = 0;
        writes_differ = done = finished = false;
        dropped = 0;
    }

    [[nodiscard]] constexpr std::span<const u32> Regs() const {
        return regs;
    }
    [[nodiscard]] constexpr u32* Dram() {
        return dram.data();
    }
    /// Maxwell3D::FrontLaneDrops on the copy.
    [[nodiscard]] constexpr bool Drops(u32 method, u32 value) const {
        return block == 0 && method < Registers && lane_methods[method] != 0 &&
               shadow[method] == value && regs[method] == value;
    }
    constexpr bool Write(u32 method, u32 value) {
        if (writes_differ || next == record->writes.size() ||
            record->writes[next].method != method || record->writes[next].value != value) {
            writes_differ = true;
            return method < Registers;
        }
        const Record::Write& write = record->writes[next++];
        if (!write.known) {
            return false;
        }
        for (size_t i = 0; i < SideRegisters; ++i) {
            regs[side_methods[i]] = write.side[i];
        }
        regs[method] = write.reg;
        shadow[method] = write.shadow;
        block = write.block;
        draw_pending = write.draw_pending;
        return true;
    }
    constexpr void Done(const char*, u32 lane_dropped) {
        done = true;
        dropped = lane_dropped;
    }
    [[nodiscard]] constexpr bool TakeDrawPending() {
        return std::exchange(draw_pending, false);
    }
    constexpr void Finish() {
        finished = true;
    }

    /// Runs the short body on the copy and compares it with the old body, which left the front
    /// with these registers and data RAM and, if `old_finished`, sent the end's entry.
    /// `Front`: Trial, or a test's that does something wrong.
    template <typename Front, typename Id>
    [[nodiscard]] static constexpr u32 Compare(Front& trial, Id id, std::span<const u32, Registers> old_regs,
                                     std::span<const u32, Registers> old_shadow,
                                     std::span<const u32, DataRam> old_dram, bool old_finished) {
        const Record& record = *trial.record;
        if (!record.ran) {
            // The JIT ran the call since: only that the short body declines it without a trace.
            trial.dram_before = trial.dram;
        }
        const bool ran = RunShort(trial, id, trial.words);
        u32 difference = ran == record.ran ? 0U : u32{DiffAccept};
        if (trial.writes_differ || trial.next != record.writes.size() ||
            trial.dropped != record.dropped) {
            difference |= DiffWrites;
        }
        if (!record.ran) {
            difference |= trial.dram == trial.dram_before ? 0U : u32{DiffDataRam};
            difference |= trial.done || trial.finished ? u32{DiffEnd} : 0U;
            return difference;
        }
        if (!std::ranges::equal(trial.regs, old_regs) ||
            !std::ranges::equal(trial.shadow, old_shadow)) {
            difference |= DiffRegisters;
        }
        if (!std::ranges::equal(trial.dram, old_dram)) {
            difference |= DiffDataRam;
        }
        if (!trial.done || trial.draw_pending || trial.finished != old_finished) {
            difference |= DiffEnd;
        }
        return difference;
    }
};

inline void CountDifferences(Stats& stats, u32 difference) {
    for (size_t kind = 0; kind < DifferenceKinds; ++kind) {
        const u64 one = (difference >> kind) & 1;
        stats.body_differ[kind] += one;
        g_differences += one;
    }
}

} // namespace Headchii::FrontCall
