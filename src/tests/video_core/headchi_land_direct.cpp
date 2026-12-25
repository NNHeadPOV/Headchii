// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <random>
#include <span>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/div_ceil.h"
#include "common/thread_worker.h"
#include "common/unique_function.h"
#include "video_core/texture_cache/land_direct.h"

using namespace VideoCommon;
using Tegra::Texture::SwizzleTexture;
using Task = Common::UniqueFunction<void>;
using Found = LandDirect::Pages::Found;

namespace {

constexpr size_t Page = LandDirect::PageBytes;

std::vector<u8> Noise(size_t size, u32 seed = 7) {
    std::mt19937 random{seed};
    std::vector<u8> bytes(size);
    for (u8& byte : bytes) {
        byte = static_cast<u8>(random());
    }
    return bytes;
}

struct Shape {
    u32 bytes;
    u32 width;
    u32 height;
    u32 block_height;
    bool native = false;

    size_t Guest() const {
        return Common::DivCeil(size_t{width} * bytes, size_t{64}) *
               (size_t{512} << block_height) * Common::DivCeil(height, 8U << block_height);
    }
    size_t Input() const {
        return size_t{width} * height * bytes;
    }
    std::optional<LandDirect::Layout> Layout() const {
        return LandDirect::MakeLayout(bytes, width, height, 1, block_height, 0, native, Guest(),
                                      Input());
    }
};

/// Page aligned memory with a table in front of it.
struct Memory {
    size_t pages;
    std::unique_ptr<u8[], void (*)(u8*)> host;
    std::vector<u32> table; ///< host page of a page
    static constexpr u32 None = ~0U;

    explicit Memory(size_t count)
        : pages{count}, host{static_cast<u8*>(::operator new(count * Page, std::align_val_t{Page})),
                             [](u8* p) { ::operator delete(p, std::align_val_t{Page}); }},
          table(count) {
        const auto noise = Noise(count * Page, 3);
        std::ranges::copy(noise, host.get());
        for (u32 i = 0; i < count; ++i) {
            table[i] = i;
        }
    }
    u8* Pointer(u64 address) const {
        const u32 page = table[address / Page];
        return page == None ? nullptr : host.get() + page * Page + address % Page;
    }
    void Each(u64 address, size_t size, auto&& each) const {
        for (size_t at = 0; at < size;) {
            const size_t bytes = (std::min)(Page - (address + at) % Page, size - at);
            each(Pointer(address + at), at, bytes);
            at += bytes;
        }
    }
    void Read(u64 address, u8* data, size_t size) const {
        Each(address, size, [&](const u8* from, size_t at, size_t bytes) {
            std::memcpy(data + at, from, bytes);
        });
    }
    void Write(u64 address, const u8* data, size_t size) const {
        Each(address, size, [&](u8* to, size_t at, size_t bytes) {
            std::memcpy(to, data + at, bytes);
        });
    }
    std::vector<u8> All() const {
        return {host.get(), host.get() + pages * Page};
    }
    void SetAll(const std::vector<u8>& bytes) {
        std::ranges::copy(bytes, host.get());
    }
};

/// The usual way for memory that is not one range: read all, convert over it, write all.
std::vector<u8> Usual(Memory& memory, u64 address, const Shape& s, std::span<const u8> input) {
    const auto before = memory.All();
    std::vector<u8> bytes(s.Guest());
    memory.Read(address, bytes.data(), bytes.size());
    SwizzleTexture(bytes, input, s.bytes, s.width, s.height, 1, s.block_height, 0, 1, s.native);
    memory.Write(address, bytes.data(), bytes.size());
    auto after = memory.All();
    memory.SetAll(before);
    return after;
}

const auto Never = [](u64, size_t) { return false; };

template <typename MayLand, typename TryQueue>
LandDirect::Counts Direct(Memory& memory, u64 address, const Shape& s, std::span<const u8> input,
                          MayLand&& may_land, TryQueue&& try_queue, bool* helped = nullptr) {
    const auto layout = s.Layout();
    REQUIRE(layout);
    const auto pointer = [&memory](u64 at) { return memory.Pointer(at); };
    LandDirect::Pages pages;
    REQUIRE(pages.Find(address, layout->GuestBytes(), pointer) == Found::Yes);
    // What a piece leaves out would show.
    std::vector<u8> scratch(layout->GuestBytes(), 0xEE);
    LandDirect::Counts counts{};
    const bool any = LandDirect::Write(
        *layout, address, input, scratch, pages, 7, counts, pointer, may_land,
        [&](u64 at, u8* data, size_t size) { memory.Read(at, data, size); },
        [&](u64 at, const u8* data, size_t size) { memory.Write(at, data, size); }, try_queue);
    if (helped != nullptr) {
        *helped = any;
    }
    return counts;
}

void Compare(const Shape& s, u64 offset, Common::ThreadWorker& pool) {
    CAPTURE(s.bytes, s.width, s.height, s.block_height, s.native, offset);
    const auto input = Noise(s.Input());
    Memory memory{s.Guest() / Page + 3};
    std::mt19937 random{5};
    std::ranges::shuffle(memory.table, random);
    const auto expected = Usual(memory, offset, s, input);
    const auto counts = Direct(memory, offset, s, input, Never,
                               [&pool](Task task) { return pool.TryQueueWork(std::move(task)); });
    REQUIRE(memory.All() == expected);
    REQUIRE(counts.left_pages == 0);
}

constexpr Shape Screen{4, 2560, 1440, 4};

} // namespace

