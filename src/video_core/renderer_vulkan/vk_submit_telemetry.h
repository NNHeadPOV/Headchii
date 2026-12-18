// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <source_location>
#include <string_view>

#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/vulkan_common/vulkan_cmd_stats.h"

namespace Vulkan {

/// HEADCHI_SUBMITS=1 (boot, default 0): dry submit class counter and waiter/work/idle stats.
/// Zero behavior change; single cached load when off (HEADCHI_SUBMITS != 1).
class SubmitTelemetry {
public:
    enum class SubmitClass : u8 {
        BufDl = 0,     ///< Fence submit carrying buffer-cache downloads (C1+C2; ext_waited separates read-backs)
        TexDl,         ///< Fence submit carrying texture eviction write-backs (C3)
        QueryUnsynced, ///< Fence submit carrying unsynced host queries only (C4)
        DelayedFence,  ///< DelayFences / EXP33 / SEM_E_LANDED (C5)
        FlushCommands, ///< RasterizerVulkan::FlushCommands (C6)
        HostRead,      ///< BufferCacheRuntime::SubmitForHostRead (C7)
        Present,       ///< RendererVulkan::Composite (C8)
        ListCopy,      ///< SubmitNx2ListCopies
        DrawBudget,    ///< TickWork draw-count flush
        Finish,        ///< Scheduler::Finish
        Other,
        Count,
    };

    static constexpr size_t NumClasses = static_cast<size_t>(SubmitClass::Count);
    static constexpr size_t RingSlots = 4096;

    static constexpr std::array<const char*, NumClasses> ClassNames{{
        "BufDl",
        "TexDl",
        "QueryUnsynced",
        "DelayedFence",
        "FlushCommands",
        "HostRead",
        "Present",
        "ListCopy",
        "DrawBudget",
        "Finish",
        "Other",
    }};

    [[nodiscard]] static bool Enabled() noexcept {
        static const bool enabled = [] {
            const char* value = std::getenv("HEADCHI_SUBMITS");
            const bool on = value != nullptr && std::atoi(value) == 1;
            if (on) {
                LOG_INFO(Render_Vulkan,
                         "HEADCHI_SUBMITS=1: dry submit class counter, waiter timing, work and "
                         "GPU idle telemetry (zero behavior change)");
            }
            return on;
        }();
        return enabled;
    }

    [[nodiscard]] static u64 NowNs() noexcept {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
    }

    static SubmitTelemetry& Get() noexcept {
        static SubmitTelemetry instance;
        return instance;
    }

    static void SetPendingFenceClass(SubmitClass cls) noexcept {
        t_pending_fence_class = cls;
        t_has_pending_fence_class = true;
    }

    [[nodiscard]] static SubmitClass ClassifySite(const std::source_location& site, bool is_finish,
                                                  bool has_signal_sem) noexcept {
        const bool had_fence = t_has_pending_fence_class;
        const SubmitClass fence_cls = t_pending_fence_class;
        t_has_pending_fence_class = false;
        if (is_finish) {
            return SubmitClass::Finish;
        }
        if (has_signal_sem) {
            return SubmitClass::Present;
        }
        const std::string_view file = site.file_name() != nullptr ? site.file_name() : "";
        const std::string_view func = site.function_name() != nullptr ? site.function_name() : "";
        if (file.find("vk_fence_manager") != std::string_view::npos) {
            return had_fence ? fence_cls : SubmitClass::Other;
        }
        if (file.find("renderer_vulkan") != std::string_view::npos) {
            return SubmitClass::Present;
        }
        if (file.find("vk_buffer_cache") != std::string_view::npos) {
            return SubmitClass::HostRead;
        }
        if (file.find("vk_rasterizer") != std::string_view::npos) {
            if (func.find("FlushCommands") != std::string_view::npos) {
                return SubmitClass::FlushCommands;
            }
            if (func.find("ListCopies") != std::string_view::npos) {
                return SubmitClass::ListCopy;
            }
            if (func.find("TickWork") != std::string_view::npos) {
                return SubmitClass::DrawBudget;
            }
            return SubmitClass::FlushCommands;
        }
        return had_fence ? fence_cls : SubmitClass::Other;
    }

