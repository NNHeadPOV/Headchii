// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/present.h"

using Settings::ScalingFilter;

TEST_CASE("Window filter: Auto takes Area for a picture bigger than the window, FSR 1 otherwise",
          "[video_core][headchi_window_filter]") {
    for (const bool fsr_too : {false, true}) {
        REQUIRE(ResolveScalingFilter(ScalingFilter::Auto, true, fsr_too) == ScalingFilter::Area);
        REQUIRE(ResolveScalingFilter(ScalingFilter::Auto, false, fsr_too) == ScalingFilter::Fsr);
    }
}

TEST_CASE("Window filter: with the switch FSR 1 does the same, without it nothing changes",
          "[video_core][headchi_window_filter]") {
    for (const ScalingFilter filter : {ScalingFilter::Fsr, ScalingFilter::Fsr3}) {
        REQUIRE(ResolveScalingFilter(filter, true, true) == ScalingFilter::Area);
        REQUIRE(ResolveScalingFilter(filter, false, true) == filter);
        REQUIRE(ResolveScalingFilter(filter, true, false) == filter);
        REQUIRE(ResolveScalingFilter(filter, false, false) == filter);
    }
}

TEST_CASE("Window filter: every other choice stays as it is",
          "[video_core][headchi_window_filter]") {
    for (const ScalingFilter filter :
         {ScalingFilter::NearestNeighbor, ScalingFilter::Bilinear, ScalingFilter::Bicubic,
          ScalingFilter::ScaleForce, ScalingFilter::Area, ScalingFilter::Sgsr,
          ScalingFilter::SgsrEdge}) {
        REQUIRE(ResolveScalingFilter(filter, true, true) == filter);
        REQUIRE(ResolveScalingFilter(filter, false, true) == filter);
    }
}
