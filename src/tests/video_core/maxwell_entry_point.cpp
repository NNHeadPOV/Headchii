// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"

namespace {

namespace IR = Shader::IR;

constexpr u64 Nop = 0x50B0000000070F00ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 Return = 0xE32000000007000FULL;
constexpr u64 True = 7ULL << 16;       // the instruction's predicate, PT
constexpr u64 Unset = 0ULL << 16;      // P0, which no program here writes: false
constexpr u64 NotUnset = 8ULL << 16;   // !P0: true
constexpr u64 AnyPredicate = 15 << 16; // the predicate's bits

/// The instruction with another predicate
constexpr u64 If(u64 predicate, u64 instruction) {
    return (instruction & ~AnyPredicate) | predicate;
}

/// BRA to `target` from an instruction at `pc`
constexpr u64 Branch(u32 pc, u32 target) {
    return 0xE24000000007000FULL | (u64{(target - (pc + 8)) & 0xFFFFFF} << 20);
}

/// CAL of `target` from an instruction at `pc`
constexpr u64 Call(u32 pc, u32 target) {
    return 0xE260000000000040ULL | (u64{(target - (pc + 8)) & 0xFFFFFF} << 20);
}

/// STS [offset], RZ: what the programs do, for the test to see
constexpr u64 Store(u32 offset) {
    return 0xEF58000000000000ULL | (4ULL << 48) | True | (u64{offset} << 20) | (0xFFULL << 8) |
           0xFFULL;
}

/// The instructions of a program by address, among NOPs
using Code = std::map<u32, u64>;

class CodeEnvironment final : public Shader::Environment {
public:
    explicit CodeEnvironment(const Code& code_) : code{code_} {
        stage = Shader::Stage::Compute;
    }
    u64 ReadInstruction(u32 address) override {
        if (++reads > 4096) {
            throw std::runtime_error("The analysis ran away");
        }
        const auto it{code.find(address)};
        return it != code.end() ? it->second : Nop;
    }
    u32 ReadCbufValue(u32, u32 offset) override {
        return offset < table.size() * 4 ? table[offset / 4] : 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 256;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

    std::array<u32, 2> table{}; ///< c0[0] and c0[4]

private:
    const Code& code;
    std::size_t reads{};
};

struct Translation {
    explicit Translation(CodeEnvironment& env, u32 start)
        : cfg{env, flow_pool, start},
          program{Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, {})} {}

    Shader::ObjectPool<IR::Inst> inst_pool{8192};
    Shader::ObjectPool<IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg;
    IR::Program program;
};

/// Runs the translated program over its syntax list, as the backends emit it, and returns the
/// offsets it stores to in order. It knows the instructions these programs translate to.
std::vector<u32> Run(const IR::Program& program) {
    using Type = IR::AbstractSyntaxNode::Type;
    const auto& list{program.syntax_list};
    std::unordered_map<const IR::Inst*, bool> flags;
    std::vector<u32> stores;
    const IR::Block* previous{};
    const auto flag = [&](const IR::Value& operand) {
        const IR::Value value{operand.Resolve()};
        return value.IsImmediate() ? value.U1() : flags.at(value.Inst());
    };
    const auto run_block = [&](const IR::Block& block) {
        std::unordered_map<const IR::Inst*, bool> phis;
        for (const IR::Inst& inst : block.Instructions()) {
            switch (inst.GetOpcode()) {
            case IR::Opcode::Phi:
                for (std::size_t arg = 0; arg < inst.NumArgs(); ++arg) {
                    if (inst.PhiBlock(arg) == previous && inst.Flags<IR::Type>() == IR::Type::U1) {
                        phis[&inst] = flag(inst.Arg(arg));
                    }
                }
                continue;
            case IR::Opcode::UndefU1:
                flags[&inst] = false;
                break;
            case IR::Opcode::ConditionRef:
                for (const auto& [phi, value] : phis) {
                    flags[phi] = value;
                }
                flags[&inst] = flag(inst.Arg(0));
                break;
            case IR::Opcode::LogicalNot:
                for (const auto& [phi, value] : phis) {
                    flags[phi] = value;
                }
                flags[&inst] = !flag(inst.Arg(0));
                break;
            case IR::Opcode::WriteSharedU32:
                stores.push_back(inst.Arg(0).U32());
                break;
            default:
                break;
            }
        }
        for (const auto& [phi, value] : phis) {
            flags[phi] = value;
        }
        previous = &block;
    };
    const auto find = [&](auto&& matches) {
        const auto it{std::ranges::find_if(list, matches)};
        REQUIRE(it != list.end());
        return static_cast<std::size_t>(it - list.begin());
    };
    std::size_t steps{};
    for (std::size_t index = 0; index < list.size(); ++index) {
        REQUIRE(++steps < 1000);
        const auto& [data, type]{list[index]};
        switch (type) {
        case Type::Block:
            run_block(*data.block);
            break;
        case Type::If:
            if (!flag(data.if_node.cond)) {
                index = find([&](const auto& node) {
                    return node.type == Type::EndIf && node.data.end_if.merge == data.if_node.merge;
                });
            }
            break;
        case Type::Repeat:
            if (flag(data.repeat.cond)) {
                // Back to the loop's header, a block of its own in front of the loop
                index = find([&](const auto& node) {
                            return node.type == Type::Block &&
                                   node.data.block == data.repeat.loop_header;
                        }) -
                        1;
            }
            break;
        case Type::Break:
            if (flag(data.break_node.cond)) {
                index = find([&](const auto& node) {
                    return node.type == Type::Repeat &&
                           node.data.repeat.merge == data.break_node.merge;
                });
            }
            break;
        case Type::Return:
            return stores;
        case Type::Unreachable:
            FAIL("Ran into an unreachable node");
            break;
        default:
            break;
        }
    }
    FAIL("Ran past the end of the program");
    return stores;
}

std::vector<u32> StoresOf(const Code& code, u32 start) {
    CodeEnvironment env{code};
    const Translation translation{env, start};
    return Run(translation.program);
}

} // Anonymous namespace

