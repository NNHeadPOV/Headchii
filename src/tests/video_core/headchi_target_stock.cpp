// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/headchi_target_stock.h"

namespace {

namespace Target = Vulkan::TargetStock;

/// The members of ImagePoolKey, which lives in a header too large for a test.
struct Key {
    bool valid{true};
    VkImageCreateFlags flags{};
    VkImageType type{VK_IMAGE_TYPE_2D};
    VkFormat format{VK_FORMAT_R8G8B8A8_UNORM};
    u32 width{};
    u32 height{};
    u32 depth{1};
    u32 levels{1};
    u32 layers{1};
    VkSampleCountFlagBits samples{VK_SAMPLE_COUNT_1_BIT};
    VkImageTiling tiling{VK_IMAGE_TILING_OPTIMAL};
    VkImageUsageFlags usage{VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    const VkFormat* view_formats{};
    size_t view_format_count{};

    bool operator==(const Key&) const noexcept = default;
};

/// Counts the pictures alive, as a vk::Image owns one.
using Picture = std::unique_ptr<std::shared_ptr<int>>;
using Stock = Target::Stock<Key, Picture>;

constexpr u64 MiB = u64{1} << 20;

Key Shape(u32 width, u32 height = 720) {
    return Key{.width = width, .height = height};
}

struct Harness {
    Stock stock;
    std::shared_ptr<int> alive = std::make_shared<int>();

    [[nodiscard]] long Alive() const {
        return alive.use_count() - 1;
    }

    /// The game needs a picture. Whether one was ready.
    bool Need(const Key& key, u64 bytes, bool target = true) {
        if (stock.Take(key, target)) {
            return true;
        }
        stock.Made(key, bytes);
        return false;
    }

    /// The end of a frame as the runtime does it.
    std::optional<Target::Asked> Frame() {
        const auto asked = stock.Tick();
        if (const Key* const next = stock.Next()) {
            const Key key = *next;
            stock.Put(key, std::make_unique<std::shared_ptr<int>>(alive));
        }
        return asked;
    }

