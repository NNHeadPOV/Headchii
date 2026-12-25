// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <random>
#include <span>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/land_touch.h"

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

using namespace VideoCommon;
using LandTouch::Run;

namespace {

constexpr size_t Page = LandTouch::PageBytes;

/// Page aligned memory of noise.
struct Memory {
    size_t pages;
    std::unique_ptr<u8[], void (*)(u8*)> host;

    explicit Memory(size_t count, u32 seed = 3)
        : pages{count}, host{static_cast<u8*>(::operator new(count * Page, std::align_val_t{Page})),
                             [](u8* p) { ::operator delete(p, std::align_val_t{Page}); }} {
        std::mt19937 random{seed};
        std::generate_n(host.get(), count * Page, [&] { return static_cast<u8>(random()); });
    }
    std::vector<u8> All() const {
        return {host.get(), host.get() + pages * Page};
    }
};

std::shared_ptr<LandTouch::Job> Whole(const Memory& memory, bool write, bool check) {
    return std::make_shared<LandTouch::Job>(
        std::vector<Run>{Run{memory.host.get(), static_cast<u32>(memory.pages)}}, write, check);
}

constexpr auto PlentyOfRam = [] { return u64{0}; }; // not known: no limit
constexpr auto NoBack = [](u64, u64) { return LandTouch::Backed{}; };

u32 TouchedOf(const LandTouch::Entry& entry) {
    u32 touched = 0;
    for (const auto& job : entry.game) {
        touched += job->Touched();
    }
    return touched;
}

} // namespace

TEST_CASE("LandTouch: the switch", "[video_core]") {
    REQUIRE(LandTouch::ParseMode(nullptr) == 0);
    REQUIRE(LandTouch::ParseMode("") == 0);
    REQUIRE(LandTouch::ParseMode("0") == 0);
    for (int mode = 1; mode <= 5; ++mode) {
        const char text[2] = {static_cast<char>('0' + mode), 0};
        REQUIRE(LandTouch::ParseMode(text) == mode);
    }
    REQUIRE(LandTouch::ParseMode("6") == 0);
    REQUIRE(LandTouch::ParseMode("-1") == 0);
    REQUIRE(LandTouch::ParseMode("on") == 0);
    // What each value touches.
    REQUIRE((LandTouch::TouchesGame(1) && LandTouch::TouchesGame(2) && LandTouch::TouchesGame(4)));
    REQUIRE_FALSE(
        (LandTouch::TouchesGame(0) || LandTouch::TouchesGame(3) || LandTouch::TouchesGame(5)));
    REQUIRE((LandTouch::TouchesDownload(3) && LandTouch::TouchesDownload(4)));
    REQUIRE_FALSE((LandTouch::TouchesDownload(1) || LandTouch::TouchesDownload(2) ||
                   LandTouch::TouchesDownload(5)));
    REQUIRE((LandTouch::AsksPresent(2) && LandTouch::AsksPresent(5)));
    REQUIRE_FALSE(
        (LandTouch::AsksPresent(1) || LandTouch::AsksPresent(3) || LandTouch::AsksPresent(4)));
}

TEST_CASE("LandTouch: a touch changes no byte", "[video_core]") {
    for (const bool write : {false, true}) {
        for (const bool check : {false, true}) {
            Memory memory{97};
            const auto before = memory.All();
            const auto job = Whole(memory, write, check);
            job->Work();
            REQUIRE(job->Touched() == 97);
            REQUIRE(job->Changed() == 0);
            REQUIRE(memory.All() == before);
        }
    }
}

TEST_CASE("LandTouch: a write of another thread to the touched byte is not lost", "[video_core]") {
    // The game may store to the very byte that is touched. A touch that read the byte and stored
    // it again would lose such stores; this one must not lose a single one.
    Memory memory{1};
    u8* const byte = memory.host.get();
    *byte = 0;
    constexpr u32 Adds = 2'000'000;
    std::atomic<bool> go{};
    std::atomic<bool> over{};
    std::thread game{[&] {
        while (!go) {
        }
        for (u32 i = 0; i < Adds; ++i) {
            std::atomic_ref<u8>{*byte}.fetch_add(1, std::memory_order_relaxed);
        }
        over = true;
    }};
    go = true;
    u64 touches = 0;
    while (!over) {
        LandTouch::TouchForWrite(byte);
        ++touches;
    }
    game.join();
    REQUIRE(touches > 0);
    REQUIRE(*byte == static_cast<u8>(Adds));
}

