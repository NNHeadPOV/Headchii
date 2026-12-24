// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cstdlib>
#include <iterator>
#include <string>

#include <fmt/format.h>

#include "common/logging.h"
#include "video_core/renderer_vulkan/copy_replace.h"

namespace Vulkan::CopyReplace {

int Mode() {
    static const int mode = [] {
        const char* const value = std::getenv("HEADCHI_COPY_REPLACE");
        const int parsed = value != nullptr ? std::atoi(value) : 0;
        const int result = parsed >= 1 && parsed <= 3 ? parsed : 0;
        if (result != 0) {
            LOG_INFO(Render_Vulkan,
                     "HEADCHI_COPY_REPLACE={}: a copy whose bytes a later copy of the same batch "
                     "writes again {}",
                     result,
                     result == 1   ? "ends the batch as today; the batches without it are counted"
                     : result == 2 ? "is taken out of the batch"
                                   : "is taken out of the batch, every batch checked");
        }
        return result;
    }();
    return mode;
}

void Recorder::StartStep() {
    using namespace std::chrono_literals;
    static constexpr std::chrono::seconds window{Seconds};
    const Time now = clock != nullptr ? clock() : std::chrono::steady_clock::now();
    if (since == Time{}) {
        since = now;
    }
    if (now - since >= window) {
        Log(std::chrono::duration<double>(now - since).count());
        counts = {};
        since += window * ((now - since) / window);
    }
    second = static_cast<size_t>((now - since) / 1s);
}

void Recorder::Log(double began) const {
    // As recorded, and as the other rule makes them (mode 2 does not know those).
    Second sum;
    std::string by_second;
    for (const Second& it : counts.seconds) {
        sum.recorded.batches += it.recorded.batches;
        sum.recorded.pairs += it.recorded.pairs;
        sum.other.batches += it.other.batches;
        sum.other.pairs += it.other.pairs;
        const Made& today = mode == 1 ? it.recorded : it.other;
        const Made& replacing = mode == 1 ? it.other : it.recorded;
        if (mode == 2) {
            fmt::format_to(std::back_inserter(by_second), " {} ({})", replacing.batches,
                           it.replaced);
        } else {
            fmt::format_to(std::back_inserter(by_second), " {}>{} ({})", today.batches,
                           replacing.batches, it.replaced);
        }
    }
    std::string made;
    if (mode == 2) {
        made = fmt::format("{} batches with {} barriers", sum.recorded.batches,
                           2 * sum.recorded.pairs);
    } else {
        const Made& today = mode == 1 ? sum.recorded : sum.other;
        const Made& replacing = mode == 1 ? sum.other : sum.recorded;
        // Signed: a batch that went on can end later, in a window where today's does not.
        const auto change = [](u64 from, u64 to) {
            return static_cast<s64>(to) - static_cast<s64>(from);
        };
        made = fmt::format("batches {} today, {} with replacing ({:+}); barriers {} today, {} with "
                           "replacing ({:+})",
                           today.batches, replacing.batches,
                           change(today.batches, replacing.batches), 2 * today.pairs,
                           2 * replacing.pairs, 2 * change(today.pairs, replacing.pairs));
    }
    const auto outcome = [this](Outcome which) {
        return counts.outcomes[static_cast<size_t>(which)];
    };
    LOG_INFO(Render_Vulkan,
             "HEADCHI_COPY_REPLACE={} 10 s: {} regions, {}; replaced {} of the same bytes, {} that "
             "cover more, {} copies and {} KiB not copied; batches still ended by some of its bytes "
             "{}, a buffer read and written {}, full {}, several regions in one call {}{}",
             mode, counts.regions, made, outcome(Outcome::Exact), outcome(Outcome::Covered),
             counts.dropped.copies, counts.dropped.bytes >> 10, outcome(Outcome::Partial),
             outcome(Outcome::Conflict), outcome(Outcome::Full), outcome(Outcome::Several),
             mode == 3 ? fmt::format("; wrong this session {} (must be 0)", wrong) : std::string{});
    LOG_INFO(Render_Vulkan, "  by second, the first began {:.1f} s ago, batches {}(replaced):{}",
             began, mode == 2 ? "" : "today>with replacing ", by_second);
}

} // namespace Vulkan::CopyReplace
