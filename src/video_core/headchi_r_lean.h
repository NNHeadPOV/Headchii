// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <utility>

#include "common/common_types.h"
#include "common/logging.h"

namespace VideoCommon::HeadchiR {

/// Boot switch HEADCHI_R_DRY (default 0 = off):
///   1 = dry counter on GPURender measuring draw-to-draw repetition, frame-to-frame view
///       repetition, and stream-order consecutive run-length histogram (pipeline + RT + layout).
[[nodiscard]] inline bool DryOn() noexcept {
    static const bool on = [] {
        const char* const v = std::getenv("HEADCHI_R_DRY");
        const bool enabled = v != nullptr && v[0] != '\0' && v[0] != '0';
        if (enabled) {
            LOG_INFO(Render_Vulkan, "HEADCHI_R_DRY=1: dry repetition counter enabled on GPURender");
        }
        return enabled;
    }();
    return on;
}

/// Boot switch HEADCHI_R_LEAN_CMD (default 0 = off):
///   0 = exact stock Fritchii v6.5 path
///   1 = compact PlayVertices + coalesced BindIndex+BindVertices + trivial-dtor CommandChunk +
///       skip dead g_view ApplySpans + collapse 3 seq_cst fences/packet to 1
///   2 = check mode: compares packed fields / g_view invariants (must-be-0 line)
[[nodiscard]] inline int LeanCmdMode() noexcept {
    static const int mode = [] {
        const char* const v = std::getenv("HEADCHI_R_LEAN_CMD");
        if (v == nullptr || v[0] == '\0') {
            return 0;
        }
        const int parsed = std::atoi(v);
        if (parsed != 0) {
            LOG_INFO(Render_Vulkan, "HEADCHI_R_LEAN_CMD={}: {}", parsed,
                     parsed == 2 ? "check mode (must-be-0 line)"
                                 : "compact vertices, trivial dtors, g_view skip & 1-fence on");
        }
        return parsed;
    }();
    return mode;
}

[[nodiscard]] inline bool LeanCmdOn() noexcept {
    return LeanCmdMode() != 0;
}

[[nodiscard]] inline bool LeanCmdCheck() noexcept {
    return LeanCmdMode() == 2;
}

inline void Add(std::atomic<u64>& counter, u64 delta = 1) noexcept {
    counter.store(counter.load(std::memory_order_relaxed) + delta, std::memory_order_relaxed);
}

inline void AddAtomic(std::atomic<u64>& counter, u64 delta = 1) noexcept {
    counter.fetch_add(delta, std::memory_order_relaxed);
}

struct LeanCmdStats {
    std::atomic<u64> vtx_compact_cmds{};
    std::atomic<u64> geom_coalesced_cmds{};
    std::atomic<u64> chunk_trivial_dtors{};
    std::atomic<u64> gview_skips{};

    std::atomic<u64> vtx_compact_checked{};
    std::atomic<u64> vtx_compact_mismatches{};
    std::atomic<u64> gview_checked{};
    std::atomic<u64> gview_mismatches{};

    u64 prev_vtx_compact_cmds{};
    u64 prev_geom_coalesced_cmds{};
    u64 prev_chunk_trivial_dtors{};
    u64 prev_gview_skips{};

    u64 prev_vtx_compact_checked{};
    u64 prev_vtx_compact_mismatches{};
    u64 prev_gview_checked{};
    u64 prev_gview_mismatches{};

