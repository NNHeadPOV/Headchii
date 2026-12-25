// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

namespace Common::CardClass {

/// Where cards sold as 16 GB begin. They report 16 GiB or a little less (15992 MiB on some), the
/// next size down 12: the line is between them. The one constant for everything that treats these
/// cards differently.
inline constexpr std::uint64_t SixteenGbFromBytes = std::uint64_t{15} << 30;

/// `memory`: a card's largest own heap in bytes, not what is free of it. 0 = unknown.
[[nodiscard]] constexpr bool Is16GbOrMore(std::uint64_t memory) noexcept {
    return memory >= SixteenGbFromBytes;
}

} // namespace Common::CardClass
