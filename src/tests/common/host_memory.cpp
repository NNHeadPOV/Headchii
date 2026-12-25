// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#include "common/host_memory_windows.h"
#else
#include <unistd.h>
#endif

#include "common/host_memory.h"
#include "common/literals.h"

using Common::HostMemory;
using namespace Common::Literals;

static constexpr size_t VIRTUAL_SIZE = 1ULL << 39;
static constexpr size_t BACKING_SIZE = 4_GiB;
static constexpr auto PERMS = Common::MemoryPermission::ReadWrite;
static constexpr auto HEAP = false;

static bool MapsSingleGuestPages() {
#ifdef _WIN32
    return true;
#else
    return sysconf(_SC_PAGESIZE) == 0x1000;
#endif
}

TEST_CASE("HostMemory: Initialize and deinitialize", "[common]") {
    {
        HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
        REQUIRE(mem.BackingBasePointer() != nullptr);
    }
    {
        HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
        REQUIRE(mem.BackingBasePointer() != nullptr);
    }
}

TEST_CASE("HostMemory: Simple map", "[common]") {
    if (!MapsSingleGuestPages()) {
        SKIP("Host pages larger than 4 KiB only map whole host pages");
    }
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x5000, 0x8000, 0x1000, PERMS, HEAP);

    volatile u8* const data = mem.VirtualBasePointer() + 0x5000;
    data[0] = 50;
    REQUIRE(data[0] == 50);
}

#ifdef _WIN32
TEST_CASE("HostMemory: reserved-section aliases need no safety-net commit after Map", "[common]") {
    using namespace Common::HostMemoryDetail;
    REQUIRE(ParseReservedFastFaultMode(nullptr) == 0);
    REQUIRE(ParseReservedFastFaultMode("") == 0);
    REQUIRE(ParseReservedFastFaultMode("0") == 0);
    REQUIRE(ParseReservedFastFaultMode("12") == 0);
    REQUIRE(ParseReservedFastFaultMode("1") == 1);
    REQUIRE(ParseReservedFastFaultMode("2") == 2);

    HostMemory mem(2_MiB, 64_MiB);
    if (!HostMemory::GetCommitStats().reserved) {
        SKIP("Requires the Windows SEC_RESERVE fastmem path");
    }
    const auto query = [](const void* address) {
        MEMORY_BASIC_INFORMATION region{};
        REQUIRE(VirtualQuery(address, &region, sizeof(region)) == sizeof(region));
        return region;
    };
    REQUIRE(IsReservedMappedRegion(query(mem.BackingBasePointer() + 0x80000)));
    const auto* const alias = mem.VirtualBasePointer() + 0x11000;
    REQUIRE_FALSE(IsReservedMappedRegion(query(alias)));
    mem.Map(0x10000, 0x80000, 0x3000, PERMS, HEAP);
    REQUIRE(query(alias).State == MEM_COMMIT);
    REQUIRE(query(alias).Type == MEM_MAPPED);
    mem.Unmap(0x10000, 0x1000, HEAP);
    REQUIRE(query(alias).State == MEM_COMMIT);
    REQUIRE(query(alias).Type == MEM_MAPPED);
    mem.Unmap(0x11000, 0x2000, HEAP);
    REQUIRE_FALSE(IsReservedMappedRegion(query(alias)));
}
#endif

TEST_CASE("HostMemory: Aligned contiguous map", "[common]") {
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x40000, 0x80000, 0x10000, PERMS, HEAP);

    volatile u8* const data = mem.VirtualBasePointer() + 0x40000;
    data[0] = 1;
    data[0x5fff] = 2;
    data[0xffff] = 3;
    REQUIRE(mem.BackingBasePointer()[0x80000] == 1);
    REQUIRE(mem.BackingBasePointer()[0x85fff] == 2);
    REQUIRE(mem.BackingBasePointer()[0x8ffff] == 3);
}

TEST_CASE("HostMemory: Simple mirror map", "[common]") {
    if (!MapsSingleGuestPages()) {
        SKIP("Host pages larger than 4 KiB only map whole host pages");
    }
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x5000, 0x3000, 0x2000, PERMS, HEAP);
    mem.Map(0x8000, 0x4000, 0x1000, PERMS, HEAP);

    volatile u8* const mirror_a = mem.VirtualBasePointer() + 0x5000;
    volatile u8* const mirror_b = mem.VirtualBasePointer() + 0x8000;
    mirror_b[0] = 76;
    REQUIRE(mirror_a[0x1000] == 76);
}

TEST_CASE("HostMemory: Simple unmap", "[common]") {
    if (!MapsSingleGuestPages()) {
        SKIP("Host pages larger than 4 KiB only map whole host pages");
    }
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x5000, 0x3000, 0x2000, PERMS, HEAP);

    volatile u8* const data = mem.VirtualBasePointer() + 0x5000;
    data[75] = 50;
    REQUIRE(data[75] == 50);

    mem.Unmap(0x5000, 0x2000, HEAP);
}

TEST_CASE("HostMemory: Simple unmap and remap", "[common]") {
    if (!MapsSingleGuestPages()) {
        SKIP("Host pages larger than 4 KiB only map whole host pages");
    }
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x5000, 0x3000, 0x2000, PERMS, HEAP);

    volatile u8* const data = mem.VirtualBasePointer() + 0x5000;
    data[0] = 50;
    REQUIRE(data[0] == 50);

    mem.Unmap(0x5000, 0x2000, HEAP);

    mem.Map(0x5000, 0x3000, 0x2000, PERMS, HEAP);
    REQUIRE(data[0] == 50);

    mem.Map(0x7000, 0x2000, 0x5000, PERMS, HEAP);
    REQUIRE(data[0x3000] == 50);
}

TEST_CASE("HostMemory: Nieche allocation", "[common]") {
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x0000, 0, 0x20000, PERMS, HEAP);
    mem.Unmap(0x0000, 0x4000, HEAP);
    mem.Map(0x1000, 0, 0x2000, PERMS, HEAP);
    mem.Map(0x3000, 0, 0x1000, PERMS, HEAP);
    mem.Map(0, 0, 0x1000, PERMS, HEAP);
}

