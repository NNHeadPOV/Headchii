// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/settings.h"
#include "common/settings_enums.h"

/// The shipped default of astc_recompression decides for a player who never chose a method.
/// It stays Bc3 until the owner decides otherwise. A player who picks another method keeps it.
/// BC7 that cannot work this session becomes BC3, never Uncompressed.
namespace VideoCommon::HeadchiBc7Default {

using Settings::AstcRecompression;

[[nodiscard]] constexpr AstcRecompression ShippedDefault() noexcept {
    return AstcRecompression::Bc3;
}

/// The method in effect for a configured value. `bc7_allowed` is AllowAstcBc7 for this session.
[[nodiscard]] constexpr AstcRecompression InEffect(AstcRecompression configured,
                                                   bool bc7_allowed) noexcept {
    return Settings::EffectiveAstcRecompression(configured, bc7_allowed);
}

} // namespace VideoCommon::HeadchiBc7Default
