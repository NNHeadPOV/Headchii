// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#ifdef LICHII_ENABLE_VTX_HLE
#include "core/memory/page_tracker.h"
#endif
#include "core/nx2_protect_stats.h"
#include "tests/core/system_test_context.h"
#include "video_core/gpu_split.h"

namespace Stats = Core::Nx2ProtectStats;

namespace {

/// Puts back the switch, the counters, the report start and the present count after a test.
class StatsScope {
public:
    StatsScope() {
        ForEach([](std::atomic<u64>& value, u64& saved) { saved = value.load(); });
    }
    ~StatsScope() {
        ForEach([](std::atomic<u64>& value, u64& saved) { value.store(saved); });
        // Guest session IDs only advance. Preserve a matching baseline across a test restart.
        if (session_matched) {
            Stats::Get().report_session.store(Core::ReadGuestPresents().session);
        }
        Stats::SetEnabledForTest(enabled);
    }
    StatsScope(const StatsScope&) = delete;
    StatsScope& operator=(const StatsScope&) = delete;

private:
    template <typename Func>
    void ForEach(Func func) {
        std::size_t i = 0;
        for (auto& role : Stats::Get().by_role) {
            for (auto* value : {&role.protect_calls, &role.protect_pages, &role.unprotect_calls,
                                &role.unprotect_pages, &role.no_host_protect,
                                &role.no_host_unprotect, &role.host_protect_calls,
                                &role.host_unprotect_calls}) {
                func(*value, values[i++]);
            }
        }
        func(Stats::Get().report_session, values[i++]);
        func(Stats::Get().last_report_frame, values[i++]);
        func(Core::g_nx2_present_count, values[i]);
    }

    const bool enabled = Stats::Enabled();
    const bool session_matched =
        Stats::Get().report_session.load() == Core::ReadGuestPresents().session;
    std::array<u64, Stats::Roles * 8 + 3> values{};
};

void SetupProcessMemory(Core::System& system, Kernel::KProcess& process, u64 vaddr, u64 size,
                        u64 dram_offset, bool enable_fastmem = false) {
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(20, 12);
    auto& memory = process.GetMemory();
    memory.SetCurrentPageTable(process);
    if (enable_fastmem) {
        table.fastmem_arena = system.DeviceMemory().buffer.VirtualBasePointer();
    }
    memory.MapMemoryRegion(table, vaddr, size, Core::DramMemoryMap::Base + dram_offset,
                           Common::MemoryPermission::ReadWrite, false);
}

} // namespace

