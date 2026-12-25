// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <memory>
#include <unordered_set>
#include <cstddef>
#include <cstdlib>
#include <utility>
#include "common/slot_vector.h"

namespace VideoCommon {

template <class Image>
struct PendingImageDownload {
    bool is_swizzle;
    size_t async_buffer_id;
    Common::SlotId object_id;
    std::shared_ptr<Image> retired_image{};
    /// The GPU tick current when the retired image was deleted (0 without one, or on OpenGL).
    u64 retired_tick{};
    /// The image's modification_tick when its copy was recorded (CommitAsyncFlushes).
    u64 tick{};

    Image& GetImage(Common::SlotVector<Image>& images) const {
        return retired_image ? *retired_image : images[object_id];
    }
};

/// HEADCHI_IMAGE_READBACK (default 0 = as before; read once): a guest read of an image the GPU
/// wrote again after an earlier read gets the new contents. Before, only the first read of an image
/// waited for a copy; later ones took what the last queued copy had left in guest memory.
/// After zortos293/Lichii#3602 (commit 25989b0c4), which clears GpuModified instead of keeping
/// readback_tick: here more depends on that flag (write-backs, joins, prepared render targets).
[[nodiscard]] inline bool ImageReadbackOn() {
    static const bool on = [] {
        const char* const value = std::getenv("HEADCHI_IMAGE_READBACK");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}

/// Whether guest memory got the image's last GPU write (ImageBase::readback_tick).
template <class Image>
[[nodiscard]] constexpr bool GuestHasLastWrite(const Image& image) noexcept {
    return image.readback_tick != 0 && image.readback_tick == image.modification_tick;
}

/// Whether a copy recorded at `tick` brings nothing newer than what a read already copied back.
template <class Image>
[[nodiscard]] constexpr bool IsOlderReadback(const Image& image, u64 tick) noexcept {
    return tick != 0 && image.readback_tick >= tick;
}

/// A copy recorded at `tick` was written to guest memory. It counts only if the GPU has not written
/// the image since, and the CPU has not either (dirty now, or uploaded again since the copy).
template <class Image>
constexpr void NoteReadback(Image& image, u64 tick, bool cpu_modified) noexcept {
    if (image.modification_tick == tick && image.load_tick < tick && !cpu_modified) {
        image.readback_tick = tick;
    }
}

// Whole-image copies are recorded together at commit time. Repeated requests
// for the same live image therefore observe the same contents. Keep the first
// occurrence so reverse CPU writeback order remains unchanged for aliases.
template <class Image, class Downloads>
size_t DeduplicatePendingImageDownloads(Downloads& downloads, Common::SlotVector<Image>& images) {
    std::unordered_set<const Image*> seen;
    const size_t previous_size = downloads.size();
    const auto end = std::remove_if(downloads.begin(), downloads.end(), [&](const auto& download) {
        return download.is_swizzle && !seen.insert(&download.GetImage(images)).second;
    });
    downloads.erase(end, downloads.end());
    return previous_size - downloads.size();
}

// Cache slots may be recycled before queued GPU downloads are submitted or
// consumed. Keep the actual image, including its metadata, until those finish.
// Returns the kept image (null when no download names it). A download lands once the GPU passed
// its own copy, which can be before the GPU is past work recorded after that copy (the image
// drawn to or read again, then deleted at `tick`): the caller holds the returned reference until
// the GPU passes `tick` (Fritchii's free guard), so the landing never frees it in use.
template <class Image, class Downloads, class Batches>
std::shared_ptr<Image> RetainPendingImageDownloads(Common::SlotId id, Image& image,
                                                   Downloads& pending, Batches& submitted,
                                                   u64 tick) {
    std::shared_ptr<Image> retained;
    const auto retain = [&](auto& downloads) {
        for (auto& download : downloads) {
            if (!download.is_swizzle || download.object_id != id || download.retired_image) continue;
            if (!retained) retained = std::make_shared<Image>(std::move(image));
            download.retired_image = retained;
            download.retired_tick = tick;
        }
    };
    retain(pending);
    for (auto& downloads : submitted) retain(downloads);
    return retained;
}

} // namespace VideoCommon
