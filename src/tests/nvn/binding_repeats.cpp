// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/nvn/nvn_binding_repeats.h"

using Vulkan::Nvn::BindingRepeats;
using Vulkan::Nvn::DrawPlan;
using Vulkan::Nvn::Pool;

TEST_CASE("NVN binding repeats compare one draw in 64 with the one before it",
          "[nvn][binding-repeats]") {
    Pool first;
    Pool second;
    DrawPlan a;
    a.UseRange(&first, 0, 64, false);
    a.UseRange(&first, 256, 64, false);
    DrawPlan b;
    b.UseRange(&second, 0, 64, false);
    b.UseRange(&first, 256, 64, false);
    b.UseRange(&first, 0, 128, false);
    BindingRepeats repeats;
    u64 checked = 0;
    u64 repeated = 0;
    const auto run = [&](u32 pass_ends_at) {
        for (u32 i = 0; i < BindingRepeats::SAMPLE_EVERY; ++i) {
            if (i == pass_ends_at) {
                repeats.EndPass();
            }
            repeats.NextDraw();
            const DrawPlan& plan = i % 2 == 0 ? a : b;
            const BindingRepeats::Result result = repeats.Compare(plan);
            checked += result.checked;
            repeated += result.repeated;
            repeats.Keep(plan);
        }
    };
    run(0);
    CHECK(checked == 3);
    CHECK(repeated == 1);
    run(BindingRepeats::SAMPLE_EVERY - 1);
    CHECK(checked == 3);
    run(BindingRepeats::SAMPLE_EVERY - 2);
    CHECK(checked == 6);
    CHECK(repeated == 2);
}
