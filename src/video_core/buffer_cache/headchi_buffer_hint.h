// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

// HEADCHI_BUFFER_HINT (boot; 0 = default, 1, 2): what the buffer cache does with the guest memory
// of large uploads (256 KiB or more) every 600 frames.
//   0: as before: every recorded upload is hinted cold in one go, repeats included, no limit.
//   1: this planner. When a window of 600 frames closes, the recorded uploads are sorted and
//      merged. Only memory uploaded once in the window is planned, and not when it was hinted in
//      the window before and has come back. The plan is then worked off a few MiB a frame; a
//      range uploaded again since the window closed is skipped. A window that recorded more
//      uploads than the list holds plans nothing (the repeats can't be told then).
//   2: no buffer hint, and nothing is recorded.
// Only the choice of ranges is here; the hint itself is DeviceMemoryManager::HintCold. No locks:
// the buffer cache calls it under its own mutex, on the thread that ends the frame.
namespace VideoCommon::HeadchiBufferHint {

using Range = std::pair<std::uint64_t, std::uint64_t>; ///< device address, size in bytes

/// Uploads recorded per window at most (modes 1 only; 16 bytes each).
inline constexpr std::size_t MaxEntries = 4096;
/// Planned ranges at most; the rest of a window's are dropped (counted).
inline constexpr std::size_t MaxPlanned = 1024;
/// Bytes hinted a frame at most (1,024 pages walked).
inline constexpr std::uint64_t BytesPerFrame = std::uint64_t{4} << 20;
/// Planned ranges looked at a frame at most: each is compared with every upload recorded since.
inline constexpr std::size_t RangesPerFrame = 16;

struct Stats {
    std::uint64_t windows{};
    std::uint64_t windows_over{};    ///< windows that recorded more than the list holds
    std::uint64_t entries{};         ///< uploads recorded
    std::uint64_t merged{};          ///< ranges after merging
    std::uint64_t once{};            ///< of those, uploaded once
    std::uint64_t returned{};        ///< of those, hinted in the window before: left alone
    std::uint64_t planned{};         ///< ranges that went into a plan
    std::uint64_t plan_dropped{};    ///< ranges past MaxPlanned, or left when the next window closed
    std::uint64_t hinted{};          ///< ranges hinted (a part counts when the range is finished)
    std::uint64_t hinted_bytes{};
    std::uint64_t skipped_again{};   ///< planned ranges uploaded again before their turn
};

[[nodiscard]] constexpr bool Overlaps(const Range& a, const Range& b) noexcept {
    return a.first < b.first + b.second && b.first < a.first + a.second;
}

class Planner {
public:
    /// The window closes: `entries` (the uploads recorded in it, in any order) are consumed and
    /// left empty. `over` says the list was full, so uploads went unrecorded.
    void CloseWindow(std::vector<Range>& entries, bool over) {
        ++stats.windows;
        stats.entries += entries.size();
        stats.plan_dropped += plan.size() - next;
        plan.clear();
        next = 0;
        // What this window hinted is the "before" of the next one.
        std::sort(hinted_now.begin(), hinted_now.end());
        hinted_before.swap(hinted_now);
        hinted_now.clear();
        if (over) {
            ++stats.windows_over;
            entries.clear();
            return;
        }
        std::sort(entries.begin(), entries.end());
        std::size_t i = 0;
        while (i < entries.size()) {
            const std::uint64_t begin = entries[i].first;
            std::uint64_t end = begin + entries[i].second;
            std::size_t uploads = 1;
            for (++i; i < entries.size() && entries[i].first < end; ++i) {
                end = (std::max)(end, entries[i].first + entries[i].second);
                ++uploads;
            }
            ++stats.merged;
            if (uploads != 1 || end == begin) {
                continue;
            }
            ++stats.once;
            const Range range{begin, end - begin};
            if (HintedBefore(range)) {
                ++stats.returned;
                continue;
            }
            if (plan.size() >= MaxPlanned) {
                ++stats.plan_dropped;
                continue;
            }
            plan.push_back(range);
            ++stats.planned;
        }
        entries.clear();
    }

    /// Once a frame: hints up to `budget` bytes of the plan through `hint(address, size)`.
    /// `since` holds the uploads recorded since the window closed; `since_over` says that list
    /// is full, in which case nothing is hinted this frame. Returns the bytes hinted.
    template <typename Hint>
    std::uint64_t Step(const std::vector<Range>& since, bool since_over, std::uint64_t budget,
                       Hint&& hint) {
        std::uint64_t done = 0;
        if (since_over) {
            return done;
        }
        for (std::size_t looked = 0;
             next < plan.size() && done < budget && looked < RangesPerFrame; ++looked) {
            Range& range = plan[next];
            const bool again = std::any_of(since.begin(), since.end(), [&range](const Range& r) {
                return Overlaps(range, r);
            });
            if (again) {
                ++stats.skipped_again;
                ++next;
                continue;
            }
            const std::uint64_t take = (std::min)(range.second, budget - done);
            hint(range.first, take);
            hinted_now.emplace_back(range.first, take);
            done += take;
            stats.hinted_bytes += take;
            if (take == range.second) {
                ++stats.hinted;
                ++next;
            } else {
                range.first += take;
                range.second -= take;
            }
        }
        return done;
    }

    [[nodiscard]] std::size_t Left() const noexcept {
        return plan.size() - next;
    }

    Stats stats;

private:
    [[nodiscard]] bool HintedBefore(const Range& range) const {
        // Sorted by address; parts of one range are contiguous, so a look at the neighbours of
        // the first entry at or past its start is not enough: scan from the last one starting
        // before its end, backwards, while they can still reach it.
        auto it = std::lower_bound(hinted_before.begin(), hinted_before.end(),
                                   Range{range.first + range.second, 0});
        while (it != hinted_before.begin()) {
            --it;
            if (Overlaps(range, *it)) {
                return true;
            }
            // Hinted parts never exceed BytesPerFrame: nothing further back reaches the range.
            if (it->first + BytesPerFrame <= range.first) {
                break;
            }
        }
        return false;
    }

    std::vector<Range> plan;
    std::size_t next{};
    std::vector<Range> hinted_now;
    std::vector<Range> hinted_before;
};

} // namespace VideoCommon::HeadchiBufferHint