    void OnSubmit(u64 tick, SubmitClass cls, u64 now_ns) noexcept {
        if (!Enabled() || tick == 0) {
            return;
        }
        if (tick > 1) {
            TickSlot& prev = ring[(tick - 1) % RingSlots];
            if (prev.tick.load(std::memory_order_acquire) == tick - 1) {
                u64 expected = 0;
                prev.next_submit_ns.compare_exchange_strong(expected, now_ns,
                                                            std::memory_order_release,
                                                            std::memory_order_relaxed);
            }
        }
        TickSlot& slot = ring[tick % RingSlots];
        slot.tick.store(0, std::memory_order_release);
        slot.submit_ns = now_ns;
        slot.next_submit_ns.store(0, std::memory_order_relaxed);
        slot.first_ext_waiter_ns.store(0, std::memory_order_relaxed);
        slot.first_fence_waiter_ns.store(0, std::memory_order_relaxed);
        slot.cls = static_cast<u8>(cls);
        slot.tick.store(tick, std::memory_order_release);

        stats[static_cast<size_t>(cls)].submits.fetch_add(1, std::memory_order_relaxed);
        MaybeReport(now_ns);
    }

    void OnExternalWaiter(u64 tick, u64 now_ns, bool is_readback = false) noexcept {
        if (!Enabled() || tick == 0) {
            return;
        }
        TickSlot& slot = ring[tick % RingSlots];
        if (slot.tick.load(std::memory_order_acquire) != tick) {
            return;
        }
        u64 expected = 0;
        if (!slot.first_ext_waiter_ns.compare_exchange_strong(expected, now_ns,
                                                              std::memory_order_acq_rel,
                                                              std::memory_order_relaxed)) {
            return;
        }
        const u64 submit_ns = slot.submit_ns;
        const u64 next_ns = slot.next_submit_ns.load(std::memory_order_acquire);
        const u8 cls = slot.cls;
        if (slot.tick.load(std::memory_order_acquire) != tick || cls >= NumClasses) {
            return;
        }
        ClassStats& st = stats[cls];
        st.ext_waited.fetch_add(1, std::memory_order_relaxed);
        if (is_readback) {
            st.readback_waited.fetch_add(1, std::memory_order_relaxed);
        }
        const u64 dt = now_ns > submit_ns ? now_ns - submit_ns : 0;
        st.ext_waiter_dt_ns.fetch_add(dt, std::memory_order_relaxed);
        if (next_ns == 0 || now_ns <= next_ns) {
            st.waited_before_next.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void OnFenceWaiter(u64 tick, u64 now_ns) noexcept {
        if (!Enabled() || tick == 0) {
            return;
        }
        TickSlot& slot = ring[tick % RingSlots];
        if (slot.tick.load(std::memory_order_acquire) != tick) {
            return;
        }
        u64 expected = 0;
        if (!slot.first_fence_waiter_ns.compare_exchange_strong(expected, now_ns,
                                                                std::memory_order_acq_rel,
                                                                std::memory_order_relaxed)) {
            return;
        }
        const u64 submit_ns = slot.submit_ns;
        const u8 cls = slot.cls;
        if (slot.tick.load(std::memory_order_acquire) != tick || cls >= NumClasses) {
            return;
        }
        ClassStats& st = stats[cls];
        st.fence_waited.fetch_add(1, std::memory_order_relaxed);
        const u64 dt = now_ns > submit_ns ? now_ns - submit_ns : 0;
        st.fence_waiter_dt_ns.fetch_add(dt, std::memory_order_relaxed);
    }

    void OnFenceReleased(u64 tick) noexcept {
        if (!Enabled() || tick == 0) {
            return;
        }
        if (tick < last_released_tick) [[unlikely]] {
            OnOrderViolation("fence wait_tick non-monotonic", last_released_tick, tick);
        }
        last_released_tick = tick;
    }

    void OnGpuTiming(u64 tick, double gpu_ns, double gap_from_prev_ns, bool follows_prev,
                     const vk::CmdStats& cmd_stats, u32 submit_call_us) noexcept {
        if (!Enabled() || tick == 0) {
            return;
        }
        const TickSlot& slot = ring[tick % RingSlots];
        if (slot.tick.load(std::memory_order_acquire) == tick && slot.cls < NumClasses) {
            ClassStats& st = stats[slot.cls];
            st.gpu_timed.fetch_add(1, std::memory_order_relaxed);
            if (gpu_ns > 0.0) {
                st.gpu_busy_ns.fetch_add(static_cast<u64>(gpu_ns), std::memory_order_relaxed);
            }
            st.draws.fetch_add(cmd_stats.draws + cmd_stats.indirect_draws,
                               std::memory_order_relaxed);
            st.dispatches.fetch_add(cmd_stats.dispatches + cmd_stats.indirect_dispatches,
                                    std::memory_order_relaxed);
            st.copies.fetch_add(cmd_stats.buffer_copies + cmd_stats.image_uploads +
                                    cmd_stats.image_downloads + cmd_stats.image_copies,
                                std::memory_order_relaxed);
            st.submit_call_us.fetch_add(submit_call_us, std::memory_order_relaxed);
        }
        if (follows_prev && tick > 1) {
            const TickSlot& prev = ring[(tick - 1) % RingSlots];
            if (prev.tick.load(std::memory_order_acquire) == tick - 1 && prev.cls < NumClasses) {
                ClassStats& pst = stats[prev.cls];
                pst.gpu_idle_samples.fetch_add(1, std::memory_order_relaxed);
                if (gap_from_prev_ns > 0.0) {
                    pst.gpu_idle_behind_ns.fetch_add(static_cast<u64>(gap_from_prev_ns),
                                                     std::memory_order_relaxed);
                }
            }
        }
    }

    void OnOrderViolation(const char* detail, u64 expected, u64 actual) noexcept {
        order_violations_window.fetch_add(1, std::memory_order_relaxed);
        const u64 total = order_violations_total.fetch_add(1, std::memory_order_relaxed) + 1;
        if (total <= 32) {
            LOG_ERROR(Render_Vulkan,
                      "HEADCHI_SUBMITS=1 (must be 0): order violation ({}): expected {}, got {} "
                      "(#{} since boot)",
                      detail != nullptr ? detail : "unknown", expected, actual, total);
        }
    }

private:
    struct TickSlot {
        std::atomic<u64> tick{0};
        u64 submit_ns{0};
        std::atomic<u64> next_submit_ns{0};
        std::atomic<u64> first_ext_waiter_ns{0};
        std::atomic<u64> first_fence_waiter_ns{0};
        u8 cls{0};
    };

    struct ClassStats {
        std::atomic<u64> submits{0};
        std::atomic<u64> ext_waited{0};
        std::atomic<u64> readback_waited{0};
        std::atomic<u64> waited_before_next{0};
        std::atomic<u64> ext_waiter_dt_ns{0};
        std::atomic<u64> fence_waited{0};
        std::atomic<u64> fence_waiter_dt_ns{0};
        std::atomic<u64> gpu_timed{0};
        std::atomic<u64> gpu_busy_ns{0};
        std::atomic<u64> gpu_idle_samples{0};
        std::atomic<u64> gpu_idle_behind_ns{0};
        std::atomic<u64> draws{0};
        std::atomic<u64> dispatches{0};
        std::atomic<u64> copies{0};
        std::atomic<u64> submit_call_us{0};
    };

    SubmitTelemetry() : ring{new TickSlot[RingSlots]{}} {}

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
        u64 total_submits = 0;
        for (size_t i = 0; i < NumClasses; ++i) {
            total_submits += stats[i].submits.load(std::memory_order_relaxed);
        }
        LOG_INFO(Render_Vulkan, "HEADCHI_SUBMITS=1 ({:.1f} s): submits {:.0f}/s (dry telemetry)",
                 sec, static_cast<double>(total_submits) / sec);
        for (size_t i = 0; i < NumClasses; ++i) {
            ClassStats& st = stats[i];
            const u64 subs = st.submits.exchange(0, std::memory_order_relaxed);
            const u64 ew = st.ext_waited.exchange(0, std::memory_order_relaxed);
            const u64 rbw = st.readback_waited.exchange(0, std::memory_order_relaxed);
            const u64 wbn = st.waited_before_next.exchange(0, std::memory_order_relaxed);
            const u64 edt = st.ext_waiter_dt_ns.exchange(0, std::memory_order_relaxed);
            const u64 fw = st.fence_waited.exchange(0, std::memory_order_relaxed);
            const u64 fdt = st.fence_waiter_dt_ns.exchange(0, std::memory_order_relaxed);
            const u64 gt = st.gpu_timed.exchange(0, std::memory_order_relaxed);
            const u64 gb = st.gpu_busy_ns.exchange(0, std::memory_order_relaxed);
            const u64 gis = st.gpu_idle_samples.exchange(0, std::memory_order_relaxed);
            const u64 gib = st.gpu_idle_behind_ns.exchange(0, std::memory_order_relaxed);
            const u64 dr = st.draws.exchange(0, std::memory_order_relaxed);
            const u64 dp = st.dispatches.exchange(0, std::memory_order_relaxed);
            const u64 cp = st.copies.exchange(0, std::memory_order_relaxed);
            const u64 scu = st.submit_call_us.exchange(0, std::memory_order_relaxed);
            if (subs == 0) {
                continue;
            }
            const double dgt = gt != 0 ? static_cast<double>(gt) : 1.0;
            const double dgis = gis != 0 ? static_cast<double>(gis) : 1.0;
            LOG_INFO(Render_Vulkan,
                     "  submit class {:<14}: {:6.0f}/s | waiters ext {:5.0f}/s (rb {:4.0f}/s, "
                     "before_next {:5.0f}/s, t_ext {:5.0f} us, t_fence {:5.0f} us) | "
                     "work dr {:5.1f} dp {:4.1f} cp {:4.1f} | gpu busy {:5.0f} us, "
                     "idle_behind {:5.0f} us, cpu_submit {:4.1f} us",
                     ClassNames[i], static_cast<double>(subs) / sec, static_cast<double>(ew) / sec,
                     static_cast<double>(rbw) / sec, static_cast<double>(wbn) / sec,
                     ew != 0 ? static_cast<double>(edt) / 1e3 / static_cast<double>(ew) : 0.0,
                     fw != 0 ? static_cast<double>(fdt) / 1e3 / static_cast<double>(fw) : 0.0,
                     gt != 0 ? static_cast<double>(dr) / dgt : 0.0,
                     gt != 0 ? static_cast<double>(dp) / dgt : 0.0,
                     gt != 0 ? static_cast<double>(cp) / dgt : 0.0,
                     gt != 0 ? static_cast<double>(gb) / 1e3 / dgt : 0.0,
                     gis != 0 ? static_cast<double>(gib) / 1e3 / dgis : 0.0,
                     gt != 0 ? static_cast<double>(scu) / dgt : 0.0);
        }
        const u64 ord_w = order_violations_window.exchange(0, std::memory_order_relaxed);
        const u64 ord_t = order_violations_total.load(std::memory_order_relaxed);
        LOG_INFO(Render_Vulkan,
                 "HEADCHI_SUBMITS=1 checks (must be 0; this window / session): "
                 "order violations {} / {}",
                 ord_w, ord_t);
    }

    static inline thread_local SubmitClass t_pending_fence_class{SubmitClass::Other};
    static inline thread_local bool t_has_pending_fence_class{false};

    std::unique_ptr<TickSlot[]> ring;
    std::array<ClassStats, NumClasses> stats{};
    std::atomic<u64> window_start_ns{0};
    u64 last_released_tick{0};
    std::atomic<u64> order_violations_window{0};
    std::atomic<u64> order_violations_total{0};
};

} // namespace Vulkan
