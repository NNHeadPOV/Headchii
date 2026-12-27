// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstddef>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/frontend/A32/ITState.h"
#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#include "dynarmic/frontend/A32/translate/a32_translate.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/tests/A32/testenv.h"

using namespace Dynarmic;

// A block that starts with a conditional instruction goes on until one writes to the flags.

TEST_CASE("arm: a conditional block ends at the first write to the flags", "[arm][A32]") {
    ArmTestEnv env;
    env.code_mem.push_back(0x01A01000);  // MOVEQ R1, R0
    for (size_t i = 0; i < 40; ++i)
        env.code_mem.push_back(0xE0833001);  // ADD R3, R3, R1
    SECTION("N, Z, C and V") {
        env.code_mem.push_back(0xE0933001);  // ADDS R3, R3, R1
    }
    SECTION("Q") {
        env.code_mem.push_back(0xE1033051);  // QADD R3, R1, R3
    }
    SECTION("nothing but the flags") {
        env.code_mem.push_back(0xE328F000);  // MSR CPSR_f, #0
    }
    env.code_mem.push_back(0xE0833001);  // ADD R3, R3, R1
    env.PadCodeMem();

    const A32::LocationDescriptor location{0, A32::PSR{0x000001D0}, A32::FPSCR{}};
    IR::Block block{location};
    A32::Translate(block, location, &env, {});

    CHECK(block.GetCondition() == IR::Cond::EQ);
    CHECK(A32::LocationDescriptor{block.EndLocation()}.PC() == 42 * 4);
}

TEST_CASE("thumb: a conditional block ends at the first write to the flags", "[thumb][A32]") {
    ArmTestEnv env;
    for (size_t i = 0; i < 20; ++i)
        env.code_mem.push_back(0x46084601);  // MOV R1, R0; MOV R0, R1
    env.code_mem.push_back(0x46012800);  // CMP R0, #0; MOV R1, R0
    env.code_mem.push_back(0xE7FEE7FE);  // B .

    const auto location = A32::LocationDescriptor{0, A32::PSR{0x000001F0}, A32::FPSCR{}}.SetIT(A32::ITState{0x08});
    IR::Block block{location};
    A32::Translate(block, location, &env, {});

    CHECK(block.GetCondition() == IR::Cond::EQ);
    CHECK(A32::LocationDescriptor{block.EndLocation()}.PC() == 41 * 2);
}
