// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "common/common_types.h"

/// HEADCHI_SPENT_VIEWS (boot, 0 = off, default): the storage views the graphics card decodes an
/// ASTC texture through, one for each mip level, are used once. Today each picture keeps them
/// until it is deleted. A driver can keep views in one table and search it for a free place at
/// each new view, so thousands of kept ones make every new view of any picture slower.
/// 1 = they are destroyed once the card is done with the decode, or with their picture if that
/// goes first. A picture that is decoded again makes them again, and keeps them from then on.
/// What is decoded, and into what, is the same.
/// HEADCHI_SPENT_VIEWS_LOG=1 (boot, also with the switch at 0): a line every 600 frames with the
/// price of a view, for the comparison.
/// HEADCHI_VIEW_CHECK=1 (view_once.h) also watches these views, at the driver calls themselves: an
/// image destroyed before a view waiting with it counts there, and must be 0.
namespace Vulkan::SpentViews {

[[nodiscard]] inline bool Parse(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

[[nodiscard]] inline bool Enabled() noexcept {
    static const bool enabled = Parse(std::getenv("HEADCHI_SPENT_VIEWS"));
    return enabled;
}

[[nodiscard]] inline bool Log() noexcept {
    static const bool enabled = Parse(std::getenv("HEADCHI_SPENT_VIEWS_LOG"));
    return enabled;
}

using Clock = std::chrono::steady_clock;

[[nodiscard]] inline u64 NsSince(Clock::time_point start) noexcept {
    return static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
}

/// The views of pictures (not the decode views) made since the last line, with HEADCHI_SPENT_VIEWS_LOG.
struct Price {
    std::atomic<u64> calls{};
    std::atomic<u64> ns{};
};
inline Price g_price;

/// Times one driver call for a view of a picture. One flag test with the log off.
template <typename Make>
[[nodiscard]] auto Timed(Make&& make) {
    if (!Log()) [[likely]] {
        return make();
    }
    const auto start = Clock::now();
    auto view = make();
    g_price.ns.fetch_add(NsSince(start), std::memory_order_relaxed);
    g_price.calls.fetch_add(1, std::memory_order_relaxed);
    return view;
}

/// What happened to decode views. The texture cache's thread only.
struct Counts {
    u64 pictures{};     ///< pictures whose decode views were let go
    u64 let_go{};       ///< those views
    u64 destroyed{};    ///< of them, destroyed by the queue: the card was done with the decode
    u64 with_picture{}; ///< of them, gone with their picture before that
    u64 destroy_ns{};   ///< time in the queue's destroying
    u64 again{};        ///< made again, because their picture was decoded again
    u64 kept{};         ///< pictures that kept theirs for lack of host memory
    u64 faults{};       ///< views used later than the work they were let go with; must be 0
};

template <typename View>
class Queue;

/// A picture's decode views on their way out. The picture owns them: whatever destroys it, on
/// whichever thread, destroys them first. `View` owns a view (vk::ImageView).
template <typename View>
class Parked {
public:
    Parked() = default;
    ~Parked() {
        Drop();
    }
    Parked(const Parked&) = delete;
    Parked& operator=(const Parked&) = delete;
    Parked(Parked&&) noexcept = default;
    Parked& operator=(Parked&& rhs) noexcept {
        if (this != &rhs) {
            Drop();
            block = std::move(rhs.block);
        }
        return *this;
    }

    /// Destroys what the queue has not destroyed yet. When it returns no view is left, also if the
    /// queue was at them just now, so the picture's image can be destroyed or given away.
    void Drop() noexcept {
        if (block) {
            {
                std::scoped_lock lock{block->mutex};
                block->views.clear();
            }
            block.reset();
        }
    }

private:
    friend class Queue<View>;
    struct Block {
        std::mutex mutex;
        std::vector<View> views;
    };
    std::shared_ptr<Block> block;
};

/// When the parked views may go. It never owns one. Used by the texture cache's thread.
template <typename View>
class Queue {
public:
    /// Besides the card being done, this many frames pass. A margin only.
    static constexpr u64 MinFrames = 8;
    /// Destroyed in one frame at most, or a sixteenth of what waits (a load screen's).
    static constexpr size_t PerFrame = 256;

    /// Moves the views of `views`, which keeps its size and holds empty ones after, to `parked`,
    /// the picture's. `used` is the work they were last asked for in, `tick` the work recorded
    /// now. False, with `views` as it was, when there is nothing in it, `parked` is in use or
    /// there is no host memory.
    [[nodiscard]] bool Add(u64 used, u64 tick, std::vector<View>& views, Parked<View>& parked,
                           Counts& counts) noexcept {
        const auto held = static_cast<size_t>(
            std::ranges::count_if(views, [](const View& view) { return static_cast<bool>(view); }));
        if (held == 0 || parked.block) {
            return false;
        }
        std::shared_ptr<Block> block;
        try {
            block = std::make_shared<Block>();
            block->views.reserve(held);
            batches.push_back(Batch{
                .tick = (std::max)(used, tick), .frame = frame, .held = held, .block = block});
        } catch (const std::bad_alloc&) {
            ++counts.kept;
            return false;
        }
        // Never before the work that used them: that they are used later is a mistake to see.
        counts.faults += used > tick ? held : 0;
        for (View& view : views) {
            if (view) {
                block->views.push_back(std::move(view));
            }
        }
        parked.block = std::move(block);
        waiting += held;
        ++counts.pictures;
        counts.let_go += held;
        return true;
    }

    /// Once a frame: destroys what the card is done with, oldest first.
    template <typename IsFree>
    void Tick(IsFree&& is_free, Counts& counts) {
        ++frame;
        if (batches.empty()) {
            return;
        }
        const size_t most = (std::max)(PerFrame, waiting / 16);
        const auto start = Clock::now();
        size_t done = 0;
        while (!batches.empty() && done < most) {
            const Batch& oldest = batches.front();
            if (frame - oldest.frame < MinFrames || !is_free(oldest.tick)) {
                break;
            }
            const size_t destroyed = Destroy(oldest);
            done += destroyed;
            counts.with_picture += oldest.held - destroyed;
            waiting -= oldest.held;
            batches.pop_front();
        }
        if (done != 0) {
            counts.destroyed += done;
            counts.destroy_ns += NsSince(start);
        }
    }

    /// Views let go and not known to be gone.
    [[nodiscard]] size_t Waiting() const noexcept {
        return waiting;
    }

private:
    using Block = typename Parked<View>::Block;
    struct Batch {
        u64 tick{};
        u64 frame{};
        size_t held{};
        std::weak_ptr<Block> block;
    };

    /// Returns how many views it destroyed: none if the picture is gone, or going on another
    /// thread at this moment (that one destroys them; there is nothing to wait for).
    [[nodiscard]] static size_t Destroy(const Batch& batch) {
        const std::shared_ptr<Block> block = batch.block.lock();
        if (!block) {
            return 0;
        }
        const std::unique_lock lock{block->mutex, std::try_to_lock};
        if (!lock.owns_lock()) {
            return 0;
        }
        const size_t views = block->views.size();
        block->views.clear();
        return views;
    }

    std::deque<Batch> batches;
    size_t waiting{};
    u64 frame{};
};

} // namespace Vulkan::SpentViews
