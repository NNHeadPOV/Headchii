// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>

#include "common/common_types.h"
#include "common/logging.h"

namespace Vulkan {

/// HEADCHI_SUBMIT_LEAN (boot, default 0):
///   0 = off: today's exact command buffer pool size (4), eager upload_cmdbuf, and 1:1 submits.
///   1 = lazy upload_cmdbuf (allocated/barriered/submitted only when RecordWithUploadBuffer
///       actually ran) + 32-entry command pools + trimmed submit clock reads (no batching).
///   2 = mode 1 + VulkanWorker vkQueueSubmit2 batching (holds a finished submission only while
///       another submit chunk is already in work_queue and no reader waits on a tick).
class SubmitLean {
public:
    [[nodiscard]] static int Mode() noexcept {
        static const int mode = [] {
            const char* value = std::getenv("HEADCHI_SUBMIT_LEAN");
            const int parsed = value != nullptr ? std::atoi(value) : 0;
            const int clamped = parsed < 0 ? 0 : (parsed > 2 ? 2 : parsed);
            if (clamped != 0) {
                LOG_INFO(Render_Vulkan,
                         "HEADCHI_SUBMIT_LEAN={}: lazy upload_cmdbuf, 32-entry command pools{}",
                         clamped,
                         clamped >= 2 ? ", and worker vkQueueSubmit2 batching" : " (no batching)");
            }
            return clamped;
        }();
        return mode;
    }

    [[nodiscard]] static bool Enabled() noexcept {
        return Mode() >= 1;
    }

    [[nodiscard]] static bool BatchEnabled() noexcept {
        return Mode() >= 2;
    }

    [[nodiscard]] static size_t PoolSize() noexcept {
        return Enabled() ? size_t{32} : size_t{4};
    }

    [[nodiscard]] static u64 NowNs() noexcept {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
    }

    static SubmitLean& Get() noexcept {
        static SubmitLean instance;
        return instance;
    }

    void OnLateUpload() noexcept {
        if (Enabled()) {
            late_uploads.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void OnWorkerSubmit(u32 submits_in_call, u32 skipped_uploads, u32 held_count = 0,
                        u64 held_ns = 0, u64 held_max_ns = 0) noexcept {
        if (!Enabled()) {
            return;
        }
        vk_calls.fetch_add(1, std::memory_order_relaxed);
        submits.fetch_add(submits_in_call, std::memory_order_relaxed);
        if (skipped_uploads != 0) {
            upload_skipped.fetch_add(skipped_uploads, std::memory_order_relaxed);
        }
        if (submits_in_call > 1) {
            batched_calls.fetch_add(1, std::memory_order_relaxed);
        }
        if (held_count != 0) {
            held_submits.fetch_add(held_count, std::memory_order_relaxed);
            held_ns_sum.fetch_add(held_ns, std::memory_order_relaxed);
            u64 prev = held_ns_max.load(std::memory_order_relaxed);
            while (held_max_ns > prev &&
                   !held_ns_max.compare_exchange_weak(prev, held_max_ns,
                                                      std::memory_order_relaxed)) {
            }
        }
        MaybeReport();
    }

private:
    void MaybeReport() noexcept {
        const u64 calls_seen = report_tick.fetch_add(1, std::memory_order_relaxed);
        if ((calls_seen & 255ULL) != 0) {
            return;
        }
        const u64 now_ns = NowNs();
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
        const u64 c = vk_calls.exchange(0, std::memory_order_relaxed);
        const u64 s = submits.exchange(0, std::memory_order_relaxed);
        const u64 u = upload_skipped.exchange(0, std::memory_order_relaxed);
        const u64 b = batched_calls.exchange(0, std::memory_order_relaxed);
        const u64 h = held_submits.exchange(0, std::memory_order_relaxed);
        const u64 h_sum = held_ns_sum.exchange(0, std::memory_order_relaxed);
        const u64 h_max = held_ns_max.exchange(0, std::memory_order_relaxed);
        const u64 lu = late_uploads.exchange(0, std::memory_order_relaxed);
        LOG_INFO(Render_Vulkan,
                 "HEADCHI_SUBMIT_LEAN={} ({:.1f} s): {:.0f} submits/s in {:.0f} vkQueueSubmit2/s "
                 "({:.2f} submits/call, {:.0f} batched calls/s), upload_cmdbuf skipped {:.0f}/s "
                 "({:.1f}%), held {:.0f}/s (avg {:.1f} us, max {:.1f} us), late uploads {:.0f}/s",
                 Mode(), sec, static_cast<double>(s) / sec, static_cast<double>(c) / sec,
                 c != 0 ? static_cast<double>(s) / static_cast<double>(c) : 0.0,
                 static_cast<double>(b) / sec, static_cast<double>(u) / sec,
                 s != 0 ? 100.0 * static_cast<double>(u) / static_cast<double>(s) : 0.0,
                 static_cast<double>(h) / sec,
                 h != 0 ? static_cast<double>(h_sum) / 1e3 / static_cast<double>(h) : 0.0,
                 static_cast<double>(h_max) / 1e3, static_cast<double>(lu) / sec);
    }

    std::atomic<u64> window_start_ns{0};
    std::atomic<u64> report_tick{0};
    std::atomic<u64> vk_calls{0};
    std::atomic<u64> submits{0};
    std::atomic<u64> upload_skipped{0};
    std::atomic<u64> batched_calls{0};
    std::atomic<u64> held_submits{0};
    std::atomic<u64> held_ns_sum{0};
    std::atomic<u64> held_ns_max{0};
    std::atomic<u64> late_uploads{0};
};

} // namespace Vulkan
