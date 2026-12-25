// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// HEADCHI_DLSS_WARM (boot, default 0): the first DLSS picture ever drawn on a PC makes the driver
// compile the DLSS model. That took 8.3 s for the default model K, with the game stopped at its
// first 3D scene. This draws one DLSS picture from black images while the loading screen shows,
// before the game's processors and the GPU thread start (MakeDlssAhead, vk_streamline_dlss.cpp).
//   0: as before.
//   1: on. The time of that evaluation and of the game's first one are logged. The log never says
//      that it worked, see Ahead.
//   2: nothing is drawn ahead, only the game's first evaluation is timed (to compare with 1).
// This part has no Vulkan in it, so the tests can run it.

#pragma once

#include <cstddef>
#include <string_view>

#include "video_core/ocarina_upscale.h"

namespace VideoCommon::DlssWarm {

enum class Switch { Off, Warm, Measure };

/// `value`: the environment's, null when unset. Anything but 1 and 2 is off.
constexpr Switch ParseSwitch(const char* value) {
    if (value == nullptr) {
        return Switch::Off;
    }
    const std::string_view text{value};
    return text == "1" ? Switch::Warm : text == "2" ? Switch::Measure : Switch::Off;
}

struct Sizes {
    unsigned render_width{};
    unsigned render_height{};
    unsigned output_width{};
    unsigned output_height{};
    bool operator==(const Sizes&) const = default;
};

/// The sizes Ocarina's first 3D scene should use, as the rasterizer picks them
/// (TryOcarinaUpscale). `scene_height`: OcarinaRenderHeightFor. `output_height`: the output
/// setting, resolved (0: Auto). `native`: the DLSS quality is Native. Without Max Resolution the
/// game picks its size as it goes, 1080p at most: that one is taken.
constexpr Sizes OcarinaSizes(bool max_resolution, unsigned scene_height, unsigned output_height,
                             bool native) {
    const unsigned render = max_resolution ? scene_height : 1080U;
    const auto plan =
        PlanOcarinaPassOutput(output_height, max_resolution, scene_height, native, false);
    const unsigned output = plan.native_aa           ? render
                            : plan.big_height != 0   ? plan.big_height
                            : plan.small_height != 0 ? plan.small_height
                                                     : 1440U;
    return {OcarinaOutputWidth(render), render, OcarinaOutputWidth(output), output};
}

/// How the evaluation ahead of the game ended, as far as this program can see. There is no
/// "succeeded": slEvaluateFeature and slFreeResources return OK as well when NVIDIA's own evaluation
/// or release failed (Streamline 2.14.16, dlssEntry.cpp drops both results). Streamline then only
/// writes a log line, on a thread of its own, so it can come after ours.
enum class Ahead { NotMade, NotReleased, Unconfirmed };

/// `accepted`: every step up to the evaluation was taken. `released`: the device went idle and
/// Streamline took the release.
constexpr Ahead Judge(bool accepted, bool released) {
    return !accepted ? Ahead::NotMade : !released ? Ahead::NotReleased : Ahead::Unconfirmed;
}

constexpr std::string_view Text(Ahead ahead) {
    switch (ahead) {
    case Ahead::NotMade:
        return "NOT made, the first 3D scene makes it";
    case Ahead::NotReleased:
        return "evaluated, but NOT released";
    case Ahead::Unconfirmed:
        break;
    }
    return "evaluated and released without a refusal; NVIDIA's own errors only show as "
           "\"Streamline: ... NGX ... failed\" lines";
}

/// What the loading screen hears (as the value of a Prepare stage that has no total, otherwise
/// always 0) while DLSS is made ahead of the game.
constexpr std::size_t LOADING_NOTE = 1;
/// Only a wait longer than this is named on the screen: with the model already compiled it is
/// meant to be over before.
constexpr int LOADING_NOTE_AFTER_MS = 1500;

constexpr bool IsLoadingNote(bool prepare, std::size_t value, std::size_t total) {
    return prepare && value == LOADING_NOTE && total == 0;
}

/// Tells LOADING_NOTE now and 0 on every way out. `tell` has to outlive it.
template <typename Tell>
class LoadingNote {
public:
    constexpr explicit LoadingNote(Tell& tell_) : tell{tell_} {
        tell(LOADING_NOTE);
    }
    constexpr ~LoadingNote() {
        tell(std::size_t{0});
    }
    LoadingNote(const LoadingNote&) = delete;
    LoadingNote& operator=(const LoadingNote&) = delete;

private:
    Tell& tell;
};

} // namespace VideoCommon::DlssWarm
