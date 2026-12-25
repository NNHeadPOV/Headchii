// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#if defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)

#include <cstddef>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPRecipEstimate.h"
#include "dynarmic/common/fp/op/FPRSqrtEstimate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

namespace {

using namespace Dynarmic;
using Vector = A64::Vector;

constexpr u32 Svc0 = 0xd4000001;

// Each instruction sequence gets its own PC so the JIT can cache it across input values.
class BlockEnv final : public A64::UserCallbacks {
    ExclusiveMonitor monitor{1};

    A64::UserConfig Config() {
        A64::UserConfig config{};
        config.callbacks = this;
        config.global_monitor = &monitor;
        config.enable_cycle_counting = false;
        return config;
    }

public:
    u64 code_start{};
    std::vector<u32> code;
    A64::Jit jit{Config()};

    std::optional<u32> MemoryReadCode(u64 address) override {
        const u64 index = (address - code_start) / sizeof(u32);
        return index < code.size() ? code[index] : Svc0;
    }
    u64 MemoryRead(u64, std::size_t) override {
        FAIL("Unexpected data read");
        return 0;
    }
    Vector MemoryRead128(u64) override {
        FAIL("Unexpected vector read");
        return {};
    }
    void MemoryWrite(u64, u64, std::size_t) override { FAIL("Unexpected data write"); }
    void MemoryWrite128(u64, Vector) override { FAIL("Unexpected vector write"); }
    void CallSVC(u32) override { jit.HaltExecution(); }
    void ExceptionRaised(u64, A64::Exception) override { FAIL("Unexpected guest exception"); }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0; }
    u64 GetCNTPCT() override { return 0; }
};

TEST_CASE("64-bit adds and subtracts preserve results and NZCV with constants",
          "[jit_codegen_options][arith_imm]") {
    constexpr u64 sign = u64{1} << 63;
    constexpr u64 operands[] = {0, 1, 127, 128, 4095, 4095 << 12, 0x7fff'ffff, 0x8000'0000,
                                0xffff'ffff'7fff'ffff, 0xffff'ffff'8000'0000, ~u64{0}};
    constexpr u64 inputs[] = {0, 1, sign - 1, sign, sign + 1, ~u64{0}};
    BlockEnv env;
    auto& jit = env.jit;

    for (const bool sub : {false, true}) {
        for (const u64 rhs : operands) {
            env.code_start += 0x100;
            const u32 op = sub ? 0xf1000020U : 0xb1000020U;
            if (rhs <= 4095) {
                // ADDS/SUBS X0, X1, #imm12
                env.code = {op | (u32(rhs) << 10), Svc0};
            } else if (rhs == (4095 << 12)) {
                env.code = {op | (1U << 22) | (4095U << 10), Svc0};
            } else {
                // MOVZ/MOVK X2, then ADDS/SUBS X0, X1, X2 for wider constants.
                env.code.clear();
                for (u32 i = 0; i < 4; ++i) {
                    const u32 part = u32(rhs >> (16 * i)) & 0xffff;
                    const u32 mov = i == 0 ? 0xd2800002U : 0xf2800002U;
                    env.code.push_back(mov | (i << 21) | (part << 5));
                }
                env.code.push_back(sub ? 0xeb020020U : 0xab020020U);
                env.code.push_back(Svc0);
            }
            for (const u64 lhs : inputs) {
                CAPTURE(sub, lhs, rhs);
                jit.SetPC(env.code_start);
                jit.SetRegister(1, lhs);
                jit.SetPstate(0xf0000000);
                jit.Run();
                const u64 result = sub ? lhs - rhs : lhs + rhs;
                const bool carry = sub ? lhs >= rhs : result < lhs;
                const u64 diff = lhs ^ rhs;
                const bool overflow = ((sub ? diff : ~diff) & (lhs ^ result) & sign) != 0;
                const u32 flags = (u32(result >> 63) << 3) | (u32(result == 0) << 2) |
                                  (u32(carry) << 1) | u32(overflow);
                REQUIRE(jit.GetRegister(0) == result);
                REQUIRE(jit.GetRegister(1) == lhs);
                REQUIRE((jit.GetPstate() >> 28) == flags);
            }
        }
    }
}

