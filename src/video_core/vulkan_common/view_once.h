// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/vulkan_common/vulkan.h"

/// HEADCHI_VIEW_ONCE (boot): fewer vkCreateImageView calls, and views that ask for less. A driver
/// may look for a free descriptor slot for every view, and for each usage of it.
/// 0 = off (default). 1 = a single-layer 2D view makes one plain view without STORAGE; its array
/// view is made when a shader first binds it. 2 = 1, and an image that goes to the image pool
/// takes these views along for the next image made from it.
/// HEADCHI_VIEW_CHECK=1 (boot, with any HEADCHI_VIEW_ONCE): checks every reused view against a
/// record of its own: the one asked for, its image still there, the card done with it. It says
/// nothing about the picture in a pooled image, which HEADCHI_VIEW_ONCE does not touch. A run
/// passes only with its "View check FINAL ... END" line, all faults 0 and no "FAULT" line. The log
/// can leave any line out, that one too: no FINAL line = no result, not a pass.
namespace Vulkan::ViewOnce {

[[nodiscard]] constexpr int ParseMode(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0' || value[1] != '\0') {
        return 0;
    }
    return value[0] == '1' ? 1 : value[0] == '2' ? 2 : 0;
}

[[nodiscard]] inline int Mode() noexcept {
    static const int mode = ParseMode(std::getenv("HEADCHI_VIEW_ONCE"));
    return mode;
}

[[nodiscard]] inline bool CheckOn() noexcept {
    static const bool on = ParseMode(std::getenv("HEADCHI_VIEW_CHECK")) == 1;
    return on;
}

struct Shape {
    bool plain_type; ///< the view is a 2D (or rectangle) one, not an array, cube, 1D or 3D one
    bool image_2d;   ///< the image is a 2D one, not a 3D one seen by slice
    s32 view_layers;
    s32 image_layers;
    u32 samples;
};

/// The views that may do with one plain view. Everything else keeps the views it always had.
[[nodiscard]] constexpr bool OnePlainView(const Shape& shape) noexcept {
    return shape.plain_type && shape.image_2d && shape.view_layers == 1 &&
           shape.image_layers == 1 && shape.samples == 1;
}

/// The usage of such a view: storage writes go through ImageView::StorageView's own views.
[[nodiscard]] constexpr VkImageUsageFlags BaseUsage(VkImageUsageFlags usage) noexcept {
    const VkImageUsageFlags without = usage & ~VkImageUsageFlags{VK_IMAGE_USAGE_STORAGE_BIT};
    return (without & VK_IMAGE_USAGE_SAMPLED_BIT) != 0 ? without : usage;
}

/// Every parameter of a view. Views are made from a key, so equal keys mean equal views.
struct ViewKey {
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
    bool astc_unorm8{}; ///< VkImageViewASTCDecodeModeEXT with R8G8B8A8_UNORM

    bool operator==(const ViewKey&) const noexcept = default;
};

/// The key of the plain view `ci` describes (its viewType and pNext are not read).
[[nodiscard]] inline ViewKey PlainKey(const VkImageViewCreateInfo& ci, VkImageUsageFlags usage,
                                      bool astc_unorm8) noexcept {
    return ViewKey{
        .image = ci.image,
        .type = VK_IMAGE_VIEW_TYPE_2D,
        .format = ci.format,
        .r = ci.components.r,
        .g = ci.components.g,
        .b = ci.components.b,
        .a = ci.components.a,
        .aspect = ci.subresourceRange.aspectMask,
        .level = ci.subresourceRange.baseMipLevel,
        .levels = ci.subresourceRange.levelCount,
        .layer = ci.subresourceRange.baseArrayLayer,
        .layers = ci.subresourceRange.layerCount,
        .usage = usage,
        .astc_unorm8 = astc_unorm8,
    };
}

[[nodiscard]] inline ViewKey ArrayKey(ViewKey plain) noexcept {
    plain.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    return plain;
}

