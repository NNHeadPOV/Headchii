// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ports of Eden #4736 (commit 8aeb5cdd3d72) and #4759 (commit 664d48a1e587).
// Copyright 2026 Eden Emulator Project. GPL-3.0-or-later.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>

#include "common/logging.h"
#include "video_core/query_cache/types.h"

namespace VideoCommon::HeadchiQuery {

/// HEADCHI_QUERY_ORDER (default 0): Eden #4736, keep a synced payload fence from landing
/// before an older occlusion report. 1 = order those payloads, 2 = count only.
[[nodiscard]] inline int OrderMode() noexcept {
    static const int mode = [] {
        const char* const value = std::getenv("HEADCHI_QUERY_ORDER");
        if (value == nullptr || value[0] == '\0') {
            return 0;
        }
        const int parsed = std::atoi(value);
        return parsed < 0 ? 0 : parsed > 2 ? 2 : parsed;
    }();
    return mode;
}

/// HEADCHI_QUERY_FENCE (default 0): Eden #4759, fence counter reports a command list
/// leaves with no later fence. 1 = signal that fence, 2 = count only.
[[nodiscard]] inline int FenceMode() noexcept {
    static const int mode = [] {
        const char* const value = std::getenv("HEADCHI_QUERY_FENCE");
        if (value == nullptr || value[0] == '\0') {
            return 0;
        }
        const int parsed = std::atoi(value);
        return parsed < 0 ? 0 : parsed > 2 ? 2 : parsed;
    }();
    return mode;
}

[[nodiscard]] inline bool OrderTracking() noexcept {
    return OrderMode() != 0;
}

[[nodiscard]] inline bool OrderLive() noexcept {
    return OrderMode() == 1;
}

[[nodiscard]] inline bool FenceTracking() noexcept {
    return FenceMode() != 0;
}

[[nodiscard]] inline bool FenceLive() noexcept {
    return FenceMode() == 1;
}

/// Same test as Eden #4736: a synced payload fence while an occlusion report or an
/// earlier ordered payload is still unpublished.
[[nodiscard]] inline bool ShouldOrderPayload(bool is_synced, QueryType type, int pending_occlusion,
                                             int pending_visibility) noexcept {
    return is_synced && type == QueryType::Payload &&
           (pending_occlusion != 0 || pending_visibility != 0);
}

/// A command list that ends with reports no fence has picked up.
[[nodiscard]] inline bool ShouldFenceUnfencedReports(bool force, bool has_unfenced) noexcept {
    return !force && has_unfenced;
}

inline std::atomic<unsigned long long> g_order_hits{};
inline std::atomic<unsigned long long> g_fence_hits{};
inline std::atomic<long long> g_order_since_ms{};
inline std::atomic<long long> g_fence_since_ms{};

inline long long NowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline void MaybeLog(std::atomic<unsigned long long>& hits, std::atomic<long long>& since,
                     const char* line) {
    const long long now = NowMs();
    long long last = since.load(std::memory_order_relaxed);
    if (last == 0) {
        since.compare_exchange_strong(last, now, std::memory_order_relaxed);
        return;
    }
    if (now - last < 5000 || !since.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
        return;
    }
    const double window = static_cast<double>(now - last) / 1000.0;
    const double rate =
        static_cast<double>(hits.exchange(0, std::memory_order_relaxed)) / window;
    LOG_INFO(HW_GPU, "{} {:.0f} s: {:.0f}/s", line, window, rate);
}

inline void NoteOrderHit() {
    if (OrderMode() != 2) {
        return;
    }
    g_order_hits.fetch_add(1, std::memory_order_relaxed);
    MaybeLog(g_order_hits, g_order_since_ms,
             "Query order check (HEADCHI_QUERY_ORDER=2): synced payload fences with unpublished occlusion");
}

inline void NoteFenceHit() {
    if (FenceMode() != 2) {
        return;
    }
    g_fence_hits.fetch_add(1, std::memory_order_relaxed);
    MaybeLog(g_fence_hits, g_fence_since_ms,
             "Unfenced report check (HEADCHI_QUERY_FENCE=2): command list ends with unfenced reports");
}

} // namespace VideoCommon::HeadchiQuery