    std::chrono::steady_clock::time_point window_start{};
};

inline LeanCmdStats& CmdStats() noexcept {
    static LeanCmdStats stats;
    return stats;
}

inline void MaybeLogLeanCmd() {
    if (!LeanCmdOn()) {
        return;
    }
    auto& s = CmdStats();
    const auto now = std::chrono::steady_clock::now();
    if (s.window_start == std::chrono::steady_clock::time_point{}) {
        s.window_start = now;
        return;
    }
    const double seconds = std::chrono::duration<double>(now - s.window_start).count();
    if (seconds < 10.0) {
        return;
    }
    s.window_start = now;

    const auto take = [](const std::atomic<u64>& cur, u64& prev) -> std::pair<u64, u64> {
        const u64 total = cur.load(std::memory_order_relaxed);
        const u64 delta = total - prev;
        prev = total;
        return {delta, total};
    };

    const auto [vc_cmd, vc_cmd_t] = take(s.vtx_compact_cmds, s.prev_vtx_compact_cmds);
    const auto [gc_cmd, gc_cmd_t] = take(s.geom_coalesced_cmds, s.prev_geom_coalesced_cmds);
    const auto [td_sk, td_sk_t] = take(s.chunk_trivial_dtors, s.prev_chunk_trivial_dtors);
    const auto [gv_sk, gv_sk_t] = take(s.gview_skips, s.prev_gview_skips);
    (void)vc_cmd_t;
    (void)gc_cmd_t;
    (void)td_sk_t;
    (void)gv_sk_t;

    LOG_INFO(Render_Vulkan,
             "Headchii lean render cmd (HEADCHI_R_LEAN_CMD={}) {:.1f} s: vtx_compact {:.0f}/s, "
             "geom_coalesced {:.0f}/s, trivial_dtors {:.0f}/s, gview_skips {:.0f}/s",
             LeanCmdMode(), seconds, static_cast<double>(vc_cmd) / seconds,
             static_cast<double>(gc_cmd) / seconds, static_cast<double>(td_sk) / seconds,
             static_cast<double>(gv_sk) / seconds);

    const auto [vx_chk, vx_chk_t] = take(s.vtx_compact_checked, s.prev_vtx_compact_checked);
    const auto [vx_mis, vx_mis_t] = take(s.vtx_compact_mismatches, s.prev_vtx_compact_mismatches);
    const auto [gv_chk, gv_chk_t] = take(s.gview_checked, s.prev_gview_checked);
    const auto [gv_mis, gv_mis_t] = take(s.gview_mismatches, s.prev_gview_mismatches);
    (void)vx_chk;
    (void)gv_chk;

    LOG_INFO(Render_Vulkan,
             "Headchii lean render cmd checks (HEADCHI_R_LEAN_CMD={}, must be 0; window / session): "
             "vtx_compact {} / {} (checked {}), gview {} / {} (checked {})",
             LeanCmdMode(), vx_mis, vx_mis_t, vx_chk_t, gv_mis, gv_mis_t, gv_chk_t);
}

/// Boot switch HEADCHI_R_LEAN_STATE (default 0 = off):
///   0 = exact stock Fritchii v6.5 path
///   1 = clean render target fast skip + 4x64 dirty-bit dynamic state fast skip + merged &
///       value-deduplicated EDS1/EDS2 dynamic state fused into Draw + EXP83 vertex-input skip
///   2 = check mode: runs old and new paths and compares post-state & values (must-be-0 line)
[[nodiscard]] inline int LeanStateMode() noexcept {
    static const int mode = [] {
        const char* const v = std::getenv("HEADCHI_R_LEAN_STATE");
        if (v == nullptr || v[0] == '\0') {
            return 0;
        }
        const int parsed = std::atoi(v);
        if (parsed != 0) {
            LOG_INFO(Render_Vulkan, "HEADCHI_R_LEAN_STATE={}: {}", parsed,
                     parsed == 2 ? "check mode (old vs new compare, must-be-0 line)"
                                 : "clean-RT skip & merged/fused dynamic state on");
        }
        return parsed;
    }();
    return mode;
}

[[nodiscard]] inline bool LeanStateOn() noexcept {
    return LeanStateMode() != 0;
}

[[nodiscard]] inline bool LeanStateCheck() noexcept {
    return LeanStateMode() == 2;
}

struct LeanStateStats {
    std::atomic<u64> rt_fast_skips{};
    std::atomic<u64> dyn_clean_skips{};
    std::atomic<u64> dyn_merged_cmds{};
    std::atomic<u64> dyn_subcmds_saved{};
    std::atomic<u64> dyn_val_deduped{};
    std::atomic<u64> dyn_fused_with_draw{};

    std::atomic<u64> rt_fast_checked{};
    std::atomic<u64> rt_fast_mismatches{};
    std::atomic<u64> dyn_state_checked{};
    std::atomic<u64> dyn_state_mismatches{};

    u64 prev_rt_fast_skips{};
    u64 prev_dyn_clean_skips{};
    u64 prev_dyn_merged_cmds{};
    u64 prev_dyn_subcmds_saved{};
    u64 prev_dyn_val_deduped{};
    u64 prev_dyn_fused_with_draw{};

    u64 prev_rt_fast_checked{};
    u64 prev_rt_fast_mismatches{};
    u64 prev_dyn_state_checked{};
    u64 prev_dyn_state_mismatches{};

