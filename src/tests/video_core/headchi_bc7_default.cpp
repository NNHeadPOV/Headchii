// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "common/settings_enums.h"
#include "video_core/texture_cache/headchi_bc7_default.h"

namespace {

using Settings::AstcRecompression;
using VideoCommon::HeadchiBc7Default::InEffect;
using VideoCommon::HeadchiBc7Default::ShippedDefault;

} // Anonymous namespace

TEST_CASE("BC7 default: the shipped default is the settings.h value", "[video_core][bc7]") {
    CHECK(ShippedDefault() == AstcRecompression::Bc3);
    CHECK(Settings::values.astc_recompression.GetDefault() == ShippedDefault());
}

TEST_CASE("BC7 default: a chosen method is kept", "[video_core][bc7]") {
    CHECK(InEffect(AstcRecompression::Bc3, true) == AstcRecompression::Bc3);
    CHECK(InEffect(AstcRecompression::Bc3, false) == AstcRecompression::Bc3);
    CHECK(InEffect(AstcRecompression::Bc1, true) == AstcRecompression::Bc1);
    CHECK(InEffect(AstcRecompression::Bc1, false) == AstcRecompression::Bc1);
    CHECK(InEffect(AstcRecompression::Uncompressed, true) == AstcRecompression::Uncompressed);
    CHECK(InEffect(AstcRecompression::Uncompressed, false) == AstcRecompression::Uncompressed);
    CHECK(InEffect(AstcRecompression::Bc7, true) == AstcRecompression::Bc7);
}

TEST_CASE("BC7 default: BC7 that cannot work becomes BC3, never Uncompressed",
          "[video_core][bc7]") {
    CHECK(InEffect(AstcRecompression::Bc7, false) == AstcRecompression::Bc3);
    CHECK(InEffect(AstcRecompression::Bc7, false) != AstcRecompression::Uncompressed);
    CHECK(InEffect(ShippedDefault(), false) == AstcRecompression::Bc3);
}