/// The create info of a key. `view` points into the object, so it stays where it was made.
struct CreateInfo {
    explicit CreateInfo(const ViewKey& key) noexcept
        : usage{
              .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
              .pNext = nullptr,
              .usage = key.usage,
          },
          astc{
              .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_ASTC_DECODE_MODE_EXT,
              .pNext = &usage,
              .decodeMode = VK_FORMAT_R8G8B8A8_UNORM,
          },
          view{
              .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
              .pNext = key.astc_unorm8 ? static_cast<const void*>(&astc) : &usage,
              .flags = 0,
              .image = key.image,
              .viewType = key.type,
              .format = key.format,
              .components{.r = key.r, .g = key.g, .b = key.b, .a = key.a},
              .subresourceRange{
                  .aspectMask = key.aspect,
                  .baseMipLevel = key.level,
                  .levelCount = key.levels,
                  .baseArrayLayer = key.layer,
                  .layerCount = key.layers,
              },
          } {}
    CreateInfo(const CreateInfo&) = delete;
    CreateInfo& operator=(const CreateInfo&) = delete;

    VkImageViewUsageCreateInfo usage;
    VkImageViewASTCDecodeModeEXT astc;
    VkImageViewCreateInfo view;
};

/// HEADCHI_VIEW_ONCE=2: the views that wait with an image for its next life. `View` owns a view
/// (vk::ImageView). Two equal views can both wait: a render target and a texture of the same
/// image often have the same parameters, and each takes its own.
template <typename View>
class KeptViews {
public:
    /// Add stops here; views that match nothing any more can't pile up.
    static constexpr size_t Max = 8;

    /// Takes `view` over; false, with `view` untouched, when it is empty, there is no room or no
    /// host memory. The room is made first: the GPU may still use the view, so it must not be lost.
    bool Add(const ViewKey& key, View& view) noexcept {
        if (!view || entries.size() >= Max || !Reserve(Max)) {
            return false;
        }
        entries.push_back(Entry{key, std::move(view)});
        return true;
    }

    /// The view made with exactly these parameters, or an empty one.
    [[nodiscard]] View Take(const ViewKey& key) {
        const auto it = std::ranges::find(entries, key, &Entry::key);
        if (it == entries.end()) {
            return View{};
        }
        View view = std::move(it->view);
        entries.erase(it);
        return view;
    }

    /// Splits off the views of `image`. Only once the GPU is done with them: without host memory
    /// for the list they are destroyed here.
    [[nodiscard]] KeptViews TakeImage(VkImage image) noexcept {
        KeptViews out;
        if (entries.empty()) {
            return out;
        }
        const auto rest = std::stable_partition(
            entries.begin(), entries.end(),
            [image](const Entry& entry) { return entry.key.image != image; });
        if (rest != entries.end() && out.Reserve(entries.size())) {
            out.entries.insert(out.entries.end(), std::make_move_iterator(rest),
                               std::make_move_iterator(entries.end()));
        }
        entries.erase(rest, entries.end());
        return out;
    }

    /// Adds all of `other`'s views (a pooled image's, to the image made from it). The GPU is done
    /// with them: without host memory for the list they are destroyed here.
    void Absorb(KeptViews&& other) noexcept {
        if (other.entries.empty()) {
            return;
        }
        if (entries.empty()) {
            entries.swap(other.entries);
        } else if (Reserve(entries.size() + other.entries.size())) {
            entries.insert(entries.end(), std::make_move_iterator(other.entries.begin()),
                           std::make_move_iterator(other.entries.end()));
        }
        other.entries.clear();
    }

    /// Destroys the views. Before their image is destroyed, and with the GPU done with them.
    void Clear() noexcept {
        entries.clear();
    }