TEST_CASE("Protect stats count cache, uncache and a repeated cache", "[core]") {
    const StatsScope stats_scope;
    ScopedSystemTestContext context;
    const bool prev_reactive = Settings::values.use_reactive_flushing.GetValue();
    const bool prev_fastmem = Settings::values.cpuopt_fastmem.GetValue();
    SCOPE_EXIT {
        Settings::values.use_reactive_flushing.SetValue(prev_reactive);
        Settings::values.cpuopt_fastmem.SetValue(prev_fastmem);
    };
    Settings::values.use_reactive_flushing.SetValue(true);
    Settings::values.cpuopt_fastmem.SetValue(true);

    Core::System system;
    REQUIRE(system.Initialize());
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };

    constexpr u64 base = 0x4000;
    constexpr u64 page_size = Core::Memory::LICHII_PAGESIZE;
    SetupProcessMemory(system, process, base, page_size * 2, 0x50000, true);
    auto& memory = process.GetMemory();
    REQUIRE(process.GetPageTable().GetImpl().fastmem_arena != nullptr);

    const auto sum = [](auto member) {
        u64 total = 0;
        for (const auto& role : Stats::Get().by_role) {
            total += (role.*member).load(std::memory_order_relaxed);
        }
        return total;
    };

    Stats::ResetForTest();
    Stats::SetEnabledForTest(false);
    memory.RasterizerMarkRegionCached(base, page_size * 2, true);
    memory.RasterizerMarkRegionCached(base, page_size * 2, false);
    REQUIRE(sum(&Stats::RoleCounts::protect_calls) == 0);
    REQUIRE(sum(&Stats::RoleCounts::protect_pages) == 0);
    REQUIRE(sum(&Stats::RoleCounts::host_protect_calls) == 0);
    REQUIRE(sum(&Stats::RoleCounts::no_host_protect) == 0);
    REQUIRE(sum(&Stats::RoleCounts::unprotect_calls) == 0);
    REQUIRE(sum(&Stats::RoleCounts::host_unprotect_calls) == 0);
    REQUIRE(sum(&Stats::RoleCounts::unprotect_pages) == 0);
    REQUIRE(sum(&Stats::RoleCounts::no_host_unprotect) == 0);

    Stats::SetEnabledForTest(true);
    memory.RasterizerMarkRegionCached(base, page_size * 2, true);
    memory.RasterizerMarkRegionCached(base, page_size * 2, false);
    memory.RasterizerMarkRegionCached(base, page_size * 2, true);
    REQUIRE(sum(&Stats::RoleCounts::host_protect_calls) == 2);
    REQUIRE(sum(&Stats::RoleCounts::host_unprotect_calls) == 1);
    memory.RasterizerMarkRegionCached(base, page_size * 2, true);

    constexpr u64 expected_repeat_host_delta = 0;
    REQUIRE(sum(&Stats::RoleCounts::protect_calls) == 3);
    REQUIRE(sum(&Stats::RoleCounts::protect_pages) == 6);
    REQUIRE(sum(&Stats::RoleCounts::unprotect_calls) == 1);
    REQUIRE(sum(&Stats::RoleCounts::unprotect_pages) == 2);
    REQUIRE(sum(&Stats::RoleCounts::host_protect_calls) == 2 + expected_repeat_host_delta);
    REQUIRE(sum(&Stats::RoleCounts::no_host_protect) == 1 - expected_repeat_host_delta);

    const auto self_role = Stats::CurrentRole(&system.Kernel());
    REQUIRE(self_role == Stats::Role::Other);
    const auto& self = Stats::Get().by_role[static_cast<std::size_t>(self_role)];
    REQUIRE(self.protect_calls.load(std::memory_order_relaxed) == 3);
    REQUIRE(self.protect_pages.load(std::memory_order_relaxed) == 6);
    REQUIRE(self.unprotect_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(self.unprotect_pages.load(std::memory_order_relaxed) == 2);
    REQUIRE(self.host_protect_calls.load(std::memory_order_relaxed) ==
            2 + expected_repeat_host_delta);
    REQUIRE(self.no_host_protect.load(std::memory_order_relaxed) == 1 - expected_repeat_host_delta);
    REQUIRE(self.host_unprotect_calls.load(std::memory_order_relaxed) == 1);

    // A thread of its own: the GPU thread mark cannot be taken back and ends with it.
    std::thread{[&] {
        VideoCommon::GpuSplit::MarkGpuThread();
        memory.RasterizerMarkRegionCached(base, page_size * 2, false);
    }}.join();
    const auto& gpu = Stats::Get().by_role[static_cast<std::size_t>(Stats::Role::Gpu)];
    REQUIRE(sum(&Stats::RoleCounts::unprotect_calls) == 2);
    REQUIRE(gpu.unprotect_calls.load() == 1);
    REQUIRE(gpu.protect_calls.load() == 0);
}

TEST_CASE("Protect stats keep each call together across reporting intervals", "[core]") {
    const StatsScope stats_scope;
    Stats::ResetForTest();
    Stats::SetEnabledForTest(true);
    auto& counts = Stats::Get().by_role[static_cast<std::size_t>(Stats::Role::Other)];
    constexpr u64 requests = 4096;
    u64 total{};
    bool consistent = true;
    const auto drain = [&] {
        // Take the same interval snapshot as MaybeReport without logging every interval.
        std::scoped_lock lock{Stats::g_report_mutex};
        const u64 calls = Stats::Take(counts.protect_calls);
        const u64 pages = Stats::Take(counts.protect_pages);
        const u64 no_host = Stats::Take(counts.no_host_protect);
        total += calls;
        consistent &= pages == 2 * calls && no_host == calls;
    };
    std::thread writer{[] {
        for (u64 i = 0; i < requests; ++i) {
            Stats::RecordCall(Stats::Role::Other, true, 2, 0);
        }
    }};
    for (u64 i = 0; i < requests; ++i) {
        drain();
    }
    writer.join();
    drain();
    CHECK(consistent);
    CHECK(total == requests);
}

