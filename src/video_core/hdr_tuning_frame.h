// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

namespace VideoCommon::HdrTuning {

// A frame may wait on a fence while another program takes over the display.
struct FrameProgram {
    u64 id{};
    u64 generation{};
};

} // namespace VideoCommon::HdrTuning
