// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The picture tuning controls (video_core/hdr_tuning.h) as the settings hold them now. Only the
// thread that applies settings calls this; the presentation reads the published copy.

#pragma once

#include <mutex>
#include <string>

#include "common/common_types.h"
#include "common/settings.h"
#include "common/settings_enums.h"
#include "video_core/hdr_tuning.h"

namespace VideoCommon::HdrTuning {

namespace Detail {
// Held while the picture tuning settings are read for publication and while StoreForAllGames
// writes one, so a set is never read with a setting's selection switched for that write.
inline std::mutex settings_mutex;
} // namespace Detail

/// The controls of the chosen profile, or custom for Custom. Off: all default.
[[nodiscard]] inline Controls ResolveControls(bool enabled, Settings::HdrProfile profile,
                                              const Controls& custom) {
    if (!enabled) {
        return {};
    }
    switch (profile) {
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
    Controls own{custom};
    own.enabled = true;
    return own;
}

namespace Detail {
[[nodiscard]] inline Controls ReadControlsLocked(bool global) {
    const auto& values = Settings::values;
    const Controls custom{
        .enabled = true,
        .tone_mapper = static_cast<u32>(values.hdr_tone_mapper.GetValue(global)),
        .scaling = static_cast<u32>(values.hdr_tone_scaling.GetValue(global)),
        .working_space = static_cast<u32>(values.hdr_working_space.GetValue(global)),
        .hue_processor = static_cast<u32>(values.hdr_hue_processor.GetValue(global)),
        .white_clip = values.hdr_white_clip.GetValue(global),
        .hue_correction = values.hdr_hue_correction.GetValue(global),
        .gamma = static_cast<u32>(values.hdr_gamma_correction.GetValue(global)),
        .sdr_to_hdr = static_cast<u32>(values.hdr_sdr_to_hdr.GetValue(global)) + 1,
        .sdr_boost = values.hdr_sdr_boost.GetValue(global),
        .exposure = values.hdr_exposure.GetValue(global),
        .highlights = values.hdr_highlights.GetValue(global),
        .shadows = values.hdr_shadows.GetValue(global),
        .contrast = values.hdr_contrast.GetValue(global),
        .saturation = values.hdr_saturation.GetValue(global),
        .highlight_saturation = values.hdr_highlight_saturation.GetValue(global),
        .blowout = values.hdr_blowout.GetValue(global),
        .flare = values.hdr_flare.GetValue(global),
    };
    return ResolveControls(values.hdr_tuning.GetValue(global), values.hdr_profile.GetValue(global), custom);
}

} // namespace Detail

[[nodiscard]] inline Controls ControlsFromSettings() {
    std::scoped_lock lock{Detail::settings_mutex};
    return Detail::ReadControlsLocked(false);
}

/// Whether none of the picture tuning settings holds a value of the running game's own, so the
/// picture comes from the values for all games.
[[nodiscard]] inline bool TuningUsesGlobalValues() {
    std::scoped_lock lock{Detail::settings_mutex};
    const auto& values = Settings::values;
    return values.hdr_tuning.UsingGlobal() && values.hdr_profile.UsingGlobal() &&
           values.hdr_tone_mapper.UsingGlobal() && values.hdr_tone_scaling.UsingGlobal() &&
           values.hdr_working_space.UsingGlobal() && values.hdr_hue_processor.UsingGlobal() &&
           values.hdr_white_clip.UsingGlobal() && values.hdr_hue_correction.UsingGlobal() &&
           values.hdr_gamma_correction.UsingGlobal() && values.hdr_sdr_to_hdr.UsingGlobal() &&
           values.hdr_sdr_boost.UsingGlobal() && values.hdr_exposure.UsingGlobal() &&
           values.hdr_highlights.UsingGlobal() && values.hdr_shadows.UsingGlobal() &&
           values.hdr_contrast.UsingGlobal() && values.hdr_saturation.UsingGlobal() &&
           values.hdr_highlight_saturation.UsingGlobal() && values.hdr_blowout.UsingGlobal() &&
           values.hdr_flare.UsingGlobal();
}

/// Stores a row of the settings for all games in the setting's value for all games. Which value
/// the row holds is decided when its window opens (global_at_entry: the setting used the value
/// for all games then), not when it closes: a game that started or stopped in between changes
/// which value the setting uses, not which one the row showed. A row that showed a game's own
/// value is not stored; any other is stored in the value for all games, and a running game's
/// own value stays in use and unchanged.
inline void StoreForAllGames(Settings::BasicSetting& setting, bool global_at_entry,
                             const std::string& text) {
    if (!global_at_entry) {
        return;
    }
    std::scoped_lock lock{Detail::settings_mutex};
    const bool using_global = setting.UsingGlobal();
    setting.SetGlobal(true);
    setting.LoadString(text);
    setting.SetGlobal(using_global);
}

/// Publishes the settings' controls as one whole set for the presentation.
inline void PublishSettings() {
    std::scoped_lock lock{Detail::settings_mutex};
    PublishControls(Detail::ReadControlsLocked(false), Detail::ReadControlsLocked(true));
}

} // namespace VideoCommon::HdrTuning
