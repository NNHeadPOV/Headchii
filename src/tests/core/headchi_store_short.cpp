// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fritchii_page_flags.h"
#include "common/page_table.h"
#include "common/scope_exit.h"
#include "core/gpu_dirty_memory_manager.h"
#include "core/headchi_store_short.h"

namespace {

namespace Short = Headchii::StoreShort;

constexpr u64 Page = 0x1000;
constexpr u64 NumPages = 4;
constexpr u64 GuestBase = 0x40000;
constexpr std::size_t CoreIndex = 2;

struct FakeDevice {
    [[nodiscard]] u64 TranslationGeneration() const {
        if (move_tracked) {
            // Between the store's first look at the generation and its bytes.
            Core::g_pages_tracked_generation.fetch_add(1);
        }
        return generation;
    }
    u64 generation{1};
    bool move_tracked{};
};

/// A small guest: pages with host memory and device addresses, one dirty manager, and the old way
/// of a store (Core::Memory's WriteToRasterizer with the store memo) in its plainest form.
struct Guest {
    struct alignas(4096) HostPage {
        std::array<u8, Page> bytes{};
    };

    Guest() : host(std::make_unique<HostPage[]>(NumPages * 2)) {
        page_table.Resize(20, 12);
        for (u64 i = 0; i < NumPages; ++i) {
            host_page[i] = i;
            device_page[i] = 0x100 + i;
            Map(i);
        }
        Common::g_store_memo_armed.store(true);
        table.Begin(Short::On, &page_table, this, &Guest::Again, &Guest::Checked);
        table.SetOwner(this);
    }
    ~Guest() {
        Common::g_store_memo_armed.store(was_armed);
    }

    static void Again(void* self, u64 vaddr, std::size_t size, u64) {
        Guest& guest = *static_cast<Guest*>(self);
        ++guest.marked_again;
        guest.Mark(vaddr, size);
    }
    static void Checked(void* self, std::size_t core, u64 vaddr, std::size_t size) {
        Guest& guest = *static_cast<Guest*>(self);
        const auto& last = guest.table.Of(core);
        guest.table.CountCheck(guest.AllMarked(vaddr, size) &&
                               last.device + vaddr == guest.Device(vaddr) &&
                               last.host + vaddr == reinterpret_cast<u64>(guest.Host(vaddr)));
    }

    void Map(u64 index, u16 block = 1) {
        const u64 guest = GuestBase + index * Page;
        auto& entry = page_table.entries.GetAndFault(guest >> 12);
        entry.Store(false, Common::PageType::Memory, block,
                    reinterpret_cast<uintptr_t>(host[host_page[index]].bytes.data()) - guest);
        entry.MarkRasterizerCached();
    }
    void Uncache(u64 index, u16 block = 1) {
        const u64 guest = GuestBase + index * Page;
        page_table.entries.GetAndFault(guest >> 12)
            .Store(false, Common::PageType::Memory, block,
                   reinterpret_cast<uintptr_t>(host[host_page[index]].bytes.data()) - guest);
    }

    [[nodiscard]] static u64 Index(u64 vaddr) {
        return ((vaddr & Short::AddressMask) - GuestBase) / Page;
    }
    [[nodiscard]] u8* Host(u64 vaddr) const {
        return host[host_page[Index(vaddr)]].bytes.data() + (vaddr & (Page - 1));
    }
    [[nodiscard]] u64 Device(u64 vaddr) const {
        return device_page[Index(vaddr)] * Page + (vaddr & (Page - 1));
    }
    [[nodiscard]] bool AllMarked(u64 vaddr, std::size_t size) {
        const u64 device = Device(vaddr);
        return dirty.Overlaps(device, size) &&
               Common::g_collected_write_pages.Any(device, size) &&
               Common::g_watch_write_pages.Any(device, size);
    }

    void Mark(u64 vaddr, std::size_t size) {
        const u64 epoch = Common::g_store_memo_epoch.load();
        const u64 device = Device(vaddr);
        Common::g_watch_write_pages.Mark(device, size);
        dirty.Collect(device, size);
        Common::g_collected_write_pages.Mark(device, size);
        table.Keep(CoreIndex, vaddr, size, Host(vaddr), device, epoch, memory.generation, &memory);
    }

    template <typename T>
    void OldWay(u64 vaddr, const T& data) {
        Mark(vaddr, sizeof(T));
        std::memcpy(Host(vaddr), &data, sizeof(T));
    }
    template <typename T>
    bool ShortWay(u64 vaddr, const T& data) {
        return table.Store(this, CoreIndex, vaddr, data);
    }

    void Gather() {
        std::function<void(PAddr, size_t)> nothing = [](PAddr, size_t) {};
        dirty.Gather(nothing);
    }