TEST_CASE("A program that branches to below its entry point runs from the entry point",
          "[shader][entry_point]") {
    SECTION("to its end") {
        const Code code{
            {0x8, Store(4)}, {0x10, Exit}, {0x108, Store(0)}, {0x110, Branch(0x110, 0x8)}};
        CHECK(StoresOf(code, 0x100) == std::vector<u32>{0, 4});
    }
    SECTION("and back up") {
        const Code code{{0x8, Store(4)},   {0x10, Branch(0x10, 0x118)},
                        {0x108, Store(0)}, {0x110, Branch(0x110, 0x8)},
                        {0x118, Store(8)}, {0x128, Exit}};
        CHECK(StoresOf(code, 0x100) == std::vector<u32>{0, 4, 8});
    }
    SECTION("under a condition") {
        for (const bool taken : {false, true}) {
            CAPTURE(taken);
            const Code code{
                {0x8, Store(4)},   {0x10, Exit},
                {0x108, Store(0)}, {0x110, If(taken ? NotUnset : Unset, Branch(0x110, 0x8))},
                {0x118, Store(8)}, {0x128, Exit}};
            CHECK(StoresOf(code, 0x100) ==
                  (taken ? std::vector<u32>{0, 4} : std::vector<u32>{0, 8}));
        }
    }
    SECTION("with a predicated instruction first") {
        // The entry block is then the one that tests the predicate, not the instruction's own.
        for (const bool exits : {false, true}) {
            CAPTURE(exits);
            const Code code{{0x8, Store(4)},
                            {0x10, Exit},
                            {0x108, If(exits ? NotUnset : Unset, Exit)},
                            {0x110, Store(0)},
                            {0x118, Branch(0x118, 0x8)}};
            CHECK(StoresOf(code, 0x100) == (exits ? std::vector<u32>{} : std::vector<u32>{0, 4}));
        }
    }
}

TEST_CASE("A called function that branches to below its entry point runs from the entry point",
          "[shader][entry_point]") {
    // Called twice, so that it is inlined twice.
    const Code code{{0x8, Store(4)},    {0x10, Return},
                    {0x108, Store(0)},  {0x110, Branch(0x110, 0x8)},
                    {0x208, Store(8)},  {0x210, Call(0x210, 0x108)},
                    {0x218, Store(12)}, {0x228, Call(0x228, 0x108)},
                    {0x230, Exit}};
    CHECK(StoresOf(code, 0x200) == std::vector<u32>{8, 0, 4, 12, 0, 4});
}

TEST_CASE("A program that starts at its lowest block runs from there", "[shader][entry_point]") {
    const Code code{{0x8, Store(0)}, {0x10, Branch(0x10, 0x48)}, {0x28, Store(4)},
                    {0x30, Exit},    {0x48, Store(8)},           {0x50, Branch(0x50, 0x28)}};
    CHECK(StoresOf(code, 0) == std::vector<u32>{0, 8, 4});
}

TEST_CASE("An indirect branch in a function below the program finds its table",
          "[shader][entry_point]") {
    // The function's branch goes to one of two stores by R4, which is never written.
    const Code code{{0x8, 0x3820000000000000ULL | True | (1ULL << 20) | (4ULL << 8) | 3},
                    {0x10, 0x3848000000000000ULL | True | (2ULL << 20) | (3ULL << 8) | 2},
                    {0x18, 0xEF90000000000000ULL | True | (4ULL << 48) | (2ULL << 8) | 1},
                    {0x28, 0xE25000000007000FULL | (1ULL << 8)}, // BRX R1
                    {0x30, Store(0)},
                    {0x38, Return},
                    {0x48, Store(4)},
                    {0x50, Return},
                    {0x108, Call(0x108, 0x8)},
                    {0x110, Exit}};
    CodeEnvironment env{code};
    env.table = {0x30 - 0x28 - 8, 0x48 - 0x28 - 8};
    const Translation translation{env, 0x100};
    std::vector<u32> stores;
    for (const IR::Block* const block : translation.program.blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::WriteSharedU32) {
                stores.push_back(inst.Arg(0).U32());
            }
        }
    }
    std::ranges::sort(stores);
    CHECK(stores == std::vector<u32>{0, 4});
}
