// SPDX-FileCopyrightText: Copyright 2026 Fritchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iterator>
#include <string>

#include "common/common_types.h"
#include "common/logging.h"
#include "common/settings_enums.h"
#include "video_core/nx2_debug_control.h"

/// FRITCHII_OCCL_FLAG (the graphics setting "Occlusion speed-up" when no switch sets it; live
/// between its values, but the device keeps the buffer device address feature only when it is
/// not 0 at boot). Occlusion test draws that can show
/// "samples passed" without a host query: a draw that counts samples, writes no colour and
/// whose pixel program can change nothing (FRITCHII_OCCL_LEAN's Lean class) is drawn with a flag
/// pipeline, the same key with a host pixel program that, with early fragment tests, stores
/// 4096 into the 64-bit slot of the open host query (vulkan_occl_flag.frag).
/// 0 off. 2 verify: the host queries stay and decide everything; at each report the fencing
/// thread compares "the query counted samples" with "a flag was stored" for the reports whose
/// counted draws were all flag draws. The disagreements must be 0. One line every 10 s.
/// On (the other values, see Value): a query window whose counted draws are all flag draws runs
/// no host query; its slots are flag slots, whose values the result copies (GPU) and reads
/// (fencing thread) take from the flag area. A window with other counted draws splits into flag and query slots (summed).
namespace VideoCommon::OcclFlag {

/// The values. 3 the core: flag variants for colour-off Lean draws ("Standard" in the graphics
/// settings, the default). 9 everything: the core, colour flag variants, the pre-pass for
/// discarding colour-off draws and the colour pre-pass ("Full"). 1 the core too: 6.2's test
/// builds had 1 for the core, so a 1 left in a switch file never turns the rest on. 2 verify:
/// every flag store of 9, the host queries still decide (and are compared); any game. The A/B
/// values (the picture stays exact): 5 as 3 with the discard pre-pass, 8 as 9 without the colour
/// pre-pass. Other values are off. (The contributed package numbered everything 1; here it is 9.)
enum Value : int {
    Off = 0,
    /// The core; also what Mode() returns for every value that turns flags on (the "=1" and
    /// "mode 1" of the comments elsewhere).
    On = 1,
    Verify = 2,
    OnColourOff = 3,
    OnPrepassOnly = 5,
    OnNoColourPrepass = 8,
    Full = 9,
};

[[nodiscard]] inline int RawMode() noexcept {
    return VideoCore::Nx2Debug::SwitchValue(VideoCore::Nx2Debug::g_occl_flag,
                                            "FRITCHII_OCCL_FLAG");
}

[[nodiscard]] inline int Mode() noexcept {
    const int value = RawMode();
    return value == Verify                                                     ? Verify
           : (value == On || value == OnColourOff || value == OnPrepassOnly ||
              value == OnNoColourPrepass || value == Full)
               ? On
               : Off;
}

/// Counted colour-off draws whose program discards may take the flag pre-pass (9, 2, 5, 8).
[[nodiscard]] inline bool PrepassAllowed() noexcept {
    const int value = RawMode();
    return value == Full || value == Verify || value == OnPrepassOnly ||
           value == OnNoColourPrepass;
}

/// Colour-writing counted draws may take the colour flag variant (9, 2, 8).
[[nodiscard]] inline bool ColourAllowed() noexcept {
    const int value = RawMode();
    return value == Full || value == Verify || value == OnNoColourPrepass;
}

/// Colour Lean draws the colour variant cannot take (subgroup or quad operations) may take the
/// colour pre-pass: the host flag program first with colour and depth writes off (9, 2).
[[nodiscard]] inline bool ColourPrepassAllowed() noexcept {
    const int value = RawMode();
    return value == Full || value == Verify;
}

/// The graphics setting "Occlusion speed-up" (Settings::values.occlusion_speedup) as a value:
/// Off 0, Standard 3 (the core), Full 9.
[[nodiscard]] inline int FromSetting(Settings::OcclusionSpeedup setting) noexcept {
    switch (setting) {
    case Settings::OcclusionSpeedup::Off:
        return Off;
    case Settings::OcclusionSpeedup::Full:
        return Full;
    default:
        return OnColourOff;
    }
}

/// Set during a session whose flags acted in OoT on AMD's proprietary driver with 64-bit shader
/// integers (the rasterizer, at a flag draw): what Full needs to add anything. The frontend's
/// one-time offer of Full reads it after the game (fritchii/occlusion_offer.cpp).
inline std::atomic<bool> g_full_could_help{};

/// At device creation (every game boot): the session's value, FRITCHII_OCCL_FLAG when the
/// environment or nx2_switches.txt sets it (tests), else `setting_value` (FromSetting). The debug
/// server can still change it live. True when it is not 0: the device then keeps the buffer
/// device address feature for the flag area (only at boot).
inline bool ReadAtBoot(int setting_value) {
    const char* const env = std::getenv("FRITCHII_OCCL_FLAG");
    const bool from_switch = env != nullptr && env[0] != '\0';
    const int value = from_switch ? std::atoi(env) : setting_value;
    VideoCore::Nx2Debug::g_occl_flag.store(value, std::memory_order_relaxed);
    VideoCore::Nx2Debug::BumpSwitchGeneration();
    g_full_could_help.store(false, std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "Occlusion flags: FRITCHII_OCCL_FLAG={} ({})", value,
             from_switch ? "set by a switch" : "the Occlusion speed-up setting");
    return value != Off;
}

/// Census (with the flag lines): why a counted draw has no flag pipeline. Set by
/// PipelineCache::OcclFlagPipeline on the recording thread, read by the draw that follows.
enum class Census : u8 {
    Unknown,      ///< not decided for this draw (counted as blocking)
    Flag,         ///< drawn with a flag pipeline
    NotReady,     ///< Lean, its flag pipeline not built yet (becomes a flag draw)
    ColourLean,   ///< colour on, Lean pixel program, no colour variant (=3, or no int64)
    ColourQuad,   ///< colour on, Lean, but quad shuffles or FSWZADD (not taken: early tests)
    ColourSubgroup, ///< colour on, Lean, but subgroup votes, masks, shuffles or helper reads
    ColourA2C,    ///< colour on, Lean, alpha to coverage in the key
    ColourDiscards,
    ColourDiscardsNoWrites, ///< discards, otherwise Lean, no depth or stencil writes this draw
    ColourKeyState,
    ColourDepthOrMask,
    ColourStores,
    ColourOther,  ///< colour on: no pixel program, mesh, or other
    RegsRefused,  ///< alpha test or alpha to coverage in the registers
    OffDiscards,  ///< colour off, the pixel program discards
    OffDiscardsNoWrites, ///< as above, otherwise Lean, no depth or stencil writes this draw
    OffKeyState,  ///< colour off, alpha test or dual source in the key
    OffDepthOrMask,
    OffStores,
    OffOther,     ///< colour off: mesh or other
    Failed,
    Count,
};
inline constexpr const char* CensusNames[] = {
    "unknown", "flag", "not ready", "colour Lean", "colour Lean quad", "colour Lean subgroup",
    "colour Lean A2C", "colour discards", "colour discards no writes", "colour key state",
    "colour depth/mask", "colour stores", "colour other", "alpha test/coverage", "off discards",
    "off discards no writes", "off key state", "off depth/mask", "off stores", "off other",
    "failed"};
static_assert(std::size(CensusNames) == static_cast<size_t>(Census::Count));
inline thread_local Census t_census{};
/// Set by PipelineCache::OcclFlagPipeline when the host flag variant it returns is for a colour
/// pre-pass (read and cleared by the draw that follows).
inline constexpr const char* ColourPrepassReasonNames[] = {
    "taken", "host failed", "pipeline not built", "no dynamic depth writes", "mesh",
    "transform feedback (key)", "alpha to coverage (key)", "stores in a stage",
    "rasterizer discard", "transform feedback", "depth bounds", "stencil writes", "EQUAL",
    "NOTEQUAL with depth writes", "host not ready", "descriptors differ"};
inline thread_local bool t_colour_prepass{};
/// Set by PipelineCache::OcclFlagPipeline when the discard variant it returns is drawn in place
/// of the draw (a colour draw that discards and writes no depth or stencil): no pre-pass.
inline thread_local bool t_discard_direct{};
/// Set by PipelineCache::OcclFlagPipeline when the discard pre-pass it returns is for a draw that
/// writes colour (the pre-pass draws with colour writes off).
inline thread_local bool t_colour_discard_prepass{};
/// The census class of that draw (restored when the draw cannot take the pre-pass).
inline thread_local Census t_colour_prepass_class{};

/// A draw of this census class keeps its window's host query even with flag stores added to
/// colour-writing Lean pixel programs.
[[nodiscard]] inline bool Blocks(Census c) noexcept {
    return c != Census::Flag && c != Census::NotReady && c != Census::ColourLean &&
           c != Census::ColourQuad && c != Census::ColourSubgroup && c != Census::ColourA2C;
}

struct Stats {
    std::atomic<u64> census[static_cast<size_t>(Census::Count)]{};
    std::atomic<u64> colour_lean_pipelines{}; ///< distinct pipelines of colour Lean draws
    /// Colour Lean draws refused for subgroup operations, by operation (a draw can count twice).
    std::atomic<u64> sg_vote{}, sg_mask{}, sg_shuffle{}, sg_invocation_id{}, sg_helper{};
    /// Colour pre-pass candidates (subgroup or quad colour Lean draws) by the first check that
    /// refused them (index: see ColourPrepassReasonNames).
    std::atomic<u64> cpp_reason[16]{};
    /// Colour-off counted draws in "off other", by pipeline class (OcclLean::PipelineClass) and,
    /// for mesh pipelines, by pixel class + 16.
    std::atomic<u64> off_other_class[32]{};
    std::atomic<u64> qslot_injectable{}; ///< query slots whose draws were all flag or colour Lean
    std::atomic<u64> qslot_blocked{};    ///< query slots with a blocking draw
    std::atomic<u64> qslot_empty{};      ///< query slots with no counted draw marked
    std::atomic<u64> flag_draws{};     ///< counted draws drawn with a flag pipeline
    std::atomic<u64> other_counted{};  ///< counted draws drawn without one
    std::atomic<u64> not_lean{};       ///< colour off and counting, but not the Lean class
    std::atomic<u64> refused_regs{};   ///< colour on, alpha test or alpha to coverage
    std::atomic<u64> not_ready{};      ///< the flag pipeline is not made or built yet
    std::atomic<u64> made{};           ///< flag pipelines made
    std::atomic<u64> colour_made{};    ///< colour flag pipelines made (guest pixel program)
    std::atomic<u64> colour_flag_draws{}; ///< counted colour-writing draws with a flag pipeline
    std::atomic<u64> prepass_draws{};  ///< counted discarding draws drawn with the pre-pass
    std::atomic<u64> colour_prepass_draws{}; ///< counted colour draws drawn with the colour pre-pass
    std::atomic<u64> discard_direct_draws{}; ///< counted colour discarding draws drawn with the discard variant
    std::atomic<u64> prepass_made{};   ///< pre-pass pipelines made
    std::atomic<u64> prepass_fallback{}; ///< pre-pass refused at the draw (indirect, delta, dump)
    std::atomic<u64> prepass_paused{}; ///< pre-passes drawn between two host queries
    std::atomic<u64> prepass_lost{};   ///< real draws the parent could not configure (must be 0)
    std::atomic<u64> prepass_skipped{}; ///< mode 1, a host query already open: real draw only
    std::atomic<u64> prepass_refused{}; ///< pre-pass variants whose descriptors differ
    std::atomic<u64> failed{};         ///< flag pipelines that failed to translate
    std::atomic<u64> no_slot{};        ///< flag draws with no open query (stored to the sink)
    std::atomic<u64> compared{};       ///< reports whose counted draws were all flag draws
    std::atomic<u64> agree{};
    std::atomic<u64> q0_f1{};          ///< the query counted 0, a flag was stored (must be 0)
    std::atomic<u64> q1_f0{};          ///< the query counted samples, no flag (must be 0)
    std::atomic<u64> mixed{};          ///< reports with flag and other counted draws
    std::atomic<u64> no_flag{};        ///< reports with no flag draw
    std::atomic<u64> reused{};         ///< reports whose banks were reserved again before the compare
    std::atomic<u64> flag_slots{};     ///< slots opened as flag slots (no host query; mode 1)
    std::atomic<u64> query_slots{};    ///< slots opened with a host query
    std::atomic<u64> disagree_total{}; ///< since boot (q0_f1 + q1_f0)
    /// prepass_refused in the window (prepass_refused itself counts since boot)
    std::atomic<u64> prepass_refused_window{};
    /// FRITCHII_OCCL_FLAG_ASYNC: variants (and FRITCHII_OCCL_LEAN siblings) queued for the
    /// occlusion translation threads, attached once translated, translated again (a stale
    /// texture descriptor or a guarded read that gave up), discarded unused (the parent gone, or
    /// no longer waiting for it), not queued this frame (the per-frame budget or a full queue),
    /// and the most in flight at once.
    std::atomic<u64> async_queued{};
    std::atomic<u64> async_adopted{};
    std::atomic<u64> async_retried{};
    std::atomic<u64> async_discarded{};
    std::atomic<u64> async_deferred{};
    std::atomic<u64> async_in_flight_max{};
    /// FRITCHII_OCCL_FLAG_PERSIST: variants (and lean siblings) queued from their records in the
    /// occlusion file (vulkan-frizti-occl), attached once built, and pre-pass variants refused at
    /// once because the file remembers their descriptors differing (no snapshot, no translation).
    std::atomic<u64> persist_queued{};
    std::atomic<u64> persist_adopted{};
    /// Prebuilt ones not used: their record did not read back or build, or the variant no
    /// longer fits this session's parent (left to the draws).
    std::atomic<u64> persist_unused{};
    std::atomic<u64> persist_memo_refusals{};
    /// Recording: variants (and lean siblings) made from a draw's state and offered for a
    /// record; recorded (of them, under the variant's own descriptor shape: it does not fit this
    /// session's parent); skipped: not recording (no file taken over yet, or a later load began),
    /// no environments, recorded already (parent key and kind), a program with a trap guard (as
    /// the disk cache), a lean sibling that does not fit its parent.
    std::atomic<u64> persist_offered{};
    std::atomic<u64> persist_recorded{};
    std::atomic<u64> persist_recorded_own{};
    std::atomic<u64> persist_skip_off{};
    std::atomic<u64> persist_skip_envs{};
    std::atomic<u64> persist_skip_dup{};
    std::atomic<u64> persist_skip_trap{};
    std::atomic<u64> persist_skip_unfit{};
    /// FRITCHII_PREP_OCCL_VARIANTS: variants started from the kept SPIR-V the preparation made
    /// for their parent (no snapshot, no translation), and kept ones that did not fit it.
    std::atomic<u64> prepared_started{};
    std::atomic<u64> prepared_unfit{};
    /// Prepared variants attached to their parent, by how the parent was built (the fast path,
    /// the disk cache's prebuild, any other: bound by PipelineCache::LookUpKeptParent).
    std::atomic<u64> prepared_attached_fast{};
    std::atomic<u64> prepared_attached_disk{};
    std::atomic<u64> prepared_attached_other{};
    std::atomic<s64> window_start{};
};
inline Stats g_stats;

inline void Add(std::atomic<u64>& counter, u64 amount = 1) noexcept {
    counter.fetch_add(amount, std::memory_order_relaxed);
}

inline void MaybeLog() {
    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    s64 start = g_stats.window_start.load(std::memory_order_relaxed);
    if (start == 0) {
        g_stats.window_start.compare_exchange_strong(start, now, std::memory_order_relaxed);
        return;
    }
    if (now - start < 10'000'000'000LL ||
        !g_stats.window_start.compare_exchange_strong(start, now, std::memory_order_relaxed)) {
        return;
    }
    const double s = static_cast<double>(now - start) / 1e9;
    const auto take = [s](std::atomic<u64>& c) {
        return static_cast<double>(c.exchange(0, std::memory_order_relaxed)) / s;
    };
    auto& g = g_stats;
    // Raw counts of the window (the rates below are these over its length).
    const auto take_raw = [](std::atomic<u64>& c) { return c.exchange(0, std::memory_order_relaxed); };
    const u64 made_raw = take_raw(g.made), colour_made_raw = take_raw(g.colour_made),
              prepass_made_raw = take_raw(g.prepass_made),
              prepass_refused_raw = take_raw(g.prepass_refused_window),
              async_queued = take_raw(g.async_queued), async_adopted = take_raw(g.async_adopted),
              async_retried = take_raw(g.async_retried),
              async_discarded = take_raw(g.async_discarded),
              async_deferred = take_raw(g.async_deferred),
              async_in_flight_max = take_raw(g.async_in_flight_max),
              persist_queued = take_raw(g.persist_queued),
              persist_adopted = take_raw(g.persist_adopted),
              persist_unused = take_raw(g.persist_unused),
              persist_memo_refusals = take_raw(g.persist_memo_refusals),
              persist_offered = take_raw(g.persist_offered),
              persist_recorded = take_raw(g.persist_recorded),
              persist_recorded_own = take_raw(g.persist_recorded_own),
              persist_skip_off = take_raw(g.persist_skip_off),
              persist_skip_envs = take_raw(g.persist_skip_envs),
              persist_skip_dup = take_raw(g.persist_skip_dup),
              persist_skip_trap = take_raw(g.persist_skip_trap),
              persist_skip_unfit = take_raw(g.persist_skip_unfit),
              prepared_started = take_raw(g.prepared_started),
              prepared_unfit = take_raw(g.prepared_unfit),
              prepared_fast = take_raw(g.prepared_attached_fast),
              prepared_disk = take_raw(g.prepared_attached_disk),
              prepared_other = take_raw(g.prepared_attached_other);
    const double made = static_cast<double>(made_raw) / s;
    const double flag_draws = take(g.flag_draws), other = take(g.other_counted),
                 not_lean = take(g.not_lean), refused = take(g.refused_regs),
                 not_ready = take(g.not_ready), failed = take(g.failed),
                 no_slot = take(g.no_slot), compared = take(g.compared), agree = take(g.agree),
                 q0_f1 = take(g.q0_f1), q1_f0 = take(g.q1_f0), mixed = take(g.mixed),
                 no_flag = take(g.no_flag), reused = take(g.reused),
                 flag_slots = take(g.flag_slots), query_slots = take(g.query_slots),
                 colour_flag_draws = take(g.colour_flag_draws),
                 colour_made = static_cast<double>(colour_made_raw) / s,
                 prepass_draws = take(g.prepass_draws),
                 prepass_made = static_cast<double>(prepass_made_raw) / s,
                 prepass_fallback = take(g.prepass_fallback),
                 prepass_paused = take(g.prepass_paused),
                 prepass_skipped = take(g.prepass_skipped),
                 colour_prepass_draws = take(g.colour_prepass_draws),
                 discard_direct_draws = take(g.discard_direct_draws);
    LOG_INFO(Render_Vulkan,
             "Occlusion flags (FRITCHII_OCCL_FLAG={}) per second: counted draws {:.0f} with a "
             "flag pipeline, {:.0f} without (not Lean {:.0f}, regs refused {:.0f}, not ready "
             "{:.0f}); flag pipelines made {:.0f}, failed {:.0f}; flag draws with no open query "
             "{:.0f}; reports compared {:.0f}: agree {:.0f}, query 0 flag 1 {:.0f}, query 1 flag 0 "
             "{:.0f} (must be 0; {} since boot); mixed {:.0f}, no flag {:.0f}, bank reused {:.0f}; "
             "slots opened: {:.0f} flag (no host query), {:.0f} with a host query; colour flag "
             "draws {:.0f}, colour flag pipelines made {:.0f}; pre-pass draws {:.0f} ({:.0f} "
             "between host queries, {:.0f} skipped: a host query open), made {:.0f}, refused at "
             "the draw {:.0f}, refused for their descriptors {} since boot, real draws lost {} "
             "(must be 0); colour pre-pass draws {:.0f}; colour discard variant draws {:.0f}; "
             "in the window: made {}, colour made {}, pre-pass made {}, pre-pass refused {}; "
             "async variants (FRITCHII_OCCL_FLAG_ASYNC): queued {}, adopted {}, stale/retried "
             "{}, discarded {}, not queued (budget or full) {}, in flight at most {}; on disk "
             "(FRITCHII_OCCL_FLAG_PERSIST): prebuilt queued {}, prebuilt adopted {}, prebuilt "
             "unused {}, memo refusals {}; recording: made {}, recorded {} ({} under their own "
             "shape), skipped: not recording {}, no environments {}, recorded already {}, trap "
             "guard {}, sibling not fitting {}; prepared (FRITCHII_PREP_OCCL_VARIANTS): started "
             "{}, not fitting {}, prepared variants attached {} (by parent path: fast {}, disk "
             "{}, other {})",
             RawMode(), flag_draws, other, not_lean, refused, not_ready, made, failed, no_slot,
             compared, agree, q0_f1, q1_f0, g.disagree_total.load(std::memory_order_relaxed),
             mixed, no_flag, reused, flag_slots, query_slots, colour_flag_draws, colour_made,
             prepass_draws, prepass_paused, prepass_skipped, prepass_made, prepass_fallback,
             g.prepass_refused.load(std::memory_order_relaxed),
             g.prepass_lost.load(std::memory_order_relaxed), colour_prepass_draws,
             discard_direct_draws, made_raw, colour_made_raw, prepass_made_raw,
             prepass_refused_raw, async_queued, async_adopted, async_retried, async_discarded,
             async_deferred, async_in_flight_max, persist_queued, persist_adopted,
             persist_unused, persist_memo_refusals, persist_offered, persist_recorded,
             persist_recorded_own, persist_skip_off, persist_skip_envs, persist_skip_dup,
             persist_skip_trap, persist_skip_unfit, prepared_started, prepared_unfit,
             prepared_fast + prepared_disk + prepared_other, prepared_fast, prepared_disk,
             prepared_other);
    std::string census;
    for (size_t i = 0; i < static_cast<size_t>(Census::Count); ++i) {
        census += fmt::format("{}{} {:.0f}", i == 0 ? "" : ", ", CensusNames[i], take(g.census[i]));
    }
    LOG_INFO(Render_Vulkan,
             "Occlusion flag census per second: counted draws by class: {}; colour Lean "
             "pipelines {} distinct in the window; colour Lean subgroup draws by operation: vote "
             "{:.0f}, mask {:.0f}, shuffle {:.0f}, invocation id {:.0f}, helper {:.0f}; colour "
"pre-pass candidates by outcome: {}; off other by class: {}; query "
             "slots closed: {:.0f} all flag or colour Lean, "
             "{:.0f} blocked, {:.0f} no draw marked",
             census, g.colour_lean_pipelines.exchange(0, std::memory_order_relaxed),
             take(g.sg_vote), take(g.sg_mask), take(g.sg_shuffle), take(g.sg_invocation_id),
             take(g.sg_helper),
             [&take] {
                 std::string reasons;
                 for (size_t i = 0; i < 16; ++i) {
                     const double v = take(g_stats.cpp_reason[i]);
                     if (v > 0) {
                         reasons += fmt::format("{}{} {:.0f}", reasons.empty() ? "" : ", ",
                                                ColourPrepassReasonNames[i], v);
                     }
                 }
                 return reasons.empty() ? std::string{"none"} : reasons;
             }(),
             [&take] {
                 std::string classes;
                 for (size_t i = 0; i < 32; ++i) {
                     const double v = take(g_stats.off_other_class[i]);
                     if (v > 0) {
                         classes += fmt::format("{}{}{} {:.0f}", classes.empty() ? "" : ", ",
                                                i >= 16 ? "mesh pixel " : "", i % 16, v);
                     }
                 }
                 return classes.empty() ? std::string{"none"} : classes;
             }(),
             take(g.qslot_injectable),
             take(g.qslot_blocked), take(g.qslot_empty));
}

} // namespace VideoCommon::OcclFlag
