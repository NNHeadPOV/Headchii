// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>

#include "common/common_types.h"
#include "common/logging.h"

namespace Vulkan {

/// HEADCHI_SUBMITS=2 (boot, default 0): fence/submit merging, read-back producer boundary,
/// card-dry guard, passive GPUFencingThread wait, back idle wakeup, and release/latency checks.
/// When HEADCHI_SUBMITS != 2, Enabled() is false (single cached load) and recorded commands
/// and submissions are identical to stock.
class SubmitMerge {
public:
    enum class MergeClass : u8 {
        BufDlReadBack = 0,
        BufDlOther,
        TexDl,
        QueryUnsynced,
        DelayedFence,
        FlushCommands,
        Other,
        Mixed,
        Count,
    };

    static constexpr size_t NumClasses = static_cast<size_t>(MergeClass::Count);

    static constexpr std::array<const char*, NumClasses> ClassNames{{
        "BufDl-ReadBack",
        "BufDl-Other",
        "TexDl",
        "QueryUnsynced",
        "DelayedFence",
        "FlushCommands",
        "Other",
        "Mixed",
    }};

    struct PendingFenceMeta {
        MergeClass cls;
        bool is_readback;
        bool is_delay_fence;
        bool valid;
    };

    [[nodiscard]] static bool Enabled() noexcept {
        static const bool enabled = [] {
            const char* value = std::getenv("HEADCHI_SUBMITS");
            const bool on = value != nullptr && value[0] == '2' && value[1] == '\0';
            if (on) {
                LOG_INFO(Render_Vulkan,
                         "HEADCHI_SUBMITS=2: fence submit merge, read-back producer boundary, "
                         "card-dry guard, passive fencing wait, urgent wake, and must-be-0 checks");
            }
            return on;
        }();
        return enabled;
    }

    [[nodiscard]] static u64 Timestamp(std::chrono::steady_clock::time_point time) noexcept {
        return static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count());
    }

    [[nodiscard]] static u64 NowNs() noexcept {
        return Timestamp(std::chrono::steady_clock::now());
    }

    enum class DownloadOutcome : u8 {
        AlreadySubmitted,
        Submitted,
        Unknown,
        Stopped,
        TimedOut,
        OwnerUnavailable,
        Count,
    };

    static SubmitMerge& Get() noexcept {
        static SubmitMerge instance;
        return instance;
    }

    static void SetPendingFenceMeta(MergeClass cls, bool is_readback,
                                    bool is_delay_fence) noexcept {
        PendingMeta() = PendingFenceMeta{
            .cls = cls,
            .is_readback = is_readback,
            .is_delay_fence = is_delay_fence,
            .valid = true,
        };
    }

    [[nodiscard]] static PendingFenceMeta TakePendingFenceMeta() noexcept {
        PendingFenceMeta& slot = PendingMeta();
        PendingFenceMeta out = slot;
        slot = PendingFenceMeta{MergeClass::Other, false, false, false};
        return out;
    }

    void OnSubmit(MergeClass cls, u32 merged_fences, u64 now_ns) noexcept {
        if (!Enabled()) {
            return;
        }
        const size_t idx = static_cast<size_t>(cls);
        if (idx < NumClasses) {
            class_submits[idx].fetch_add(1, std::memory_order_relaxed);
            if (merged_fences != 0) {
                class_merged_fences[idx].fetch_add(merged_fences, std::memory_order_relaxed);
            }
        }
        total_submits.fetch_add(1, std::memory_order_relaxed);
        MaybeReport(now_ns);
    }

    void OnFenceQueued(MergeClass cls) noexcept {
        class_queued_fences[static_cast<size_t>(cls)].fetch_add(1, std::memory_order_relaxed);
    }

    void OnDeferred(MergeClass cls) noexcept {
        if (!Enabled()) {
            return;
        }
        const size_t idx = static_cast<size_t>(cls);
        if (idx < NumClasses) {
            class_deferred[idx].fetch_add(1, std::memory_order_relaxed);
        }
        total_deferred.fetch_add(1, std::memory_order_relaxed);
    }

    void OnUrgentPoke() noexcept {
        if (!Enabled()) {
            return;
        }
        urgent_pokes.fetch_add(1, std::memory_order_relaxed);
    }

    void OnExactWaitStopped() noexcept {
        exact_wait_stopped.fetch_add(1, std::memory_order_relaxed);
    }

    void OnDownloadWait(DownloadOutcome outcome, u64 sequence, u64 tick = 0,
                        u64 wait_ns = 0) noexcept {
        const auto idx = static_cast<size_t>(outcome);
        const u64 count = download_outcomes[idx].fetch_add(1, std::memory_order_relaxed) + 1;
        if (outcome == DownloadOutcome::Submitted) {
            OnUnsubmittedWait(wait_ns, "WaitFenceDownload", tick, sequence);
        } else if (outcome != DownloadOutcome::AlreadySubmitted && count <= 8) {
            constexpr std::array names{"already submitted", "submitted", "unknown producer",
                                       "split stopped", "submission timed out", "on recorder"};
            LOG_WARNING(Render_Vulkan, "HEADCHI_SUBMITS=2: download {} tick {}: {}",
                        sequence, tick, names[idx]);
        }
    }

