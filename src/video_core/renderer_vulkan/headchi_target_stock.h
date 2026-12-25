// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan.h"

/// HEADCHI_TARGET_STOCK (boot, 0 = off, default): the game renders to about 60 new pictures in the
/// one frame in which a far view first comes into sight, most of them of sizes it already used
/// while the world loaded, and each has to be made and given card memory there and then. The image
/// pool (EXP42) can't help: it holds deleted pictures, and there are none yet.
/// 1 = the shapes of the targets made in a busy spell (a load) are remembered, and in the quiet
/// after it one new picture a frame is made for them. One is given out only for exactly its own
/// create info, unused, so it is what the driver would have made at that moment. This costs up to
/// 256 MiB of card memory; the log lines say how much.
/// 2 = count only: the same bookkeeping and log lines, no picture is made ahead. "At most": it
/// can't see that making a picture ahead would have failed. 1 then drops its whole stock and has
/// fewer ready, until it has made them again.
namespace Vulkan::TargetStock {

[[nodiscard]] constexpr int Parse(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0' || value[1] != '\0') {
        return 0;
    }
    return value[0] == '1' ? 1 : value[0] == '2' ? 2 : 0;
}

[[nodiscard]] inline int Mode() noexcept {
    static const int mode = Parse(std::getenv("HEADCHI_TARGET_STOCK"));
    return mode;
}

/// The create info `key` (ImagePoolKey) stands for. `image` points into the object, so it stays
/// where it was made.
template <typename Key>
struct CreateInfo {
    explicit CreateInfo(const Key& key, bool format_list) noexcept
        : formats{
              .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
              .pNext = nullptr,
              .viewFormatCount = static_cast<u32>(key.view_format_count),
              .pViewFormats = key.view_formats,
          },
          image{
              .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
              .pNext = format_list && key.view_format_count > 1 ? &formats : nullptr,
              .flags = key.flags,
              .imageType = key.type,
              .format = key.format,
              .extent{.width = key.width, .height = key.height, .depth = key.depth},
              .mipLevels = key.levels,
              .arrayLayers = key.layers,
              .samples = key.samples,
              .tiling = key.tiling,
              .usage = key.usage,
              .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
              .queueFamilyIndexCount = 0,
              .pQueueFamilyIndices = nullptr,
              .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
          } {}
    CreateInfo(const CreateInfo&) = delete;
    CreateInfo& operator=(const CreateInfo&) = delete;

    VkImageFormatListCreateInfo formats;
    VkImageCreateInfo image;
};

/// Whether two create infos ask for the same picture. A pNext that is not one format list is
/// never the same as anything.
[[nodiscard]] inline bool Same(const VkImageCreateInfo& a, const VkImageCreateInfo& b) noexcept {
    if (a.flags != b.flags || a.imageType != b.imageType || a.format != b.format ||
        a.extent.width != b.extent.width || a.extent.height != b.extent.height ||
        a.extent.depth != b.extent.depth || a.mipLevels != b.mipLevels ||
        a.arrayLayers != b.arrayLayers || a.samples != b.samples || a.tiling != b.tiling ||
        a.usage != b.usage || a.sharingMode != b.sharingMode || a.queueFamilyIndexCount != 0 ||
        b.queueFamilyIndexCount != 0 || a.initialLayout != b.initialLayout ||
        (a.pNext == nullptr) != (b.pNext == nullptr)) {
        return false;
    }
    if (a.pNext == nullptr) {
        return true;
    }
    const auto* const x = static_cast<const VkImageFormatListCreateInfo*>(a.pNext);
    const auto* const y = static_cast<const VkImageFormatListCreateInfo*>(b.pNext);
    constexpr VkStructureType List = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
    return x->sType == List && y->sType == List && x->pNext == nullptr && y->pNext == nullptr &&
           std::equal(x->pViewFormats, x->pViewFormats + x->viewFormatCount, y->pViewFormats,
                      y->pViewFormats + y->viewFormatCount);
}

/// What was asked for in one frame, of pictures the image pool did not have.
struct Asked {
    u32 images{};  ///< all of them
    u32 targets{}; ///< of them, for a render target
    u32 ready{};   ///< given from the stock (count only: at most so many would have been)
    u32 out{};     ///< a known shape, none ready
    u32 unknown{}; ///< a shape the stock does not know
};

/// For the log: how many of a busy frame's pictures were ready.
[[nodiscard]] inline std::string ReadyText(int mode, u32 ready) {
    return fmt::format("{}{} ready", mode == 2 ? "at most " : "", ready);
}

/// For the log: the card memory the stock costs, now and at its fullest since the start.
[[nodiscard]] inline std::string MemoryText(int mode, size_t pictures, u64 bytes, u64 most) {
    return fmt::format("{} {} pictures, {} MiB of card memory (most so far {} MiB)",
                       mode == 2 ? "would hold at most" : "holds", pictures, bytes >> 20,
                       most >> 20);
}

/// Used by the texture cache's thread only. `Image` owns a picture; with count only, empty ones
/// stand for the pictures that would have been made.
template <typename Key, typename Image>
class Stock {
public:
    /// This many pictures asked for in one frame open a busy spell...
    static constexpr u32 BusyImages = 8;
    /// ...which is over after this many frames without another such frame.
    static constexpr u64 SpellFrames = 60;
    /// The stock of one shape, however many a spell made.
    static constexpr u32 MaxEach = 8;
    static constexpr size_t MaxShapes = 64;
    static constexpr u64 MaxBytes = u64{256} << 20;
    /// A shape no target had in this many spells is forgotten, with its pictures.
    static constexpr u64 KeptSpells = 8;
    /// After card memory ran short nothing is made for this many frames.
    static constexpr u64 PauseFrames = 600;

