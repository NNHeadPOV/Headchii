// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdlib>

namespace Common {

// The diagnostic is compiled into the combined private build. Sample once at boot.
inline bool EarlyTextureCapture() {
    static const bool enabled = [] {
        const char* value = std::getenv("HEADCHI_EARLY_TEXTURES");
        return value && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
}

} // namespace Common