TEST_CASE("LandDirect: the switch", "[video_core]") {
    REQUIRE(LandDirect::ParseMode(nullptr) == 0);
    REQUIRE(LandDirect::ParseMode("") == 0);
    REQUIRE(LandDirect::ParseMode("0") == 0);
    REQUIRE(LandDirect::ParseMode("1") == 1);
    REQUIRE(LandDirect::ParseMode("2") == 2);
    REQUIRE(LandDirect::ParseMode("3") == 0);
    REQUIRE(LandDirect::ParseMode("-1") == 0);
}

TEST_CASE("LandDirect: same bytes as the usual way", "[video_core]") {
    Common::ThreadWorker pool{7, "LandDirect"};
    for (const bool native : {false, true}) {
        // The game's: full screen with four and one bytes, half screen with eight, town's squares.
        for (const Shape& s : {Shape{4, 2560, 1440, 4}, Shape{1, 2560, 1440, 4},
                               Shape{8, 1280, 720, 4}, Shape{4, 1856, 1856, 4},
                               Shape{4, 1664, 1664, 4}, Shape{4, 1920, 1080, 4}}) {
            Compare({s.bytes, s.width, s.height, s.block_height, native}, 0, pool);
        }
        for (const u32 block_height : {0U, 1U, 2U, 3U, 4U, 5U}) {
            for (const u32 height : {1024U, 1025U, 1151U}) {
                // Not at the start of a page: pieces and the last band meet inside pages.
                Compare({4, 1040, height, block_height, native}, 512, pool);
                Compare({16, 516, height, block_height, native}, 1536, pool);
            }
        }
    }
}

TEST_CASE("LandDirect: whole bands take nothing from the old bytes", "[video_core]") {
    for (const bool native : {false, true}) {
        for (const u32 block_height : {0U, 3U, 4U, 5U}) {
            const Shape s{4, 1040, 1151, block_height, native};
            const auto layout = s.Layout();
            REQUIRE(layout);
            const auto input = Noise(s.Input());
            std::vector<u8> zeros(s.Guest(), 0);
            std::vector<u8> ones(s.Guest(), 0xFF);
            layout->ConvertAll(zeros, input);
            layout->ConvertAll(ones, input);
            REQUIRE(std::equal(zeros.begin(), zeros.begin() + layout->FullBytes(), ones.begin()));
        }
    }
}

TEST_CASE("LandDirect: what is written the usual way", "[video_core]") {
    const auto fits = [](u32 bytes, u32 width, u32 height, u32 depth, u32 block_height,
                         u32 block_depth, size_t guest, size_t input) {
        return LandDirect::MakeLayout(bytes, width, height, depth, block_height, block_depth, false,
                                      guest, input)
            .has_value();
    };
    const size_t guest = Screen.Guest();
    const size_t input = Screen.Input();
    REQUIRE(fits(4, 2560, 1440, 1, 4, 0, guest, input));
    REQUIRE_FALSE(fits(4, 2560, 1440, 2, 4, 0, guest * 2, input * 2)); // 3D
    REQUIRE_FALSE(fits(4, 2560, 1440, 1, 4, 1, guest * 2, input));     // blocks with depth
    REQUIRE_FALSE(fits(4, 2561, 1440, 1, 4, 0, guest * 2, input * 2)); // padding in every row
    REQUIRE_FALSE(fits(4, 0, 1440, 1, 4, 0, guest, input));
    REQUIRE_FALSE(fits(4, 2560, 1440, 1, 4, 0, guest - 1, input));
    REQUIRE_FALSE(fits(4, 2560, 1440, 1, 4, 0, guest, input - 1));
    REQUIRE_FALSE(fits(4, 32768, 64, 1, 5, 0, guest, input)); // no whole band
}