    /// Exact list/host waits measure scheduler hand-off. Downloads measure queue submission.
    void OnUnsubmittedWait(u64 wait_ns, const char* site, u64 tick, u64 download = 0) noexcept {
        if (!Enabled()) {
            return;
        }
        unsubmitted_waits.fetch_add(1, std::memory_order_relaxed);
        unsubmitted_waits_total.fetch_add(1, std::memory_order_relaxed);
        unsubmitted_wait_ns.fetch_add(wait_ns, std::memory_order_relaxed);
        u64 prev_max = unsubmitted_max_ns.load(std::memory_order_relaxed);
        while (wait_ns > prev_max &&
               !unsubmitted_max_ns.compare_exchange_weak(prev_max, wait_ns,
                                                         std::memory_order_relaxed)) {
        }
        if (wait_ns > 50'000ULL) [[unlikely]] {
            waiter_over_50us_window.fetch_add(1, std::memory_order_relaxed);
            const u64 total = waiter_over_50us_total.fetch_add(1, std::memory_order_relaxed) + 1;
            if (total <= 32) {
                LOG_ERROR(Render_Vulkan,
                          "HEADCHI_SUBMITS=2: {} wait for tick {} (download sequence {}) "
                          "took {:.1f} us (>50 us, #{} since boot)",
                          site, tick, download, static_cast<double>(wait_ns) / 1e3, total);
            }
        }
    }

    void OnImmediateCallback() noexcept {
        immediate_callbacks.fetch_add(1, std::memory_order_relaxed);
    }

    void OnCheckedCallback() noexcept {
        checked_callbacks.fetch_add(1, std::memory_order_relaxed);
    }

