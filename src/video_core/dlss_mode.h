// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include "common/settings_enums.h"

namespace VideoCommon::DlssMode {

using Quality = Settings::NvidiaDlssQuality;

struct Extent {
    u32 width;
    u32 height;
};

struct Range {
    Extent min;
    Extent max;
};

constexpr bool Fits(Extent render, Extent output, Quality mode, Range range) {
    return render.width != 0 && render.height != 0 && output.width != 0 && output.height != 0 &&
           render.width >= range.min.width && render.width <= range.max.width &&
           render.height >= range.min.height && render.height <= range.max.height &&
           (mode != Quality::Native ||
            (render.width == output.width && render.height == output.height));
}

constexpr Quality Preferred(Extent render, Extent output) {
    const float ratio =
        output.width ? static_cast<float>(render.width) / static_cast<float>(output.width) : 0.0f;
    if (ratio >= 0.99f) {
        return Quality::Native;
    }
    if (ratio >= 0.65f) {
        return Quality::Quality;
    }
    if (ratio >= 0.57f) {
        return Quality::Balanced;
    }
    if (ratio >= 0.49f) {
        return Quality::Performance;
    }
    return Quality::UltraPerformance;
}

/// What a DLSS evaluation runs with. A change of any of these starts DLSS's history anew.
struct Options {
    Extent render;
    Extent output;
    bool hdr;
    Quality quality;
    Settings::NvidiaDlssPreset preset;
};

/// Whether an evaluation with `next` keeps the history of the one before, which ran with `last`
/// (nothing: there was none).
constexpr bool KeepsHistory(const std::optional<Options>& last, const Options& next) {
    return last && last->render.width == next.render.width &&
           last->render.height == next.render.height &&
           last->output.width == next.output.width &&
           last->output.height == next.output.height && last->hdr == next.hdr &&
           last->quality == next.quality && last->preset == next.preset;
}

struct Selection {
    std::optional<Quality> mode;
    std::optional<Range> requested_range;
    bool fallback{};
};

template <typename Query>
Selection Select(Quality requested, Extent render, Extent output, Query&& query) {
    std::optional<Range> requested_range;
    if (requested != Quality::Automatic) {
        requested_range = query(requested);
        if (requested_range && Fits(render, output, requested, *requested_range)) {
            return {requested, requested_range, false};
        }
    }
    const auto preferred = Preferred(render, output);
    for (const auto mode : {preferred, Quality::Quality, Quality::Balanced, Quality::Performance,
                            Quality::UltraPerformance, Quality::Native}) {
        if (const auto range = query(mode); range && Fits(render, output, mode, *range)) {
            return {mode, requested_range, requested != Quality::Automatic};
        }
    }
    return {std::nullopt, requested_range, requested != Quality::Automatic};
}

} // namespace VideoCommon::DlssMode