TEST_CASE("LandTouch: the host pages of a range", "[video_core]") {
    Memory memory{16};
    u8* const host = memory.host.get();
    // GPU page n is host page table[n]; -1: no memory.
    const std::vector<int> table{0, 1, 2, -1, 9, 10, 4, 3, 3, 5};
    const auto pointer = [&](u64 address) -> u8* {
        const int page = table[address / Page];
        return page < 0 ? nullptr : host + size_t(page) * Page + address % Page;
    };
    const auto runs = LandTouch::FindRuns(0, table.size() * Page, pointer);
    // 0-2, a hole, 9-10, 4, 3, 3 again (the same memory twice), 5.
    REQUIRE(runs.size() == 6);
    REQUIRE((runs[0].first == host && runs[0].pages == 3));
    REQUIRE((runs[1].first == host + 9 * Page && runs[1].pages == 2));
    REQUIRE((runs[2].first == host + 4 * Page && runs[2].pages == 1));
    REQUIRE((runs[3].first == host + 3 * Page && runs[3].pages == 1));
    REQUIRE((runs[4].first == host + 3 * Page && runs[4].pages == 1));
    REQUIRE((runs[5].first == host + 5 * Page && runs[5].pages == 1));
    REQUIRE(LandTouch::PagesOf(runs) == 9);

    // Not at the start of a page: the first and the last page count, none outside.
    const auto inner = LandTouch::FindRuns(Page + 700, Page + 1, pointer);
    REQUIRE(inner.size() == 1);
    REQUIRE((inner[0].first == host + Page && inner[0].pages == 2));
    const auto one = LandTouch::FindRuns(Page + 700, 100, pointer);
    REQUIRE((one.size() == 1 && one[0].first == host + Page && one[0].pages == 1));
    const auto to_end = LandTouch::FindRuns(Page + 700, Page - 700, pointer);
    REQUIRE((to_end.size() == 1 && to_end[0].pages == 1));
    REQUIRE(LandTouch::FindRuns(0, 0, pointer).empty());
    // Only memory without host pages.
    REQUIRE(LandTouch::FindRuns(3 * Page, Page, pointer).empty());
}

TEST_CASE("LandTouch: pages of a range, and a range in pieces", "[video_core]") {
    REQUIRE(LandTouch::PagesIn(0, 0) == 0);
    REQUIRE(LandTouch::PagesIn(5 * Page, 3 * Page) == 3);
    REQUIRE(LandTouch::PagesIn(5 * Page + 1, 3 * Page) == 4);
    REQUIRE(LandTouch::PagesIn(5 * Page + 700, Page - 700) == 1);
    REQUIRE(LandTouch::PagesIn(0x81282ee000, 15360 * 1024) == 3840);

    Memory memory{100};
    u8* const host = memory.host.get();
    const std::vector<Run> runs{{host + 40 * Page, 31}, {host, 7}, {host + 90 * Page, 1}};
    const auto in_order = [](std::span<const Run> of) {
        std::vector<u8*> pages;
        for (const Run& run : of) {
            for (u32 page = 0; page < run.pages; ++page) {
                pages.push_back(run.first + page * Page);
            }
        }
        return pages;
    };
    for (const size_t parts : {1, 2, 4, 39, 50}) {
        const auto pieces = LandTouch::Split(runs, parts);
        REQUIRE((!pieces.empty() && pieces.size() <= parts));
        std::vector<Run> joined;
        for (const auto& piece : pieces) {
            REQUIRE(LandTouch::PagesOf(piece) <= (39 + parts - 1) / parts);
            REQUIRE(LandTouch::PagesOf(piece) != 0);
            joined.insert(joined.end(), piece.begin(), piece.end());
        }
        // Every page once, in the same order.
        REQUIRE((in_order(joined) == in_order(runs)));
    }
    REQUIRE(LandTouch::Split({}, 4).empty());
}

