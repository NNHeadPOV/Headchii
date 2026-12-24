// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

namespace Common::X64 {

/// Whether a five-byte `call rel32` written at `ref` can reach `target`. The displacement is a
/// signed 32-bit number counted from the end of the instruction. Xbyak also checks the distance
/// from its start and throws "offset is too big" outside the same range, so both have to fit.
constexpr bool IsWithin2G(std::uintptr_t ref, std::uintptr_t target) noexcept {
    const auto fits = [](std::uint64_t distance) {
        return distance <= 0x7FFF'FFFFULL || distance >= 0xFFFF'FFFF'8000'0000ULL;
    };
    return fits(std::uint64_t{target} - std::uint64_t{ref}) &&
           fits(std::uint64_t{target} - (std::uint64_t{ref} + 5));
}

} // namespace Common::X64
