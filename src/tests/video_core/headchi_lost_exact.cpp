// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/lost_exact.h"

using namespace VideoCommon;
using LostExact::Layout;
using LostExact::Picture;
using LostExact::Reader;
using LostExact::Why;
using VideoCore::Surface::PixelFormat;

namespace {

constexpr u64 KiB = 1024;
constexpr u64 MiB = 1024 * KiB;
constexpr u64 Page = LostExact::PageBytes;

struct Drop {
    u64 cpu_addr;
    u64 size;
};

struct Learned {
    u64 begin;
    u64 end;
};

/// Pictures with blocks of 128 lines, as the game's large ones.
constexpr u32 High = 4;
constexpr Layout Wide = Layout::Plain(2560 * 4, High);
constexpr Layout Bytes = Layout::Plain(2560, High);
constexpr Layout Shadow = Layout::Plain(1344 * 4, High);
constexpr u64 WideSize = 15360 * KiB;

constexpr ImageInfo Info(PixelFormat format, u32 width, u32 height, u32 block_height,
                         u32 width_spacing = 0) {
    ImageInfo info;
    info.format = format;
    info.type = ImageType::e2D;
    info.size = {width, height, 1};
    info.block = {0, block_height, 0};
    info.tile_width_spacing = width_spacing;
    return info;
}

/// What the texture cache keeps: learned ranges and their readers, added in its way.
struct Memory {
    std::vector<Learned> ranges;
    std::vector<LostExact::Range> known;

    constexpr bool Lose(const Picture& picture, bool match = false) {
        const Reader reader{picture, match || LostExact::LostBefore(known, picture.addr)};
        for (size_t i = 0; i < ranges.size(); ++i) {
            if (ranges[i].begin <= picture.addr && picture.addr + picture.size <= ranges[i].end) {
                return known[i].Learn(reader);
            }
        }
        ranges.push_back({picture.addr, picture.addr + picture.size});
        return known.emplace_back().Learn(reader);
    }
    constexpr Why Decide(const Picture& picture) const {
        return LostExact::Decide(ranges, known, picture);
    }
};

/// Guest memory from address 0.
struct Guest {
    std::vector<u8> bytes;
    int reads = 0;

    explicit Guest(size_t size) : bytes(size) {}

    void Write(u64 addr, std::span<const u8> data) {
        std::ranges::copy(data, bytes.begin() + static_cast<std::ptrdiff_t>(addr));
    }
    LostExact::Saved::Found StillThere(const LostExact::Saved& saved, const Picture& picture) {
        return saved.StillThere(picture, [this](u64 from, std::span<u8> page) {
            ++reads;
            std::memcpy(page.data(), bytes.data() + from, page.size());
        });
    }
    u64 Pages(const LostExact::Saved& saved, u64 addr, u64 size) {
        return StillThere(saved, {addr, size, {}}).pages;
    }
};

std::vector<u8> Content(size_t size, u8 first) {
    std::vector<u8> bytes(size);
    for (size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<u8>(first + i / Page + i % 7);
    }
    return bytes;
}

} // namespace

TEST_CASE("LostExact: a loss of the same address and size counts for all", "[video_core]") {
    const std::vector<Drop> other{{0x10000, 8 * MiB}};
    REQUIRE_FALSE(LostExact::Matches(other, 0x10000, 4 * MiB));
    REQUIRE_FALSE(LostExact::Matches(other, 0x20000, 8 * MiB));
    REQUIRE(LostExact::Matches(other, 0x10000, 8 * MiB));
    // Wherever it is in the list.
    const std::vector<Drop> older{{0x10000, 4 * MiB}, {0, 16 * MiB}, {0x20000, 2 * MiB}};
    REQUIRE(LostExact::Matches(older, 0x10000, 4 * MiB));
    // Small readers, and losses that are not remembered.
    REQUIRE(LostExact::Matches(other, 0x11000, LostExact::AlwaysLearned));
    REQUIRE_FALSE(LostExact::Matches(other, 0x11000, LostExact::AlwaysLearned + 1));
    REQUIRE(LostExact::Matches(std::vector<Drop>{}, 0x1000, 8 * MiB));
    REQUIRE(LostExact::Matches(other, 64 * MiB, 8 * MiB));
}