TEST_CASE("LandDirect: pages without memory or twice the same", "[video_core]") {
    Memory memory{40};
    const auto pointer = [&memory](u64 at) { return memory.Pointer(at); };
    LandDirect::Pages pages;
    REQUIRE(pages.Find(512, 39 * Page, pointer) == Found::Yes);
    memory.table[39] = memory.table[3];
    REQUIRE(pages.Find(512, 39 * Page, pointer) == Found::Twice); // ends in page 39
    REQUIRE(pages.Find(0, 39 * Page, pointer) == Found::Yes);     // does not
    memory.table[20] = Memory::None;
    REQUIRE(pages.Find(0, 39 * Page, pointer) == Found::NoMemory);
}

TEST_CASE("LandDirect: pages that may still get bytes are stored last, by the caller",
          "[video_core]") {
    Common::ThreadWorker pool{7, "LandDirect"};
    const auto queue = [&pool](Task task) { return pool.TryQueueWork(std::move(task)); };
    const auto input = Noise(Screen.Input());
    Memory memory{Screen.Guest() / Page + 1};
    const auto expected = Usual(memory, 512, Screen, input);
    // Two whole pages, and the one that the last piece and the last band share.
    const u64 full = 512 + Screen.Layout()->FullBytes();
    const auto may_land = [&](u64 at, size_t) {
        return at / Page == 5 || at / Page == 1000 || at / Page == full / Page;
    };
    const auto counts = Direct(memory, 512, Screen, input, may_land, queue);
    REQUIRE(counts.left_pages == 3);
    REQUIRE(memory.All() == expected);
}

TEST_CASE("LandDirect: a page mapped anew is not written where it was", "[video_core]") {
    const auto input = Noise(Screen.Input());
    Memory memory{Screen.Guest() / Page + 1};
    const u32 spare = static_cast<u32>(memory.pages - 1);
    const u32 old = memory.table[700];
    const std::vector<u8> before = memory.All();
    bool changed = false;
    // The change comes after the pages were found, before the first piece is stored.
    const auto counts = Direct(memory, 0, Screen, input, Never, [&](Task) {
        if (!changed) {
            std::swap(memory.table[700], memory.table[spare]);
            changed = true;
        }
        return false;
    });
    REQUIRE(counts.left_pages == 1);
    REQUIRE(std::equal(memory.host.get() + old * Page, memory.host.get() + (old + 1) * Page,
                       before.begin() + old * Page));
    std::vector<u8> bytes(Screen.Guest(), 0);
    std::vector<u8> wanted(Screen.Guest(), 0);
    memory.Read(0, bytes.data(), bytes.size());
    Screen.Layout()->ConvertAll(wanted, input);
    REQUIRE(std::equal(bytes.begin(), bytes.begin() + Screen.Layout()->FullBytes(),
                       wanted.begin()));
}

TEST_CASE("LandDirect: no worker, a late one and a failing pool", "[video_core]") {
    const auto input = Noise(Screen.Input());
    Memory memory{Screen.Guest() / Page + 1};
    const auto before = memory.All();
    const auto expected = Usual(memory, 0, Screen, input);
    bool helped = true;

    Direct(memory, 0, Screen, input, Never, [](Task) { return false; }, &helped);
    REQUIRE_FALSE(helped);
    REQUIRE(memory.All() == expected);

    memory.SetAll(before);
    std::vector<Task> late;
    Direct(
        memory, 0, Screen, input, Never,
        [&late](Task task) {
            late.push_back(std::move(task));
            return true;
        },
        &helped);
    REQUIRE_FALSE(helped);
    REQUIRE(memory.All() == expected);
    memory.SetAll(before);
    for (auto& task : late) {
        task(); // everything it worked on is gone
    }
    REQUIRE(memory.All() == before);

    Common::ThreadWorker pool{4, "LandDirect"};
    int asked = 0;
    Direct(memory, 0, Screen, input, Never, [&](Task task) -> bool {
        if (++asked == 3) {
            throw std::bad_alloc{};
        }
        pool.QueueWork(std::move(task));
        return true;
    });
    REQUIRE(memory.All() == expected);
}

TEST_CASE("LandDirect: every piece once, none after the end", "[video_core]") {
    Common::ThreadWorker pool{4, "LandDirect"};
    for (int round = 0; round < 300; ++round) {
        std::vector<std::atomic<int>> done(23);
        std::atomic<bool> over{};
        std::atomic<int> after{};
        const bool leave = round % 3 == 0;
        {
            LandDirect::Crew crew;
            crew.Start(
                23, 3,
                [&](u32 piece) {
                    after += over ? 1 : 0;
                    ++done[piece];
                },
                [&pool](Task task) { return pool.TryQueueWork(std::move(task)); });
            if (!leave) {
                crew.Finish();
            }
        }
        over = true;
        for (const auto& count : done) {
            REQUIRE((leave ? count <= 1 : count == 1));
        }
        pool.WaitForRequests();
        REQUIRE(after == 0);
    }
}