    std::chrono::steady_clock::time_point window_start{};
};

inline LeanStateStats& StateStats() noexcept {
    static LeanStateStats stats;
    return stats;
}

inline void MaybeLogLeanState() {
    if (!LeanStateOn()) {
        return;
    }
    auto& s = StateStats();
    const auto now = std::chrono::steady_clock::now();
    if (s.window_start == std::chrono::steady_clock::time_point{}) {
        s.window_start = now;
        return;
    }
    const double seconds = std::chrono::duration<double>(now - s.window_start).count();
    if (seconds < 10.0) {
        return;
    }
    s.window_start = now;

    const auto take = [](const std::atomic<u64>& cur, u64& prev) -> std::pair<u64, u64> {
        const u64 total = cur.load(std::memory_order_relaxed);
        const u64 delta = total - prev;
        prev = total;
        return {delta, total};
    };

    const auto [rt_sk, rt_sk_t] = take(s.rt_fast_skips, s.prev_rt_fast_skips);
    const auto [dc_sk, dc_sk_t] = take(s.dyn_clean_skips, s.prev_dyn_clean_skips);
    const auto [dm_cmd, dm_cmd_t] = take(s.dyn_merged_cmds, s.prev_dyn_merged_cmds);
    const auto [ds_sav, ds_sav_t] = take(s.dyn_subcmds_saved, s.prev_dyn_subcmds_saved);
    const auto [dv_ded, dv_ded_t] = take(s.dyn_val_deduped, s.prev_dyn_val_deduped);
    const auto [df_drw, df_drw_t] = take(s.dyn_fused_with_draw, s.prev_dyn_fused_with_draw);
    (void)rt_sk_t;
    (void)dc_sk_t;
    (void)dm_cmd_t;
    (void)ds_sav_t;
    (void)dv_ded_t;
    (void)df_drw_t;

    LOG_INFO(Render_Vulkan,
             "Headchii lean render state (HEADCHI_R_LEAN_STATE={}) {:.1f} s: rt_skips {:.0f}/s, "
             "dyn_clean {:.0f}/s, dyn_merged {:.0f}/s (saved {:.0f}/s cmds, {:.0f}/s val-dedup, "
             "{:.0f}/s draw-fused)",
             LeanStateMode(), seconds, static_cast<double>(rt_sk) / seconds,
             static_cast<double>(dc_sk) / seconds, static_cast<double>(dm_cmd) / seconds,
             static_cast<double>(ds_sav) / seconds, static_cast<double>(dv_ded) / seconds,
             static_cast<double>(df_drw) / seconds);

    const auto [rt_chk, rt_chk_t] = take(s.rt_fast_checked, s.prev_rt_fast_checked);
    const auto [rt_mis, rt_mis_t] = take(s.rt_fast_mismatches, s.prev_rt_fast_mismatches);
    const auto [dy_chk, dy_chk_t] = take(s.dyn_state_checked, s.prev_dyn_state_checked);
    const auto [dy_mis, dy_mis_t] = take(s.dyn_state_mismatches, s.prev_dyn_state_mismatches);
    (void)rt_chk;
    (void)dy_chk;

    LOG_INFO(Render_Vulkan,
             "Headchii lean render state checks (HEADCHI_R_LEAN_STATE={}, must be 0; window / session): "
             "rt_fast {} / {} (checked {}), dyn_state {} / {} (checked {})",
             LeanStateMode(), rt_mis, rt_mis_t, rt_chk_t, dy_mis, dy_mis_t, dy_chk_t);
}

/// Boot switch HEADCHI_R_LEAN_VIEWS (default 0 = off):
///   0 = exact stock Fritchii v6.5 path
///   1 = 1024-slot 2-way memoised graphics view-set cache in TextureCache::FillImageViews
///       keyed on (channel, tic_pool, tic_limit, native_tiling, handles[]) + epochs + live 32B TIC
///   2 = check mode: runs full FillImageViews on every memo hit and compares every ImageViewId
///       (must-be-0 line)
[[nodiscard]] inline int LeanViewsMode() noexcept {
    static const int mode = [] {
        const char* const v = std::getenv("HEADCHI_R_LEAN_VIEWS");
        if (v == nullptr || v[0] == '\0') {
            return 0;
        }
        const int parsed = std::atoi(v);
        if (parsed != 0) {
            LOG_INFO(Render_Vulkan, "HEADCHI_R_LEAN_VIEWS={}: {}", parsed,
                     parsed == 2 ? "check mode (old vs new compare, must-be-0 line)"
                                 : "memoised FillImageViews view-set cache on");
        }
        return parsed;
    }();
    return mode;
}

[[nodiscard]] inline bool LeanViewsOn() noexcept {
    return LeanViewsMode() != 0;
}

[[nodiscard]] inline bool LeanViewsCheck() noexcept {
    return LeanViewsMode() == 2;
}

/// Boot switch HEADCHI_VIEWS_ACROSS_FRAMES (default 0 = off):
///   0 = TickFrame still raises bindings_epoch, and a lean hit touches every sampled image
///       on every draw while the render clock is live
///   1 = keep the lean view-set cache across frames while the render-target skip is off;
///       on a hit, touch each sampled image once per host frame and once per render frame
///   2 = check: full lookup as today, compare with what the cache would have answered
[[nodiscard]] inline int ViewsAcrossFramesMode() noexcept {
    static const int mode = [] {
        const char* const v = std::getenv("HEADCHI_VIEWS_ACROSS_FRAMES");
        if (v == nullptr || v[0] == '\0') {
            return 0;
        }
        const int parsed = std::atoi(v);
        if (parsed != 0) {
            LOG_INFO(Render_Vulkan, "HEADCHI_VIEWS_ACROSS_FRAMES={}: {}", parsed,
                     parsed == 2 ? "check mode (full lookup, must-be-0 line)"
                                 : "lean view-set cache kept across frames");
        }
        return parsed;
    }();
    return mode;
}

[[nodiscard]] inline bool ViewsAcrossFramesOn() noexcept {
    return ViewsAcrossFramesMode() != 0;
}

[[nodiscard]] inline bool ViewsAcrossFramesCheck() noexcept {
    return ViewsAcrossFramesMode() == 2;
}

/// Mode 0 always raises the epoch. Modes 1 and 2 raise it only while the render-target skip
/// that needed the once-a-frame bump is on.
[[nodiscard]] inline bool ViewsAcrossFramesBumpBindingsEpoch(int mode,
                                                             bool render_target_skip_on) noexcept {
    return mode == 0 || render_target_skip_on;
}

/// Mode 0: touch every draw while the render clock is live (today's lean hit).
/// Mode 1: touch when the host frame or the render frame has moved since this set was touched.
/// Mode 2: the full lookup prepares the views; the cache answer is not applied.
[[nodiscard]] inline bool ViewsAcrossFramesTouchOnHit(int mode, bool render_clock_live,
                                                      u64 stamped_render, u64 stamped_host,
                                                      u64 render_frame, u64 host_frame) noexcept {
    if (mode == 2) {
        return false;
    }
    if (mode == 0) {
        return render_clock_live;
    }
    return stamped_render != render_frame || stamped_host != host_frame;
}

struct LeanViewsStats {
    std::atomic<u64> view_set_lookups{};
    std::atomic<u64> view_set_hits{};
    std::atomic<u64> view_set_misses{};
    std::atomic<u64> view_set_ineligible{};