    /// Checks measure fence/work order and a non-stub fence's independent GPU completion.
    void OnFenceVerified(bool stubbed) noexcept {
        if (!Enabled()) {
            return;
        }
        fences_verified_window.fetch_add(1, std::memory_order_relaxed);
        fences_verified_total.fetch_add(1, std::memory_order_relaxed);
        if (stubbed) {
            stubbed_fences_verified.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void ReportSession() const {
        const u64 fences = fences_verified_total.load(std::memory_order_relaxed);
        const u64 stubs = stubbed_fences_verified.load(std::memory_order_relaxed);
        LOG_INFO(Render_Vulkan,
                 "HEADCHI_SUBMITS=2 since boot: real fences checked {}, stubs checked {}, "
                 "queued callbacks checked {}, immediate callbacks {}, order violations {}; "
                 "unsubmitted waits checked {}, over 50 us {}, exact waits interrupted by stop {}; "
                 "download requests already submitted {}, "
                 "timed to queue {}, unknown {}, stopped {}, timed out {}, on recorder {}",
                 fences >= stubs ? fences - stubs : 0, stubs,
                 checked_callbacks.load(std::memory_order_relaxed),
                 immediate_callbacks.load(std::memory_order_relaxed),
                 order_violations_total.load(std::memory_order_relaxed),
                 unsubmitted_waits_total.load(std::memory_order_relaxed),
                 waiter_over_50us_total.load(std::memory_order_relaxed),
                 exact_wait_stopped.load(std::memory_order_relaxed),
                 DownloadCount(DownloadOutcome::AlreadySubmitted),
                 DownloadCount(DownloadOutcome::Submitted), DownloadCount(DownloadOutcome::Unknown),
                 DownloadCount(DownloadOutcome::Stopped), DownloadCount(DownloadOutcome::TimedOut),
                 DownloadCount(DownloadOutcome::OwnerUnavailable));
    }

    void OnOrderViolation(const char* detail, u64 expected, u64 actual) noexcept {
        if (!Enabled()) {
            return;
        }
        order_violations_window.fetch_add(1, std::memory_order_relaxed);
        const u64 total = order_violations_total.fetch_add(1, std::memory_order_relaxed) + 1;
        if (total <= 32) {
            LOG_ERROR(Render_Vulkan,
                      "HEADCHI_SUBMITS=2 (must be 0): order violation ({}): expected {}, got {} "
                      "(#{} since boot)",
                      detail != nullptr ? detail : "unknown", expected, actual, total);
        }
    }

private:
    [[nodiscard]] u64 DownloadCount(DownloadOutcome outcome) const noexcept {
        return download_outcomes[static_cast<size_t>(outcome)].load(std::memory_order_relaxed);
    }

    void MaybeReport(u64 now_ns) noexcept {
        u64 start = window_start_ns.load(std::memory_order_relaxed);
        if (start == 0) {
            window_start_ns.compare_exchange_strong(start, now_ns, std::memory_order_relaxed);
            return;
        }
        constexpr u64 WindowNs = 10'000'000'000ULL;
        if (now_ns <= start || now_ns - start < WindowNs) {
            return;
        }
        if (!window_start_ns.compare_exchange_strong(start, now_ns, std::memory_order_acq_rel)) {
            return;
        }
        const double sec = static_cast<double>(now_ns - start) / 1e9;
        const u64 subs = total_submits.exchange(0, std::memory_order_relaxed);
        const u64 def = total_deferred.exchange(0, std::memory_order_relaxed);
        const u64 pokes = urgent_pokes.exchange(0, std::memory_order_relaxed);
        const u64 unsub_w = unsubmitted_waits.exchange(0, std::memory_order_relaxed);
        const u64 unsub_ns = unsubmitted_wait_ns.exchange(0, std::memory_order_relaxed);
        const u64 unsub_max = unsubmitted_max_ns.exchange(0, std::memory_order_relaxed);

        LOG_INFO(Render_Vulkan,
                 "HEADCHI_SUBMITS=2 ({:.1f} s): submits {:.0f}/s, deferred {:.0f}/s, "
                 "urgent pokes {:.0f}/s, unsubmitted waits {:.0f}/s (avg {:.1f} us, max {:.1f} us)",
                 sec, static_cast<double>(subs) / sec, static_cast<double>(def) / sec,
                 static_cast<double>(pokes) / sec, static_cast<double>(unsub_w) / sec,
                 unsub_w != 0 ? static_cast<double>(unsub_ns) / 1e3 / static_cast<double>(unsub_w)
                              : 0.0,
                 static_cast<double>(unsub_max) / 1e3);

        for (size_t i = 0; i < NumClasses; ++i) {
            const u64 cs = class_submits[i].exchange(0, std::memory_order_relaxed);
            const u64 cd = class_deferred[i].exchange(0, std::memory_order_relaxed);
            const u64 cmf = class_merged_fences[i].exchange(0, std::memory_order_relaxed);
            const u64 queued = class_queued_fences[i].exchange(0, std::memory_order_relaxed);
            if (cs == 0 && cd == 0 && queued == 0) {
                continue;
            }
            LOG_INFO(Render_Vulkan,
                     "  merge class {:<14}: batches {:6.0f}/s, accepted deferrals {:6.0f}/s, "
                     "real fences queued {:6.0f}/s, deferred fences/batch {:.1f}",
                     ClassNames[i], static_cast<double>(cs) / sec, static_cast<double>(cd) / sec,
                     static_cast<double>(queued) / sec,
                     cs != 0 ? static_cast<double>(cmf) / static_cast<double>(cs) : 0.0);
        }

        const u64 over50_w = waiter_over_50us_window.exchange(0, std::memory_order_relaxed);
        const u64 over50_t = waiter_over_50us_total.load(std::memory_order_relaxed);
        const u64 ord_w = order_violations_window.exchange(0, std::memory_order_relaxed);
        const u64 ord_t = order_violations_total.load(std::memory_order_relaxed);
        const u64 fv_w = fences_verified_window.exchange(0, std::memory_order_relaxed);
        const u64 fv_t = fences_verified_total.load(std::memory_order_relaxed);
        const u64 uw_t = unsubmitted_waits_total.load(std::memory_order_relaxed);
        LOG_INFO(Render_Vulkan,
                 "HEADCHI_SUBMITS=2 checks (must be 0; this window / session): "
                 "waiter unsubmitted >50us {} / {} (checked {} / {}), "
                 "order violations {} / {} (fences verified {} / {})",
                 over50_w, over50_t, unsub_w, uw_t, ord_w, ord_t, fv_w, fv_t);
        ReportSession();
    }

    static PendingFenceMeta& PendingMeta() noexcept {
        thread_local PendingFenceMeta meta{MergeClass::Other, false, false, false};
        return meta;
    }

    std::atomic<u64> window_start_ns{0};
    std::atomic<u64> total_submits{0};
    std::atomic<u64> total_deferred{0};
    std::array<std::atomic<u64>, NumClasses> class_submits{};
    std::array<std::atomic<u64>, NumClasses> class_deferred{};
    std::array<std::atomic<u64>, NumClasses> class_queued_fences{};
    std::array<std::atomic<u64>, NumClasses> class_merged_fences{};
    std::atomic<u64> urgent_pokes{0};
    std::atomic<u64> unsubmitted_waits{0};
    std::atomic<u64> unsubmitted_waits_total{0};
    std::atomic<u64> unsubmitted_wait_ns{0};
    std::atomic<u64> unsubmitted_max_ns{0};
    std::atomic<u64> waiter_over_50us_window{0};
    std::atomic<u64> waiter_over_50us_total{0};
    std::atomic<u64> fences_verified_window{0};
    std::atomic<u64> fences_verified_total{0};
    std::atomic<u64> stubbed_fences_verified{0};
    std::atomic<u64> checked_callbacks{0};
    std::atomic<u64> immediate_callbacks{0};
    std::atomic<u64> exact_wait_stopped{0};
    std::array<std::atomic<u64>, static_cast<size_t>(DownloadOutcome::Count)> download_outcomes{};
    std::atomic<u64> order_violations_window{0};
    std::atomic<u64> order_violations_total{0};
};

} // namespace Vulkan
