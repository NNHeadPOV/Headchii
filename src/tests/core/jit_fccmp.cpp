// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#if defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)

#include <catch2/catch_test_macros.hpp>

#include "jit_codegen_test_env.h"

namespace {

using namespace Dynarmic;
using namespace JitTest;

TEST_CASE("A false FCCMP or FCCMPE condition suppresses floating-point exceptions",
          "[jit_codegen_options][fccmp]") {
    BlockEnv env;
    ExclusiveMonitor monitor{1};
    A64::UserConfig cfg{};
    cfg.callbacks = &env;
    cfg.global_monitor = &monitor;
    cfg.enable_cycle_counting = false;
    A64::Jit jit{cfg};
    env.jit = &jit;

    for (const bool wide : {false, true}) {
        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const u64 snan = wide ? 0x7ff0000000000001ULL : 0x7f800001ULL;
        const u64 qnan = snan | (wide ? 1ULL << 51 : 1ULL << 22);
        for (const bool signal : {false, true}) {
            // Test Z alone, C && !Z and N != V. Each pair sets NZCV for false and true.
            struct Predicate {
                u32 condition;
                u32 skipped;
                u32 matched;
            };
            for (const auto pred : {Predicate{0, 0, 4}, Predicate{8, 6, 2}, Predicate{11, 9, 1}}) {
                env.code_start += 0x100;
                env.code = {0x1e210405U | (u32(wide) << 22) | (pred.condition << 12) |
                                (u32(signal) << 4),
                            Svc0};
                for (const bool taken : {false, true}) {
                    CAPTURE(wide, signal, pred.condition, taken);
                    const auto check = [&](u64 a, u64 b, u32 flags, bool invalid) {
                        jit.SetPC(env.code_start);
                        jit.SetPstate((taken ? pred.matched : pred.skipped) << 28);
                        jit.SetFpsr(0x10);
                        jit.SetVector(0, {a, 0});
                        jit.SetVector(1, {b, 0});
                        jit.Run();
                        CHECK((jit.GetPstate() >> 28) == (taken ? flags : 5U));
                        CHECK((jit.GetFpsr() & 0x11) == (0x10U | u32(taken && invalid)));
                    };
                    check(one, one, 6, false);
                    check(one, 0, 2, false);
                    check(0, one, 8, false);
                    check(snan, one, 3, true);
                    check(one, snan, 3, true);
                    check(one, qnan, 3, signal);
                }
            }
        }
    }
}

} // namespace

#endif