TEST_CASE("LandTouch: a picture whose memory does not exist when it is queued", "[video_core]") {
    // As nx2:gpu does it: blocks of 1024 pages, none with memory at first.
    constexpr size_t Block = 1024 * Page;
    Memory memory{3 * 1024};
    std::fill_n(memory.host.get(), 3 * Block, u8{0});
    const auto before = memory.All();
    std::array<bool, 3> has{};
    u32 ready = 3;
    u32 asked = 0;
    const auto pointer = [&](u64 address) {
        return has[address / Block] ? memory.host.get() + address : nullptr;
    };
    const auto back = [&](u64 address, u64 size) {
        ++asked;
        LandTouch::Backed out{};
        for (u64 block = address / Block; block <= (address + size - 1) / Block; ++block) {
            if (has[block]) {
                continue;
            }
            if (ready == 0) {
                ++out.left;
                continue;
            }
            --ready;
            has[block] = true;
            ++out.given;
        }
        return out;
    };
    constexpr u64 Address = 300 * Page;
    constexpr size_t Bytes = 1500 * Page; // blocks 0 and 1; 2 is none of its business
    LandTouch::Lander lander;
    LandTouch::Entry entry;

    SECTION("it gets its memory and every page is touched") {
        lander.Queued(entry, 2, Address, Bytes, {}, pointer, back, PlentyOfRam);
        REQUIRE((asked == 1 && has[0] && has[1] && !has[2]));
        REQUIRE((entry.no_memory == 1500 && entry.backed.given == 2 && entry.backed.left == 0));
        REQUIRE(entry.game.size() == LandTouch::Helpers);
        // Only its own pages, although its blocks have more.
        for (const auto& job : entry.game) {
            for (const Run& run : job->runs) {
                REQUIRE((run.first >= memory.host.get() + Address));
                REQUIRE((run.first + run.pages * Page <= memory.host.get() + Address + Bytes));
            }
        }
        lander.WaitIdle();
        auto store = lander.BeforeStore(entry, 2, Address, Bytes, pointer);
        REQUIRE((store.covers == 1500 && store.pages == 1500 && store.ahead == 1500));
        REQUIRE((store.no_memory == 0 && store.changed == 0));
        REQUIRE((store.through_ns > 0 && store.waited_ns >= store.through_ns));
        lander.AfterStore(store, 1);
        lander.Left(entry);
        REQUIRE((lander.counts.no_memory == 1500 && lander.counts.blocks_given == 2));
        REQUIRE((lander.counts.blocks_left == 0 && lander.counts.store_no_memory == 0));
        // The next time there is nothing to give.
        lander.Queued(entry, 2, Address, Bytes, {}, pointer, back, PlentyOfRam);
        REQUIRE((asked == 1 && entry.no_memory == 0 && entry.backed.given == 0));
        lander.Left(entry);
    }

    SECTION("not enough ready: the rest is left to the store, and said") {
        ready = 1;
        lander.Queued(entry, 1, Address, Bytes, {}, pointer, back, PlentyOfRam);
        REQUIRE((has[0] && !has[1]));
        REQUIRE((entry.backed.given == 1 && entry.backed.left == 1));
        lander.WaitIdle();
        auto store = lander.BeforeStore(entry, 1, Address, Bytes, pointer);
        REQUIRE((store.covers == 1500 && store.pages == 724 && store.ahead == 724));
        REQUIRE((store.present == -1 && store.no_memory == -1)); // =1 does not ask
        lander.Left(entry);
        REQUIRE(lander.counts.blocks_left == 1);
    }

    SECTION("none ready: nothing is touched, the store is as without the switch") {
        ready = 0;
        lander.Queued(entry, 2, Address, Bytes, {}, pointer, back, PlentyOfRam);
        REQUIRE((entry.game.empty() && entry.no_memory == 1500 && entry.backed.left == 2));
        REQUIRE((lander.AheadBytes() == 0 && lander.counts.queued == 0));
        auto store = lander.BeforeStore(entry, 2, Address, Bytes, pointer);
        REQUIRE((store.covers == 1500 && store.pages == 0 && store.ahead == 0));
        REQUIRE((store.no_memory == 1500 && !store.handed && store.through_ns == -1));
        lander.AfterStore(store, 1);
        lander.Left(entry);
        REQUIRE(lander.counts.store_no_memory == 1500);
    }

    SECTION("measuring, the download buffer only, or refused: no memory is given") {
        lander.Queued(entry, 5, Address, Bytes, {}, pointer, back, PlentyOfRam);
        REQUIRE((entry.game.empty() && entry.no_memory == 1500));
        auto store = lander.BeforeStore(entry, 5, Address, Bytes, pointer);
        REQUIRE((store.covers == 1500 && store.pages == 0 && store.no_memory == 1500));
        lander.Left(entry);
        lander.Queued(entry, 3, Address, Bytes, {}, pointer, back, PlentyOfRam);
        REQUIRE(entry.no_memory == -1);
        lander.Left(entry);
        lander.Queued(entry, 1, Address, Bytes, {}, pointer, back,
                      [] { return LandTouch::MinFreeRam - 1; });
        REQUIRE((entry.no_memory == -1 && lander.counts.low_ram == 1));
        lander.Left(entry);
        REQUIRE((asked == 0 && !has[0] && !has[1]));
    }
    REQUIRE(memory.All() == before);
}

