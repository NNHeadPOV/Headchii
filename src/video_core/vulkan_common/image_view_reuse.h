// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <exception>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan {

/// The usage of a view that no shader stores through: ImageView::StorageView makes views of its own
/// for that. A driver may set up a descriptor for each usage a view has.
[[nodiscard]] constexpr VkImageUsageFlags UsageWithoutStorage(VkImageUsageFlags usage) noexcept {
    const VkImageUsageFlags without = usage & ~VkImageUsageFlags{VK_IMAGE_USAGE_STORAGE_BIT};
    return (without & VK_IMAGE_USAGE_SAMPLED_BIT) != 0 ? without : usage;
}

/// Everything a texture view is made from. Views are made from their key (ImageViewCreateInfo), so
/// two views with equal keys are interchangeable.
struct ImageViewKey {
    VkImage image{};
    VkImageViewType type{};
    VkFormat format{};
    VkComponentSwizzle r{};
    VkComponentSwizzle g{};
    VkComponentSwizzle b{};
    VkComponentSwizzle a{};
    VkImageAspectFlags aspect{};
    u32 level{};
    u32 levels{};
    u32 layer{};
    u32 layers{};
    VkImageUsageFlags usage{};
    bool astc_unorm8{}; ///< Decodes ASTC to R8G8B8A8_UNORM (VK_EXT_astc_decode_mode)

    bool operator==(const ImageViewKey&) const noexcept = default;
};

/// The create info of a key. `view` points into the object.
struct ImageViewCreateInfo {
    explicit ImageViewCreateInfo(const ImageViewKey& key) noexcept
        : usage{
              .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
              .pNext = nullptr,
              .usage = key.usage,
          },
          astc_decode_mode{
              .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_ASTC_DECODE_MODE_EXT,
              .pNext = &usage,
              .decodeMode = VK_FORMAT_R8G8B8A8_UNORM,
          },
          view{
              .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
              .pNext = key.astc_unorm8 ? static_cast<const void*>(&astc_decode_mode)
                                       : static_cast<const void*>(&usage),
              .flags = 0,
              .image = key.image,
              .viewType = key.type,
              .format = key.format,
              .components{
                  .r = key.r,
                  .g = key.g,
                  .b = key.b,
                  .a = key.a,
              },
              .subresourceRange{
                  .aspectMask = key.aspect,
                  .baseMipLevel = key.level,
                  .levelCount = key.levels,
                  .baseArrayLayer = key.layer,
                  .layerCount = key.layers,
              },
          } {}

    ImageViewCreateInfo(const ImageViewCreateInfo&) = delete;
    ImageViewCreateInfo& operator=(const ImageViewCreateInfo&) = delete;

    VkImageViewUsageCreateInfo usage;
    VkImageViewASTCDecodeModeEXT astc_decode_mode;
    VkImageViewCreateInfo view;
};

/// Views without an owner that wait with their image for its next life. View owns a view
/// (vk::ImageView) and destroys it. Equal views may wait side by side: a render target and a
/// texture of one image can have the same key, and each takes its own.
///
/// The oldest are at the front: first the idle ones, which came with the image from the pool (the
/// GPU was done with them then, and nobody took them since), then the ones Add brought, which the
/// GPU may still use. Nothing here throws: without host memory for the list, a view stays with its
/// owner (Add) or is destroyed where the GPU is known to be done with it (Absorb, TakeImage).
template <typename View>
class KeptImageViews {
public:
    /// The most views Add leaves here, so also the most that come with one image. An image and its
    /// upscaled one can bring as many each (Absorb).
    static constexpr size_t MaxViews = 8;

    KeptImageViews() = default;
    KeptImageViews(KeptImageViews&& other) noexcept
        : entries{std::move(other.entries)}, num_idle{std::exchange(other.num_idle, 0)} {}
    KeptImageViews& operator=(KeptImageViews&& other) noexcept {
        if (this != &other) {
            Clear();
            entries.swap(other.entries);
            num_idle = std::exchange(other.num_idle, 0);
        }
        return *this;
    }

    /// Takes view over. An idle view makes room when the list is full. False, with view untouched,
    /// when view is empty or there is no room or no host memory for it.
    bool Add(const ImageViewKey& key, View& view) noexcept {
        if (!view || !Reserve(MaxViews)) {
            return false;
        }
        while (entries.size() >= MaxViews) {
            if (num_idle == 0) {
                return false;
            }
            entries.erase(entries.begin());
            --num_idle;
        }
        entries.push_back(Entry{key, std::move(view)});
        return true;
    }

    /// A view made from exactly this key, or an empty one.
    [[nodiscard]] View Take(const ImageViewKey& key) noexcept {
        const auto it = std::ranges::find(entries, key, &Entry::key);
        if (it == entries.end()) {
            return View{};
        }
        View view = std::move(it->view);
        if (static_cast<size_t>(it - entries.begin()) < num_idle) {
            --num_idle;
        }
        entries.erase(it);
        return view;
    }

    /// Splits off the views of image. Only once the GPU is done with every view here.
    [[nodiscard]] KeptImageViews TakeImage(VkImage image) noexcept {
        KeptImageViews out;
        if (std::ranges::all_of(
                entries, [image](const Entry& entry) { return entry.key.image == image; })) {
            out.entries.swap(entries);
        } else if (out.Reserve(entries.size())) {
            for (Entry& entry : entries) {
                if (entry.key.image == image) {
                    out.entries.push_back(Entry{entry.key, std::move(entry.view)});
                }
            }
        }
        std::erase_if(entries, [image](const Entry& entry) { return entry.key.image == image; });
        num_idle = entries.size();
        out.num_idle = out.entries.size();
        return out;
    }

    /// Adds the views that came with an image from the pool. The GPU is done with them.
    void Absorb(KeptImageViews&& other) noexcept {
        if (entries.empty()) {
            entries.swap(other.entries);
            num_idle = entries.size();
        } else if (Reserve(entries.size() + other.entries.size())) {
            for (Entry& entry : other.entries) {
                entries.insert(entries.begin() + static_cast<std::ptrdiff_t>(num_idle),
                               Entry{entry.key, std::move(entry.view)});
                ++num_idle;
            }
        }
        other.Clear();
    }

    /// Destroys the views. Only once the GPU is done with them.
    void Clear() noexcept {
        entries.clear();
        num_idle = 0;
    }

    [[nodiscard]] size_t Size() const noexcept {
        return entries.size();
    }

    [[nodiscard]] bool Empty() const noexcept {
        return entries.empty();
    }

private:
    struct Entry {
        ImageViewKey key;
        View view;
    };

    [[nodiscard]] bool Reserve(size_t size) noexcept {
        try {
            entries.reserve(size);
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }

    std::vector<Entry> entries;
    size_t num_idle = 0;
};

} // namespace Vulkan