    std::atomic<u64> view_set_checked{};
    std::atomic<u64> view_set_mismatches{};

    u64 prev_view_set_lookups{};
    u64 prev_view_set_hits{};
    u64 prev_view_set_ineligible{};

    u64 prev_view_set_checked{};
    u64 prev_view_set_mismatches{};

    std::chrono::steady_clock::time_point window_start{};
};

inline LeanViewsStats& ViewsStats() noexcept {
    static LeanViewsStats stats;
    return stats;
}

inline void MaybeLogLeanViews() {
    if (!LeanViewsOn()) {
        return;
    }
    auto& s = ViewsStats();
    const auto now = std::chrono::steady_clock::now();
    if (s.window_start == std::chrono::steady_clock::time_point{}) {
        s.window_start = now;
        return;
    }
    const double seconds = std::chrono::duration<double>(now - s.window_start).count();
    if (seconds < 10.0) {
        return;
    }
    s.window_start = now;

    const auto take = [](const std::atomic<u64>& cur, u64& prev) -> std::pair<u64, u64> {
        const u64 total = cur.load(std::memory_order_relaxed);
        const u64 delta = total - prev;
        prev = total;
        return {delta, total};
    };

    const auto [vs_look, vs_look_t] = take(s.view_set_lookups, s.prev_view_set_lookups);
    const auto [vs_hit, vs_hit_t] = take(s.view_set_hits, s.prev_view_set_hits);
    const auto [vs_inel, vs_inel_t] = take(s.view_set_ineligible, s.prev_view_set_ineligible);
    (void)vs_look_t;
    (void)vs_hit_t;
    (void)vs_inel_t;

    const double hit_pct =
        vs_look != 0 ? 100.0 * static_cast<double>(vs_hit) / static_cast<double>(vs_look) : 0.0;
    LOG_INFO(Render_Vulkan,
             "Headchii lean render views (HEADCHI_R_LEAN_VIEWS={}) {:.1f} s: view_sets {:.0f}/{:.0f}/s "
             "({:.1f}%, inel {:.0f}/s)",
             LeanViewsMode(), seconds, static_cast<double>(vs_hit) / seconds,
             static_cast<double>(vs_look) / seconds, hit_pct,
             static_cast<double>(vs_inel) / seconds);

    const auto [vs_chk, vs_chk_t] = take(s.view_set_checked, s.prev_view_set_checked);
    const auto [vs_mis, vs_mis_t] = take(s.view_set_mismatches, s.prev_view_set_mismatches);
    (void)vs_chk;

    LOG_INFO(Render_Vulkan,
             "Headchii lean render views checks (HEADCHI_R_LEAN_VIEWS={}, must be 0; window / session): "
             "view_set {} / {} (checked {})",
             LeanViewsMode(), vs_mis, vs_mis_t, vs_chk_t);
}

} // namespace VideoCommon::HeadchiR