    [[nodiscard]] size_t Size() const noexcept {
        return entries.size();
    }

private:
    struct Entry {
        ViewKey key;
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
};

/// In a constructor's body: when the body throws, the views go before the members, among them the
/// images the views belong to, are destroyed (the destructor does not run then).
template <typename View>
class ClearIfThrown {
public:
    explicit ClearIfThrown(KeptViews<View>& views_) noexcept
        : views{views_}, exceptions{std::uncaught_exceptions()} {}
    ~ClearIfThrown() {
        if (std::uncaught_exceptions() > exceptions) {
            views.Clear();
        }
    }
    ClearIfThrown(const ClearIfThrown&) = delete;
    ClearIfThrown& operator=(const ClearIfThrown&) = delete;

private:
    KeptViews<View>& views;
    int exceptions;
};

/// HEADCHI_VIEW_CHECK: what became of each view made from a key, kept apart from KeptViews so
/// that a mistake there shows. Destroying calls come in before the driver call, so a handle the
/// driver gives out again is a new entry.
class ViewLedger {
public:
    enum class Verdict {
        Right,
        WrongKey,  ///< not the view asked for: other parameters, another image or not known
        ImageGone, ///< its image was destroyed since the view was made
        InUse,     ///< the graphics card had not finished the work recorded before the delete
    };

    /// Since the program started.
    struct Totals {
        u64 reused{};
        u64 wrong_key{};
        u64 image_gone{};
        u64 in_use{};
        u64 left_waiting{};       ///< views still waiting when their image was destroyed
        u64 unconfirmed_fences{}; ///< fence waits that failed, without timeline semaphores
    };

    void Made(VkImageView view, const ViewKey& key) {
        std::scoped_lock lock{mutex};
        entries.insert_or_assign(view, Entry{.key = key});
    }

    /// The view waits with its deleted image; `tick` is the work that may still use it.
    void Waits(VkImageView view, u64 tick) {
        std::scoped_lock lock{mutex};
        if (const auto it = entries.find(view); it != entries.end()) {
            it->second.waits = true;
            it->second.tick = tick;
        }
    }

    /// The image of these handles was queued for deletion: `tick` is the work every view waiting
    /// with it waits for, also one that went unused through the image's last life.
    void Queued(VkImage original, VkImage scaled, u64 tick) {
        std::scoped_lock lock{mutex};
        for (auto& [view, entry] : entries) {
            if (entry.waits && !entry.image_gone &&
                (entry.key.image == original || entry.key.image == scaled)) {
                entry.tick = (std::max)(entry.tick, tick);
            }
        }
    }

    /// A fence wait failed and its tick counts as done all the same: InUse can't be trusted.
    void FenceUnconfirmed() {
        std::scoped_lock lock{mutex};
        ++totals.unconfirmed_fences;
    }

    /// Counts every fault it finds and returns the first.
    template <typename IsFree>
    [[nodiscard]] Verdict Reused(VkImageView view, const ViewKey& key, IsFree&& is_free) {
        std::scoped_lock lock{mutex};
        ++totals.reused;
        const auto it = entries.find(view);
        if (it == entries.end()) {
            ++totals.wrong_key;
            return Verdict::WrongKey;
        }
        Entry& entry = it->second;
        const bool waited = std::exchange(entry.waits, false);
        const bool wrong = !waited || !(entry.key == key);
        const bool busy = waited && !is_free(entry.tick);
        totals.wrong_key += wrong ? 1 : 0;
        totals.image_gone += entry.image_gone ? 1 : 0;
        totals.in_use += busy ? 1 : 0;
        if (wrong) {
            return Verdict::WrongKey;
        }
        if (entry.image_gone) {
            return Verdict::ImageGone;
        }
        return busy ? Verdict::InUse : Verdict::Right;
    }

    void ViewDestroyed(VkImageView view) {
        std::scoped_lock lock{mutex};
        entries.erase(view);
    }

    /// Returns how many views still wait with the image (they must go first).
    size_t ImageDestroyed(VkImage image) {
        std::scoped_lock lock{mutex};
        size_t waiting = 0;
        for (auto& [view, entry] : entries) {
            if (entry.key.image == image && !entry.image_gone) {
                entry.image_gone = true;
                waiting += entry.waits ? 1 : 0;
            }
        }
        totals.left_waiting += waiting;
        return waiting;
    }

    [[nodiscard]] Totals Read() {
        std::scoped_lock lock{mutex};
        return totals;
    }

private:
    struct Entry {
        ViewKey key;
        u64 tick{};
        bool waits{};
        bool image_gone{};
    };