TEST_CASE("Protect stats report a second session from its own first present", "[core]") {
    const StatsScope stats_scope;
    const auto& last_report = Stats::Get().last_report_frame;
    const auto& counts = Stats::Get().by_role[static_cast<std::size_t>(Stats::Role::Other)];

    // A long and a short first game: the second one may reach either count before its first report.
    for (const u64 first_game : {u64{5000}, u64{400}}) {
        Core::g_nx2_present_count = first_game;
        Stats::ReadSwitch(); // CreateGPU, before the service restarts the count
        Stats::SetEnabledForTest(true);
        Stats::RecordCall(Stats::Role::Other, true, 1, 1);
        Stats::ReportIfEnabled(); // a composite before the restart
        CHECK(counts.protect_calls.load() == 1);

        Stats::RestartPresentCount();
        REQUIRE(Core::g_nx2_present_count.load() == 0);
        REQUIRE(last_report.load() == 0);
        CHECK(counts.protect_calls.load() == 0); // the call before the restart is dropped
        Stats::RecordCall(Stats::Role::Other, true, 1, 1);
        Core::g_nx2_present_count = 599;
        Stats::ReportIfEnabled();
        CHECK(last_report.load() == 0);
        CHECK(counts.protect_calls.load() == 1);

        Core::g_nx2_present_count = 600;
        Stats::ReportIfEnabled();
        CHECK(last_report.load() == 600);
        CHECK(counts.protect_calls.load() == 0);

        // The next interval starts at that report.
        Core::g_nx2_present_count = 1199;
        Stats::ReportIfEnabled();
        CHECK(last_report.load() == 600);
        Core::g_nx2_present_count = 1200;
        Stats::ReportIfEnabled();
        CHECK(last_report.load() == 1200);
    }

    // An inner test that restarts the guest must leave the outer interval usable.
    Stats::RecordCall(Stats::Role::Other, true, 1, 1);
    {
        const StatsScope inner;
        Stats::RestartPresentCount();
    }
    CHECK(Core::ReadGuestPresents().count == 1200);
    CHECK(counts.protect_calls.load() == 1);
    Core::g_nx2_present_count = 1800;
    Stats::ReportIfEnabled();
    CHECK(last_report.load() == 1800);
    CHECK(counts.protect_calls.load() == 0);
}

TEST_CASE("Protect stats drop a report that a session restart overtakes", "[core]") {
    const StatsScope stats_scope;
    const auto& last_report = Stats::Get().last_report_frame;
    const auto& counts = Stats::Get().by_role[static_cast<std::size_t>(Stats::Role::Other)];
    Stats::SetEnabledForTest(true);

    // The first game was due for its first report, or far past it.
    for (const u64 first_game : {u64{600}, u64{5000}}) {
        Stats::RestartPresentCount();
        Core::g_nx2_present_count = first_game;
        const Core::GuestPresents overtaken = Core::ReadGuestPresents();

        // The composite observed its session, then the next game starts before it reports.
        Stats::RestartPresentCount();
        Stats::RecordCall(Stats::Role::Other, true, 1, 1);
        Stats::MaybeReport(overtaken.session);
        CHECK(last_report.load() == 0);
        CHECK(counts.protect_calls.load() == 1);

        // The new session still reports at its own 600th present.
        Core::g_nx2_present_count = 600;
        Stats::ReportIfEnabled();
        CHECK(last_report.load() == 600);
        CHECK(counts.protect_calls.load() == 0);
    }

    // Within one session the rate uses the count at the drain, even for a delayed report.
    Core::g_nx2_present_count = 1200;
    const auto delayed = Core::ReadGuestPresents();
    Stats::RecordCall(Stats::Role::Other, true, 2, 0);
    Core::g_nx2_present_count = 1800;
    Stats::MaybeReport(delayed.session);
    CHECK(last_report.load() == 1800);
    CHECK(counts.protect_calls.load() == 0);

    // The other way round: the count has restarted, the statistics have not yet.
    Stats::RestartPresentCount();
    Stats::RecordCall(Stats::Role::Other, true, 1, 1);
    Core::ResetGuestPresents();
    Core::g_nx2_present_count = 600;
    Stats::ReportIfEnabled();
    CHECK(last_report.load() == 0);
    CHECK(counts.protect_calls.load() == 1);
}

TEST_CASE("Protect stats report nothing before the first present", "[core]") {
    const StatsScope stats_scope;
    const auto& last_report = Stats::Get().last_report_frame;
    const auto& counts = Stats::Get().by_role[static_cast<std::size_t>(Stats::Role::Other)];
    Stats::SetEnabledForTest(true);
    Stats::RestartPresentCount();
    Stats::RecordCall(Stats::Role::Other, true, 1, 1);
    REQUIRE(Core::ReadGuestPresents().count == 0);
    Stats::ReportIfEnabled();
    Stats::ReportIfEnabled();
    CHECK(last_report.load() == 0);
    CHECK(counts.protect_calls.load() == 1);
}

