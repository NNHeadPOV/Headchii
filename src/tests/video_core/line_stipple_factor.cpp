// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/renderer_vulkan/fixed_pipeline_state.h"

TEST_CASE("The line stipple factor register holds the factor minus one",
          "[video_core][vulkan][line_stipple_factor]") {
    // SET_LINE_STIPPLE_PARAMETERS keeps factor - 1 in 8 bits; Vulkan's lineStippleFactor is 1
    // to 256 (VUID 02767).
    using Vulkan::FixedPipelineState;
    Tegra::Engines::Maxwell3D::Regs::LineStippleParams params{};
    params.factor.Assign(0);
    CHECK(FixedPipelineState::UnpackLineStippleFactor(params.factor) == 1);
    params.factor.Assign(255);
    CHECK(FixedPipelineState::UnpackLineStippleFactor(params.factor) == 256);
    for (u32 field = 0; field < 256; ++field) {
        params.factor.Assign(field);
        const u32 factor{FixedPipelineState::UnpackLineStippleFactor(params.factor)};
        CHECK(factor == field + 1);
        CHECK(factor >= 1);
        CHECK(factor <= 256);
    }
}