    bool was_armed = Common::g_store_memo_armed.load();
    std::unique_ptr<HostPage[]> host;
    std::array<u64, NumPages> host_page{};
    std::array<u64, NumPages> device_page{};
    Common::PageTable page_table;
    Core::GPUDirtyMemoryManager dirty;
    FakeDevice memory;
    Short::Table<FakeDevice> table;
    u64 marked_again{};
};

} // Anonymous namespace

TEST_CASE("Store shortcut: the switch's values", "[core][headchi_store_short]") {
    REQUIRE(Short::ModeFrom(nullptr) == Short::Off);
    REQUIRE(Short::ModeFrom("") == Short::Off);
    REQUIRE(Short::ModeFrom("0") == Short::Off);
    REQUIRE(Short::ModeFrom("1") == Short::On);
    REQUIRE(Short::ModeFrom("2") == Short::Check);
    REQUIRE(Short::ModeFrom("3") == Short::Off);
    REQUIRE(Short::ModeFrom("10") == Short::Off);
}

TEST_CASE("Store shortcut: only the block of the last marked store", "[core][headchi_store_short]") {
    Guest guest;
    const u64 at = GuestBase + 0x140;
    REQUIRE_FALSE(guest.ShortWay(at, u64{1})); // nothing kept yet

    guest.OldWay(at, u64{1});
    REQUIRE(guest.ShortWay(at + 8, u64{0x1122334455667788}));
    u64 landed{};
    std::memcpy(&landed, guest.Host(at + 8), sizeof(landed));
    REQUIRE(landed == 0x1122334455667788);
    REQUIRE(guest.ShortWay(at + 0x3f, u8{7}));
    REQUIRE(*guest.Host(at + 0x3f) == 7);
    REQUIRE(guest.ShortWay(at + 0x30, std::array<u64, 2>{3, 4}));
    std::memcpy(&landed, guest.Host(at + 0x38), sizeof(landed));
    REQUIRE(landed == 4);
    REQUIRE(guest.table.Served() == 3);

    REQUIRE_FALSE(guest.ShortWay(at - 1, u8{1}));                 // the block before
    REQUIRE_FALSE(guest.ShortWay(at + 0x40, u8{1}));              // the block after
    REQUIRE_FALSE(guest.ShortWay(at + 0x3c, u64{1}));             // half in it
    REQUIRE_FALSE(guest.table.Store(nullptr, CoreIndex, at, u64{1}));    // another process
    REQUIRE_FALSE(guest.table.Store(&guest, CoreIndex + 1, at, u64{1})); // another core
    REQUIRE_FALSE(guest.table.Store(&guest, 99, at, u64{1}));            // no core
    REQUIRE(guest.table.Served() == 3);

    // A store over a block border keeps nothing.
    guest.OldWay(at + 0x3c, u64{1});
    REQUIRE_FALSE(guest.ShortWay(at, u64{1}));
}

TEST_CASE("Store shortcut: anything that moved sends the store the old way",
          "[core][headchi_store_short]") {
    Guest guest;
    const u64 at = GuestBase + Page + 0x80;

    SECTION("the collected writes were taken") {
        guest.OldWay(at, u64{1});
        guest.Gather();
        REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
        guest.OldWay(at, u64{2});
        REQUIRE(guest.ShortWay(at, u64{3}));
    }
    SECTION("the watch flag was taken") {
        guest.OldWay(at, u64{1});
        REQUIRE(Common::g_watch_write_pages.Take(guest.Device(at)));
        REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
    }
    SECTION("the collected flag was taken") {
        guest.OldWay(at, u64{1});
        REQUIRE(Common::g_collected_write_pages.Take(guest.Device(at)));
        REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
    }
    SECTION("a clear was running at the marks") {
        const Common::StoreMemoClear clear{Common::StoreMemoGatherGen};
        guest.OldWay(at, u64{1});
        REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
    }
    SECTION("the page is not watched any more") {
        guest.OldWay(at, u64{1});
        guest.Uncache(1);
        REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
        guest.table.Keep(CoreIndex, at, 8, guest.Host(at), guest.Device(at),
                         Common::g_store_memo_epoch.load(), 1, &guest.memory);
        REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
    }
    SECTION("the page has other memory behind it") {
        guest.OldWay(at, u64{1});
        guest.host_page[1] = NumPages;
        guest.Map(1, 2);
        REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
    }
    SECTION("the page is gone") {
        guest.OldWay(at, u64{1});
        guest.page_table.entries.ZeroRegion((GuestBase + Page) >> 12, (GuestBase + 2 * Page) >> 12);
        REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
    }
    SECTION("the device map changed") {
        guest.OldWay(at, u64{1});
        ++guest.memory.generation;
        REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
    }
    SECTION("the game ended") {
        guest.OldWay(at, u64{1});
        guest.table.End();
        REQUIRE_FALSE(guest.table.Enabled());
        REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
    }
}

