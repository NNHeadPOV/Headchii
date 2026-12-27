// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/upscaler.h"

#include "common/settings.h"

namespace VideoCore::Upscaler {

Settings::Upscaler Effective() {
    return Settings::values.game_dlss_network.GetValue() ? Settings::Upscaler::Game
                                                        : Settings::Upscaler::Auto;
}

void ResetSession() noexcept {}

}