TEST_CASE("LandTouch: who gives the memory", "[video_core]") {
    REQUIRE((LandTouch::BackAhead(1, 2).given == 0 && LandTouch::BackAhead(1, 2).left == 0));
    LandTouch::SetBackAhead([](u64 address, u64 size) {
        return LandTouch::Backed{static_cast<u32>(address), static_cast<u32>(size)};
    });
    const auto backed = LandTouch::BackAhead(7, 9);
    LandTouch::SetBackAhead({});
    REQUIRE((backed.given == 7 && backed.left == 9));
    REQUIRE(LandTouch::BackAhead(7, 9).given == 0);
}

TEST_CASE("LandTouch: after Stop nobody is in the pages, and a late start touches none",
          "[video_core]") {
    Memory memory{4096};
    for (int round = 0; round < 200; ++round) {
        const auto job = Whole(memory, true, round % 2 == 0);
        std::thread helper{[job] { job->Work(); }};
        if (round % 3 != 0) {
            std::this_thread::yield();
        }
        const u32 at_stop = job->Stop();
        // Nothing moves after Stop returned.
        REQUIRE(job->Touched() == at_stop);
        helper.join();
        REQUIRE(job->Touched() == at_stop);
        REQUIRE(at_stop <= 4096);
        REQUIRE(at_stop % LandTouch::Batch == 0);
        REQUIRE(job->Stop() == at_stop); // any number of times
    }
    const auto late = Whole(memory, true, false);
    REQUIRE(late->Stop() == 0);
    late->Work();
    REQUIRE(late->Touched() == 0);
}

