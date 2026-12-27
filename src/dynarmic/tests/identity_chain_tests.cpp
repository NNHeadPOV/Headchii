// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A chain of Identity instructions is as long as the guest block that makes it, and compiles run
// on guest fibers, whose stacks are small. Everything here runs on a thread with a small stack, so
// code that needs stack for each link of a chain ends the process.

#include <deque>
#include <functional>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#include "dynarmic/frontend/A32/a32_types.h"
#include "dynarmic/frontend/A32/translate/a32_translate.h"
#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/ir/acc_type.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/opt_passes.h"
#include "dynarmic/ir/type.h"
#include "dynarmic/ir/value.h"
#include "dynarmic/tests/A32/testenv.h"
#include "dynarmic/tests/A64/testenv.h"

using namespace Dynarmic;

namespace {

constexpr size_t SmallStack = 192 * 1024;
constexpr size_t DeepChain = 256 * 1024;
constexpr size_t CopiesPerBlock = 6 * 1024;

/// Runs func on a thread with a stack of SmallStack bytes and waits for it. Catch2's macros stay
/// out of func: they are for the test's own thread.
bool RunOnSmallStack(std::function<void()> func) {
#ifdef _WIN32
    const auto entry = [](void* arg) -> DWORD {
        (*static_cast<std::function<void()>*>(arg))();
        return 0;
    };
    const HANDLE thread = CreateThread(nullptr, SmallStack, entry, &func,
                                       STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (thread == nullptr)
        return false;
    const bool joined = WaitForSingleObject(thread, INFINITE) == WAIT_OBJECT_0;
    CloseHandle(thread);
    return joined;
#else
    const auto entry = [](void* arg) -> void* {
        (*static_cast<std::function<void()>*>(arg))();
        return nullptr;
    };
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0)
        return false;
    pthread_t thread;
    const bool started = pthread_attr_setstacksize(&attr, SmallStack) == 0
                      && pthread_create(&thread, &attr, entry, &func) == 0;
    pthread_attr_destroy(&attr);
    return started && pthread_join(thread, nullptr) == 0;
#endif
}

/// Identity instructions in a row, the first one of `end`.
class Chain {
public:
    Chain(IR::Value end, size_t length) : last{end} {
        for (size_t i = 0; i < length; ++i) {
            // Not SetArg: it looks at the whole chain for every link.
            IR::Inst& inst = insts.emplace_back(IR::Opcode::Identity);
            inst.args[0] = last;
            last = IR::Value{&inst};
        }
    }

    const IR::Value& Last() const {
        return last;
    }

private:
    std::deque<IR::Inst> insts;
    IR::Value last;
};

/// Reads the end of a chain with `get` on the small stack, for chains of no, one, two and very
/// many links.
template<typename T, typename Get>
void CheckChains(IR::Value end, T expected, Get get) {
    for (const size_t length : {size_t{0}, size_t{1}, size_t{2}, DeepChain}) {
        const Chain chain{end, length};
        T result{};
        REQUIRE(RunOnSmallStack([&] { result = get(chain.Last()); }));
        INFO("links: " << length);
        CHECK((result == expected));
    }
}

}  // namespace

