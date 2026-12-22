// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/headchi_r_lean.h"

TEST_CASE("View sets kept across frames: when to drop and when to touch", "[combo][views_across]") {
    using VideoCommon::HeadchiR::ViewsAcrossFramesBumpBindingsEpoch;
    using VideoCommon::HeadchiR::ViewsAcrossFramesTouchOnHit;

    CHECK(ViewsAcrossFramesBumpBindingsEpoch(0, false));
    CHECK(ViewsAcrossFramesBumpBindingsEpoch(0, true));
    CHECK_FALSE(ViewsAcrossFramesBumpBindingsEpoch(1, false));
    CHECK(ViewsAcrossFramesBumpBindingsEpoch(1, true));
    CHECK_FALSE(ViewsAcrossFramesBumpBindingsEpoch(2, false));
    CHECK(ViewsAcrossFramesBumpBindingsEpoch(2, true));

    CHECK(ViewsAcrossFramesTouchOnHit(0, true, 4, 10, 4, 10));
    CHECK_FALSE(ViewsAcrossFramesTouchOnHit(0, false, 4, 10, 5, 11));

    CHECK_FALSE(ViewsAcrossFramesTouchOnHit(1, true, 4, 10, 4, 10));
    CHECK(ViewsAcrossFramesTouchOnHit(1, true, 4, 10, 5, 10));
    CHECK(ViewsAcrossFramesTouchOnHit(1, true, 4, 10, 4, 11));
    CHECK(ViewsAcrossFramesTouchOnHit(1, false, 4, 10, 4, 11));

    CHECK_FALSE(ViewsAcrossFramesTouchOnHit(2, true, 4, 10, 5, 11));
}