TEST_CASE("LostExact: layout from the texture cache's own sizes", "[video_core]") {
    const auto is = [](const ImageInfo& info, const Layout& want) {
        const Layout got = LostExact::LayoutOf(info);
        return got.plain == want.plain && got.pitch == want.pitch &&
               got.block_row == want.block_row;
    };
    using enum PixelFormat;
    REQUIRE(Wide.block_row == 10240 * 128);
    REQUIRE(WideSize == Wide.block_row * 12); // 1440 lines
    REQUIRE(is(Info(A8B8G8R8_UNORM, 2560, 1440, High), Wide));
    REQUIRE(is(Info(R8_UNORM, 2560, 1440, High), Bytes));
    REQUIRE(is(Info(D32_FLOAT, 1344, 1344, High), Shadow));
    REQUIRE(is(Info(A8B8G8R8_UNORM, 17, 4096, 0), Layout::Plain(128, 0)));
    REQUIRE(is(Info(BC7_UNORM, 1024, 1024, 1), Layout::Plain(256 * 16, 1))); // 4x4 texels a block
    // A picture lower than its blocks has lower ones.
    REQUIRE(is(Info(A8B8G8R8_UNORM, 2560, 60, High), Layout::Plain(10240, 3)));

    // Extra width alignment of 8 blocks of 64 bytes. A small picture (no wider or no higher than
    // such a block) does not have it: 40 texels of 8 bytes are lines of 320 bytes all the same.
    const ImageInfo narrow = Info(R16G16B16A16_FLOAT, 40, 4096, High, 3);
    REQUIRE(is(narrow, Layout::Plain(320, High)));
    REQUIRE(is(Info(R16G16B16A16_FLOAT, 1000, 100, High, 3), Layout::Plain(8000, High)));
    REQUIRE(is(Info(A8B8G8R8_UNORM, 2560, 1440, High, 3), Wide)); // aligned as it is
    // Read with lines of 8192 bytes, written back with 8000: not compared.
    REQUIRE(is(Info(R16G16B16A16_FLOAT, 1000, 1440, High, 3), {}));

    // Such a small picture and one without the alignment, a row of blocks further on.
    const Picture a{16 * MiB, 1280 * KiB, LostExact::LayoutOf(narrow)};
    const Picture b{a.addr + a.layout.block_row, 1280 * KiB,
                    LostExact::LayoutOf(Info(R16G16B16A16_FLOAT, 40, 4096, High))};
    REQUIRE(LostExact::Related(a, b));
    REQUIRE(LostExact::Related(b, a));
}

TEST_CASE("LostExact: pictures that are not plain have no layout", "[video_core]") {
    const auto none = [](auto change) {
        ImageInfo info = Info(PixelFormat::A8B8G8R8_UNORM, 2560, 1440, High);
        change(info);
        return !LostExact::LayoutOf(info).plain;
    };
    REQUIRE_FALSE(none([](ImageInfo&) {}));
    REQUIRE(none([](ImageInfo& info) { info.resources.levels = 2; }));
    REQUIRE(none([](ImageInfo& info) { info.resources.layers = 2; }));
    REQUIRE(none([](ImageInfo& info) { info.num_samples = 4; }));
    REQUIRE(none([](ImageInfo& info) { info.type = ImageType::e3D; }));
    REQUIRE(none([](ImageInfo& info) { info.type = ImageType::Linear; }));
    REQUIRE(none([](ImageInfo& info) { info.block.depth = 1; }));
}

TEST_CASE("LostExact: pictures that could show one another", "[video_core]") {
    const Picture wide{16 * MiB, WideSize, Wide};
    // The same place: any size and format, larger or smaller.
    REQUIRE(LostExact::Related(wide, {16 * MiB, 4 * MiB, Shadow}));
    REQUIRE(LostExact::Related({16 * MiB, 4 * MiB, Shadow}, wide));
    // A part of it from a row of blocks on, from either side.
    REQUIRE(LostExact::Related(wide, {16 * MiB + Wide.block_row, 2 * MiB, Wide}));
    REQUIRE(LostExact::Related({16 * MiB + 3 * Wide.block_row, 2 * MiB, Wide}, wide));
    // The same rows with lower blocks: the lower ones count.
    const Layout low = Layout::Plain(1280 * 8, 0);
    REQUIRE(low.pitch == Wide.pitch);
    REQUIRE(LostExact::Related(wide, {16 * MiB + low.block_row, 2 * MiB, low}));
    // Staggered pictures.
    REQUIRE_FALSE(LostExact::Related(wide, {16 * MiB + Page, WideSize, Wide}));
    REQUIRE_FALSE(LostExact::Related(wide, {16 * MiB + Wide.block_row, 4 * MiB, Shadow}));
    // Levels, layers, plain rows, several samples: not compared.
    REQUIRE(LostExact::Related(wide, {16 * MiB + Page, WideSize, {}}));
    REQUIRE(LostExact::Related({16 * MiB + Page, WideSize, {}}, wide));
}

