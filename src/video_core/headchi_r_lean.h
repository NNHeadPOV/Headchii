// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdlib>

#include "common/common_types.h"
#include "common/logging.h"

namespace VideoCommon::HeadchiR {

/// Boot switch HEADCHI_R_DRY (default 0 = off):
///   1 = dry counter on GPURender measuring draw-to-draw repetition, frame-to-frame view
///       repetition, and stream-order consecutive run-length histogram (pipeline + RT + layout).
[[nodiscard]] inline bool DryOn() noexcept {
    static const bool on = [] {
        const char* const v = std::getenv("HEADCHI_R_DRY");
        const bool enabled = v != nullptr && v[0] != '\0' && v[0] != '0';
        if (enabled) {
            LOG_INFO(Render_Vulkan, "HEADCHI_R_DRY=1: dry repetition counter enabled on GPURender");
        }
        return enabled;
    }();
    return on;
}

} // namespace VideoCommon::HeadchiR