    std::mutex mutex;
    std::unordered_map<VkImageView, Entry> entries;
    Totals totals;
};
inline ViewLedger g_ledger;

/// At once, so that a fault after the last 10 second line shows too; the first 16 only.
inline void ReportFault(const char* what) {
    static std::atomic<u32> reported{};
    if (reported.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_ERROR(Render_Vulkan, "View check FAULT: {}", what);
    }
}

inline void ReportVerdict(ViewLedger::Verdict verdict) {
    switch (verdict) {
    case ViewLedger::Verdict::Right:
        break;
    case ViewLedger::Verdict::WrongKey:
        ReportFault("a reused view is not the one asked for");
        break;
    case ViewLedger::Verdict::ImageGone:
        ReportFault("the image of a reused view was destroyed");
        break;
    case ViewLedger::Verdict::InUse:
        ReportFault("a view was reused before the card was done with it");
        break;
    }
}

/// Before a vkDestroyImageView, from any thread.
inline void NoteViewDestroyed(VkImageView view) {
    if (CheckOn()) [[unlikely]] {
        g_ledger.ViewDestroyed(view);
    }
}

/// Before a vkDestroyImage, from any thread.
inline void NoteImageDestroyed(VkImage image) {
    if (CheckOn()) [[unlikely]] {
        if (g_ledger.ImageDestroyed(image) != 0) {
            ReportFault("an image was destroyed before the views waiting with it");
        }
    }
}

/// The result of a fence wait, before its tick counts as done (no timeline semaphores).
inline void NoteFenceWait(VkResult result) {
    if (result != VK_SUCCESS && CheckOn()) [[unlikely]] {
        g_ledger.FenceUnconfirmed();
        ReportFault("a fence wait failed: the card's progress is not certain");
    }
}

/// Each tick of the texture cache, from one thread: HEADCHI_VIEW_CHECK's line every 10 seconds.
inline void TickCheck() {
    if (!CheckOn()) [[likely]] {
        return;
    }
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last = Clock::now();
    const auto now = Clock::now();
    if (now - last < std::chrono::seconds{10}) {
        return;
    }
    last = now;
    const ViewLedger::Totals totals = g_ledger.Read();
    LOG_INFO(Render_Vulkan,
             "View check (HEADCHI_VIEW_ONCE={}), totals since the program started: {} reused views "
             "checked; must be 0: not the view asked for {}, image destroyed since {}, card not "
             "done with the work before the delete {}, views still waiting with an image when it "
             "was destroyed {}, fence waits that failed {}. Only the FINAL line counts",
             Mode(), totals.reused, totals.wrong_key, totals.image_gone, totals.in_use,
             totals.left_waiting, totals.unconfirmed_fences);
}

/// The first member of RendererVulkan, so it is destroyed after the others: the texture cache, the
/// image pool, the free thread and the fence worker are gone, and nothing counts any more.
/// An ordinary log line: a filter, the log's size limit or a killed process can leave it out, the
/// first two on a normal close too. No FINAL line = no result, not a pass.
struct FinalRecord {
    FinalRecord() = default;
    FinalRecord(const FinalRecord&) = delete;
    FinalRecord& operator=(const FinalRecord&) = delete;

    /// The renderer's destructor waited for the card. Without this, or if it failed: no line.
    void Closing(VkResult idle) noexcept {
        closed = idle == VK_SUCCESS;
    }

    ~FinalRecord() {
        if (!closed || !CheckOn() || std::uncaught_exceptions() != 0) {
            return;
        }
        const ViewLedger::Totals totals = g_ledger.Read();
        LOG_INFO(Render_Vulkan,
                 "View check FINAL mode={} reused={} wrong_view={} image_destroyed={} in_use={} "
                 "left_waiting={} failed_fence_waits={} END",
                 Mode(), totals.reused, totals.wrong_key, totals.image_gone, totals.in_use,
                 totals.left_waiting, totals.unconfirmed_fences);
    }

private:
    bool closed = false;
};

} // namespace Vulkan::ViewOnce