TEST_CASE("LostExact: only a picture no reader has to do with is left out", "[video_core]") {
    Memory memory;
    REQUIRE(memory.Decide({0, WideSize, Wide}) == Why::None);
    REQUIRE_FALSE(memory.Lose({16 * MiB, WideSize, Wide}));
    REQUIRE(memory.Decide({0, 16 * MiB, Wide}) == Why::None);
    REQUIRE(memory.Decide({16 * MiB + Page, WideSize, Wide}) == Why::Out);
    REQUIRE(memory.Decide({16 * MiB + Page, 8 * MiB, Shadow}) == Why::Out);
    REQUIRE(memory.Decide({16 * MiB, 8 * MiB, Shadow}) == Why::Layout);
    REQUIRE(memory.Decide({16 * MiB - Wide.block_row, WideSize, Wide}) == Why::Layout);
    REQUIRE(memory.Decide({16 * MiB + Page, WideSize, {}}) == Why::Layout);

    // One more reader over it is enough, whatever the order.
    REQUIRE(memory.Lose({20 * MiB + Page, 512 * KiB, Bytes}, true));
    REQUIRE(memory.Decide({16 * MiB + Page, WideSize, Wide}) == Why::Small);
    REQUIRE(memory.Decide({16 * MiB + Page, 2 * MiB, Wide}) == Why::Out);
    REQUIRE(memory.Lose({30 * MiB, 4 * MiB, Bytes}, true));
    REQUIRE(memory.Decide({16 * MiB + Page, WideSize, Wide}) == Why::Match);
}

TEST_CASE("LostExact: a second loss at an address ends the exception", "[video_core]") {
    Memory memory;
    const Picture stray{16 * MiB + Page, WideSize, Wide};
    REQUIRE_FALSE(memory.Lose({16 * MiB, WideSize, Wide}));
    REQUIRE(memory.Decide(stray) == Why::Out);
    REQUIRE(memory.Lose({16 * MiB, WideSize, Wide}));
    REQUIRE(memory.Decide(stray) == Why::Match);

    // Also with another size, inside the range or as a new one.
    for (const u64 size : {8 * MiB, 24 * MiB}) {
        Memory again;
        REQUIRE_FALSE(again.Lose({16 * MiB, WideSize, Wide}));
        REQUIRE(again.Lose({16 * MiB, size, Shadow}));
        REQUIRE(again.Decide(stray) == Why::Match);
    }
}

TEST_CASE("LostExact: a reader inside a learned range is kept too", "[video_core]") {
    Memory memory;
    REQUIRE_FALSE(memory.Lose({16 * MiB, WideSize, Wide}));
    const Picture stray{20 * MiB + Page, 4 * MiB, Shadow};
    REQUIRE(memory.Decide(stray) == Why::Out);
    REQUIRE_FALSE(memory.Lose({20 * MiB + Page, 2 * MiB, Bytes}));
    REQUIRE(memory.ranges.size() == 1);
    REQUIRE(memory.Decide(stray) == Why::Layout);
}

TEST_CASE("LostExact: more readers than are kept count for all", "[video_core]") {
    LostExact::Range range;
    REQUIRE(range.All()); // nothing known about it
    for (size_t i = 0; i < LostExact::Range::Kept; ++i) {
        REQUIRE_FALSE(range.Learn({{i * Page, 2 * MiB, Wide}, false}));
        REQUIRE_FALSE(range.All());
    }
    REQUIRE(range.Learn({{99 * Page, 2 * MiB, Wide}, false}));
    REQUIRE(range.All());
    const std::vector<Learned> ranges{{0, 32 * MiB}};
    const Picture far{30 * MiB + Page, 2 * MiB, Shadow};
    REQUIRE(LostExact::Decide(ranges, std::span{&range, 1}, far) == Why::Match);
    range.Reset();
    REQUIRE_FALSE(range.Learn({{0, 32 * MiB, Wide}, false}));
    REQUIRE(LostExact::Decide(ranges, std::span{&range, 1}, far) == Why::Out);
    // A range without its readers.
    REQUIRE(LostExact::Decide(ranges, {}, far) == Why::Match);
}