TEST_CASE("Signed and unsigned divides by zero give zero", "[jit_codegen_options][div]") {
    // SDIV and UDIV X0, X1, X2 of both widths, and the same register twice.
    constexpr u32 sdiv_w = 0x1ac20c20, sdiv_x = 0x9ac20c20;
    constexpr u32 udiv_w = 0x1ac20820, udiv_x = 0x9ac20820;
    constexpr u32 sdiv_w_same = 0x1ac10c20; // SDIV W0, W1, W1
    struct Case {
        u32 instruction;
        u64 dividend, divisor, expected;
    };
    constexpr Case cases[] = {
        {sdiv_w, 7, 0, 0},
        {sdiv_w, 0xffff'fff9, 0, 0},
        {sdiv_w, 0x8000'0000, 0, 0},
        {sdiv_w, 0, 0, 0},
        // Only the low halves count.
        {sdiv_w, 0x1234'5678'0000'0007, 0xffff'ffff'0000'0000, 0},
        {sdiv_w, 7, 2, 3},
        {sdiv_w, 0xffff'fff9, 2, 0xffff'fffd},
        {sdiv_w, 7, 0xffff'fffe, 0xffff'fffd},
        {sdiv_w, 7, 0xffff'ffff, 0xffff'fff9},
        {sdiv_w, 0x8000'0000, 0xffff'ffff, 0x8000'0000},
        {sdiv_w, 0x8000'0000, 1, 0x8000'0000},
        {sdiv_w_same, 0, 0, 0},
        {sdiv_w_same, 0x8000'0000, 0, 1},
        {sdiv_x, 7, 0, 0},
        {sdiv_x, ~u64{6}, 2, ~u64{2}},
        {sdiv_x, u64{1} << 63, ~u64{0}, u64{1} << 63},
        {udiv_w, 7, 0, 0},
        {udiv_w, 0xffff'fff9, 2, 0x7fff'fffc},
        {udiv_x, 7, 0, 0},
    };
    BlockEnv env;
    auto& jit = env.jit;
    for (const auto& test : cases) {
        // The divide is not folded: its operands are registers the block does not set.
        env.code_start += 0x1000;
        env.code = {test.instruction, Svc0};
        jit.SetRegister(0, ~u64{0});
        jit.SetRegister(1, test.dividend);
        jit.SetRegister(2, test.divisor);
        jit.SetPC(env.code_start);
        jit.Run();
        CAPTURE(test.instruction, test.dividend, test.divisor);
        CHECK(jit.GetRegister(0) == test.expected);
    }
}

TEST_CASE("Divides of two known values match divides of registers", "[jit_codegen_options][div]") {
    // SDIV and UDIV X0, X1, X2 of both widths.
    constexpr u32 sdiv_w = 0x1ac20c20, sdiv_x = 0x9ac20c20;
    constexpr u32 udiv_w = 0x1ac20820, udiv_x = 0x9ac20820;
    constexpr u64 min64 = u64{1} << 63, ones = ~u64{0};
    struct Case {
        u32 instruction;
        u64 dividend, divisor, expected;
    };
    constexpr Case cases[] = {
        // The bits of MIN / -1 overflow only in a signed divide.
        {udiv_w, 0x8000'0000, 0xffff'ffff, 0},
        {udiv_x, min64, ones, 0},
        {sdiv_w, 0x8000'0000, 0xffff'ffff, 0x8000'0000},
        {sdiv_x, min64, ones, min64},
        // The same with other high halves, and one width's values in the other.
        {udiv_w, 0x1234'5678'8000'0000, ones, 0},
        {sdiv_w, 0x1234'5678'8000'0000, ones, 0x8000'0000},
        {udiv_x, 0x8000'0000, 0xffff'ffff, 0},
        {sdiv_x, 0x8000'0000, 0xffff'ffff, 0},
        // Neighbours.
        {udiv_w, 0xffff'ffff, 0xffff'ffff, 1},
        {udiv_w, 0xffff'ffff, 0x8000'0000, 1},
        {udiv_w, 0x8000'0000, 0x7fff'ffff, 1},
        {udiv_w, 0x8000'0000, 1, 0x8000'0000},
        {udiv_w, 0xffff'fff9, 2, 0x7fff'fffc},
        {udiv_x, ones, ones, 1},
        {udiv_x, ones, min64, 1},
        {udiv_x, min64, 1, min64},
        {sdiv_w, 0x8000'0000, 1, 0x8000'0000},
        {sdiv_w, 0x8000'0001, 0xffff'ffff, 0x7fff'ffff},
        {sdiv_w, 0xffff'fff9, 2, 0xffff'fffd},
        {sdiv_x, min64 + 1, ones, min64 - 1},
        {sdiv_x, ~u64{6}, 2, ~u64{2}},
        // By zero.
        {udiv_w, 0x8000'0000, 0, 0},
        {udiv_x, min64, 0, 0},
        {sdiv_w, 0x8000'0000, 0, 0},
        {sdiv_x, min64, 0, 0},
    };
    BlockEnv env;
    auto& jit = env.jit;
    const auto load = [&env](u32 reg, u64 value) { // MOVZ, then three MOVK
        for (u32 i = 0; i < 4; ++i) {
            const u32 part = u32(value >> (16 * i)) & 0xffff;
            env.code.push_back((i == 0 ? 0xd2800000U : 0xf2800000U) | (i << 21) | (part << 5) | reg);
        }
    };
    for (const auto& test : cases) {
        // Known: the block sets both operands itself, so the divide is folded when it is
        // translated. Otherwise they come from registers and the divide runs.
        for (const bool known : {true, false}) {
            env.code_start += 0x1000;
            env.code.clear();
            if (known) {
                load(1, test.dividend);
                load(2, test.divisor);
            }
            env.code.push_back(test.instruction);
            env.code.push_back(Svc0);
            jit.SetRegister(0, ones);
            jit.SetRegister(1, known ? 3 : test.dividend);
            jit.SetRegister(2, known ? 5 : test.divisor);
            jit.SetPC(env.code_start);
            jit.Run();
            CAPTURE(test.instruction, test.dividend, test.divisor, known);
            CHECK(jit.GetRegister(0) == test.expected);
            CHECK(jit.GetRegister(1) == test.dividend);
            CHECK(jit.GetRegister(2) == test.divisor);
        }
    }
}

TEST_CASE("A64 AND immediate clears the high half for unsigned word masks",
          "[jit_codegen_options][and_mask]") {
    BlockEnv env;
    auto& jit = env.jit;

    const auto check = [&](u32 encoding, u64 mask) {
        for (const u32 dest : {1U, 2U}) {
            for (const bool flags : {false, true}) {
                env.code_start += 0x100;
                env.code = {encoding | (flags ? 0x60000000U : 0U) | dest, Svc0};
                for (const u64 input : {0ULL, ~0ULL, 0xffffffff00000000ULL, 0x8000000080000010ULL}) {
                    CAPTURE(mask, input, dest, flags);
                    jit.SetPC(env.code_start);
                    jit.SetRegister(1, input);
                    jit.SetPstate(0xf0000000);
                    jit.Run();
                    const u64 result = input & mask;
                    CHECK(jit.GetRegister(dest) == result);
                    const u32 nz = result == 0 ? 0x40000000U : u32(result >> 63) << 31;
                    CHECK((jit.GetPstate() & 0xf0000000) == (flags ? nz : 0xf0000000U));
                }
            }
        }
    };
    // AND{S} Xd, X1, #mask with bit 31 set, then signed and wider controls.
    check(0x92610020, 0x80000000);
    check(0x92703c20, 0xffff0000);
    check(0x92407c20, 0xffffffff);
    check(0x92407820, 0x7fffffff);
    check(0x92408020, 0x1ffffffffULL);
    check(0x92618020, 0xffffffff80000000ULL);
}

TEST_CASE("CSET reads arithmetic flags and preserves them for later consumers",
          "[jit_codegen_options][cset]") {
    BlockEnv env;
    auto& jit = env.jit;

    for (const bool wide : {false, true}) {
        const u64 mask = wide ? ~u64{0} : 0xffffffffULL;
        const u64 sign = (mask >> 1) + 1;
        const u64 values[] = {0, 1, sign - 1, sign, mask};
        for (const bool sub : {false, true}) {
            for (u32 cond = 0; cond < 14; ++cond) {
                env.code_start += 0x100;
                // ADDS/SUBS R2,R0,R1, CSET W3,cond, CSET X4,!cond, CSET X5,CS.
                env.code = {0x2b010002U | (u32(wide) << 31) | (u32(sub) << 30),
                            0x1a9f07e3U | ((cond ^ 1U) << 12), 0x9a9f07e4U | (cond << 12),
                            0x9a9f37e5U, Svc0};
                for (const u64 a : values) {
                    for (const u64 b : values) {
                        CAPTURE(wide, sub, cond, a, b);
                        const u64 result = (sub ? a - b : a + b) & mask;
                        const bool n = (result & sign) != 0;
                        const bool z = result == 0;
                        const bool c = sub ? a >= b : result < a;
                        const bool v = ((a ^ result) & (sub ? a ^ b : ~(a ^ b)) & sign) != 0;
                        const bool tests[] = {z, c, n, v, c && !z, n == v, !z && n == v};
                        const bool pass = tests[cond / 2] != bool(cond & 1);
                        jit.SetPC(env.code_start);
                        jit.SetPstate(0);
                        jit.SetRegister(0, a);
                        jit.SetRegister(1, b);
                        jit.SetRegister(3, ~u64{0});
                        jit.Run();
                        REQUIRE(jit.GetRegister(2) == result);
                        REQUIRE(jit.GetRegister(3) == u64(pass));
                        REQUIRE(jit.GetRegister(4) == u64(!pass));
                        REQUIRE(jit.GetRegister(5) == u64(c));
                        const u32 nzcv = (u32(n) << 3) | (u32(z) << 2) | (u32(c) << 1) | u32(v);
                        REQUIRE((jit.GetPstate() >> 28) == nzcv);
                    }
                }
            }
        }
    }
}

TEST_CASE("Single-precision arithmetic keeps unused lanes clear after scalar writes",
          "[jit_codegen_options][scalar_upper]") {
    BlockEnv env;
    auto& jit = env.jit;

    constexpr u32 ops[] = {0x1e202800U, 0x1e203800U, 0x1e200800U, 0x1e201800U};
    for (size_t index = 0; index < 4; ++index) {
        const u32 op = ops[index];
        for (const bool clean_rhs : {false, true}) {
            env.code_start += 0x100;
            // FADD S0,S1,S1 and FADD S3,S2,S2. Use S3 or the original S2 as RHS.
            env.code = {0x1e212820U, 0x1e222843U, op | (clean_rhs ? 3U : 2U) << 16, Svc0};
            for (const bool dn : {false, true}) {
                for (const bool nan : {false, true}) {
                    CAPTURE(op, clean_rhs, dn, nan);
                    const u32 a = nan ? 0x7fc01234U : 0x3f800000U;
                    const u32 b = nan ? 0xff800123U : 0x3f800000U;
                    const Vector lhs{0xaaaaaaaa00000000ULL | a, ~u64{0}};
                    const Vector rhs{0xbbbbbbbb00000000ULL | b, ~u64{0}};
                    jit.SetPC(env.code_start);
                    jit.SetFpcr(u32(dn) << 25);
                    jit.SetFpsr(0);
                    jit.SetVector(1, lhs);
                    jit.SetVector(2, rhs);
                    jit.Run();
                    const u32 payload = dn ? 0x7fc00000U : (clean_rhs ? a : 0xffc00123U);
                    const u32 finite[] = {clean_rhs ? 0x40800000U : 0x40400000U,
                                          clean_rhs ? 0U : 0x3f800000U,
                                          clean_rhs ? 0x40800000U : 0x40000000U,
                                          clean_rhs ? 0x3f800000U : 0x40000000U};
                    CHECK(jit.GetVector(0)[0] == (nan ? payload : finite[index]));
                    CHECK(jit.GetVector(0)[1] == 0);
                    CHECK(jit.GetVector(1) == lhs);
                    CHECK(jit.GetVector(2) == rhs);
                    CHECK((jit.GetFpsr() & 1) == u32(nan));
                }
            }
        }
    }
}

TEST_CASE("FDIV 2S only raises exceptions from the two active lanes",
          "[jit_codegen_options][fdiv_2s]") {
    BlockEnv env;
    auto& jit = env.jit;

    constexpr u64 one = 0x3f800000;
    constexpr u64 two = 0x40000000;
    constexpr u64 inf = 0x7f800000;
    constexpr u64 snans = 0x7f8000017f800001ULL;
    for (const u32 dest : {0U, 1U, 2U}) {
        // FDIV Vd.2S, V1.2S, V2.2S
        env.code_start += 0x100;
        env.code = {0x2e22fc20U | dest, Svc0};
        for (const u32 fpcr : {0U, 1U << 24, 1U << 25, 3U << 24}) {
            CAPTURE(dest, fpcr);
            const auto check = [&](u64 a, u64 b, u64 expected, u32 exceptions) {
                jit.SetPC(env.code_start);
                jit.SetFpcr(fpcr);
                jit.SetFpsr(0x10);
                jit.SetVector(1, {a, snans});
                jit.SetVector(2, {b, snans});
                jit.Run();
                CHECK(jit.GetVector(dest) == Vector{expected, 0});
                CHECK((jit.GetFpsr() & 0x13) == (0x10U | exceptions));
            };
            check(two | (one << 32), one | (two << 32), two | (0x3f000000ULL << 32), 0);
            check(one, one | (one << 32), one, 0);
            check(one | (two << 32), one, one | (inf << 32), 2);
            check(one << 32, one << 32, 0x7fc00000ULL | (one << 32), 1);
        }
    }
}

TEST_CASE("A false FCCMP or FCCMPE condition suppresses floating-point exceptions",
          "[jit_codegen_options][fccmp]") {
    BlockEnv env;
    auto& jit = env.jit;

    for (const bool wide : {false, true}) {
        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const u64 snan = wide ? 0x7ff0000000000001ULL : 0x7f800001ULL;
        const u64 qnan = snan | (wide ? 1ULL << 51 : 1ULL << 22);
        for (const bool signal : {false, true}) {
            // FCCMP[E] S0, S1, #5, EQ or the double-precision equivalent.
            env.code_start += 0x100;
            env.code = {0x1e210405U | (u32(wide) << 22) | (u32(signal) << 4), Svc0};
            for (const bool taken : {false, true}) {
                CAPTURE(wide, signal, taken);
                const auto check = [&](u64 a, u64 b, u32 flags, bool invalid) {
                    jit.SetPC(env.code_start);
                    jit.SetPstate(u32(taken) << 30);
                    jit.SetFpsr(0x10);
                    jit.SetVector(0, {a, 0});
                    jit.SetVector(1, {b, 0});
                    jit.Run();
                    CHECK((jit.GetPstate() >> 28) == (taken ? flags : 5U));
                    CHECK((jit.GetFpsr() & 0x11) == (0x10U | u32(taken && invalid)));
                };
                check(one, one, 6, false);
                check(one, 0, 2, false);
                check(snan, one, 3, true);
                check(one, snan, 3, true);
                check(one, qnan, 3, signal);
            }
        }
    }
}

TEST_CASE("A64 reciprocal estimates ignore inactive lanes",
          "[jit_codegen_options][recip_lanes]") {
    BlockEnv env;
    auto& jit = env.jit;

    for (const bool half : {false, true}) {
        const u64 ones = half ? 0x3c003c003c003c00ULL : 0x3f8000003f800000ULL;
        const u64 estimates = half ? 0x3bfc3bfc3bfc3bfcULL : 0x3f7f80003f7f8000ULL;
        const u64 infinity = half ? 0x7c00U : 0x7f800000U;
        const u64 low = half ? 0xffffU : 0xffffffffU;
        for (const bool rsqrt : {false, true}) {
            for (const u32 dest : {0U, 1U}) {
                CAPTURE(half, rsqrt, dest);
                // FRECPE or FRSQRTE Vd.4H, V1.4H or Vd.2S, V1.2S followed by MRS X5, FPSR.
                const u32 op = half ? 0x0ef9d820U : 0x0ea1d820U;
                env.code_start += 0x100;
                env.code = {op | (u32(rsqrt) << 29) | dest, 0xd53b4425U, Svc0};
                const auto check = [&](u64 input, u64 expected, u32 flags) {
                    jit.SetPC(env.code_start);
                    jit.SetFpsr(0x10);
                    jit.SetVector(1, {input, 0});
                    jit.Run();
                    CHECK(jit.GetVector(dest) == Vector{expected, 0});
                    CHECK((jit.GetRegister(5) & 0x13) == flags);
                    CHECK((jit.GetFpsr() & 0x13) == flags);
                };
                check(ones, estimates, 0x10);
                check(ones & ~low, (estimates & ~low) | infinity, 0x12);
            }
        }
    }
}

TEST_CASE("Reciprocal estimates preserve sign, exponent boundaries and sticky flags",
          "[jit_codegen_options][jit_recip_estimate]") {
    using namespace Dynarmic::FP;
    const auto check = []<typename T>(T input, T expected, u32 fpcr = 0, u32 raised = 0) {
        CAPTURE(input, fpcr);
        FPSR status{0x10};
        CHECK(FPRecipEstimate(input, FPCR{fpcr}, status) == expected);
        CHECK(status.Value() == (0x10U | raised));
    };

    // -1, the smallest normal input, and the last input before a subnormal estimate.
    check(u16{0xbc00}, u16{0xbbfc});
    check(u16{0x0400}, u16{0x73fc});
    check(u16{0x73ff}, u16{0x0400});
    check(0xbf800000U, 0xbf7f8000U);
    check(0x00800000U, 0x7e7f8000U);
    check(0x7e7fffffU, 0x00800000U);
    check(u64{0xbff0000000000000}, u64{0xbfeff00000000000});
    check(u64{0x0010000000000000}, u64{0x7fcff00000000000});
    check(u64{0x7fcfffffffffffff}, u64{0x0010000000000000});

    // At the next exponent, flush-to-zero changes the result and sets UFC.
    check(0x7e800000U, 0x007fc000U);
    check(0x7e800000U, 0U, 1U << 24, 8);
    check(0x80000000U, 0xff800000U, 0, 2);
    check(0x7f800001U, 0x7fc00001U, 0, 1);
}

TEST_CASE("Reciprocal square root estimates select the correct table range",
          "[jit_codegen_options][jit_rsqrt_estimate]") {
    using namespace Dynarmic::FP;
    const auto check = []<typename T>(T input, T expected, u32 raised = 0, u32 fpcr = 0) {
        CAPTURE(input, fpcr);
        FPSR status{0x10};
        CHECK(FPRSqrtEstimate(input, FPCR{fpcr}, status) == expected);
        CHECK(status.Value() == (0x10U | raised));
    };

    // Exercise both exponent parities at 1.0 and 2.0, then the normal range limits.
    check(u16{0x3c00}, u16{0x3bfc});
    check(u16{0x4000}, u16{0x39a4});
    check(u16{0x0400}, u16{0x57fc});
    check(u16{0x7bff}, u16{0x1c00});
    check(0x3f800000U, 0x3f7f8000U);
    check(0x40000000U, 0x3f348000U);
    check(0x00800000U, 0x5eff8000U);
    check(0x7f7fffffU, 0x1f800000U);
    check(u64{0x3ff0000000000000}, u64{0x3feff00000000000});
    check(u64{0x4000000000000000}, u64{0x3fe6900000000000});
    check(u64{0x0010000000000000}, u64{0x5fdff00000000000});
    check(u64{0x7fefffffffffffff}, u64{0x1ff0000000000000});

    check(0xbf800000U, 0x7fc00000U, 1);
    check(0x80000000U, 0xff800000U, 2);
    check(0x7f800000U, 0U);
    check(0x7f800001U, 0x7fc00001U, 1);
    check(0x7fc01234U, 0x7fc00000U, 0, 1U << 25);
}

} // namespace

#endif