TEST_CASE("Store shortcut: marks again when a cache took pages during the store",
          "[core][headchi_store_short]") {
    Guest guest;
    const u64 at = GuestBase + 0x200;
    guest.OldWay(at, u64{1});
    REQUIRE(guest.ShortWay(at, u64{2}));
    REQUIRE(guest.marked_again == 0);
    guest.memory.move_tracked = true;
    REQUIRE(guest.ShortWay(at, u64{3}));
    REQUIRE(guest.marked_again == 1);
    REQUIRE(*guest.Host(at) == 3);
}

TEST_CASE("Store shortcut: sets the bank check's flag again after the bytes",
          "[core][headchi_store_short]") {
    Guest guest;
    const u64 at = GuestBase + 0x300;
    Common::SetBankMarks(Common::BankMarksBankCheck, true);
    SCOPE_EXIT {
        Common::SetBankMarks(Common::BankMarksBankCheck, false);
    };
    guest.OldWay(at, u64{1});
    // Taken with the epoch unarmed, so the store itself does not hear of it.
    Common::g_store_memo_armed.store(false);
    REQUIRE(Common::g_collected_write_pages.Take(guest.Device(at)));
    Common::g_store_memo_armed.store(true);
    REQUIRE(guest.ShortWay(at, u64{2}));
    REQUIRE(Common::g_collected_write_pages.Any(guest.Device(at), 8));
    REQUIRE(Common::UniformKeepPages::t_stores.count == 0);
}

TEST_CASE("Store shortcut: check mode stores nothing and compares", "[core][headchi_store_short]") {
    Guest guest;
    guest.table.Begin(Short::Check, &guest.page_table, &guest, &Guest::Again, &Guest::Checked);
    guest.table.SetOwner(&guest);
    const u64 at = GuestBase + 0x80;
    guest.OldWay(at, u64{1});
    REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
    REQUIRE(*guest.Host(at) == 1);
    REQUIRE(guest.table.Checked() == 1);
    REQUIRE(guest.table.Differ() == 0);
    guest.device_page[0] += 0x10; // a device map change nobody announced
    REQUIRE_FALSE(guest.ShortWay(at, u64{2}));
    REQUIRE(guest.table.Differ() == 1);
    REQUIRE(guest.table.Served() == 0);
}

TEST_CASE("Store shortcut: a random mix leaves the old way's bytes and marks",
          "[core][headchi_store_short]") {
    Guest guest;
    std::mt19937 random{20261224};
    std::vector<u8> expected(NumPages * 2 * Page);
    const auto pick = [&](u32 count) { return static_cast<u32>(random() % count); };
    u64 vaddr = GuestBase;
    u16 block = 1;
    bool all_marked = true;
    bool all_landed = true;
    for (u32 step = 0; step < 200'000; ++step) {
        const u32 what = pick(100);
        const u64 index = pick(NumPages);
        if (what < 3) {
            guest.Gather();
        } else if (what == 3) {
            (void)Common::g_watch_write_pages.Take(guest.device_page[index] * Page);
        } else if (what == 4) {
            (void)Common::g_collected_write_pages.Take(guest.device_page[index] * Page);
        } else if (what == 5) {
            guest.host_page[index] = index + (pick(2) != 0 ? NumPages : 0);
            guest.Map(index, ++block);
        } else if (what == 6) {
            guest.device_page[index] = 0x100 + index + NumPages * pick(3);
            ++guest.memory.generation;
        } else {
            if (pick(6) == 0) {
                vaddr = GuestBase + pick(NumPages * Page - 32);
            } else {
                vaddr = (std::min)(vaddr + 8 * pick(3), GuestBase + NumPages * Page - 32);
            }
            const auto store = [&](const auto& data) {
                const bool is_short = guest.ShortWay(vaddr, data);
                if (is_short) {
                    all_marked &= guest.AllMarked(vaddr, sizeof(data));
                } else if ((vaddr & (Page - 1)) + sizeof(data) <= Page) {
                    guest.OldWay(vaddr, data);
                } else {
                    return;
                }
                const u64 offset = static_cast<u64>(guest.Host(vaddr) - guest.host[0].bytes.data());
                std::memcpy(expected.data() + offset, &data, sizeof(data));
                all_landed &= std::memcmp(guest.Host(vaddr), &data, sizeof(data)) == 0;
            };
            switch (pick(4)) {
            case 0:
                store(static_cast<u8>(random()));
                break;
            case 1:
                store(static_cast<u32>(random()));
                break;
            case 2:
                store(u64{random()} << 32 | random());
                break;
            default:
                store(std::array<u64, 2>{random(), random()});
                break;
            }
        }
    }
    REQUIRE(all_marked);
    REQUIRE(all_landed);
    REQUIRE(std::memcmp(expected.data(), guest.host[0].bytes.data(), expected.size()) == 0);
    REQUIRE(guest.table.Served() > 20'000);
}