    void Frames(u64 frames) {
        for (u64 i = 0; i < frames; ++i) {
            Frame();
        }
    }
};

TEST_CASE("Target stock needs an explicit switch", "[video_core]") {
    for (const char* text : {"", "0", "3", "01", "1 ", "on"}) {
        REQUIRE(Target::Parse(text) == 0);
    }
    REQUIRE(Target::Parse(nullptr) == 0);
    REQUIRE(Target::Parse("1") == 1);
    REQUIRE(Target::Parse("2") == 2);
}

TEST_CASE("Target stock: a load's targets are ready for the next busy frame", "[video_core]") {
    Harness h;
    for (u32 i = 0; i < 10; ++i) {
        REQUIRE_FALSE(h.Need(Shape(100 + i), MiB));
    }
    REQUIRE_FALSE(h.Need(Shape(100), MiB)); // two of this one
    const auto load = h.Frame();
    REQUIRE(load);
    REQUIRE(load->images == 11);
    REQUIRE(load->targets == 11);
    REQUIRE(load->unknown == 11);
    // Nothing is made while the spell lasts, then one a frame.
    h.Frames(Stock::SpellFrames - 1);
    REQUIRE(h.stock.Pictures() == 0);
    h.Frame();
    REQUIRE(h.stock.Pictures() == 1);
    h.Frame();
    REQUIRE(h.stock.Pictures() == 2);
    h.Frames(100);
    REQUIRE(h.stock.Pictures() == 11);
    REQUIRE(h.stock.Bytes() == 11 * MiB);
    REQUIRE(h.Alive() == 11);

    for (u32 i = 0; i < 10; ++i) {
        REQUIRE(h.Need(Shape(100 + i), MiB));
    }
    REQUIRE(h.Need(Shape(100), MiB));
    REQUIRE_FALSE(h.Need(Shape(100), MiB));  // a third one
    REQUIRE_FALSE(h.Need(Shape(999), MiB)); // never seen
    const auto turn = h.Frame();
    REQUIRE(turn);
    REQUIRE(turn->images == 13);
    REQUIRE(turn->ready == 11);
    REQUIRE(turn->out == 1);
    REQUIRE(turn->unknown == 1);
    REQUIRE(h.stock.Bytes() == 0);
    REQUIRE(h.Alive() == 0);
    // After it the stock is there again, with what that frame needed.
    h.Frames(200);
    REQUIRE(h.stock.Pictures() == 13);
}

TEST_CASE("Target stock gives only the exact shape", "[video_core]") {
    Harness h;
    for (int i = 0; i < 8; ++i) {
        h.Need(Shape(640), MiB);
    }
    h.Frames(200);
    REQUIRE(h.stock.Pictures() == 8);
    Key other = Shape(640);
    other.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    REQUIRE_FALSE(h.stock.Take(other, true));
    other = Shape(640);
    other.format = VK_FORMAT_R8G8B8A8_SRGB;
    REQUIRE_FALSE(h.stock.Take(other, true));
    REQUIRE_FALSE(h.stock.Take(Shape(640, 721), true));
    REQUIRE(h.stock.Pictures() == 8);
}

TEST_CASE("Target stock does not learn from calm frames or textures", "[video_core]") {
    Harness h;
    for (u32 i = 0; i < 500; ++i) {
        // A few targets a frame of ever new sizes, as for the people of a town.
        h.Need(Shape(10 + i), MiB);
        h.Need(Shape(1000 + i), MiB);
        REQUIRE_FALSE(h.Frame());
    }
    REQUIRE(h.stock.Shapes() == 0);
    // Textures open a spell, but only targets are remembered.
    for (u32 i = 0; i < 20; ++i) {
        h.Need(Shape(10 + i), MiB, false);
    }
    h.Need(Shape(5), MiB);
    REQUIRE(h.Frame());
    h.Need(Shape(6), MiB); // a later, calm frame of the same spell
    h.Frames(200);
    REQUIRE(h.stock.Shapes() == 2);
    REQUIRE(h.stock.Pictures() == 2);
    // A texture may still have a picture of the right shape.
    REQUIRE(h.Need(Shape(5), MiB, false));
}

TEST_CASE("Target stock keeps its limits", "[video_core]") {
    Harness h;
    for (int i = 0; i < 20; ++i) {
        h.Need(Shape(1), MiB); // more than one shape may have
    }
    for (int i = 0; i < 8; ++i) {
        h.Need(Shape(2), 100 * MiB);
    }
    h.Need(Shape(3), 0); // not in card memory: its size is not known
    h.Frames(500);
    REQUIRE(h.stock.Bytes() <= Stock::MaxBytes);
    REQUIRE(h.stock.Bytes() == (Stock::MaxEach + 200) * MiB);
    REQUIRE(h.stock.Pictures() == Stock::MaxEach + 2);

    Harness many;
    for (u32 i = 0; i < 500; ++i) {
        many.Need(Shape(1 + i), 1);
    }
    many.Frames(1000);
    REQUIRE(many.stock.Shapes() == Stock::MaxShapes);
    REQUIRE(many.stock.Pictures() == Stock::MaxShapes);
}

TEST_CASE("Target stock forgets the shapes of places long left", "[video_core]") {
    Harness h;
    for (u32 i = 0; i < 8; ++i) {
        h.Need(Shape(1 + i), MiB);
    }
    h.Frames(200);
    REQUIRE(h.stock.Pictures() == 8);
    for (u64 spell = 0; spell < Stock::KeptSpells; ++spell) {
        for (u32 i = 0; i < 8; ++i) {
            h.Need(Shape(500 + i), MiB);
        }
        h.Frames(200);
    }
    REQUIRE(h.stock.Shapes() == 8);
    REQUIRE(h.stock.Pictures() == 8);
    REQUIRE(h.Alive() == 8);
    REQUIRE_FALSE(h.stock.Take(Shape(1), true));
    REQUIRE(h.stock.Take(Shape(500), true));
}

TEST_CASE("Target stock lets go when card memory runs short", "[video_core]") {
    Harness h;
    for (u32 i = 0; i < 8; ++i) {
        h.Need(Shape(1 + i), MiB);
    }
    h.Frames(200);
    REQUIRE(h.Alive() == 8);
    h.stock.Drop();
    REQUIRE(h.Alive() == 0);
    REQUIRE(h.stock.Bytes() == 0);
    h.Frames(Stock::PauseFrames - 1);
    REQUIRE(h.stock.Pictures() == 0);
    h.Frames(20);
    REQUIRE(h.stock.Pictures() == 8);
}

TEST_CASE("Target stock: count only counts what the real one gives", "[video_core]") {
    Harness real;
    Stock count;
    const auto frame = [&](std::vector<std::pair<Key, u64>> needs) {
        for (const auto& [key, bytes] : needs) {
            const bool given = real.Need(key, bytes);
            const auto would = count.Take(key, true);
            count.Made(key, bytes); // the picture is made either way
            REQUIRE(would.has_value() == given);
            REQUIRE((!would || !*would)); // never a picture
        }
        const auto a = real.Frame();
        const auto b = count.Tick();
        if (const Key* const next = count.Next()) {
            const Key key = *next;
            count.Put(key, Picture{});
        }
        REQUIRE(a.has_value() == b.has_value());
        REQUIRE((!a || (a->ready == b->ready && a->out == b->out && a->unknown == b->unknown)));
        REQUIRE(real.stock.Bytes() == count.Bytes());
        REQUIRE(real.stock.Pictures() == count.Pictures());
    };
    for (u32 round = 0; round < 4; ++round) {
        std::vector<std::pair<Key, u64>> needs;
        for (u32 i = 0; i < 12 + round; ++i) {
            needs.emplace_back(Shape(1 + i % 9), (1 + i % 9) * MiB);
        }
        frame(needs);
        for (int i = 0; i < 90; ++i) {
            frame({});
        }
    }
    REQUIRE(real.stock.Pictures() != 0);
}

TEST_CASE("Target stock: count only is at most, as making a picture can fail", "[video_core]") {
    // As the runtime does it: a failed creation drops the real stock, and count only can't see it.
    Harness real;
    Harness count;
    const auto need = [](Harness& h) {
        for (u32 i = 0; i < 8; ++i) {
            h.Need(Shape(1 + i), 4 * MiB);
        }
        return h.Frame();
    };
    need(real);
    need(count);
    real.Frames(200);
    count.Frames(200);
    REQUIRE(real.stock.Pictures() == 8);
    REQUIRE(real.stock.MostBytes() == 32 * MiB);
    real.stock.Drop();
    const auto had = need(real);
    const auto counted = need(count);
    REQUIRE(had);
    REQUIRE(counted);
    REQUIRE(had->ready == 0);
    REQUIRE(counted->ready == 8);
    REQUIRE(real.stock.MostBytes() == 32 * MiB); // what it once held stays in the log

    // So the log says so, and names the card memory in both modes.
    REQUIRE(Target::ReadyText(1, 0) == "0 ready");
    REQUIRE(Target::ReadyText(2, 8) == "at most 8 ready");
    REQUIRE(Target::MemoryText(1, 3, 12 * MiB, 32 * MiB) ==
            "holds 3 pictures, 12 MiB of card memory (most so far 32 MiB)");
    REQUIRE(Target::MemoryText(2, 8, 32 * MiB, 32 * MiB) ==
            "would hold at most 8 pictures, 32 MiB of card memory (most so far 32 MiB)");
}

TEST_CASE("Target stock rebuilds the exact create info", "[video_core]") {
    static constexpr std::array Formats{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};
    Key key = Shape(2560, 1440);
    key.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    key.view_formats = Formats.data();
    key.view_format_count = Formats.size();
    const Target::CreateInfo<Key> with{key, true};
    const Target::CreateInfo<Key> again{key, true};
    const Target::CreateInfo<Key> without{key, false};
    REQUIRE(with.image.pNext == &with.formats);
    REQUIRE(without.image.pNext == nullptr);
    REQUIRE(Target::Same(with.image, again.image));
    REQUIRE(Target::Same(without.image, without.image));
    REQUIRE_FALSE(Target::Same(with.image, without.image));

    // Every field that can differ is seen.
    const auto differs = [&](auto&& change) {
        VkImageCreateInfo ci = with.image;
        change(ci);
        return !Target::Same(with.image, ci);
    };
    REQUIRE(differs([](auto& ci) { ci.flags = 0; }));
    REQUIRE(differs([](auto& ci) { ci.imageType = VK_IMAGE_TYPE_3D; }));
    REQUIRE(differs([](auto& ci) { ci.format = VK_FORMAT_D16_UNORM; }));
    REQUIRE(differs([](auto& ci) { ++ci.extent.width; }));
    REQUIRE(differs([](auto& ci) { ++ci.extent.height; }));
    REQUIRE(differs([](auto& ci) { ++ci.extent.depth; }));
    REQUIRE(differs([](auto& ci) { ++ci.mipLevels; }));
    REQUIRE(differs([](auto& ci) { ++ci.arrayLayers; }));
    REQUIRE(differs([](auto& ci) { ci.samples = VK_SAMPLE_COUNT_4_BIT; }));
    REQUIRE(differs([](auto& ci) { ci.tiling = VK_IMAGE_TILING_LINEAR; }));
    REQUIRE(differs([](auto& ci) { ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT; }));
    REQUIRE(differs([](auto& ci) { ci.sharingMode = VK_SHARING_MODE_CONCURRENT; }));
    REQUIRE(differs([](auto& ci) { ci.queueFamilyIndexCount = 1; }));
    REQUIRE(differs([](auto& ci) { ci.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED; }));
    VkImageFormatListCreateInfo shorter = with.formats;
    shorter.viewFormatCount = 1;
    REQUIRE(differs([&](auto& ci) { ci.pNext = &shorter; }));
    VkImageFormatListCreateInfo chained = with.formats;
    chained.pNext = &shorter;
    REQUIRE(differs([&](auto& ci) { ci.pNext = &chained; }));
}

} // namespace