    /// A picture of `key` is needed. The one ready for it, or nothing.
    [[nodiscard]] std::optional<Image> Take(const Key& key, bool target) {
        if (target) {
            asks.push_back(Ask{key, 0}); // first: it can throw
        }
        ++asked.images;
        asked.targets += target ? 1 : 0;
        Shape* const shape = Find(key);
        if (shape == nullptr) {
            ++asked.unknown;
            return std::nullopt;
        }
        if (shape->ready.empty()) {
            ++asked.out;
            return std::nullopt;
        }
        std::optional<Image> image{std::move(shape->ready.back())};
        shape->ready.pop_back();
        held -= shape->bytes;
        --pictures;
        ++asked.ready;
        return image;
    }

    /// The picture Take had nothing for was made, and takes `bytes` of card memory.
    void Made(const Key& key, u64 bytes) noexcept {
        for (auto it = asks.rbegin(); it != asks.rend(); ++it) {
            if (it->key == key && it->bytes == 0) {
                it->bytes = bytes;
                return;
            }
        }
    }

    /// The end of a frame. What was asked for in it, if it was a busy one.
    std::optional<Asked> Tick() {
        ++frame;
        const Asked last = std::exchange(asked, Asked{});
        const bool busy = last.images >= BusyImages;
        if (busy) {
            if (!InSpell()) {
                ++spell;
            }
            spell_until = frame + SpellFrames;
        }
        if (InSpell()) {
            for (const Ask& ask : asks) {
                Learn(ask);
            }
        } else {
            ForgetOne();
        }
        asks.clear();
        return busy ? std::optional{last} : std::nullopt;
    }

    /// The shape to make one picture of now, newest spell first, or nothing. Valid until the next
    /// call that changes the stock.
    [[nodiscard]] const Key* Next() const noexcept {
        if (InSpell() || frame < paused_until) {
            return nullptr;
        }
        const Shape* best = nullptr;
        for (const Shape& shape : shapes) {
            if (shape.ready.size() < (std::min)(shape.wanted, MaxEach) && shape.bytes != 0 &&
                !IsOld(shape) && held + shape.bytes <= MaxBytes &&
                (best == nullptr || shape.spell > best->spell)) {
                best = &shape;
            }
        }
        return best != nullptr ? &best->key : nullptr;
    }

    /// Adds the picture made for the key Next gave.
    void Put(const Key& key, Image image) {
        Shape* const shape = Find(key);
        if (shape == nullptr) {
            return;
        }
        shape->ready.push_back(std::move(image));
        held += shape->bytes;
        most = (std::max)(most, held);
        ++pictures;
    }

    /// Card memory ran short: every picture goes, and nothing is made for a while.
    void Drop() noexcept {
        for (Shape& shape : shapes) {
            shape.ready.clear();
        }
        held = 0;
        pictures = 0;
        paused_until = frame + PauseFrames;
    }

    [[nodiscard]] u64 Bytes() const noexcept {
        return held;
    }
    /// The most Bytes has been.
    [[nodiscard]] u64 MostBytes() const noexcept {
        return most;
    }
    [[nodiscard]] size_t Pictures() const noexcept {
        return pictures;
    }
    [[nodiscard]] size_t Shapes() const noexcept {
        return shapes.size();
    }

private:
    struct Ask {
        Key key;
        u64 bytes;
    };
    struct Shape {
        Key key{};
        u64 bytes{};    ///< of one picture
        u64 spell{};    ///< the last spell a target had this shape in
        u32 wanted{};   ///< targets of this shape in that spell
        std::vector<Image> ready;
    };

    [[nodiscard]] bool InSpell() const noexcept {
        return frame < spell_until;
    }

    [[nodiscard]] bool IsOld(const Shape& shape) const noexcept {
        return shape.spell + KeptSpells <= spell;
    }

    [[nodiscard]] Shape* Find(const Key& key) noexcept {
        const auto it = std::ranges::find(shapes, key, &Shape::key);
        return it != shapes.end() ? &*it : nullptr;
    }

    void Learn(const Ask& ask) {
        Shape* shape = Find(ask.key);
        if (shape == nullptr) {
            if (shapes.size() >= MaxShapes) {
                // The place of one from an earlier spell, if it has no pictures.
                const auto old = std::ranges::find_if(shapes, [this](const Shape& other) {
                    return other.spell != spell && other.ready.empty();
                });
                if (old == shapes.end()) {
                    return;
                }
                *old = Shape{};
                shape = &*old;
            } else {
                shape = &shapes.emplace_back();
            }
            shape->key = ask.key;
        }
        if (shape->spell != spell) {
            shape->spell = spell;
            shape->wanted = 0;
        }
        ++shape->wanted;
        if (shape->bytes == 0) { // fixed from here on: `held` counts with it
            shape->bytes = ask.bytes;
        }
    }

    /// One picture a frame, so that no frame destroys many.
    void ForgetOne() {
        const auto old =
            std::ranges::find_if(shapes, [this](const Shape& shape) { return IsOld(shape); });
        if (old == shapes.end()) {
            return;
        }
        if (old->ready.empty()) {
            shapes.erase(old);
            return;
        }
        old->ready.pop_back();
        held -= old->bytes;
        --pictures;
    }

    std::vector<Shape> shapes;
    std::vector<Ask> asks; ///< of this frame's targets
    Asked asked{};
    u64 frame{};
    u64 spell{};
    u64 spell_until{};
    u64 paused_until{};
    u64 held{};
    u64 most{};
    size_t pictures{};
};

} // namespace Vulkan::TargetStock
