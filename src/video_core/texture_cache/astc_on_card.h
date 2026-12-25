// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

#include "common/headchi_card_class.h"

/// Whether a Switch 2 game keeps uncompressed ASTC textures on this card when the player chose them
/// (UseBc3ForSwitch2OnSmallCards in vk_texture_cache.cpp).
namespace VideoCommon::AstcOnCard {

inline constexpr std::uint64_t MiB = std::uint64_t{1} << 20;

/// From this much video memory budget on every Switch 2 game keeps them. Mario Kart World filled a
/// 16 GB card's 13.5 GB budget with them, went on without memory for some and crashed.
inline constexpr std::uint64_t AnyGameBudget = 20480 * MiB;

/// Ocarina of Time took less where it was measured (a 32 GB card, DLSS, 2560x1440, Castle Town): up
/// to 11560 MiB without a limit for the texture cache, 9233 MiB with the built-in one of 7680 MiB.
/// With HEADCHI_ASTC_ON_16GB=1 it keeps them on cards sold as 16 GB, but not when other programs
/// leave less of such a card than this. The choice holds for the session: views, uploads and copies
/// ask the setting again, so pictures of both kinds cannot be there at once.
inline constexpr std::uint64_t OcarinaOfTime = 0x0400486024DEC000ULL;
inline constexpr std::uint64_t OcarinaBudget = 12288 * MiB;

enum class Way {
    Keep,        ///< there is room for any game's
    KeepOcarina, ///< there is room for Ocarina of Time's
    Bc3,         ///< they are compressed again for this session
};

/// `budget`: what the renderer counts as its memory. `card`: the card's own memory, 0 for graphics
/// that share the PC's. `room`: what the driver lets this program use of that, 0 if it does not
/// tell.
[[nodiscard]] constexpr Way Choose(std::uint64_t program_id, std::uint64_t budget,
                                   std::uint64_t card, std::uint64_t room) noexcept {
    if (budget >= AnyGameBudget) {
        return Way::Keep;
    }
    if (program_id == OcarinaOfTime && Common::CardClass::Is16GbOrMore(card) &&
        room >= OcarinaBudget) {
        return Way::KeepOcarina;
    }
    return Way::Bc3;
}

} // namespace VideoCommon::AstcOnCard
