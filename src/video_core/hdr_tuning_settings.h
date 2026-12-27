// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The picture tuning controls (video_core/hdr_tuning.h) as the settings hold them now. Only the
// thread that applies settings calls this; the presentation reads the published copy.

#pragma once

#include <mutex>
#include <string>
#include <type_traits>
#include <utility>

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
[[nodiscard]] inline Controls ReadControlsLocked(const auto& read) {
    auto& values = Settings::values;
    const Controls custom{
        .enabled = true,
        .tone_mapper = static_cast<u32>(read(values.hdr_tone_mapper)),
        .scaling = static_cast<u32>(read(values.hdr_tone_scaling)),
        .working_space = static_cast<u32>(read(values.hdr_working_space)),
        .hue_processor = static_cast<u32>(read(values.hdr_hue_processor)),
        .white_clip = read(values.hdr_white_clip),
        .hue_correction = read(values.hdr_hue_correction),
        .gamma = static_cast<u32>(read(values.hdr_gamma_correction)),
        .sdr_to_hdr = static_cast<u32>(read(values.hdr_sdr_to_hdr)) + 1,
        .sdr_boost = read(values.hdr_sdr_boost),
        .exposure = read(values.hdr_exposure),
        .highlights = read(values.hdr_highlights),
        .shadows = read(values.hdr_shadows),
        .contrast = read(values.hdr_contrast),
        .saturation = read(values.hdr_saturation),
        .highlight_saturation = read(values.hdr_highlight_saturation),
        .blowout = read(values.hdr_blowout),
        .flare = read(values.hdr_flare),
    };
    return ResolveControls(read(values.hdr_tuning), read(values.hdr_profile), custom);
}

} // namespace Detail

[[nodiscard]] inline Controls ControlsFromSettings() {
    std::scoped_lock lock{Detail::settings_mutex};
    return Detail::ReadControlsLocked([](const auto& setting) { return setting.GetValue(); });
}

namespace Detail {
[[nodiscard]] inline bool UsesGlobalLocked() {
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

} // namespace Detail

// A per-game dialog loads the whole set of switchable settings. Restore just the
// tuning rows from the last applied values, without publishing a cancelled edit.
// Call this on the settings thread after the editor closes and before building
// global rows, since the active program may have changed in between.
inline u64 RestoreActiveTuning() {
    std::scoped_lock lock{Detail::settings_mutex, Detail::published_mutex};
    if (!Detail::program_running) {
        return 0;
    }
    Detail::settings_owner = Detail::current_program;
    const auto title = Detail::overrides.find(Detail::settings_owner);
    (void)Detail::ReadControlsLocked([&](auto& setting) {
        if (title != Detail::overrides.end()) {
            const auto& own = title->second.own;
            if (const auto it = own.find(setting.Id()); it != own.end()) {
                setting.SetGlobal(false);
                using Value = std::remove_cvref_t<decltype(setting.GetValue())>;
                setting.SetValue(static_cast<Value>(it->second));
                return setting.GetValue();
            }
        }
        setting.SetGlobal(true);
        return setting.GetValue();
    });
    return Detail::program_changing ? 0 : Detail::program_number;
}

/// A global preview needs global rows and a running title without retained overrides.
[[nodiscard]] inline bool TuningUsesGlobalValues() {
    std::scoped_lock lock{Detail::settings_mutex, Detail::published_mutex};
    return Detail::UsesGlobalLocked() &&
           (!Detail::program_running || Detail::current_program == Detail::settings_owner ||
            !Detail::overrides.contains(Detail::current_program));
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
    std::scoped_lock lock{Detail::settings_mutex, Detail::published_mutex};
    Detail::TitleControls loaded;
    loaded.applied = Detail::ReadControlsLocked([&](const auto& setting) {
        const auto value = setting.GetValue();
        if (!setting.UsingGlobal()) {
            loaded.own.emplace(setting.Id(), static_cast<u32>(value));
        }
        return value;
    });
    if (loaded.own.empty()) {
        Detail::overrides.erase(Detail::settings_owner);
    } else {
        Detail::overrides.insert_or_assign(Detail::settings_owner, std::move(loaded));
    }
    Detail::global_controls =
        Detail::ReadControlsLocked([](const auto& setting) { return setting.GetValue(true); });

    // Re-resolve profiles and inherited rows on the applying thread. Presentation only
    // reads the resulting controls, even for a frame queued before a program switch.
    for (auto& [id, title] : Detail::overrides) {
        if (id == Detail::settings_owner) {
            continue;
        }
        title.applied = Detail::ReadControlsLocked([&](const auto& setting) {
            auto value = setting.GetValue(true);
            if (const auto it = title.own.find(setting.Id()); it != title.own.end()) {
                value = static_cast<decltype(value)>(it->second);
            }
            return value;
        });
    }
}

} // namespace VideoCommon::HdrTuning
