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

} // namespace VideoCommon::HeadchiR
