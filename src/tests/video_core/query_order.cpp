// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ordering tests for the Eden #4736 and #4759 ports. Copyright 2026 Eden Emulator Project.
// GPL-3.0-or-later.

#include <catch2/catch_test_macros.hpp>

#include "video_core/headchi_query_order.h"

using VideoCommon::QueryType;
using VideoCommon::HeadchiQuery::ShouldFenceUnfencedReports;
using VideoCommon::HeadchiQuery::ShouldOrderPayload;

TEST_CASE("Synced payload waits while an occlusion report is unpublished",
          "[video_core][query_order]") {
    CHECK(ShouldOrderPayload(true, QueryType::Payload, 1, 0));
    CHECK(ShouldOrderPayload(true, QueryType::Payload, 0, 1));
    CHECK(ShouldOrderPayload(true, QueryType::Payload, 2, 3));
}

TEST_CASE("Payload order stays off when nothing earlier is unpublished",
          "[video_core][query_order]") {
    CHECK_FALSE(ShouldOrderPayload(true, QueryType::Payload, 0, 0));
}

TEST_CASE("Unsynced payloads and non-payload reports are not reordered",
          "[video_core][query_order]") {
    CHECK_FALSE(ShouldOrderPayload(false, QueryType::Payload, 1, 0));
    CHECK_FALSE(ShouldOrderPayload(true, QueryType::ZPassPixelCount64, 1, 0));
    CHECK_FALSE(ShouldOrderPayload(true, QueryType::ZPassPixelCount, 1, 1));
}

TEST_CASE("A command list end fences leftover reports, a forced wait does not",
          "[video_core][query_order]") {
    CHECK(ShouldFenceUnfencedReports(false, true));
    CHECK_FALSE(ShouldFenceUnfencedReports(false, false));
    CHECK_FALSE(ShouldFenceUnfencedReports(true, true));
    CHECK_FALSE(ShouldFenceUnfencedReports(true, false));
}

TEST_CASE("Later payloads stay behind an earlier ordered payload", "[video_core][query_order]") {
    // First payload saw one occlusion report: it is ordered and becomes a visibility completion.
    CHECK(ShouldOrderPayload(true, QueryType::Payload, 1, 0));
    // After that occlusion report lands, the next payload still waits for the first payload.
    CHECK(ShouldOrderPayload(true, QueryType::Payload, 0, 1));
    // Once both have landed, a later payload takes today's immediate fence path.
    CHECK_FALSE(ShouldOrderPayload(true, QueryType::Payload, 0, 0));
}