TEST_CASE("LostExact: an older picture does not land where a newer one was left out",
          "[video_core]") {
    LostExact::State state;
    REQUIRE_FALSE(state.NewerLeftOut(0, 1 * MiB, 5));
    state.NoteLeftOut({4 * MiB, 4 * MiB, 10});
    REQUIRE(state.NewerLeftOut(0, 5 * MiB, 9));
    REQUIRE_FALSE(state.NewerLeftOut(0, 5 * MiB, 10));
    REQUIRE_FALSE(state.NewerLeftOut(0, 5 * MiB, 11));
    REQUIRE_FALSE(state.NewerLeftOut(0, 4 * MiB, 9));
    REQUIRE_FALSE(state.NewerLeftOut(8 * MiB, 4 * MiB, 9));
    for (size_t i = 0; i < LostExact::State::LeftOutKept; ++i) {
        state.NoteLeftOut({64 * MiB, 4 * MiB, 11 + i});
    }
    REQUIRE_FALSE(state.NewerLeftOut(0, 5 * MiB, 9));
}

TEST_CASE("LostExact: check finds saved bytes until they are overwritten", "[video_core]") {
    LostExact::Saved saved;
    Guest guest{64 * Page};
    REQUIRE(guest.Pages(saved, 0, 64 * Page) == 0);
    REQUIRE(guest.reads == 0);

    const auto picture = Content(8 * Page, 1);
    guest.Write(16 * Page, picture);
    saved.Keep({16 * Page, 8 * Page, Wide}, picture);
    REQUIRE(guest.Pages(saved, 0, 64 * Page) == 8);
    REQUIRE(guest.Pages(saved, 16 * Page, 1) == 1);
    REQUIRE(guest.Pages(saved, 23 * Page + 5, 4 * Page) == 1);
    REQUIRE(guest.Pages(saved, 0, 16 * Page) == 0);
    REQUIRE(guest.Pages(saved, 24 * Page, 8 * Page) == 0);

    // One changed byte is another page.
    guest.bytes[18 * Page + 100] ^= 1;
    REQUIRE(guest.Pages(saved, 0, 64 * Page) == 7);

    // Which of them could show the picture.
    REQUIRE(guest.StillThere(saved, {16 * Page, 2 * Page, Shadow}).fits);
    REQUIRE_FALSE(guest.StillThere(saved, {17 * Page, 2 * Page, Shadow}).fits);
    REQUIRE(guest.StillThere(saved, {17 * Page, 2 * Page, Shadow}).pages == 1);
}

TEST_CASE("LostExact: check leaves out zeros and pages written in part", "[video_core]") {
    LostExact::Saved saved;
    Guest guest{16 * Page};
    const std::vector<u8> zeros(4 * Page);
    saved.Keep({0, 4 * Page, Wide}, zeros);
    REQUIRE(guest.Pages(saved, 0, 16 * Page) == 0);

    // From the middle of page 4 to the middle of page 7: pages 5 and 6 are whole.
    const auto picture = Content(3 * Page, 1);
    guest.Write(4 * Page + Page / 2, picture);
    saved.Keep({4 * Page + Page / 2, 3 * Page, Wide}, picture);
    REQUIRE(guest.Pages(saved, 0, 16 * Page) == 2);

    // Smaller than a page.
    LostExact::Saved small;
    small.Keep({10, 100, Wide}, std::span{picture}.first(100));
    REQUIRE(guest.Pages(small, 0, 16 * Page) == 0);
}

TEST_CASE("LostExact: check keeps the newest pictures", "[video_core]") {
    LostExact::Saved saved;
    Guest guest{4 * Page};
    const auto first = Content(Page, 1);
    const auto second = Content(Page, 50);
    guest.Write(0, first);
    saved.Keep({0, Page, Wide}, first);
    // Another picture at the same place, then the first one's bytes again: still found.
    saved.Keep({0, Page, Wide}, second);
    REQUIRE(guest.Pages(saved, 0, Page) == 1);
    for (size_t i = 0; i + 1 < LostExact::Saved::Kept; ++i) {
        saved.Keep({Page, Page, Wide}, second);
    }
    REQUIRE(guest.Pages(saved, 0, Page) == 0);
}