TEST_CASE("IR: values are read through identity chains of any length", "[ir][identity_chain_depth]") {
    using IR::Value;

    SECTION("GetType of an immediate") {
        CheckChains(Value{u32{7}}, IR::Type::U32, [](const Value& v) { return v.GetType(); });
    }
    SECTION("GetType of an instruction") {
        IR::Inst inst{IR::Opcode::A64GetX};
        CheckChains(Value{&inst}, IR::Type::U64, [](const Value& v) { return v.GetType(); });
    }
    SECTION("GetInstRecursive") {
        IR::Inst inst{IR::Opcode::A64GetX};
        CheckChains(Value{&inst}, &inst, [](const Value& v) { return v.GetInstRecursive(); });
    }
    SECTION("GetU1") {
        CheckChains(Value{true}, true, [](const Value& v) { return v.GetU1(); });
    }
    SECTION("GetU8") {
        CheckChains(Value{u8{0xA5}}, u8{0xA5}, [](const Value& v) { return v.GetU8(); });
    }
    SECTION("GetU16") {
        CheckChains(Value{u16{0xA55A}}, u16{0xA55A}, [](const Value& v) { return v.GetU16(); });
    }
    SECTION("GetU32") {
        CheckChains(Value{u32{0xA55A1234}}, u32{0xA55A1234}, [](const Value& v) { return v.GetU32(); });
    }
    SECTION("GetU64") {
        CheckChains(Value{u64{0xA55A123456789ABC}}, u64{0xA55A123456789ABC}, [](const Value& v) { return v.GetU64(); });
    }
    SECTION("GetCoprocInfo") {
        const Value::CoprocessorInfo info{1, 2, 3, 4, 5, 6, 7, 8};
        CheckChains(Value{info}, info, [](const Value& v) { return v.GetCoprocInfo(); });
    }
    SECTION("GetCond") {
        CheckChains(Value{IR::Cond::GE}, IR::Cond::GE, [](const Value& v) { return v.GetCond(); });
    }
    SECTION("GetAccType") {
        CheckChains(Value{IR::AccType::ORDERED}, IR::AccType::ORDERED, [](const Value& v) { return v.GetAccType(); });
    }
    // A guard, not a demonstration: this one has always walked the chain in a loop.
    SECTION("IsImmediate") {
        IR::Inst inst{IR::Opcode::A64GetX};
        CheckChains(Value{u64{1}}, true, [](const Value& v) { return v.IsImmediate(); });
        CheckChains(Value{&inst}, false, [](const Value& v) { return v.IsImmediate(); });
    }
}

TEST_CASE("IR: an instruction is replaced with the end of an identity chain", "[ir][identity_chain_depth]") {
    IR::Inst first{IR::Opcode::A64GetX};
    IR::Inst second{IR::Opcode::A64GetX};
    IR::Inst third{IR::Opcode::A64GetX};

    SECTION("an instruction") {
        second.ReplaceUsesWith(IR::Value{&first});
        third.ReplaceUsesWith(IR::Value{&second});
        CHECK(third.GetArg(0).GetInst() == &first);
        CHECK(first.UseCount() == 2);
        CHECK(second.UseCount() == 0);
    }
    SECTION("an immediate") {
        second.ReplaceUsesWith(IR::Value{u64{7}});
        third.ReplaceUsesWith(IR::Value{&second});
        CHECK_FALSE(third.GetArg(0).IsIdentity());
        CHECK(third.GetArg(0).GetU64() == 7);
        CHECK(second.UseCount() == 0);
    }
}

TEST_CASE("A32: reads of the carry leave no identity chain to the passes that fold", "[arm][A32][identity_chain_depth]") {
    // Asked about the literal load while memory reads are folded, after the reads of the carry have
    // been replaced.
    struct Env final : ArmTestEnv {
        const IR::Block* block{};
        size_t asked{};
        size_t chained{};

        bool IsReadOnlyMemory(u32) override {
            ++asked;
            for (const auto& inst : block->instructions)
                if (inst.GetOpcode() == IR::Opcode::Identity && inst.GetArg(0).IsIdentity())
                    ++chained;
            return false;
        }
    } env;
    env.code_mem.push_back(0xE59F1000);  // LDR R1, [PC]
    SECTION("the carry of the caller") {}
    SECTION("a constant carry") {
        env.code_mem.push_back(0xE3B00102);  // MOVS R0, #0x80000000: sets the carry
    }
    for (size_t i = 0; i < 8; ++i)
        env.code_mem.push_back(0xE0833001);  // ADD R3, R3, R1: the shifter reads the carry
    env.PadCodeMem();

    const A32::LocationDescriptor location{0, A32::PSR{0x000001D0}, A32::FPSCR{}};
    A32::UserConfig config{};
    config.callbacks = &env;
    config.optimizations &= ~OptimizationFlag::DisableVerification;  // Checks the use counts
    IR::Block block{location};
    env.block = &block;
    A32::Translate(block, location, &env, {.arch_version = config.arch_version});
    Optimization::Optimize(block, config, {});

    CHECK(env.asked == 1);
    CHECK(env.chained == 0);
}

