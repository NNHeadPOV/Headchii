// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <string>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/logging.h"
#include "core/core.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "video_core/gpu_split.h"

// EDEN_NX2_PROTECT_STATS=1: the Vulkan renderer logs, at the first tick at or after each
// 600-guest-present interval in the GPU session, rasterizer cache and uncache calls, requested
// guest pages, calls that issued no host protection request, and host protection calls, with a
// per-thread breakdown. Off by default. Diagnostic only: it does not change protection or the
// picture.
namespace Core::Nx2ProtectStats {

inline bool SwitchSet() {
    const char* value = std::getenv("EDEN_NX2_PROTECT_STATS");
    return value != nullptr && value[0] == '1';
}

/// Starts false. CreateGPU samples the switch after nx2_switches.txt is loaded.
inline constinit std::atomic<bool> g_enabled{false};

[[nodiscard]] inline bool Enabled() {
    return g_enabled.load(std::memory_order_relaxed);
}

enum class Role : u8 { Game, Gpu, GpuBack, GpuRender, Other, Count };
inline constexpr std::size_t Roles = static_cast<std::size_t>(Role::Count);
inline constexpr std::array<const char*, Roles> role_names{
    "game CPU", "GPU", "GPUBack", "GPURender", "other",
};

struct RoleCounts {
    std::atomic<u64> protect_calls{};
    std::atomic<u64> protect_pages{};
    std::atomic<u64> unprotect_calls{};
    std::atomic<u64> unprotect_pages{};
    std::atomic<u64> no_host_protect{};
    std::atomic<u64> no_host_unprotect{};
    std::atomic<u64> host_protect_calls{};
    std::atomic<u64> host_unprotect_calls{};
};

struct Counters {
    std::array<RoleCounts, Roles> by_role{};
    /// The session and the present the interval starts at. Written under g_report_mutex.
    std::atomic<u64> report_session{};
    std::atomic<u64> last_report_frame{};
};

static_assert(std::atomic<u64>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
inline constinit Counters g_counters{};
/// Record a complete call in one interval, even when a report or reset runs concurrently.
inline std::mutex g_report_mutex;

inline Counters& Get() {
    return g_counters;
}

/// GPURender first: a lent render call also satisfies OnBackThread.
/// Game means an emulated user thread. The lookup does not create a dummy thread.
[[nodiscard]] inline Role CurrentRole(Kernel::KernelCore* kernel) {
    if (VideoCommon::GpuSplit::OnRenderThread()) {
        return Role::GpuRender;
    }
    if (VideoCommon::GpuSplit::OnBackThread()) {
        return Role::GpuBack;
    }
    if (VideoCommon::GpuSplit::OnGpuThread()) {
        return Role::Gpu;
    }
    if (kernel != nullptr) {
        const Kernel::KThread* thread = kernel->GetCurrentEmuThreadIfSet();
        if (thread != nullptr && thread->GetThreadType() == Kernel::ThreadType::User) {
            return Role::Game;
        }
    }
    return Role::Other;
}

/// One logical RasterizerMarkRegionCached. host_calls is the number of host Protect
/// invocations that call issued, including native runs and read-trap runs.
inline void RecordCall(Role role, bool cached, u64 pages, u64 host_calls) {
    std::scoped_lock lock{g_report_mutex};
    auto& counts = Get().by_role[static_cast<std::size_t>(role)];
    auto& calls = cached ? counts.protect_calls : counts.unprotect_calls;
    auto& page_count = cached ? counts.protect_pages : counts.unprotect_pages;
    auto& host_count = cached ? counts.host_protect_calls : counts.host_unprotect_calls;
    auto& no_host_count = cached ? counts.no_host_protect : counts.no_host_unprotect;
    calls.fetch_add(1, std::memory_order_relaxed);
    page_count.fetch_add(pages, std::memory_order_relaxed);
    if (host_calls != 0) {
        host_count.fetch_add(host_calls, std::memory_order_relaxed);
    } else {
        no_host_count.fetch_add(1, std::memory_order_relaxed);
    }
}

[[nodiscard]] inline u64 Take(std::atomic<u64>& value) {
    return value.exchange(0, std::memory_order_relaxed);
}

/// Starts an interval at the given present of the current session.
inline void ResetCounters(u64 frame) {
    const u64 session = Core::ReadGuestPresents().session;
    Counters& counters = Get();
    std::scoped_lock lock{g_report_mutex};
    for (RoleCounts& role : counters.by_role) {
        role.protect_calls.store(0, std::memory_order_relaxed);
        role.protect_pages.store(0, std::memory_order_relaxed);
        role.unprotect_calls.store(0, std::memory_order_relaxed);
        role.unprotect_pages.store(0, std::memory_order_relaxed);
        role.no_host_protect.store(0, std::memory_order_relaxed);
        role.no_host_unprotect.store(0, std::memory_order_relaxed);
        role.host_protect_calls.store(0, std::memory_order_relaxed);
        role.host_unprotect_calls.store(0, std::memory_order_relaxed);
    }
    counters.report_session.store(session, std::memory_order_relaxed);
    counters.last_report_frame.store(frame, std::memory_order_relaxed);
}

inline void ResetForTest() {
    ResetCounters(0);
}

/// Called by VideoCore::CreateGPU: static initialization runs before the frontend loads
/// nx2_switches.txt, so a switch set only there takes effect from that point on.
/// The previous GPU and its workers are assumed stopped before the next creation.
inline void ReadSwitch() {
    g_enabled.store(false, std::memory_order_relaxed);
    ResetCounters(Core::g_nx2_present_count.load(std::memory_order_relaxed));
    g_enabled.store(SwitchSet(), std::memory_order_relaxed);
}

/// The Nvidia service restarts the guest present count for a new session here. ReadSwitch runs
/// before that and still sees the count of the previous session, so the calls counted in between
/// are dropped and the first interval starts at present 0.
inline void RestartPresentCount() {
    Core::ResetGuestPresents();
    if (Enabled()) [[unlikely]] {
        ResetCounters(0);
    }
}

inline void SetEnabledForTest(bool enabled) {
    g_enabled.store(enabled, std::memory_order_relaxed);
}

/// One line at the first Vulkan composite at or after each 600-guest-present interval.
/// A queued report must not consume a replacement session's counters. Sample the current
/// present count while writers are excluded so it covers the same interval as the calls.
inline void MaybeReport(u64 expected_session) {
    constexpr u64 report_frames = 600;
    Counters& counters = Get();
    std::unique_lock lock{g_report_mutex};
    const auto present = Core::ReadGuestPresents();
    const u64 frame = present.count;
    const u64 last = counters.last_report_frame.load(std::memory_order_relaxed);
    if (present.session != expected_session ||
        present.session != counters.report_session.load(std::memory_order_relaxed) ||
        frame < last || frame - last < report_frames) {
        return;
    }
    counters.last_report_frame.store(frame, std::memory_order_relaxed);

    std::array<u64, Roles> protect_calls{};
    std::array<u64, Roles> protect_pages{};
    std::array<u64, Roles> unprotect_calls{};
    std::array<u64, Roles> unprotect_pages{};
    std::array<u64, Roles> no_host_protect{};
    std::array<u64, Roles> no_host_unprotect{};
    std::array<u64, Roles> host_protect_calls{};
    std::array<u64, Roles> host_unprotect_calls{};
    u64 protect_calls_all = 0;
    u64 protect_pages_all = 0;
    u64 unprotect_calls_all = 0;
    u64 unprotect_pages_all = 0;
    u64 no_host_protect_all = 0;
    u64 no_host_unprotect_all = 0;
    u64 host_protect_all = 0;
    u64 host_unprotect_all = 0;
    for (std::size_t i = 0; i < Roles; ++i) {
        RoleCounts& role = counters.by_role[i];
        protect_calls[i] = Take(role.protect_calls);
        protect_pages[i] = Take(role.protect_pages);
        unprotect_calls[i] = Take(role.unprotect_calls);
        unprotect_pages[i] = Take(role.unprotect_pages);
        no_host_protect[i] = Take(role.no_host_protect);
        no_host_unprotect[i] = Take(role.no_host_unprotect);
        host_protect_calls[i] = Take(role.host_protect_calls);
        host_unprotect_calls[i] = Take(role.host_unprotect_calls);
        protect_calls_all += protect_calls[i];
        protect_pages_all += protect_pages[i];
        unprotect_calls_all += unprotect_calls[i];
        unprotect_pages_all += unprotect_pages[i];
        no_host_protect_all += no_host_protect[i];
        no_host_unprotect_all += no_host_unprotect[i];
        host_protect_all += host_protect_calls[i];
        host_unprotect_all += host_unprotect_calls[i];
    }
    lock.unlock();
    const u64 frames = frame - last;
    const double elapsed = static_cast<double>(frames);
    std::string by_thread;
    for (std::size_t i = 0; i < Roles; ++i) {
        fmt::format_to(std::back_inserter(by_thread),
                       " | {} protect {} calls {} pages, unprotect {} calls {} pages, "
                       "zero host calls {}/{}, host calls {}/{}",
                       role_names[i], protect_calls[i], protect_pages[i], unprotect_calls[i],
                       unprotect_pages[i], no_host_protect[i], no_host_unprotect[i],
                       host_protect_calls[i], host_unprotect_calls[i]);
    }
    LOG_INFO(HW_Memory,
             "Page protection last {} guest presents: protect {} calls {} pages, "
             "unprotect {} calls {} pages, zero host calls {}/{}, host calls {}/{}, "
             "calls per frame {:.2f}/{:.2f}{}",
             frames, protect_calls_all, protect_pages_all, unprotect_calls_all, unprotect_pages_all,
             no_host_protect_all, no_host_unprotect_all, host_protect_all, host_unprotect_all,
             static_cast<double>(protect_calls_all) / elapsed,
             static_cast<double>(unprotect_calls_all) / elapsed, by_thread);
}

/// Called by the Vulkan renderer after each composite.
inline void ReportIfEnabled() {
    if (Enabled()) [[unlikely]] {
        MaybeReport(Get().report_session.load(std::memory_order_relaxed));
    }
}

} // namespace Core::Nx2ProtectStats
