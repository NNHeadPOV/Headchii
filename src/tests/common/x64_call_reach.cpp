// SPDX-License-Identifier: GPL-3.0-or-later

#if defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <catch2/catch_test_macros.hpp>

#define XBYAK_STRICT_CHECK_MEM_REG_SIZE 0
#define XBYAK_OLD_DISP_CHECK 1
#include "common/common_types.h"
#include "common/x64/call_reach.h"
#include "common/x64/xbyak.h"

namespace {

constexpr s64 MiB = s64{1} << 20;
constexpr s64 GiB = s64{1} << 30;

struct Case {
    s64 distance; ///< from the first byte of the call to its target
    bool direct;  ///< a rel32 call reaches it
};

constexpr std::array Cases{
    Case{0, true},
    Case{4096, true},
    Case{-4096, true},
    // Forward: Xbyak's check from the start of the instruction is the tighter one.
    Case{2 * GiB - 2, true},
    Case{2 * GiB - 1, true},
    Case{2 * GiB, false},
    Case{2 * GiB + 4, false}, // rel32 0x7FFFFFFF: encodable, but Xbyak refuses it
    Case{2 * GiB + 5, false},
    // Backward: the displacement from the end of the instruction is the tighter one.
    Case{-2 * GiB + 6, true},
    Case{-2 * GiB + 5, true}, // rel32 -0x80000000
    Case{-2 * GiB + 4, false}, // Xbyak accepts it and the displacement wraps around
    Case{-2 * GiB, false},
    Case{-2 * GiB - 1, false},
    // The old check took every forward distance up to 4 GiB for a direct call.
    Case{3 * GiB, false},
    Case{4 * GiB - 1, false},
    Case{4 * GiB, false},
    Case{4 * GiB + 4, false},
    Case{4 * GiB + 5, false},
    Case{-4 * GiB, false},
    // Code cache at B, helper at B + 4256 MiB, call at 192 MiB of a 256 MiB near region.
    Case{(4256 - 192) * MiB, false},
    // The same helper from the end of the old 128 MiB near region.
    Case{(4256 - 128) * MiB, false},
};

} // namespace

TEST_CASE("x64 call reach: signed 32 bits in both directions", "[x64][call_reach]") {
    constexpr std::uintptr_t Ref = 0x0000'0200'0000'0000ULL;
    for (const Case& c : Cases) {
        CAPTURE(c.distance);
        CHECK(Common::X64::IsWithin2G(Ref, Ref + static_cast<std::uintptr_t>(c.distance)) ==
              c.direct);
    }
}

// Only written into a plain buffer, never run.
TEST_CASE("x64 call reach: a host call is written for every distance", "[x64][call_reach]") {
    for (const Case& c : Cases) {
        CAPTURE(c.distance);
        std::array<u8, 64> buffer{};
        Xbyak::CodeGenerator code(buffer.size(), buffer.data());
        const auto start = reinterpret_cast<std::uintptr_t>(buffer.data());
        const std::uintptr_t target = start + static_cast<std::uintptr_t>(c.distance);
        REQUIRE_NOTHROW(
            Common::X64::CallFarFunction(code, reinterpret_cast<void (*)()>(target)));
        const std::size_t size = code.getSize();
        if (c.direct) {
            REQUIRE(size == 5);
            CHECK(buffer[0] == 0xE8);
            s32 displacement;
            std::memcpy(&displacement, buffer.data() + 1, sizeof(displacement));
            CHECK(start + 5 + static_cast<std::uintptr_t>(static_cast<s64>(displacement)) ==
                  target);
        } else {
            // mov rax, target; call rax
            REQUIRE(size > 5);
            CHECK(buffer[size - 2] == 0xFF);
            CHECK(buffer[size - 1] == 0xD0);
        }
    }
}

TEST_CASE("x64 call reach: Xbyak refuses the distances the old check let through",
          "[x64][call_reach]") {
    for (const s64 distance : {2 * GiB, 3 * GiB, (4256 - 192) * MiB, 4 * GiB + 4}) {
        CAPTURE(distance);
        std::array<u8, 64> buffer{};
        Xbyak::CodeGenerator code(buffer.size(), buffer.data());
        const auto target = reinterpret_cast<std::uintptr_t>(buffer.data()) +
                            static_cast<std::uintptr_t>(distance);
        CHECK_THROWS_AS(code.call(reinterpret_cast<const void*>(target)), Xbyak::Error);
    }
}

#endif
