// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The picture tuning controls (video_core/hdr_tuning.h) as the settings hold them now. Only the
// thread that applies settings calls this; the presentation reads the published copy.

#pragma once

#include "common/common_types.h"
#include "common/settings.h"
#include "common/settings_enums.h"
#include "video_core/hdr_tuning.h"

namespace VideoCommon::HdrTuning {

/// The controls of the chosen profile, or the settings' own for Custom. Off: all default.
[[nodiscard]] inline Controls ControlsFromSettings() {
    const auto& values = Settings::values;
    if (!values.hdr_tuning.GetValue()) {
        return {};
    }
    switch (values.hdr_profile.GetValue()) {
    case Settings::HdrProfile::Neutral: {
        // Every control at its default: the picture as without the tuning.
        Controls neutral{};
        neutral.enabled = true;
        return neutral;
    }
    case Settings::HdrProfile::RenoDxZelda: {
        // The tone mapper RenoDX's Ocarina of Time mod uses (src/games/zelda-oot-oz: PsychoV 35)
        // with the gamma correction 2.2 of its Tears of the Kingdom and Breath of the Wild mods
        // (src/games/totk/tonemap.slang), as far as a finished picture allows; their SDR hue and
        // blowout emulation needs the scene before the game's tone mapper.
        Controls zelda{};
        zelda.enabled = true;
        zelda.tone_mapper = static_cast<u32>(Mapper::PsychoV);
        zelda.gamma = 1;
        return zelda;
    }
    case Settings::HdrProfile::Custom:
        break;
    }
    return {
        .enabled = true,
        .tone_mapper = static_cast<u32>(values.hdr_tone_mapper.GetValue()),
        .scaling = static_cast<u32>(values.hdr_tone_scaling.GetValue()),
        .working_space = static_cast<u32>(values.hdr_working_space.GetValue()),
        .hue_processor = static_cast<u32>(values.hdr_hue_processor.GetValue()),
        .white_clip = values.hdr_white_clip.GetValue(),
        .hue_correction = values.hdr_hue_correction.GetValue(),
        .gamma = static_cast<u32>(values.hdr_gamma_correction.GetValue()),
        .sdr_to_hdr = static_cast<u32>(values.hdr_sdr_to_hdr.GetValue()) + 1,
        .sdr_boost = values.hdr_sdr_boost.GetValue(),
        .exposure = values.hdr_exposure.GetValue(),
        .highlights = values.hdr_highlights.GetValue(),
        .shadows = values.hdr_shadows.GetValue(),
        .contrast = values.hdr_contrast.GetValue(),
        .saturation = values.hdr_saturation.GetValue(),
        .highlight_saturation = values.hdr_highlight_saturation.GetValue(),
        .blowout = values.hdr_blowout.GetValue(),
        .flare = values.hdr_flare.GetValue(),
    };
}

/// Publishes the settings' controls as one whole set for the presentation.
inline void PublishSettings() {
    PublishControls(ControlsFromSettings());
}

} // namespace VideoCommon::HdrTuning