TEST_CASE("Thumb: additions fold when a branch compares their result with zero", "[thumb][A32][identity_chain_depth]") {
    // The comparison is a pseudo-operation. On the sum itself, and not on the read of the register,
    // it would keep constant propagation from folding the sum.
    ArmTestEnv env;
    env.code_mem.push_back(0x0010F201);  // ADDW R0, R1, #16
    env.code_mem.push_back(0x0020F200);  // ADDW R0, R0, #32
    env.code_mem.push_back(0xE7FEB108);  // CBZ R0, +2; B .

    const A32::LocationDescriptor location{0, A32::PSR{0x000001F0}, A32::FPSCR{}};
    A32::UserConfig config{};
    config.callbacks = &env;
    config.optimizations &= ~OptimizationFlag::DisableVerification;
    IR::Block block{location};
    A32::Translate(block, location, &env, {.arch_version = config.arch_version});
    Optimization::Optimize(block, config, {});

    size_t sums = 0;
    for (const auto& inst : block.instructions) {
        if (inst.GetOpcode() == IR::Opcode::Add32) {
            ++sums;
            REQUIRE(inst.GetArg(1).IsImmediate());
            CHECK(inst.GetArg(1).GetU32() == 48);
        }
    }
    CHECK(sums == 1);
}

TEST_CASE("A64: a long block of register copies compiles on a small stack", "[a64][identity_chain_depth]") {
    A64TestEnv env;
    for (size_t i = 0; i < CopiesPerBlock; i += 2) {
        env.code_mem.push_back(0xAA0003E1);  // MOV X1, X0
        env.code_mem.push_back(0xAA0103E0);  // MOV X0, X1
    }
    env.code_mem.push_back(0x14000000);  // B .

    A64::UserConfig config{};
    config.callbacks = &env;
    A64::Jit jit{config};
    jit.SetPC(0);
    jit.SetRegister(0, 0x0123456789ABCDEF);
    env.ticks_left = env.code_mem.size();

    REQUIRE(RunOnSmallStack([&] { jit.Run(); }));

    CHECK(jit.GetRegister(0) == 0x0123456789ABCDEF);
    CHECK(jit.GetRegister(1) == 0x0123456789ABCDEF);
    CHECK(jit.GetPC() == CopiesPerBlock * 4);
}

TEST_CASE("A32: a long block of register copies compiles on a small stack", "[arm][A32][identity_chain_depth]") {
    ArmTestEnv env;
    for (size_t i = 0; i < CopiesPerBlock; i += 2) {
        env.code_mem.push_back(0xE1A01000);  // MOV R1, R0
        env.code_mem.push_back(0xE1A00001);  // MOV R0, R1
    }
    // Something has to read the end of the chain: the copies alone did not run out of stack even with
    // accessors that call themselves for each link.
    env.code_mem.push_back(0xE2802001);  // ADD R2, R0, #1
    env.PadCodeMem();

    A32::UserConfig config{};
    config.callbacks = &env;
    A32::Jit jit{config};
    jit.SetCpsr(0x000001D0);  // User mode
    jit.Regs()[15] = 0;
    jit.Regs()[0] = 0x89ABCDEF;
    env.ticks_left = CopiesPerBlock + 2;

    REQUIRE(RunOnSmallStack([&] { jit.Run(); }));

    CHECK(jit.Regs()[0] == 0x89ABCDEF);
    CHECK(jit.Regs()[1] == 0x89ABCDEF);
    CHECK(jit.Regs()[2] == 0x89ABCDF0);
    CHECK(jit.Regs()[15] == (CopiesPerBlock + 1) * 4);
}