TEST_CASE("LandTouch: queue, store and give up", "[video_core]") {
    Memory memory{1024}; // 4 MiB
    const auto before = memory.All();
    u8* const host = memory.host.get();
    const auto pointer = [&](u64 address) { return host + address; };
    const size_t bytes = 1024 * Page;
    std::vector<u8> download(bytes + 100, 7);

    SECTION("off and small: nothing is handed over") {
        LandTouch::Lander lander;
        LandTouch::Entry entry;
        lander.Queued(entry, 0, 0, bytes, download, pointer, NoBack, PlentyOfRam);
        lander.Queued(entry, 1, 0, LandTouch::MinBytes - 1, download, pointer, NoBack, PlentyOfRam);
        REQUIRE((entry.queued_at == 0 && entry.no_memory == -1));
        lander.Queued(entry, 5, 0, bytes, download, pointer, NoBack, PlentyOfRam);
        REQUIRE((entry.game.empty() && !entry.download && entry.no_memory == 0));
        REQUIRE(lander.AheadBytes() == 0);
        REQUIRE(lander.counts.queued == 0);
    }

    SECTION("the game's pages, stored after the helper is through") {
        for (const int mode : {1, 2, 4}) {
            LandTouch::Lander lander;
            LandTouch::Entry entry;
            lander.Queued(entry, mode, 0, bytes, download, pointer, NoBack, PlentyOfRam);
            REQUIRE(entry.game.size() == LandTouch::Helpers);
            REQUIRE((entry.download != nullptr) == (mode == 4));
            REQUIRE(lander.AheadBytes() == bytes);
            lander.WaitIdle();
            auto store = lander.BeforeStore(entry, mode, 0, bytes, pointer);
            REQUIRE(store.active);
            REQUIRE((store.pages == 1024 && store.ahead == 1024));
            if (mode == 4) {
                REQUIRE(store.download_pages >= 1024);
                REQUIRE(store.download_ahead == store.download_pages);
            }
            lander.AfterStore(store, 1000);
            lander.Left(entry);
            REQUIRE(lander.AheadBytes() == 0);
            REQUIRE((lander.counts.stores == 1 && lander.counts.late_stores == 0));
            REQUIRE((lander.counts.dropped == 0 && lander.counts.changed == 0));
            REQUIRE(lander.counts.ahead_pages == 1024);
            REQUIRE(memory.All() == before);
        }
    }

    SECTION("the download buffer only") {
        LandTouch::Lander lander;
        LandTouch::Entry entry;
        lander.Queued(entry, 3, 0, bytes, download, pointer, NoBack, PlentyOfRam);
        REQUIRE((entry.game.empty() && entry.download));
        lander.WaitIdle();
        auto store = lander.BeforeStore(entry, 3, 0, bytes, pointer);
        REQUIRE((store.active && store.pages == 0 && !store.handed));
        REQUIRE(store.download_ahead == store.download_pages);
        lander.AfterStore(store, 1);
        lander.Left(entry);
        REQUIRE(lander.counts.late_stores == 0);
    }

    SECTION("given up: counted, and the helper is out before Left returns") {
        LandTouch::Lander lander;
        for (int round = 0; round < 50; ++round) {
            LandTouch::Entry entry;
            lander.Queued(entry, 4, 0, bytes, download, pointer, NoBack, PlentyOfRam);
            const LandTouch::Entry kept = entry;
            lander.Left(entry);
            const u32 touched = TouchedOf(kept);
            const u32 read = kept.download->Touched();
            std::this_thread::yield();
            REQUIRE(TouchedOf(kept) == touched);
            REQUIRE(kept.download->Touched() == read);
            REQUIRE((entry.game.empty() && !entry.download));
            REQUIRE(lander.AheadBytes() == 0);
        }
        REQUIRE(lander.counts.dropped == 50);
        REQUIRE(lander.counts.stores == 0);
        REQUIRE(memory.All() == before);
    }

    SECTION("no more than MaxAheadBytes wait, and none with little RAM") {
        LandTouch::Lander lander;
        const size_t held = LandTouch::MaxAheadBytes / bytes;
        std::vector<LandTouch::Entry> entries(held + 1);
        for (auto& entry : entries) {
            lander.Queued(entry, 1, 0, bytes, download, pointer, NoBack, PlentyOfRam);
        }
        REQUIRE(lander.AheadBytes() == LandTouch::MaxAheadBytes);
        REQUIRE(entries.back().game.empty());
        REQUIRE(lander.counts.over_cap == 1);
        for (auto& entry : entries) {
            lander.Left(entry);
        }
        REQUIRE(lander.AheadBytes() == 0);
        LandTouch::Entry entry;
        lander.Queued(entry, 1, 0, bytes, download, pointer, NoBack,
                      [] { return LandTouch::MinFreeRam - 1; });
        REQUIRE(entry.game.empty());
        REQUIRE(lander.counts.low_ram == 1);
        lander.Queued(entry, 1, 0, bytes, download, pointer, NoBack,
                      [] { return LandTouch::MinFreeRam; });
        REQUIRE(!entry.game.empty());
        lander.Left(entry);
    }

    SECTION("measuring only") {
        LandTouch::Lander lander;
        LandTouch::Entry entry;
        lander.Queued(entry, 5, 0, bytes, download, pointer, NoBack, PlentyOfRam);
        auto store = lander.BeforeStore(entry, 5, 0, bytes, pointer);
        REQUIRE((store.active && store.pages == 1024 && store.ahead == 0 && !store.handed));
#ifdef _WIN32
        REQUIRE(store.present == 1024); // Memory wrote all of them
#else
        REQUIRE(store.present == -1);
#endif
        lander.AfterStore(store, 1);
        lander.Left(entry);
        REQUIRE(lander.counts.late_stores == 0);
#ifdef _WIN32
        REQUIRE((lander.counts.asked == 1024 && lander.counts.not_known == 0));
#endif
        // No answer is counted as no answer, never as present pages.
        const u64 asked = lander.counts.asked;
        const u64 not_known = lander.counts.not_known;
        LandTouch::Store silent{.active = true, .pages = 1024, .ahead = 1024, .handed = true};
        silent.asked = true;
        silent.present = -1;
        lander.AfterStore(silent, 1);
        REQUIRE(lander.counts.not_known == not_known + 1);
        REQUIRE((lander.counts.asked == asked && lander.counts.absent_after_touch == 0));
    }

    SECTION("a cache that goes with write-backs still queued") {
        std::vector<LandTouch::Entry> entries(8);
        {
            LandTouch::Lander lander;
            for (auto& entry : entries) {
                lander.Queued(entry, 4, 0, bytes, download, pointer, NoBack, PlentyOfRam);
            }
        }
        // The helpers are gone: nothing moves any more.
        std::vector<u32> touched;
        for (const auto& entry : entries) {
            touched.push_back(TouchedOf(entry) + entry.download->Touched());
        }
        std::this_thread::yield();
        for (size_t i = 0; i < entries.size(); ++i) {
            REQUIRE(TouchedOf(entries[i]) + entries[i].download->Touched() == touched[i]);
        }
        REQUIRE(memory.All() == before);
    }
}

