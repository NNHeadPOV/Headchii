// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <memory>
#include <random>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/buffer_cache/memory_tracker_base.h"
#include "video_core/headchi_bind_walk.h"
#include "video_core/page_filter.h"

namespace {

using namespace Headchii::BindWalk;

constexpr u64 Page = 4096;
constexpr u64 Word = FullWords::WordBytes;

struct ModeScope {
    explicit ModeScope(int mode) : before{Mode()} {
        SetMode(mode);
    }
    ~ModeScope() {
        SetMode(before);
    }
    int before;
};

/// Records what the tracker asks to protect and to release.
struct FakeTracker {
    void UpdatePagesCachedCount(u64 address, size_t size, s32 delta) {
        calls.push_back({address, size, delta});
    }
    void UpdatePagesCachedBatch(std::span<const std::pair<u64, size_t>> ranges, s32 delta) {
        for (const auto& [address, size] : ranges) {
            calls.push_back({address, size, delta});
        }
    }
    struct Call {
        u64 address;
        size_t size;
        s32 delta;
        bool operator==(const Call&) const = default;
    };
    std::vector<Call> calls;
};

} // namespace

TEST_CASE("Bind walk: known words leave the page filter as a full mark does", "[video_core]") {
    VideoCommon::PageFilter plain;
    VideoCommon::PageFilter quick;
    FullWords full;
    std::mt19937_64 rng{1};
    constexpr u64 base = u64{0x1b} << 24;
    constexpr u64 span = 64 * Word;
    u64 known = 0;
    for (int i = 0; i < 3000; ++i) {
        const u64 address = base + rng() % span;
        const u64 size = 1 + rng() % (i % 2 == 0 ? 8 * Word : 2 * Page);
        plain.Mark(address, size);
        known += full.Mark(address, size, [&](u64 a, u64 s) { quick.Mark(a, s); });
        if (i % 50 != 0) {
            continue;
        }
        for (u64 page = base; page < base + span + 9 * Word; page += Page) {
            REQUIRE(plain.Any(page, 1) == quick.Any(page, 1));
        }
    }
    REQUIRE(known > 100);
    // Past the filter's space nothing is ever known.
    REQUIRE_FALSE(full.Known(FullWords::Whole(FullWords::Limit - Word, 2 * Word)));
    REQUIRE_FALSE(full.Known(FullWords::Whole(FullWords::Limit, Word)));
}

TEST_CASE("Bind walk: scanned uploads are the same off, on and checking", "[video_core]") {
    using Tracker = VideoCommon::MemoryTrackerBase<FakeTracker>;
    using Uploads = std::vector<std::pair<u64, u64>>;
    const auto play = [](int mode) {
        ModeScope scope{mode};
        FakeTracker device;
        auto tracker = std::make_unique<Tracker>(device);
        std::mt19937_64 rng{7};
        Uploads uploads;
        constexpr u64 base = u64{16} << 22;
        constexpr u64 span = u64{24} << 20;
        for (int i = 0; i < 4000; ++i) {
            const u64 address = base + (rng() % (span / Page)) * Page;
            switch (rng() % 8) {
            case 0:
                tracker->MarkRegionAsCpuModified(address, 1 + rng() % (3 * Page));
                break;
            case 1:
                tracker->CachedCpuWrite(address, 1 + rng() % (2 * Page));
                break;
            case 2:
                tracker->FlushCachedWrites();
                break;
            case 3:
                tracker->MarkRegionAsGpuModified(address, 1 + rng() % (2 * Word));
                break;
            case 4:
                tracker->MarkRegionAsWrittenTracked(address, 1 + rng() % Page);
                break;
            default:
                tracker->ForEachScannedUploadRange(
                    address, 1 + rng() % (u64{16} << 20),
                    [&](u64 begin, u64 size) { uploads.emplace_back(begin, size); });
                uploads.emplace_back(0, 0);
                break;
            }
        }
        std::vector<bool> pages;
        for (u64 page = base; page < base + span + (u64{16} << 20); page += Page) {
            pages.push_back(tracker->IsRegionEverSynchronized(page, 1));
            pages.push_back(tracker->IsRegionEverGpuModified(page, 1));
            pages.push_back(tracker->IsRegionCpuModified(page, 1));
        }
        return std::tuple{uploads, device.calls, pages};
    };
    const u64 marks_wrong = g_stats.marks_wrong.load();
    const u64 scans_wrong = g_stats.scans_wrong.load();
    const u64 scans_clean = g_stats.scans_clean.load();
    const auto off = play(Off);
    REQUIRE(g_stats.scans_clean.load() == scans_clean);
    REQUIRE(play(On) == off);
    REQUIRE(play(Check) == off);
    REQUIRE(g_stats.scans_clean.load() > scans_clean);
    REQUIRE(g_stats.marks_wrong.load() == marks_wrong);
    REQUIRE(g_stats.scans_wrong.load() == scans_wrong);
}

TEST_CASE("Bind walk: a run memo answers as the walk does", "[video_core]") {
    std::mt19937_64 rng{3};
    constexpr u64 pages = 4096;
    std::vector<u64> table(pages); // 0: not mapped, else the device page
    const auto walk = [&](u64 address, size_t size) -> size_t {
        size_t reached = 0;
        u64 expected = 0;
        while (reached < size) {
            const u64 page = (address + reached) / Page;
            if (page >= pages || table[page] == 0 || (reached != 0 && table[page] != expected)) {
                break;
            }
            expected = table[page] + 1;
            reached += (std::min<size_t>)(size - reached, Page - (address + reached) % Page);
        }
        return reached;
    };
    RunMemo memo;
    u64 serial = 1;
    u64 walks = 0;
    u64 asked = 0;
    for (int round = 0; round < 200; ++round) {
        // A page table change: runs of one device range, gaps, and joins that only look continuous.
        const u64 first = rng() % pages;
        const u64 count = (std::min<u64>)(1 + rng() % 900, pages - first);
        const u64 device = rng() % 4 == 0 ? 0 : 1 + rng() % 3 * 5000 + (rng() % 2) * first;
        for (u64 i = 0; i < count; ++i) {
            table[first + i] = device == 0 ? 0 : device + i;
        }
        ++serial;
        const u64 near = rng() % pages;
        for (int query = 0; query < 200; ++query) {
            const u64 page = query % 3 == 0 ? rng() % pages : (near + rng() % 300) % pages;
            const u64 address = page * Page + rng() % Page;
            const size_t size = 1 + rng() % (query % 2 == 0 ? 1024 * Page : 3 * Page);
            bool walked = false;
            const bool settled = rng() % 16 != 0;
            const size_t answer = memo.Answer(
                1, serial, address, size,
                [&](u64 a, size_t s) {
                    walked = true;
                    return walk(a, s);
                },
                [&] { return settled; });
            REQUIRE(answer == walk(address, size));
            walks += walked;
            ++asked;
        }
    }
    REQUIRE(walks < asked);
    // Another address space and another serial know nothing of the runs.
    std::fill(table.begin(), table.end(), 0);
    const auto stable = [] { return true; };
    REQUIRE(memo.Answer(2, serial, 0, Page, walk, stable) == 0);
    REQUIRE(memo.Answer(1, serial + 1, 0, Page, walk, stable) == 0);
}