TEST_CASE("HostMemory: Full unmap", "[common]") {
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x8000, 0, 0x4000, PERMS, HEAP);
    mem.Unmap(0x8000, 0x4000, HEAP);
    mem.Map(0x6000, 0, 0x16000, PERMS, HEAP);
}

TEST_CASE("HostMemory: Right out of bounds unmap", "[common]") {
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x0000, 0, 0x4000, PERMS, HEAP);
    mem.Unmap(0x2000, 0x4000, HEAP);
    mem.Map(0x2000, 0x80000, 0x4000, PERMS, HEAP);
}

TEST_CASE("HostMemory: Left out of bounds unmap", "[common]") {
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);

    mem.Map(0x8000, 0, 0x4000, PERMS, HEAP);
    mem.Unmap(0x6000, 0x4000, HEAP);
    mem.Map(0x8000, 0, 0x2000, PERMS, HEAP);
}

TEST_CASE("HostMemory: Multiple placeholder unmap", "[common]") {
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x0000, 0, 0x4000, PERMS, HEAP);
    mem.Map(0x4000, 0, 0x1b000, PERMS, HEAP);
    mem.Unmap(0x3000, 0x1c000, HEAP);
    mem.Map(0x3000, 0, 0x20000, PERMS, HEAP);
}

TEST_CASE("HostMemory: Unmap between placeholders", "[common]") {
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x0000, 0, 0x4000, PERMS, HEAP);
    mem.Map(0x4000, 0, 0x4000, PERMS, HEAP);
    mem.Unmap(0x2000, 0x4000, HEAP);
    mem.Map(0x2000, 0, 0x4000, PERMS, HEAP);
}

TEST_CASE("HostMemory: Unmap to origin", "[common]") {
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x4000, 0, 0x4000, PERMS, HEAP);
    mem.Map(0x8000, 0, 0x4000, PERMS, HEAP);
    mem.Unmap(0x4000, 0x4000, HEAP);
    mem.Map(0, 0, 0x4000, PERMS, HEAP);
    mem.Map(0x4000, 0, 0x4000, PERMS, HEAP);
}

TEST_CASE("HostMemory: Unmap to right", "[common]") {
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x4000, 0, 0x4000, PERMS, HEAP);
    mem.Map(0x8000, 0, 0x4000, PERMS, HEAP);
    mem.Unmap(0x8000, 0x4000, HEAP);
    mem.Map(0x8000, 0, 0x4000, PERMS, HEAP);
}

TEST_CASE("HostMemory: Partial right unmap check bindings", "[common]") {
    if (!MapsSingleGuestPages()) {
        SKIP("Host pages larger than 4 KiB only map whole host pages");
    }
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x4000, 0x10000, 0x4000, PERMS, HEAP);

    volatile u8* const ptr = mem.VirtualBasePointer() + 0x4000;
    ptr[0x1000] = 17;

    mem.Unmap(0x6000, 0x2000, HEAP);

    REQUIRE(ptr[0x1000] == 17);
}

TEST_CASE("HostMemory: Partial left unmap check bindings", "[common]") {
    if (!MapsSingleGuestPages()) {
        SKIP("Host pages larger than 4 KiB only map whole host pages");
    }
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x4000, 0x10000, 0x4000, PERMS, HEAP);

    volatile u8* const ptr = mem.VirtualBasePointer() + 0x4000;
    ptr[0x3000] = 19;
    ptr[0x3fff] = 12;

    mem.Unmap(0x4000, 0x2000, HEAP);

    REQUIRE(ptr[0x3000] == 19);
    REQUIRE(ptr[0x3fff] == 12);
}

TEST_CASE("HostMemory: Partial middle unmap check bindings", "[common]") {
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x4000, 0x10000, 0x4000, PERMS, HEAP);

    volatile u8* const ptr = mem.VirtualBasePointer() + 0x4000;
    ptr[0x0000] = 19;
    ptr[0x3fff] = 12;

    mem.Unmap(0x1000, 0x2000, HEAP);

    REQUIRE(ptr[0x0000] == 19);
    REQUIRE(ptr[0x3fff] == 12);
}

TEST_CASE("HostMemory: Partial sparse middle unmap and check bindings", "[common]") {
    if (!MapsSingleGuestPages()) {
        SKIP("Host pages larger than 4 KiB only map whole host pages");
    }
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x4000, 0x10000, 0x2000, PERMS, HEAP);
    mem.Map(0x6000, 0x20000, 0x2000, PERMS, HEAP);

    volatile u8* const ptr = mem.VirtualBasePointer() + 0x4000;
    ptr[0x0000] = 19;
    ptr[0x3fff] = 12;

    mem.Unmap(0x5000, 0x2000, HEAP);

    REQUIRE(ptr[0x0000] == 19);
    REQUIRE(ptr[0x3fff] == 12);
}

#ifdef _WIN32
// A partial Unmap that splits a view maps the kept parts again: their protections (the write
// traps) must survive it (ported test; credits in the commit message).
TEST_CASE("HostMemory: Partial unmap preserves the protections of both kept pieces", "[common]") {
    constexpr size_t Page = 0x1000;
    constexpr size_t VirtualOffset = 0x80000;
    constexpr size_t BackingOffset = 0x20000;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.VirtualBasePointer() != nullptr);
    mem.Map(VirtualOffset, BackingOffset, 6 * Page, PERMS, HEAP);
    u8* const view = mem.VirtualBasePointer() + VirtualOffset;
    const auto protection = [view](size_t page) {
        MEMORY_BASIC_INFORMATION info{};
        REQUIRE(VirtualQuery(view + page * Page, &info, sizeof(info)) == sizeof(info));
        return info.Protect;
    };

    view[5 * Page] = 0x15;
    mem.Protect(VirtualOffset, Page, Common::MemoryPermission::Read);
    mem.Protect(VirtualOffset + 4 * Page, Page, Common::MemoryPermission{});
    mem.Protect(VirtualOffset + 5 * Page, Page, Common::MemoryPermission::Read);
    REQUIRE(protection(0) == PAGE_READONLY);
    REQUIRE(protection(4) == PAGE_NOACCESS);

    mem.Unmap(VirtualOffset + 2 * Page, 2 * Page, HEAP);

    REQUIRE(protection(0) == PAGE_READONLY);
    REQUIRE(protection(1) == PAGE_READWRITE);
    REQUIRE(protection(4) == PAGE_NOACCESS);
    REQUIRE(protection(5) == PAGE_READONLY);
    REQUIRE(view[5 * Page] == 0x15);

    mem.Protect(VirtualOffset + 4 * Page, 2 * Page, PERMS);
    REQUIRE(protection(4) == PAGE_READWRITE);
    REQUIRE(protection(5) == PAGE_READWRITE);
    view[4 * Page] = 0x24;
    REQUIRE(mem.BackingBasePointer()[BackingOffset + 4 * Page] == 0x24);
}

