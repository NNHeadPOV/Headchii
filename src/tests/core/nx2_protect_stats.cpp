// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstddef>

#include <catch2/catch_test_macros.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "core/nx2_protect_stats.h"
#include "tests/core/system_test_context.h"

namespace Stats = Core::Nx2ProtectStats;

namespace {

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
    ScopedSystemTestContext context;
    const bool prev_reactive = Settings::values.use_reactive_flushing.GetValue();
    const bool prev_fastmem = Settings::values.cpuopt_fastmem.GetValue();
    const bool previous_enabled = Stats::Enabled();
    SCOPE_EXIT {
        Settings::values.use_reactive_flushing.SetValue(prev_reactive);
        Settings::values.cpuopt_fastmem.SetValue(prev_fastmem);
        Stats::SetEnabledForTest(previous_enabled);
        Stats::ResetForTest();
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
    memory.RasterizerMarkRegionCached(base, page_size * 2, false);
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
}

TEST_CASE("Protect stats name a call with no kernel thread as other", "[core]") {
    const bool previous_enabled = Stats::Enabled();
    Stats::ResetForTest();
    Stats::SetEnabledForTest(true);
    SCOPE_EXIT {
        Stats::SetEnabledForTest(previous_enabled);
        Stats::ResetForTest();
    };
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