TEST_CASE("Protect stats switched off ignore a due report and a restart", "[core]") {
    const StatsScope stats_scope;
    const auto& last_report = Stats::Get().last_report_frame;
    const auto& session = Stats::Get().report_session;
    const auto& counts = Stats::Get().by_role[static_cast<std::size_t>(Stats::Role::Other)];
    Stats::RestartPresentCount();
    Stats::ResetForTest();
    Stats::RecordCall(Stats::Role::Other, true, 1, 1);
    const u64 first_session = session.load();
    Core::g_nx2_present_count = 600;

    Stats::SetEnabledForTest(false);
    Stats::ReportIfEnabled();
    CHECK(last_report.load() == 0);
    CHECK(counts.protect_calls.load() == 1);

    // The report was due: with the switch on the same state reports.
    Stats::SetEnabledForTest(true);
    Stats::ReportIfEnabled();
    CHECK(last_report.load() == 600);
    CHECK(counts.protect_calls.load() == 0);

    // A restart still restarts the count, which input replay uses too.
    Stats::RecordCall(Stats::Role::Other, true, 1, 1);
    Stats::SetEnabledForTest(false);
    Stats::RestartPresentCount();
    CHECK(Core::ReadGuestPresents().count == 0);
    CHECK(Core::ReadGuestPresents().session > first_session);
    CHECK(session.load() == first_session);
    CHECK(last_report.load() == 600);
    CHECK(counts.protect_calls.load() == 1);
}

TEST_CASE("Protect stats name a call with no kernel thread as other", "[core]") {
    const StatsScope stats_scope;
    Stats::ResetForTest();
    Stats::SetEnabledForTest(true);
    REQUIRE(Stats::CurrentRole(nullptr) == Stats::Role::Other);
    Stats::RecordCall(Stats::CurrentRole(nullptr), true, 2, 1);
    REQUIRE(Stats::Get().by_role[static_cast<std::size_t>(Stats::Role::Other)].protect_calls.load(
                std::memory_order_relaxed) == 1);
    REQUIRE(Stats::Get()
                .by_role[static_cast<std::size_t>(Stats::Role::Other)]
                .host_protect_calls.load(std::memory_order_relaxed) == 1);
    REQUIRE(Stats::Get().by_role[static_cast<std::size_t>(Stats::Role::Other)].unprotect_calls.load(
                std::memory_order_relaxed) == 0);
    REQUIRE(Stats::Get().by_role[static_cast<std::size_t>(Stats::Role::Other)].no_host_protect.load(
                std::memory_order_relaxed) == 0);
}

#ifdef LICHII_ENABLE_VTX_HLE
TEST_CASE("Protect stats count one rasterizer request across split tracker claims",
          "[core][page_tracker]") {
    const StatsScope stats_scope;
    ScopedSystemTestContext context;
    Core::System system;
    REQUIRE(system.Initialize());
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };

    constexpr u64 base = 0x4000;
    constexpr u64 page = Core::Memory::LICHII_PAGESIZE;
    SetupProcessMemory(system, process, base, 3 * page, 0x50000, true);
    REQUIRE(process.GetPageTable().GetImpl().fastmem_arena != nullptr);
    auto& memory = process.GetMemory();
    memory.EnablePageTracker();
    auto& tracker = memory.PageTracker();
    Stats::ResetForTest();
    Stats::SetEnabledForTest(true);
    const u64 id = tracker.Register(base + page, page);
    REQUIRE(id != 0);
    const auto role = Stats::CurrentRole(&system.Kernel());
    const auto& counts = Stats::Get().by_role[static_cast<std::size_t>(role)];
    CHECK(counts.protect_calls.load() == 0);
    memory.RasterizerMarkRegionCached(base, 3 * page, true);
    memory.RasterizerMarkRegionCached(base, 3 * page, false);
    tracker.Unregister(id);
    CHECK(counts.protect_calls.load() == 1);
    CHECK(counts.protect_pages.load() == 3);
    CHECK(counts.host_protect_calls.load() == 3);
    CHECK(counts.unprotect_calls.load() == 1);
    CHECK(counts.unprotect_pages.load() == 3);
    CHECK(counts.host_unprotect_calls.load() == 3);
}
#endif