TEST_CASE("HostMemory: Threads meet in 64 KiB nobody committed", "[common]") {
    // Without the second look in ReservedPageHandler this ends the test program: one thread
    // commits the 64 KiB while the others' faults are on their way to the handler.
    static constexpr size_t Threads = 8;
    static constexpr size_t Granule = 64_KiB;
    static constexpr size_t Granules = 4096;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    u8* const data = mem.BackingBasePointer();
    std::barrier together{static_cast<std::ptrdiff_t>(Threads)};
    std::vector<std::thread> threads;
    for (size_t t = 0; t < Threads; ++t) {
        threads.emplace_back([&, t] {
            for (size_t i = 0; i < Granules; ++i) {
                together.arrive_and_wait();
                data[i * Granule + t * 0x1000] = static_cast<u8>(t + 1);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    size_t wrong = 0;
    for (size_t i = 0; i < Granules; ++i) {
        for (size_t t = 0; t < Threads; ++t) {
            wrong += data[i * Granule + t * 0x1000] != t + 1 ? 1 : 0;
        }
    }
    REQUIRE(wrong == 0);
}

TEST_CASE("HostMemory: Trim zero pages keeps contents", "[common]") {
    constexpr size_t Page = 0x1000;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(0x10000, 0x100000, 2 * Page, PERMS, HEAP);
    // Two views next to each other: one run that VirtualUnlock can't take as a whole.
    mem.Map(0x12000, 0x200000, Page, PERMS, HEAP);
    mem.Map(0x13000, 0x300000, Page, PERMS, HEAP);
    u8* const view = mem.VirtualBasePointer() + 0x10000;
    u8* const backing = mem.BackingBasePointer();
    std::memset(view, 0, Page);
    std::memset(view + Page, 0x5a, Page);
    std::memset(view + 2 * Page, 0, 2 * Page);
    std::memset(backing + 0x400000, 0, Page);

    const auto resident = [](const void* address) {
        PSAPI_WORKING_SET_EX_INFORMATION info{};
        info.VirtualAddress = const_cast<void*>(address);
        REQUIRE(QueryWorkingSetEx(GetCurrentProcess(), &info, sizeof(info)));
        return info.VirtualAttributes.Valid != 0;
    };
    REQUIRE(resident(view));
    REQUIRE(!resident(backing + 0x100000 + Page));

    const auto [looked_at, trimmed] = mem.TrimZeroPages();
    REQUIRE(looked_at >= 5 * Page);
    REQUIRE(trimmed >= 4 * Page);
    REQUIRE(!resident(view));
    REQUIRE(!resident(view + 2 * Page));
    REQUIRE(!resident(view + 3 * Page));
    REQUIRE(!resident(backing + 0x400000));
    REQUIRE(resident(view + Page));
    REQUIRE(!resident(backing + 0x100000 + Page));

    const auto all = [](const u8* page, u8 value) {
        return std::all_of(page, page + Page, [value](u8 byte) { return byte == value; });
    };
    REQUIRE(all(view, 0));
    REQUIRE(all(view + Page, 0x5a));
    REQUIRE(all(view + 2 * Page, 0));
    REQUIRE(all(view + 3 * Page, 0));
    REQUIRE(all(backing + 0x400000, 0));
}

// EDEN_NX2_WARM_VIEW is read when a HostMemory is made: on for those made while this lives.
struct WarmViewOn {
    WarmViewOn() {
        static_cast<void>(_putenv_s("EDEN_NX2_WARM_VIEW", "1"));
    }
    ~WarmViewOn() {
        static_cast<void>(_putenv_s("EDEN_NX2_WARM_VIEW", ""));
    }
};

// Whether the page is in the working set through this address.
static bool IsResident(const void* address) {
    PSAPI_WORKING_SET_EX_INFORMATION info{};
    info.VirtualAddress = const_cast<void*>(address);
    REQUIRE(QueryWorkingSetEx(GetCurrentProcess(), &info, sizeof(info)));
    return info.VirtualAttributes.Valid != 0;
}

// Whether the page is locked in the working set.
static bool IsLocked(const void* address) {
    PSAPI_WORKING_SET_EX_INFORMATION info{};
    info.VirtualAddress = const_cast<void*>(address);
    REQUIRE(QueryWorkingSetEx(GetCurrentProcess(), &info, sizeof(info)));
    return info.VirtualAttributes.Valid != 0 && info.VirtualAttributes.Locked != 0;
}

TEST_CASE("HostMemory: WarmBacking does nothing without EDEN_NX2_WARM_VIEW", "[common]") {
    constexpr size_t Page = 0x1000;
    static_cast<void>(_putenv_s("EDEN_NX2_WARM_VIEW", ""));
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    CHECK(!mem.WarmsViews());
    mem.Map(0x5000, 0x8000, 2 * Page, PERMS, HEAP);
    volatile u8* const data = mem.VirtualBasePointer() + 0x5000;
    data[0] = 1;
    data[Page] = 2;
    std::vector<u64> known(BACKING_SIZE / Page / 64 + 1);
    const auto stats = mem.WarmBacking(0x5000, 2 * Page, known);
    CHECK(stats.asked == 0);
    CHECK(stats.touched == 0);
    CHECK(known[0] == 0);
    CHECK(!IsResident(mem.BackingBasePointer() + 0x8000));
    mem.HintCold(0x8000, 2 * Page, size_t{0x5000});
    CHECK(mem.ColdEpoch() == 0);
}

TEST_CASE("HostMemory: WarmBacking leaves a view alone that maps another page than expected",
          "[common]") {
    const WarmViewOn warm_view;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    REQUIRE(mem.WarmsViews());
    // Views 0x5000 and 0x6000 map backing pages 8 and 9.
    mem.Map(0x5000, 0x8000, 0x2000, PERMS, HEAP);
    volatile u8* const data = mem.VirtualBasePointer() + 0x5000;
    data[0] = 1;
    data[0x1000] = 2;
    std::vector<u64> known(BACKING_SIZE / 0x1000 / 64 + 1);
    const auto is_known = [&](size_t page) { return ((known[page / 64] >> (page % 64)) & 1) != 0; };

    // The caller meant other backing pages: nothing is asked about or brought in.
    const size_t stale[2]{0x20, 0x21};
    auto stats = mem.WarmBacking(0x5000, 0x2000, known, stale);
    CHECK(stats.other == 2);
    CHECK(stats.asked == 0);
    CHECK(stats.touched == 0);
    CHECK(!is_known(8));
    CHECK(!is_known(9));

    // Only the second page is still the one the caller meant.
    const size_t half[2]{0x20, 9};
    stats = mem.WarmBacking(0x5000, 0x2000, known, half);
    CHECK(stats.other == 1);
    CHECK(stats.asked == 1);
    CHECK(stats.resident + stats.touched == 1);
    CHECK(!is_known(8));
    CHECK(is_known(9));

    // Without expected pages, and with the right ones, every page is taken.
    const size_t right[2]{8, 9};
    stats = mem.WarmBacking(0x5000, 0x2000, known, right);
    CHECK(stats.other == 0);
    CHECK(stats.asked == 2);
    CHECK(stats.resident + stats.touched == 2);
    CHECK(is_known(8));
    stats = mem.WarmBacking(0x5000, 0x2000, known);
    CHECK(stats.other == 0);
    CHECK(stats.asked == 2);
}

TEST_CASE("HostMemory: WarmBacking brings pages in and leaves none locked", "[common]") {
    constexpr size_t Page = 0x1000;
    constexpr size_t Pages = 40; // More than WarmBacking locks in one call
    constexpr size_t ViewOffset = 0x40000;
    constexpr size_t BackingOffset = 0x600000;
    const WarmViewOn warm_view;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    REQUIRE(mem.WarmsViews());
    mem.Map(ViewOffset, BackingOffset, Pages * Page, PERMS, HEAP);
    u8* const view = mem.VirtualBasePointer() + ViewOffset;
    u8* const backing = mem.BackingBasePointer() + BackingOffset;
    for (size_t page = 0; page < Pages; ++page) {
        view[page * Page] = static_cast<u8>(page + 1);
    }
    for (size_t page = 0; page < Pages; ++page) {
        REQUIRE(!IsResident(backing + page * Page));
    }
    std::vector<u64> known(BACKING_SIZE / Page / 64 + 1);

    auto stats = mem.WarmBacking(ViewOffset, Pages * Page, known);
    CHECK(stats.asked == Pages);
    CHECK(stats.resident == 0);
    CHECK(stats.touched == Pages);
    CHECK(stats.raced == 0);
    CHECK(stats.refused == 0);
    for (size_t page = 0; page < Pages; ++page) {
        CHECK(IsResident(backing + page * Page));
    }
    // Unlocking a page that is not locked fails and takes it out of the working set; one left
    // locked would unlock and stay.
    for (size_t page = 0; page < Pages; ++page) {
        SetLastError(ERROR_SUCCESS);
        const bool unlocked = VirtualUnlock(backing + page * Page, Page) != 0;
        const DWORD error = GetLastError();
        CHECK(!unlocked);
        CHECK(error == ERROR_NOT_LOCKED);
        CHECK(!IsResident(backing + page * Page));
    }

    // Two pages in the middle are no longer the ones the caller meant: the pages around them
    // come in, in runs that end and begin at them, and they stay out.
    std::vector<size_t> expected(Pages);
    for (size_t page = 0; page < Pages; ++page) {
        expected[page] = BackingOffset / Page + page;
    }
    expected[20] = 0;
    expected[21] = 0;
    stats = mem.WarmBacking(ViewOffset, Pages * Page, known, expected);
    CHECK(stats.other == 2);
    CHECK(stats.asked == Pages - 2);
    CHECK(stats.touched == Pages - 2);
    CHECK(stats.refused == 0);
    for (size_t page = 0; page < Pages; ++page) {
        CHECK(IsResident(backing + page * Page) == (page != 20 && page != 21));
    }
    for (size_t page = 0; page < Pages; ++page) {
        const u8 value = backing[page * Page];
        CHECK(value == static_cast<u8>(page + 1));
    }
}

TEST_CASE("HostMemory: WarmBacking leaves out what a cold hint took out", "[common]") {
    constexpr size_t Page = 0x1000;
    constexpr size_t Pages = 8;
    constexpr size_t ViewOffset = 0x200000;
    constexpr size_t BackingOffset = 0x700000;
    constexpr size_t OtherViewOffset = 0x210000;
    constexpr size_t OtherBackingOffset = 0x800000;
    const WarmViewOn warm_view;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    REQUIRE(mem.WarmsViews());
    mem.Map(ViewOffset, BackingOffset, Pages * Page, PERMS, HEAP);
    volatile u8* const view = mem.VirtualBasePointer() + ViewOffset;
    const u8* const backing = mem.BackingBasePointer() + BackingOffset;
    std::vector<u64> known(BACKING_SIZE / Page / 64 + 1);
    const auto use_pages = [view] {
        for (size_t page = 0; page < Pages; ++page) {
            view[page * Page] = static_cast<u8>(page + 1);
        }
    };

    use_pages();
    const u64 epoch = mem.ColdEpoch();
    mem.HintCold(BackingOffset, Pages * Page, ViewOffset);
    // The caller of WarmBacking drops what it knows when this has changed.
    CHECK(mem.ColdEpoch() != epoch);
    for (size_t page = 0; page < Pages; ++page) {
        REQUIRE(!IsResident(mem.VirtualBasePointer() + ViewOffset + page * Page));
    }
    auto stats = mem.WarmBacking(ViewOffset, Pages * Page, known);
    CHECK(stats.asked == Pages);
    CHECK(stats.resident == 0);
    CHECK(stats.touched == 0);
    for (size_t page = 0; page < Pages; ++page) {
        CHECK(!IsResident(backing + page * Page));
    }
    // The guest uses one page again.
    view[Page] = 2;
    stats = mem.WarmBacking(ViewOffset, Pages * Page, known);
    CHECK(stats.touched >= 1);
    CHECK(IsResident(backing + Page));

    // Cold hints, guest writes and map calls for a neighbouring view, all while pages are
    // warmed: no call waits for another for ever, and no page is refused. The other threads stay
    // at most two rounds ahead of the warming passes: left to run freely they take their locks
    // again before a waiting pass gets them, and a pass then takes tens of milliseconds.
    u64 refused = 0;
    {
        std::atomic<bool> done{false};
        std::atomic<int> passed{0};
        const auto pace = [&](int& rounds) {
            ++rounds;
            while (!done.load(std::memory_order_relaxed) &&
                   rounds - passed.load(std::memory_order_relaxed) > 2) {
                std::this_thread::yield();
            }
        };
        std::jthread guest([&] {
            for (int rounds = 0; !done.load(std::memory_order_relaxed); pace(rounds)) {
                use_pages();
            }
        });
        std::jthread cold([&] {
            for (int rounds = 0; !done.load(std::memory_order_relaxed); pace(rounds)) {
                mem.HintCold(BackingOffset, Pages * Page, ViewOffset);
                // This hint can run before, during or after the neighbouring view is replaced.
                mem.HintCold(OtherBackingOffset + Pages * Page, Pages * Page, OtherViewOffset);
            }
        });
        std::jthread mapper([&] {
            for (int rounds = 0; !done.load(std::memory_order_relaxed); pace(rounds)) {
                const size_t offset = OtherBackingOffset + (rounds % 2 == 0 ? 0 : Pages * Page);
                mem.Map(OtherViewOffset, offset, Pages * Page, PERMS, HEAP);
                mem.VirtualBasePointer()[OtherViewOffset] = 1;
                mem.Protect(OtherViewOffset, 2 * Page, Common::MemoryPermission::Read);
                mem.Unmap(OtherViewOffset + 2 * Page, 2 * Page, HEAP);
                mem.Unmap(OtherViewOffset, Pages * Page, HEAP);
            }
        });
        for (int pass = 0; pass < 400; ++pass) {
            const auto part = mem.WarmBacking(
                ViewOffset, OtherViewOffset + Pages * Page - ViewOffset, known);
            refused += part.refused;
            passed.store(pass + 1, std::memory_order_relaxed);
        }
        done = true;
    }
    CHECK(refused == 0);

    use_pages();
    mem.HintCold(BackingOffset, Pages * Page, ViewOffset);
    stats = mem.WarmBacking(ViewOffset, Pages * Page, known);
    CHECK(stats.touched == 0);
    for (size_t page = 0; page < Pages; ++page) {
        CHECK(!IsResident(backing + page * Page));
    }
    for (size_t page = 0; page < Pages; ++page) {
        const u8 value = view[page * Page];
        CHECK(value == static_cast<u8>(page + 1));
    }
}

// The zero-page pass with EDEN_NX2_WARM_VIEW: pages holding zeros leave the working set through
// their view and their backing, a page with data stays in through both, and WarmBacking brings
// none of the zero pages back.
TEST_CASE("HostMemory: Trim zero pages after WarmBacking", "[common]") {
    constexpr size_t Page = 0x1000;
    const WarmViewOn warm_view;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    REQUIRE(mem.WarmsViews());
    mem.Map(0x10000, 0x100000, 2 * Page, PERMS, HEAP);
    mem.Map(0x12000, 0x200000, Page, PERMS, HEAP);
    mem.Map(0x13000, 0x300000, Page, PERMS, HEAP);
    u8* const view = mem.VirtualBasePointer() + 0x10000;
    u8* const backing = mem.BackingBasePointer();
    std::memset(view, 0, Page);
    std::memset(view + Page, 0x5a, Page);
    std::memset(view + 2 * Page, 0, 2 * Page);
    std::vector<u64> known(BACKING_SIZE / Page / 64 + 1);
    auto stats = mem.WarmBacking(0x10000, 4 * Page, known);
    REQUIRE(stats.touched == 4);
    REQUIRE(IsResident(backing + 0x100000));
    REQUIRE(IsResident(backing + 0x100000 + Page));
    REQUIRE(IsResident(backing + 0x200000));
    REQUIRE(IsResident(backing + 0x300000));

    const u64 epoch = mem.ColdEpoch();
    const auto [looked_at, trimmed] = mem.TrimZeroPages();
    CHECK(looked_at >= 8 * Page);
    CHECK(trimmed >= 6 * Page);
    // Once for the pass's backing pages, however many unlock calls it made (five here, two of
    // them for view pages).
    CHECK(mem.ColdEpoch() == epoch + 1);
    CHECK(!IsResident(view));
    CHECK(!IsResident(view + 2 * Page));
    CHECK(!IsResident(view + 3 * Page));
    CHECK(!IsResident(backing + 0x100000));
    CHECK(!IsResident(backing + 0x200000));
    CHECK(!IsResident(backing + 0x300000));
    CHECK(IsResident(view + Page));
    CHECK(IsResident(backing + 0x100000 + Page));

    std::fill(known.begin(), known.end(), u64{0});
    stats = mem.WarmBacking(0x10000, 4 * Page, known);
    CHECK(stats.asked == 4);
    CHECK(stats.resident == 1);
    CHECK(stats.touched == 0);
    CHECK(!IsResident(backing + 0x100000));

    const auto all = [](const u8* page, u8 value) {
        return std::all_of(page, page + Page, [value](u8 byte) { return byte == value; });
    };
    CHECK(all(view, 0));
    CHECK(all(view + Page, 0x5a));
    CHECK(all(view + 2 * Page, 0));
    CHECK(all(view + 3 * Page, 0));
}

TEST_CASE("HostMemory: HintCold takes out pages that lie in more than one view", "[common]") {
    constexpr size_t Page = 0x1000;
    constexpr size_t Pages = 4;
    constexpr size_t ViewOffset = 0x280000;
    constexpr size_t BackingOffset = 0x880000;
    const WarmViewOn warm_view;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    // Two views next to each other over backing pages next to each other: one range for a hint,
    // but not one the host unlocks in one call.
    mem.Map(ViewOffset, BackingOffset, 2 * Page, PERMS, HEAP);
    mem.Map(ViewOffset + 2 * Page, BackingOffset + 2 * Page, 2 * Page, PERMS, HEAP);
    volatile u8* const view = mem.VirtualBasePointer() + ViewOffset;
    const u8* const view_pages = mem.VirtualBasePointer() + ViewOffset;
    const u8* const backing = mem.BackingBasePointer() + BackingOffset;
    std::vector<u64> known(BACKING_SIZE / Page / 64 + 1);

    for (size_t page = 0; page < Pages; ++page) {
        view[page * Page] = static_cast<u8>(page + 1);
    }
    auto stats = mem.WarmBacking(ViewOffset, Pages * Page, known);
    CHECK(stats.touched == Pages);
    mem.HintCold(BackingOffset, Pages * Page, ViewOffset);
    for (size_t page = 0; page < Pages; ++page) {
        CHECK(!IsResident(view_pages + page * Page));
        CHECK(!IsResident(backing + page * Page));
    }
    stats = mem.WarmBacking(ViewOffset, Pages * Page, known);
    CHECK(stats.asked == Pages);
    CHECK(stats.touched == 0);

    // The same with a page in the middle that is not mapped any more.
    mem.Unmap(ViewOffset + Page, Page, HEAP);
    for (size_t page = 0; page < Pages; ++page) {
        if (page != 1) {
            view[page * Page] = static_cast<u8>(page + 1);
        }
    }
    mem.HintCold(BackingOffset, Pages * Page, ViewOffset);
    for (size_t page = 0; page < Pages; ++page) {
        if (page != 1) {
            CHECK(!IsResident(view_pages + page * Page));
        }
        CHECK(!IsResident(backing + page * Page));
    }
    stats = mem.WarmBacking(ViewOffset, Pages * Page, known);
    CHECK(stats.touched == 0);
    for (size_t page = 0; page < Pages; ++page) {
        if (page != 1) {
            const u8 value = view[page * Page];
            CHECK(value == static_cast<u8>(page + 1));
        }
    }

    // The hint was queued before the hole was filled with a different backing page. Neither
    // the whole range nor a hint for that page alone may take the replacement view out.
    constexpr size_t Replacement = 0x980000;
    mem.Map(ViewOffset + Page, Replacement, Page, PERMS, HEAP);
    view[Page] = 42;
    REQUIRE(IsResident(view_pages + Page));
    mem.HintCold(BackingOffset, Pages * Page, ViewOffset);
    CHECK(!IsResident(view_pages));
    CHECK(IsResident(view_pages + Page));
    CHECK(!IsResident(view_pages + 2 * Page));
    CHECK(!IsResident(view_pages + 3 * Page));
    mem.HintCold(BackingOffset + Page, Page, ViewOffset + Page);
    CHECK(IsResident(view_pages + Page));
    mem.HintCold(Replacement, Page, ViewOffset + Page);
    CHECK(!IsResident(view_pages + Page));
    CHECK(view[Page] == 42);
}

TEST_CASE("HostMemory: A failed working set query after a partial lock", "[common]") {
    constexpr size_t Page = 0x1000;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    u8* const backing = mem.BackingBasePointer();
    for (const bool fail_single : {false, true}) {
        // Refuse a run after locking just its first page. A reader brought in the second.
        // Both are written: a reserved section commits from the page written to the end of its
        // 64 KiB, not the pages before it, and a page that is not committed cannot be locked.
        backing[0] = 1;
        backing[Page] = 42;
        VirtualUnlock(backing, Page); // Not locked: takes the first page out again
        REQUIRE(IsResident(backing + Page));
        bool locked = false;
        DWORD lock_error = ERROR_SUCCESS;
        const auto refuse = [&](void* address, size_t length) {
            if (length > Page) {
                locked = VirtualLock(address, Page) != 0;
                lock_error = locked ? ERROR_SUCCESS : GetLastError();
                SetLastError(ERROR_WORKING_SET_QUOTA);
                return false;
            }
            return VirtualLock(address, length) != 0;
        };
        size_t queries = 0;
        const auto query = [&](HANDLE process, PSAPI_WORKING_SET_EX_INFORMATION* info,
                               DWORD bytes) -> BOOL {
            ++queries;
            if (fail_single || bytes > sizeof(*info)) {
                info->VirtualAddress = nullptr;
                SetLastError(ERROR_BAD_LENGTH);
                return FALSE;
            }
            return K32QueryWorkingSetEx(process, info, bytes);
        };
        const bool result =
            Common::HostMemoryDetail::MakeResident(backing, 2 * Page, Page, refuse, query);
        const DWORD error = GetLastError();
        CAPTURE(fail_single, lock_error);
        REQUIRE(locked);
        CHECK(!result);
        CHECK(error == ERROR_WORKING_SET_QUOTA);
        CHECK(queries == 3);
        CHECK(!IsLocked(backing));
        CHECK(!IsLocked(backing + Page));
        CHECK(IsResident(backing));
        CHECK(IsResident(backing + Page));
        CHECK(backing[0] == 1);
        CHECK(backing[Page] == 42);
    }

    // Both queries fail and the fallback lock is refused. The reader's page must stay.
    backing[Page] = 42;
    REQUIRE(IsResident(backing + Page));
    const auto refuse_all = [&](void*, size_t) {
        SetLastError(ERROR_WORKING_SET_QUOTA);
        return false;
    };
    const auto fail_query = [&](HANDLE, PSAPI_WORKING_SET_EX_INFORMATION* info, DWORD) -> BOOL {
        info->VirtualAddress = nullptr;
        SetLastError(ERROR_BAD_LENGTH);
        return FALSE;
    };
    const bool refused =
        Common::HostMemoryDetail::MakeResident(backing, 2 * Page, Page, refuse_all, fail_query);
    const DWORD error = GetLastError();
    CHECK(!refused);
    CHECK(error == ERROR_WORKING_SET_QUOTA);
    CHECK(!IsLocked(backing));
    CHECK(!IsLocked(backing + Page));
    CHECK(IsResident(backing + Page));
    CHECK(backing[Page] == 42);
}

TEST_CASE("HostMemory: WarmBacking leaves nothing locked and takes nothing out when the host "
          "refuses to lock",
          "[common]") {
    constexpr size_t Page = 0x1000;
    constexpr size_t Pages = 48;
    constexpr size_t ResidentBegin = 32; // Pages 32 to 39 are resident through the backing before
    constexpr size_t ResidentEnd = 40;
    constexpr size_t ViewOffset = 0x300000;
    constexpr size_t BackingOffset = 0x900000;
    constexpr size_t ProbeOffset = 0xa00000; // Backing no view maps
    constexpr size_t ProbePages = 16;        // As many as WarmBacking locks in one call at first
    const WarmViewOn warm_view;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    mem.Map(ViewOffset, BackingOffset, Pages * Page, PERMS, HEAP);
    u8* const view = mem.VirtualBasePointer() + ViewOffset;
    u8* const backing = mem.BackingBasePointer() + BackingOffset;
    u8* const probe = mem.BackingBasePointer() + ProbeOffset;

    // What WarmBacking and the checks below rest on: the host reports a locked page as locked,
    // and a page stays resident when it is unlocked.
    probe[0] = 1;
    REQUIRE(VirtualLock(probe, Page) != 0);
    const bool reported_locked = IsLocked(probe);
    REQUIRE(VirtualUnlock(probe, Page) != 0);
    REQUIRE(reported_locked);
    REQUIRE(!IsLocked(probe));
    REQUIRE(IsResident(probe));

    // A process may hold fewer pages locked than its minimum working set: with the smallest one
    // the host takes, 20 pages, it should refuse 16 at once. Put back when this block ends.
    struct WorkingSetLimits {
        SIZE_T minimum{};
        SIZE_T maximum{};
        DWORD flags{};
        bool changed{};
        ~WorkingSetLimits() {
            if (changed) {
                SetProcessWorkingSetSizeEx(GetCurrentProcess(), minimum, maximum, flags);
            }
        }
    };
    SIZE_T minimum_before{};
    Common::HostMemory::WarmStats stats{};
    DWORD refusal{};
    size_t left_locked = 0;
    const char* skip_reason = nullptr;
    // Asked about before the limits are put back: putting them back can take pages out.
    bool locked_after[Pages]{};
    bool resident_after[Pages]{};
    std::vector<u64> known(BACKING_SIZE / Page / 64 + 1);
    {
        WorkingSetLimits limits;
        REQUIRE(GetProcessWorkingSetSizeEx(GetCurrentProcess(), &limits.minimum, &limits.maximum,
                                           &limits.flags) != 0);
        minimum_before = limits.minimum;
        if (!SetProcessWorkingSetSizeEx(GetCurrentProcess(), 20 * Page, limits.maximum,
                                        limits.flags)) {
            SKIP("The minimum working set could not be made smaller");
        }
        limits.changed = true;

        // On pages of their own, so that the pages asked about below are as they were.
        u8* const refused = probe + ProbePages * Page;
        refused[0] = 1; // Committed, all 64 KiB: only the limit can refuse them
        if (VirtualLock(refused, ProbePages * Page)) {
            VirtualUnlock(refused, ProbePages * Page);
            // Not SKIP here: the check below that the minimum is back must still run.
            skip_reason = "The host locks 16 pages even with the smallest minimum working set";
        } else {
            refusal = GetLastError();
            // The host does not say whether a refused call locked a part of its range.
            for (size_t page = 0; page < ProbePages; ++page) {
                if (IsLocked(refused + page * Page)) {
                    ++left_locked;
                    VirtualUnlock(refused + page * Page, Page);
                }
            }

            // Set up only now: making the minimum working set smaller takes pages out of it.
            // Every view page resident, and of the backing pages exactly 32 to 39: a read can
            // bring in pages next to the one read, so the others are taken out again.
            for (size_t page = 0; page < Pages; ++page) {
                view[page * Page] = static_cast<u8>(page + 1);
            }
            for (size_t page = ResidentBegin; page < ResidentEnd; ++page) {
                const u8 value = backing[page * Page];
                REQUIRE(value == static_cast<u8>(page + 1));
            }
            VirtualUnlock(backing, ResidentBegin * Page);
            VirtualUnlock(backing + ResidentEnd * Page, (Pages - ResidentEnd) * Page);
            for (size_t page = 0; page < Pages; ++page) {
                REQUIRE(IsResident(view + page * Page));
                REQUIRE(IsResident(backing + page * Page) ==
                        (page >= ResidentBegin && page < ResidentEnd));
            }

            stats = mem.WarmBacking(ViewOffset, Pages * Page, known);
            for (size_t page = 0; page < Pages; ++page) {
                locked_after[page] = IsLocked(backing + page * Page);
                resident_after[page] = IsResident(backing + page * Page);
            }
        }
    }
    SIZE_T minimum_after{};
    SIZE_T maximum_after{};
    DWORD flags_after{};
    REQUIRE(GetProcessWorkingSetSizeEx(GetCurrentProcess(), &minimum_after, &maximum_after,
                                       &flags_after) != 0);
    CHECK(minimum_after == minimum_before);
    if (skip_reason != nullptr) {
        SKIP(skip_reason);
    }
    // tests -s shows it.
    SUCCEED("A call for 16 pages was refused with error "
            << refusal << " and left " << left_locked << " of them locked");

    const size_t wanted = Pages - (ResidentEnd - ResidentBegin);
    CHECK(stats.asked == Pages);
    CHECK(stats.resident == ResidentEnd - ResidentBegin);
    CHECK(stats.touched + stats.refused == wanted);
    size_t brought_in = 0;
    for (size_t page = 0; page < Pages; ++page) {
        CHECK(!locked_after[page]);
        if (page >= ResidentBegin && page < ResidentEnd) {
            CHECK(resident_after[page]);
        } else if (resident_after[page]) {
            ++brought_in;
        }
    }
    CHECK(brought_in >= stats.touched);
    CHECK(brought_in <= wanted);
    for (size_t page = 0; page < Pages; ++page) {
        const u8 value = backing[page * Page];
        CHECK(value == static_cast<u8>(page + 1));
    }
}

// What a caller of WarmBacking knows is dropped piece by piece (16 MiB of backing): only where a
// cold hint or the zero-page pass took backing pages out.
TEST_CASE("HostMemory: DropCold clears only the pieces that pages were taken out of", "[common]") {
    constexpr size_t Page = 0x1000;
    constexpr size_t Piece = size_t{1} << HostMemory::ColdPieceBits;
    constexpr size_t NearView = 0x40000;
    constexpr size_t NearBacking = 0x600000; // Piece 0
    constexpr size_t FarView = 0x80000;
    constexpr size_t FarBacking = 3 * Piece;
    constexpr size_t EdgeView = 0xc0000;
    constexpr size_t EdgeBacking = 6 * Piece - Page; // The last page of piece 5, the first of 6
    const WarmViewOn warm_view;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    REQUIRE(mem.WarmsViews());
    std::vector<u64> known(BACKING_SIZE / Page / 64 + 1);
    const auto is_known = [&](size_t backing_offset) {
        const size_t page = backing_offset / Page;
        return ((known[page / 64] >> (page % 64)) & 1) != 0;
    };
    for (const auto& [view_offset, backing_offset] :
         {std::pair{NearView, NearBacking}, std::pair{FarView, FarBacking},
          std::pair{EdgeView, EdgeBacking}}) {
        mem.Map(view_offset, backing_offset, 2 * Page, PERMS, HEAP);
        u8* const view = mem.VirtualBasePointer() + view_offset;
        view[0] = 1;
        view[Page] = 2;
        REQUIRE(mem.WarmBacking(view_offset, 2 * Page, known).touched == 2);
        REQUIRE(is_known(backing_offset));
        REQUIRE(is_known(backing_offset + Page));
    }
    HostMemory::ColdSeen seen{};
    CHECK(mem.DropCold(known, seen) == 0);

    // A hint in piece 3 leaves the others alone.
    mem.HintCold(FarBacking, 2 * Page, FarView);
    CHECK(mem.DropCold(known, seen) == 1);
    CHECK(!is_known(FarBacking));
    CHECK(!is_known(FarBacking + Page));
    CHECK(is_known(NearBacking));
    CHECK(is_known(NearBacking + Page));
    CHECK(is_known(EdgeBacking));
    CHECK(is_known(EdgeBacking + Page));
    CHECK(mem.DropCold(known, seen) == 0);

    // A hint across the end of a piece counts for both.
    mem.HintCold(EdgeBacking, 2 * Page, EdgeView);
    CHECK(mem.DropCold(known, seen) == 2);
    CHECK(!is_known(EdgeBacking));
    CHECK(!is_known(EdgeBacking + Page));
    CHECK(is_known(NearBacking));

    // The zero-page pass takes one view page and its backing page out, in two unlock calls:
    // counted once, for the backing page's piece.
    std::memset(mem.VirtualBasePointer() + NearView, 0, Page);
    u64 epoch = mem.ColdEpoch();
    mem.TrimZeroPages();
    CHECK(mem.ColdEpoch() == epoch + 1);
    CHECK(!IsResident(mem.BackingBasePointer() + NearBacking));
    CHECK(mem.DropCold(known, seen) == 1);
    CHECK(!is_known(NearBacking));

    // A pass that takes nothing out changes nothing.
    epoch = mem.ColdEpoch();
    mem.TrimZeroPages();
    CHECK(mem.ColdEpoch() == epoch);
    CHECK(mem.DropCold(known, seen) == 0);
}

// What WarmBacking takes to bring a page in, in chunks of 256 pages as its caller asks: first
// pages next to each other, then pages on their own. tests "[.warm_backing_benchmark]" runs it.
TEST_CASE("HostMemory: WarmBacking cost per page", "[.warm_backing_benchmark]") {
    constexpr size_t Page = 0x1000;
    constexpr size_t Pages = 16384;
    constexpr size_t ChunkPages = 256;
    constexpr size_t ViewOffset = 0x100000000;
    const WarmViewOn warm_view;
    HostMemory mem(BACKING_SIZE, VIRTUAL_SIZE);
    REQUIRE(mem.BackingBasePointer() != nullptr);
    REQUIRE(mem.WarmsViews());
    // View page n maps backing page n.
    mem.Map(ViewOffset, 0, Pages * Page, PERMS, HEAP);
    u8* const view = mem.VirtualBasePointer() + ViewOffset;
    for (size_t page = 0; page < Pages; ++page) {
        view[page * Page] = 1;
    }
    std::vector<u64> known(BACKING_SIZE / Page / 64 + 1);
    std::vector<size_t> expected(Pages);
    for (size_t page = 0; page < Pages; ++page) {
        expected[page] = page;
    }
    const auto measure = [&](const char* name) {
        u64 brought_in = 0;
        const auto start = std::chrono::steady_clock::now();
        for (size_t page = 0; page < Pages; page += ChunkPages) {
            brought_in += mem.WarmBacking(ViewOffset + page * Page, ChunkPages * Page, known,
                                          std::span<const size_t>{expected}.subspan(page,
                                                                                    ChunkPages))
                              .touched;
        }
        const double us =
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start)
                .count();
        std::printf("%s: %llu pages brought in, %.3f us a page\n", name,
                    static_cast<unsigned long long>(brought_in),
                    brought_in != 0 ? us / static_cast<double>(brought_in) : 0.0);
        return brought_in;
    };
    CHECK(measure("pages next to each other") == Pages);

    // Out again through the backing only, and every second page is not the one meant.
    mem.HintCold(0, Pages * Page, std::nullopt);
    for (size_t page = 1; page < Pages; page += 2) {
        expected[page] = Pages;
    }
    CHECK(measure("pages on their own") == Pages / 2);
}
#endif