// The touch must be a store to the page, not a load: a compiler that knows the OR's operand is
// zero may leave the address alone.
#ifdef _WIN32
TEST_CASE("LandTouch: the touch is a write (write watch)", "[video_core]") {
    constexpr size_t Pages = 64;
    void* const memory = VirtualAlloc(nullptr, Pages * Page,
                                      MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    REQUIRE(memory != nullptr);
    // The count since the last call: asking takes the marks off again.
    const auto written = [&] {
        std::vector<void*> addresses(Pages);
        ULONG_PTR count = Pages;
        DWORD granularity = 0;
        REQUIRE(GetWriteWatch(WRITE_WATCH_FLAG_RESET, memory, Pages * Page, addresses.data(),
                              &count, &granularity) == 0);
        return static_cast<size_t>(count);
    };
    REQUIRE(written() == 0);
    LandTouch::Job read{{Run{static_cast<u8*>(memory), Pages}}, false, false};
    // The first touch of a new page counts as written even when it is a read (Windows 11 26300).
    read.Work();
    static_cast<void>(written());
    LandTouch::Job again{{Run{static_cast<u8*>(memory), Pages}}, false, false};
    again.Work();
    REQUIRE(again.Touched() == Pages);
    REQUIRE(written() == 0);
    LandTouch::Job write{{Run{static_cast<u8*>(memory), Pages}}, true, false};
    write.Work();
    REQUIRE(written() == Pages);
    REQUIRE(VirtualFree(memory, 0, MEM_RELEASE));
}
#elif defined(__linux__)
TEST_CASE("LandTouch: the touch is a write (a private page of its own)", "[video_core]") {
    constexpr size_t Pages = 64;
    const int pagemap = open("/proc/self/pagemap", O_RDONLY);
    if (pagemap < 0) {
        SUCCEED("no /proc/self/pagemap here");
        return;
    }
    auto* const memory = static_cast<u8*>(
        mmap(nullptr, Pages * Page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    REQUIRE(memory != MAP_FAILED);
    // Bit 63: present. Bit 56: mapped by this process alone, which the shared page of zeros a
    // read maps is not.
    const auto count = [&](int bit) {
        size_t pages = 0;
        for (size_t i = 0; i < Pages; ++i) {
            u64 entry = 0;
            const auto offset = static_cast<off_t>(
                (reinterpret_cast<uintptr_t>(memory) / Page + i) * sizeof(entry));
            REQUIRE(pread(pagemap, &entry, sizeof(entry), offset) == sizeof(entry));
            pages += (entry >> bit) & 1;
        }
        return pages;
    };
    REQUIRE(count(63) == 0);
    LandTouch::Job read{{Run{memory, Pages}}, false, false};
    read.Work();
    const size_t own_after_read = count(56);
    LandTouch::Job write{{Run{memory, Pages}}, true, false};
    write.Work();
    REQUIRE(count(63) == Pages);
    if (own_after_read == 0) {
        REQUIRE(count(56) == Pages);
    } else {
        SUCCEED("this kernel gives a read a page of its own: nothing to tell apart");
    }
    REQUIRE(munmap(memory, Pages * Page) == 0);
    close(pagemap);
}
#endif

#ifdef _WIN32
// What the first store through a second view of a section costs on this PC, and what is left of it
// after the touch: tests.exe "[.land_touch_timing]". A section as the game's memory is one
// (page file backed), one view the "game" has written through, a second, fresh view for the store.
TEST_CASE("LandTouch timings on a second view", "[.land_touch_timing]") {
    constexpr size_t Bytes = 3840 * Page; // one 2560x1440 picture in the game's layout
    constexpr int Rounds = 12;
    std::vector<u8> picture(Bytes, 0x5a);
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::duration time) {
        return std::chrono::duration<double, std::milli>(time).count();
    };
    // First pages nobody wrote, then pages the game wrote through its own view.
    for (const bool game_wrote : {false, true}) {
        std::array<std::vector<double>, 3> times; // plain store, the touch, store after the touch
        for (int round = 0; round < Rounds * 2; ++round) {
            // A new section every time: its pages are as new as its views.
            const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                                      0, static_cast<DWORD>(Bytes), nullptr);
            REQUIRE(section != nullptr);
            auto* const game = static_cast<u8*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0));
            REQUIRE(game != nullptr);
            if (game_wrote) {
                std::memset(game, round + 1, Bytes);
            }
            auto* const view = static_cast<u8*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0));
            REQUIRE(view != nullptr);
            const bool ahead = (round & 1) != 0;
            if (ahead) {
                LandTouch::Job job{{Run{view, 3840}}, true, false};
                const auto start = Clock::now();
                job.Work();
                times[1].push_back(ms(Clock::now() - start));
            }
            const auto start = Clock::now();
            std::memcpy(view, picture.data(), Bytes);
            times[ahead ? 2 : 0].push_back(ms(Clock::now() - start));
            REQUIRE(std::memcmp(game, picture.data(), Bytes) == 0);
            REQUIRE(UnmapViewOfFile(view));
            REQUIRE(UnmapViewOfFile(game));
            REQUIRE(CloseHandle(section));
        }
        for (auto& list : times) {
            std::sort(list.begin(), list.end());
        }
        std::printf("%s: store %.2f ms; touch %.2f ms on the helper (%.2f us a page), then store "
                    "%.2f ms (medians of %d)\n",
                    game_wrote ? "pages the game wrote" : "pages nobody wrote yet",
                    times[0][Rounds / 2], times[1][Rounds / 2],
                    times[1][Rounds / 2] * 1000.0 / 3840.0, times[2][Rounds / 2], Rounds);
    }
}
#endif
