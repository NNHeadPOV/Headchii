// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Code after a call to a function that never returns can stay in a program without being reached.
// What the SPIR-V backend declares comes from the reached code, but it goes through the whole
// syntax list, so something only the unreached code uses wasn't declared. The backend refused most
// of those programs, and a few stopped the process. Such blocks now lose their instructions. The
// programs are written by hand from the instruction encodings.

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/post_order.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 Nop = 0x50B0000000070F00ULL;
// Branch targets are pc + 8 + the offset in bits 20..43.
constexpr u64 Offset(u32 from, u32 to) {
    return u64{(to - from - 8) & 0xFFFFFF} << 20;
}
constexpr u64 Call(u32 from, u32 to) {
    return 0xE26000000000000FULL | Offset(from, to);
}
constexpr u64 Branch(u32 from, u32 to) {
    return 0xE24000000007000FULL | Offset(from, to);
}
constexpr u64 BranchIfP0(u32 from, u32 to) {
    return 0xE24000000000000FULL | Offset(from, to);
}
// The predicate is in bits 16..18.
constexpr u64 WithPredicate(u64 instruction, u64 predicate) {
    return (instruction & ~(0x7ULL << 16)) | (predicate << 16);
}
// KIL if P0
constexpr u64 DiscardIfP0 = 0xE33000000000000FULL;
// IMNMX R1, R1, 0; SHL R1, R1, 2; LDC R1, c[0x3][R1]; BRX R1: a table with one target, which is
// the branch's own offset, since every constant reads as zero.
constexpr u64 LimitIndex = 0x3820000000070101ULL;
constexpr u64 ScaleIndex = 0x3848000000270101ULL;
constexpr u64 LoadTarget = 0xEF94003000070101ULL;
constexpr u64 IndirectBranch(u32 from, u32 to) {
    return 0xE25000000007010FULL | Offset(from, to);
}
// BAR.SYNC 0x0, 0x0
constexpr u64 Barrier = 0xF0A81B8000070000ULL;
// ISETP.NE.AND P1, PT, R0, RZ, PT
constexpr u64 SetP1IfR0 = 0x5B60000000000000ULL | (5ULL << 49) | (0x7ULL << 39) | (0xFFULL << 20) |
                          (0x7ULL << 16) | (1ULL << 3) | 0x7ULL;
// MOV32I
constexpr u64 SetRegister(u32 reg, u32 value) {
    return (0x010ULL << 52) | (u64{value} << 20) | (0x7ULL << 16) | (0xFULL << 12) | reg;
}
// ATOMS.DEC R0, [RZ], RZ: calls a function of the backend.
constexpr u64 SharedDecrement =
    0xEC00000000000000ULL | (4ULL << 52) | (0xFFULL << 20) | (0x7ULL << 16) | (0xFFULL << 8);
// ATOM R0, [R2], RZ on global memory, 32 bits: DEC calls a function of the backend for every
// storage buffer the address can be in, XOR an instruction.
constexpr u64 GlobalAtomic =
    0xED00000000000000ULL | (1ULL << 48) | (0xFFULL << 20) | (0x7ULL << 16) | (2ULL << 8);
constexpr u64 GlobalDecrement = GlobalAtomic | (4ULL << 52);
constexpr u64 GlobalXor = GlobalAtomic | (7ULL << 52);
// LDC.64 R6, c[0x0][0x310]: the address of a storage buffer.
constexpr u64 LoadStorageAddress =
    0xEF90000000000000ULL | (5ULL << 48) | (0x310ULL << 20) | (0x7ULL << 16) | (0xFFULL << 8) | 6;
// STG.E [R6], R0
constexpr u64 StoreStorage =
    0xEED8000000000000ULL | (4ULL << 48) | (1ULL << 45) | (0x7ULL << 16) | (6ULL << 8);
// S2R R0, SR_LANEID: an input.
constexpr u64 ReadLaneId = 0xF0C8000000000000ULL | (0x7ULL << 16);
// LDC R0, c[0x3][0x10]: a constant buffer.
constexpr u64 LoadConstant = 0xEF90000000000000ULL | (4ULL << 48) | (3ULL << 36) | (0x10ULL << 20) |
                             (0x7ULL << 16) | (0xFFULL << 8);
// LDC R0, c[0x4][0x10]
constexpr u64 LoadOtherConstant = LoadConstant ^ (7ULL << 36);
// HMMA R0, R2, R4, RZ, 16 deep: calls the software matrix function.
constexpr u64 MatrixMulAdd = 0x5D30000000000000ULL | (1ULL << 48) | (0xFFULL << 39) | (4ULL << 20) |
                             (0x7ULL << 16) | (2ULL << 8);

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(const std::vector<u64>& words, Shader::Stage stage_)
        : code{words} {
        stage = stage_;
        start_address = 0;
        // What a geometry program says it emits, and how many vertices a tessellation patch has
        sph.common2.threads_per_input_primitive.Assign(1);
        sph.common3.output_topology.Assign(Shader::OutputTopology::TriangleStrip);
        sph.common4.max_output_vertices.Assign(3);
    }

    u64 ReadInstruction(u32 address) override {
        const std::size_t index = address / sizeof(u64);
        return index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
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
        return {32, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code;
};

// STS.32 [RZ], R0
constexpr u64 StoreShared = 0xEF58000000000000ULL | (4ULL << 48) | (0x7ULL << 16) | (0xFFULL << 8);

struct Emitted {
    Shader::Info info;
    std::size_t blocks{};
    std::size_t reached{};
    std::vector<u32> words;
    std::string refusal;
};

/// The words are laid out as given, scheduling words included.
Emitted Emit(const std::vector<u64>& words, Shader::Stage stage = Shader::Stage::Compute,
             bool joins_demotes = false) {
    HandWrittenEnvironment env{words, stage};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    Shader::HostTranslateInfo host{};
    host.support_int64 = true;
    host.needs_demote_reorder = joins_demotes;
    Shader::IR::Program program{
        Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host)};
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.support_int64 = true;
    profile.support_demote_to_helper_invocation = true;
    Shader::Backend::Bindings bindings;
    Emitted emitted{.info = program.info,
                    .blocks = program.blocks.size(),
                    .reached = program.post_order_blocks.size()};
    try {
        emitted.words = Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings);
    } catch (const Shader::Exception& e) {
        emitted.refusal = e.what();
    }
    return emitted;
}

std::size_t CountOpcode(const std::vector<u32>& words, spv::Op opcode) {
    std::size_t count = 0;
    for (std::size_t at = 5; at < words.size();) {
        const u32 length = words[at] >> 16;
        if (length == 0) {
            break;
        }
        if ((words[at] & 0xFFFF) == static_cast<u32>(opcode)) {
            ++count;
        }
        at += length;
    }
    return count;
}

/// The words of a program, without the scheduling words: they are added where they belong.
class Program {
public:
    u32 Here() const {
        return static_cast<u32>(words.size() + (words.size() % 4 == 0 ? 1 : 0)) * 8;
    }
    u32 Add(u64 word) {
        if (words.size() % 4 == 0) {
            words.push_back(Sched);
        }
        words.push_back(word);
        return static_cast<u32>(words.size() - 1) * 8;
    }
    /// A branch or call whose target is set later
    u32 AddTo(u64 (*make)(u32, u32)) {
        const u32 at = Add(Nop);
        pending.emplace_back(at, make);
        return at;
    }
    void Target(u32 at, u32 to) {
        for (const auto& [where, make] : pending) {
            if (where == at) {
                words[at / 8] = make(at, to);
            }
        }
    }
    std::vector<u64> words;

private:
    std::vector<std::pair<u32, u64 (*)(u32, u32)>> pending;
};

/// How many conditional branches there are, and how many are never taken: their condition is the
/// constant false, which the backend joins with its limit of iterations for a loop. The same for
/// selections, which is how a branch votes.
struct Branches {
    std::size_t all{};
    std::size_t never{};
    std::size_t never_votes{};
};
Branches CountBranches(const std::vector<u32>& words) {
    u32 constant_false = 0;
    std::vector<u32> never;
    Branches branches;
    for (std::size_t at = 5; at < words.size(); at += words[at] >> 16) {
        REQUIRE(words[at] >> 16 != 0);
        const auto opcode = static_cast<spv::Op>(words[at] & 0xFFFF);
        if (opcode == spv::Op::OpConstantFalse) {
            constant_false = words[at + 2];
            never.push_back(constant_false);
        } else if (opcode == spv::Op::OpLogicalAnd && words[at + 3] == constant_false) {
            never.push_back(words[at + 2]);
        } else if (opcode == spv::Op::OpBranchConditional) {
            ++branches.all;
            branches.never += std::ranges::count(never, words[at + 1]);
        } else if (opcode == spv::Op::OpSelect) {
            branches.never_votes += words[at + 3] == constant_false ? 1 : 0;
        }
    }
    return branches;
}

/// Whether branches lead from the start of a function to a return
bool ReachesReturn(const std::vector<u32>& words) {
    std::map<u32, std::vector<u32>> next; // Where the block of each label can go, 0 being a return
    std::vector<u32> pending;
    u32 label = 0;
    for (std::size_t at = 5; at < words.size(); at += words[at] >> 16) {
        REQUIRE(words[at] >> 16 != 0);
        const auto opcode = static_cast<spv::Op>(words[at] & 0xFFFF);
        if (opcode == spv::Op::OpLabel) {
            label = words[at + 1];
            if (pending.empty()) {
                pending.push_back(label);
            }
        } else if (opcode == spv::Op::OpBranch) {
            next[label] = {words[at + 1]};
        } else if (opcode == spv::Op::OpBranchConditional) {
            next[label] = {words[at + 2], words[at + 3]};
        } else if (opcode == spv::Op::OpReturn) {
            next[label] = {0};
        }
    }
    for (std::size_t i = 0; i < pending.size(); ++i) {
        for (const u32 target : next[pending[i]]) {
            if (target == 0) {
                return true;
            }
            if (std::ranges::find(pending, target) == pending.end()) {
                pending.push_back(target);
            }
        }
    }
    return false;
}

/// How many demotes are inside a loop, whose blocks are between its header and its merge block
std::size_t CountDemotesInLoops(const std::vector<u32>& words) {
    std::vector<u32> merges; // Of the loops that aren't over
    std::size_t count = 0;
    for (std::size_t at = 5; at < words.size(); at += words[at] >> 16) {
        REQUIRE(words[at] >> 16 != 0);
        const auto opcode = static_cast<spv::Op>(words[at] & 0xFFFF);
        if (opcode == spv::Op::OpLoopMerge) {
            merges.push_back(words[at + 1]);
        } else if (opcode == spv::Op::OpLabel) {
            std::erase(merges, words[at + 1]);
        } else if (opcode == spv::Op::OpDemoteToHelperInvocationEXT && !merges.empty()) {
            ++count;
        }
    }
    return count;
}

/// Every operand that is an id of these instructions has to be one: 0 isn't.
bool HasMissingIds(const std::vector<u32>& words) {
    for (std::size_t at = 5; at < words.size(); at += words[at] >> 16) {
        REQUIRE(words[at] >> 16 != 0);
        const auto opcode = static_cast<spv::Op>(words[at] & 0xFFFF);
        if (opcode != spv::Op::OpLogicalOr && opcode != spv::Op::OpLogicalNot &&
            opcode != spv::Op::OpBranchConditional && opcode != spv::Op::OpPhi) {
            continue;
        }
        for (u32 i = 1; i < words[at] >> 16; ++i) {
            if (words[at + i] == 0) {
                return true;
            }
        }
    }
    return false;
}

/// Translates a pair as the emulator does: each exit of Vertex A is a branch to its last block.
std::vector<u32> EmitPair(const std::vector<u64>& a, const std::vector<u64>& b) {
    HandWrittenEnvironment env_a{a, Shader::Stage::VertexA};
    HandWrittenEnvironment env_b{b, Shader::Stage::VertexB};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    const Shader::HostTranslateInfo host{};
    Shader::Maxwell::Flow::CFG cfg_a{env_a, flow_pool, 0, true};
    Shader::Maxwell::Flow::CFG cfg_b{env_b, flow_pool, 0};
    Shader::IR::Program vertex_a{
        Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env_a, cfg_a, host)};
    Shader::IR::Program vertex_b{
        Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env_b, cfg_b, host)};
    Shader::IR::Program merged{
        Shader::Maxwell::MergeDualVertexPrograms(vertex_a, vertex_b, env_b, host)};
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    Shader::Backend::Bindings bindings;
    return Shader::Backend::SPIRV::EmitSPIRV(profile, {}, merged, bindings);
}

} // Anonymous namespace

TEST_CASE("A loop that is never reached leaves nothing to declare", "[shader][unreached_code]") {
    const u64 instruction = GENERATE(SharedDecrement, ReadLaneId, LoadConstant, MatrixMulAdd);
    CAPTURE(instruction);
    // The called function only exits. The loop right after the call keeps its blocks, as they
    // reach each other.
    const Emitted emitted = Emit({Sched, Call(0x08, 0x28), instruction, Branch(0x18, 0x10), //
                                  Sched, Exit});
    CHECK(emitted.blocks > emitted.reached);
    REQUIRE(emitted.refusal.empty());
    CHECK(CountOpcode(emitted.words, spv::Op::OpFunction) == 1);
    CHECK(CountOpcode(emitted.words, spv::Op::OpLoopMerge) == 1);
    CHECK(CountOpcode(emitted.words, spv::Op::OpFunctionCall) == 0);
    CHECK(CountOpcode(emitted.words, spv::Op::OpAccessChain) == 0);
    CHECK(emitted.info.constant_buffer_descriptors.empty());
    CHECK_FALSE(emitted.info.uses_subgroup_invocation_id);
}

TEST_CASE("A program with a block taken out is refused", "[shader][unreached_code]") {
    // Nothing comes before the block after the call, so it is taken out. It does come before the
    // next one, which stays.
    const Emitted emitted =
        Emit({Sched, Call(0x08, 0x48), BranchIfP0(0x10, 0x28), SharedDecrement, //
              Sched, Exit, Nop, Nop,                                            //
              Sched, Exit});
    CHECK(emitted.blocks > emitted.reached);
    CHECK(emitted.refusal.find("Block removed from the program") != std::string::npos);
}

TEST_CASE("The global memory functions leave unreached atomics out", "[shader][unreached_code]") {
    // The XOR needs the functions for global memory. The decrement after the call that never
    // returns needs one of its own, which only a reached one declares.
    const bool taken_out = GENERATE(false, true);
    CAPTURE(taken_out);
    std::vector<u64> words{Sched, LoadStorageAddress, StoreStorage,    SetRegister(2, 0x1000), //
                           Sched, GlobalXor,          Call(0x30, 0x68)};
    const std::vector<u64> rest =
        taken_out ? std::vector{BranchIfP0(0x38, 0x50), Sched, GlobalDecrement, Exit, Nop}
                  : std::vector{GlobalDecrement, Sched, Branch(0x48, 0x38), Exit, Nop};
    words.insert(words.end(), rest.begin(), rest.end());
    words.insert(words.end(), {Sched, Exit});
    const Emitted emitted = Emit(words);
    CHECK(emitted.blocks > emitted.reached);
    CHECK(emitted.info.uses_global_memory);
    CAPTURE(emitted.refusal);
    if (taken_out) {
        CHECK(emitted.refusal.find("Block removed from the program") != std::string::npos);
    } else {
        CHECK(emitted.refusal.empty());
        CHECK(CountOpcode(emitted.words, spv::Op::OpAtomicXor) != 0);
        CHECK(CountOpcode(emitted.words, spv::Op::OpAtomicCompareExchange) == 0);
    }
}

TEST_CASE("The same instructions are emitted where they are reached", "[shader][unreached_code]") {
    const Emitted global = Emit({Sched, LoadStorageAddress, StoreStorage, SetRegister(2, 0x1000), //
                                 Sched, GlobalDecrement, Exit});
    CAPTURE(global.refusal);
    REQUIRE(global.refusal.empty());
    CHECK(CountOpcode(global.words, spv::Op::OpAtomicCompareExchange) != 0);
    const Emitted decrement = Emit({Sched, SharedDecrement, Exit});
    REQUIRE(decrement.refusal.empty());
    CHECK(CountOpcode(decrement.words, spv::Op::OpFunctionCall) != 0);
    // In a loop that is reached
    const Emitted loop = Emit({Sched, SharedDecrement, BranchIfP0(0x10, 0x08), Exit});
    REQUIRE(loop.refusal.empty());
    CHECK(loop.blocks == loop.reached);
    CHECK(CountOpcode(loop.words, spv::Op::OpFunctionCall) != 0);
}

TEST_CASE("What a reached block reads through unreached ones is undefined",
          "[shader][unreached_code]") {
    // R0 = 1; if (!P0) { exit(); do { } while (P0); R0 = 2; } shared[0] = R0;
    const Emitted emitted = Emit({Sched, SetRegister(0, 1), BranchIfP0(0x10, 0x48),      //
                                  Call(0x18, 0x68),                                      //
                                  Sched, BranchIfP0(0x28, 0x28), SetRegister(0, 2), Nop, //
                                  Sched, StoreShared, Exit, Nop,                         //
                                  Sched, Exit});
    CHECK(emitted.blocks > emitted.reached);
    REQUIRE(emitted.refusal.empty());
    u32 one = 0;
    std::vector<u32> undefined; // The backend gives zeros instead, unless told not to.
    std::vector<std::vector<u32>> phis;
    for (std::size_t at = 5; at < emitted.words.size(); at += emitted.words[at] >> 16) {
        REQUIRE(emitted.words[at] >> 16 != 0);
        const auto opcode = static_cast<spv::Op>(emitted.words[at] & 0xFFFF);
        const bool constant = opcode == spv::Op::OpConstant;
        if (constant && emitted.words[at + 3] == 1) {
            one = emitted.words[at + 2];
        } else if (opcode == spv::Op::OpUndef || (constant && emitted.words[at + 3] == 0)) {
            undefined.push_back(emitted.words[at + 2]);
        } else if (opcode == spv::Op::OpPhi) {
            // Two blocks come before the one with the store.
            REQUIRE(emitted.words[at] >> 16 == 7);
            phis.push_back({emitted.words[at + 3], emitted.words[at + 5]});
        }
    }
    REQUIRE(phis.size() == 1);
    CHECK(std::ranges::count(phis.front(), one) == 1);
    CHECK(std::ranges::count_if(phis.front(), [&](u32 value) {
              return std::ranges::count(undefined, value) != 0;
          }) == 1);
}

TEST_CASE("Every variable read through an unreached block is undefined there",
          "[shader][unreached_code]") {
    namespace IR = Shader::IR;
    struct Variable {
        void (*set)(IR::IREmitter&);
        IR::Value (*get)(IR::IREmitter&);
        IR::Opcode undefined;
    };
    const Variable variable = GENERATE(
        Variable{[](IR::IREmitter& ir) { ir.SetReg(IR::Reg::R0, ir.Imm32(1)); },
                 [](IR::IREmitter& ir) -> IR::Value { return ir.GetReg(IR::Reg::R0); },
                 IR::Opcode::UndefU32},
        Variable{[](IR::IREmitter& ir) { ir.SetPred(IR::Pred::P0, ir.Imm1(true)); },
                 [](IR::IREmitter& ir) -> IR::Value { return ir.GetPred(IR::Pred::P0); },
                 IR::Opcode::UndefU1},
        Variable{[](IR::IREmitter& ir) { ir.SetGotoVariable(3, ir.Imm1(true)); },
                 [](IR::IREmitter& ir) -> IR::Value { return ir.GetGotoVariable(3); },
                 IR::Opcode::UndefU1},
        Variable{[](IR::IREmitter& ir) { ir.SetIndirectBranchVariable(ir.Imm32(1)); },
                 [](IR::IREmitter& ir) -> IR::Value { return ir.GetIndirectBranchVariable(); },
                 IR::Opcode::UndefU32},
        Variable{[](IR::IREmitter& ir) { ir.SetZFlag(ir.Imm1(true)); },
                 [](IR::IREmitter& ir) -> IR::Value { return ir.GetZFlag(); }, IR::Opcode::UndefU1},
        Variable{[](IR::IREmitter& ir) { ir.SetSFlag(ir.Imm1(true)); },
                 [](IR::IREmitter& ir) -> IR::Value { return ir.GetSFlag(); }, IR::Opcode::UndefU1},
        Variable{[](IR::IREmitter& ir) { ir.SetCFlag(ir.Imm1(true)); },
                 [](IR::IREmitter& ir) -> IR::Value { return ir.GetCFlag(); }, IR::Opcode::UndefU1},
        Variable{[](IR::IREmitter& ir) { ir.SetOFlag(ir.Imm1(true)); },
                 [](IR::IREmitter& ir) -> IR::Value { return ir.GetOFlag(); },
                 IR::Opcode::UndefU1});
    // Two blocks come before the one that reads: the entry, which sets the variable, and one that
    // doesn't. The same whether that one is reached or not.
    const bool reached = GENERATE(true, false);
    CAPTURE(variable.undefined, reached);
    Shader::ObjectPool<IR::Inst> pool{64};
    std::array<IR::Block, 3> blocks{IR::Block{pool}, IR::Block{pool}, IR::Block{pool}};
    auto& [entry, other, join] = blocks;
    IR::IREmitter start{entry};
    variable.set(start);
    entry.AddBranch(&join);
    if (reached) {
        // Undefined there: the entry is the only one that sets it, and it comes after.
        other.AddBranch(&join);
        other.AddBranch(&entry);
    } else {
        other.AddBranch(&other);
        other.AddBranch(&join);
    }
    IR::IREmitter after{join};
    const IR::Value got{variable.get(after)};
    const bool is_bool{variable.undefined == IR::Opcode::UndefU1};
    join.AppendNewInst(is_bool ? IR::Opcode::ConditionRef : IR::Opcode::BitwiseNot32, {got});
    const IR::Inst& use{join.back()};

    IR::Program program;
    auto& node{program.syntax_list.emplace_back()};
    node.type = IR::AbstractSyntaxNode::Type::Block;
    node.data.block = reached ? &other : &entry;
    for (IR::Block& block : blocks) {
        program.blocks.push_back(&block);
    }
    program.post_order_blocks = IR::PostOrder(node);
    REQUIRE(program.post_order_blocks.size() == (reached ? 3 : 2));
    Shader::Optimization::SsaRewritePass(program);

    const IR::Value value{use.Arg(0).Resolve()};
    REQUIRE(value.IsPhi());
    const IR::Inst& phi{*value.Inst()};
    REQUIRE(phi.NumArgs() == 2);
    for (std::size_t i = 0; i < 2; ++i) {
        const IR::Value input{phi.Arg(i).Resolve()};
        if (phi.PhiBlock(i) == &entry) {
            CHECK(input.IsImmediate());
        } else {
            REQUIRE_FALSE(input.IsImmediate());
            CHECK(input.Inst()->GetOpcode() == variable.undefined);
        }
    }
}

TEST_CASE("Unreached branches and loops of every kind are left without instructions",
          "[shader][unreached_code]") {
    // exit(); do { if (P0) { load } do { load } while (P0); if (P0) break; load } while (true);
    Program program;
    const u32 call = program.AddTo(Call);
    const u32 loop = program.Here();
    const u32 skip = program.AddTo(BranchIfP0);
    program.Add(LoadConstant);
    program.Target(skip, program.Here());
    const u32 inner = program.Add(LoadConstant);
    program.Target(program.AddTo(BranchIfP0), inner);
    const u32 leave = program.AddTo(BranchIfP0);
    program.Add(LoadConstant);
    program.Target(program.AddTo(Branch), loop);
    program.Target(leave, program.Here());
    program.Add(LoadConstant);
    program.Add(Exit);
    program.Target(call, program.Here());
    program.Add(Exit);

    const Emitted emitted = Emit(program.words);
    CHECK(emitted.blocks > emitted.reached);
    CAPTURE(emitted.refusal);
    REQUIRE(emitted.refusal.empty());
    CHECK(CountOpcode(emitted.words, spv::Op::OpLoopMerge) == 2);
    const Branches branches = CountBranches(emitted.words);
    CHECK(branches.all >= 4);
    CHECK(branches.never == branches.all);
    CHECK(CountOpcode(emitted.words, spv::Op::OpAccessChain) == 0);
    CHECK_FALSE(HasMissingIds(emitted.words));
}

TEST_CASE("A reached loop can go on through unreached code", "[shader][unreached_code]") {
    // R0 = 1; do { shared[0] = R0; exit(); do { load } while (P0); R0 = 2; } while (true);
    Program program;
    program.Add(SetRegister(0, 1));
    const u32 loop = program.Add(StoreShared);
    const u32 call = program.AddTo(Call);
    const u32 inner = program.Add(LoadConstant);
    program.Target(program.AddTo(BranchIfP0), inner);
    program.Add(SetRegister(0, 2));
    program.Target(program.AddTo(Branch), loop);
    program.Target(call, program.Here());
    program.Add(Exit);

    const Emitted emitted = Emit(program.words);
    CHECK(emitted.blocks > emitted.reached);
    CAPTURE(emitted.refusal);
    REQUIRE(emitted.refusal.empty());
    CHECK(CountOpcode(emitted.words, spv::Op::OpLoopMerge) == 2);
    CHECK_FALSE(HasMissingIds(emitted.words));
}

TEST_CASE("A vote for an unreached branch has what it needs", "[shader][unreached_code]") {
    // do { barrier(); if (lane != 0) break; exit(); do { load } while (P0); if (P0) break; }
    // while (true);
    Program program;
    const u32 loop = program.Add(Barrier);
    program.Add(ReadLaneId);
    program.Add(SetP1IfR0);
    const u32 leave =
        program.AddTo([](u32 from, u32 to) { return WithPredicate(BranchIfP0(from, to), 1); });
    const u32 call = program.AddTo(Call);
    const u32 inner = program.Add(LoadConstant);
    program.Target(program.AddTo(BranchIfP0), inner);
    const u32 leave_too = program.AddTo(BranchIfP0);
    program.Target(program.AddTo(Branch), loop);
    program.Target(leave, program.Here());
    program.Target(leave_too, program.Here());
    program.Add(Exit);
    program.Target(call, program.Here());
    program.Add(Exit);

    const Emitted emitted = Emit(program.words);
    CHECK(emitted.blocks > emitted.reached);
    CAPTURE(emitted.refusal);
    REQUIRE(emitted.refusal.empty());
    CHECK(emitted.info.uses_barrier_vote);
    // A vote selects 1 or 0 by the branch's condition.
    const Branches branches = CountBranches(emitted.words);
    CHECK(branches.never_votes == 2);
    CHECK_FALSE(HasMissingIds(emitted.words));
}

TEST_CASE("Joined demotes leave the unreached ones out", "[shader][unreached_code]") {
    // Some drivers need all conditional demotes at the end, with one condition.
    // if (P0) discard; ... exit(); do { if (P0) discard; load } while (true);
    const bool joins = GENERATE(false, true);
    const u32 reached = GENERATE(range(0u, 9u));
    const bool unreached = GENERATE(false, true);
    CAPTURE(joins, reached, unreached);
    Program program;
    for (u32 i = 0; i < reached; ++i) {
        program.Add(DiscardIfP0);
    }
    if (unreached) {
        const u32 call = program.AddTo(Call);
        const u32 loop = program.Add(DiscardIfP0);
        program.Add(LoadConstant);
        program.Target(program.AddTo(Branch), loop);
        program.Target(call, program.Here());
    }
    program.Add(Exit);

    const Emitted emitted = Emit(program.words, Shader::Stage::Fragment, joins);
    CAPTURE(emitted.refusal);
    REQUIRE(emitted.refusal.empty());
    const u32 demotes = joins ? (std::min)(reached, 1u) : reached;
    CHECK(CountOpcode(emitted.words, spv::Op::OpDemoteToHelperInvocationEXT) == demotes);
    CHECK(emitted.info.constant_buffer_descriptors.empty());
    CHECK_FALSE(HasMissingIds(emitted.words));
}

TEST_CASE("Demotes stay where they are when no reached code returns", "[shader][unreached_code]") {
    const bool joins = GENERATE(false, true);
    const bool exits = GENERATE(false, true);
    CAPTURE(joins, exits);
    Program program;
    program.Add(DiscardIfP0);
    program.Add(DiscardIfP0);
    if (exits) {
        // discard twice; call f; do { load } while (P0); exit(); f: an indirect branch to itself.
        // The only exit is in code that isn't reached.
        const u32 call = program.AddTo(Call);
        const u32 loop = program.Add(LoadConstant);
        program.Target(program.AddTo(BranchIfP0), loop);
        program.Add(Exit);
        const u32 function = program.Add(LimitIndex);
        program.Target(call, function);
        program.Add(ScaleIndex);
        program.Add(LoadTarget);
        program.Target(program.AddTo(IndirectBranch), function);
    } else {
        // discard twice; while (true) {}
        const u32 loop = program.AddTo(Branch);
        program.Target(loop, loop);
    }

    const Emitted emitted = Emit(program.words, Shader::Stage::Fragment, joins);
    CHECK((emitted.blocks > emitted.reached) == exits);
    CAPTURE(emitted.refusal);
    REQUIRE(emitted.refusal.empty());
    CHECK(CountOpcode(emitted.words, spv::Op::OpDemoteToHelperInvocationEXT) == 2);
    CHECK_FALSE(HasMissingIds(emitted.words));
}

TEST_CASE("Demotes stay where they are when the only return comes before one of them",
          "[shader][unreached_code]") {
    // Joined before the return, they would use conditions that are known only later.
    const bool joins = GENERATE(false, true);
    const bool called = GENERATE(false, true);
    const bool one_before = GENERATE(false, true);
    CAPTURE(joins, called, one_before);
    // if (P1) exit(); if (P0) discard; and then code that never returns
    Program program;
    if (one_before) {
        program.Add(DiscardIfP0);
    }
    program.Add(WithPredicate(Exit, 1));
    program.Add(DiscardIfP0);
    if (called) {
        // f(); do { load } while (P0); exit(); f: an indirect branch to itself. The second exit is
        // in code that isn't reached.
        const u32 call = program.AddTo(Call);
        const u32 loop = program.Add(LoadConstant);
        program.Target(program.AddTo(BranchIfP0), loop);
        program.Add(Exit);
        const u32 function = program.Add(LimitIndex);
        program.Target(call, function);
        program.Add(ScaleIndex);
        program.Add(LoadTarget);
        program.Target(program.AddTo(IndirectBranch), function);
    } else {
        const u32 loop = program.AddTo(Branch);
        program.Target(loop, loop);
    }

    const Emitted emitted = Emit(program.words, Shader::Stage::Fragment, joins);
    CHECK((emitted.blocks > emitted.reached) == called);
    CAPTURE(emitted.refusal);
    REQUIRE(emitted.refusal.empty());
    CHECK(CountOpcode(emitted.words, spv::Op::OpDemoteToHelperInvocationEXT) ==
          (one_before ? 2 : 1));
    CHECK(ReachesReturn(emitted.words));
    CHECK_FALSE(HasMissingIds(emitted.words));
}

TEST_CASE("Demotes stay where they are when an unreached exit comes with the reached one",
          "[shader][unreached_code]") {
    // Moved after the loop, the demote would only use the condition of the last iteration.
    // do { if (lane != 0) discard; } while (c[0x3][0x10] != 0); exit(); do {} while (P0); exit();
    const bool joins = GENERATE(false, true);
    CAPTURE(joins);
    Program program;
    const u32 loop = program.Add(ReadLaneId);
    program.Add(SetP1IfR0);
    program.Add(WithPredicate(DiscardIfP0, 1));
    program.Add(LoadConstant);
    program.Add(SetP1IfR0);
    program.Target(
        program.AddTo([](u32 from, u32 to) { return WithPredicate(BranchIfP0(from, to), 1); }),
        loop);
    const u32 call = program.AddTo(Call);
    const u32 inner = program.Add(Nop);
    program.Target(program.AddTo(BranchIfP0), inner);
    program.Add(Exit);
    program.Target(call, program.Here());
    program.Add(Exit);

    const Emitted emitted = Emit(program.words, Shader::Stage::Fragment, joins);
    CHECK(emitted.blocks > emitted.reached);
    CAPTURE(emitted.refusal);
    REQUIRE(emitted.refusal.empty());
    CHECK(CountOpcode(emitted.words, spv::Op::OpDemoteToHelperInvocationEXT) == 1);
    CHECK(CountDemotesInLoops(emitted.words) == 1);
    CHECK(ReachesReturn(emitted.words));
    CHECK_FALSE(HasMissingIds(emitted.words));
}

TEST_CASE("Unreached code is left out in six stages", "[shader][unreached_code]") {
    // All but task and mesh
    using enum Shader::Stage;
    const auto stage =
        GENERATE(VertexB, TessellationControl, TessellationEval, Geometry, Fragment, Compute);
    CAPTURE(static_cast<u32>(stage));
    // exit(); do { load } while (P0);
    Program program;
    const u32 call = program.AddTo(Call);
    const u32 loop = program.Add(LoadConstant);
    program.Target(program.AddTo(BranchIfP0), loop);
    program.Add(Exit);
    program.Target(call, program.Here());
    program.Add(Exit);

    const Emitted emitted = Emit(program.words, stage);
    CHECK(emitted.blocks > emitted.reached);
    CAPTURE(emitted.refusal);
    REQUIRE(emitted.refusal.empty());
    CHECK(emitted.info.constant_buffer_descriptors.empty());
    CHECK(CountOpcode(emitted.words, spv::Op::OpAccessChain) == 0);
    CHECK_FALSE(HasMissingIds(emitted.words));
}

TEST_CASE("Vertex B follows a Vertex A with unreached code", "[shader][unreached_code]") {
    // Vertex A: if (P1) exit(); and then one of
    // - load; exit(); which is all reached
    // - while (true) {}
    // or a call to a function that never returns, and
    // - other_load; exit(); whose block is taken out
    // - do { other_load } while (P0); exit();
    // - while (true) { other_load }
    // - an indirect branch over other_load; exit();
    enum class Tail { Reached, Spins, TakenOut, Exits, NeverEnds, Indirect };
    const auto tail = GENERATE(Tail::Reached, Tail::Spins, Tail::TakenOut, Tail::Exits,
                               Tail::NeverEnds, Tail::Indirect);
    const bool can_exit = GENERATE(true, false);
    const bool indirect_function = GENERATE(false, true);
    CAPTURE(static_cast<int>(tail), can_exit, indirect_function);
    Program program;
    if (can_exit) {
        program.Add(LoadConstant);
        program.Add(SetP1IfR0);
        program.Add(WithPredicate(Exit, 1));
    }
    const auto spin = [&program](bool indirect) {
        if (indirect) {
            const u32 start = program.Add(LimitIndex);
            program.Add(ScaleIndex);
            program.Add(LoadTarget);
            program.Target(program.AddTo(IndirectBranch), start);
        } else {
            const u32 branch = program.AddTo(Branch);
            program.Target(branch, branch);
        }
    };
    if (tail == Tail::Reached) {
        program.Add(LoadConstant);
        program.Add(Exit);
    } else if (tail == Tail::Spins) {
        spin(indirect_function);
    } else {
        const u32 call = program.AddTo(Call);
        if (tail == Tail::Indirect) {
            program.Add(LimitIndex);
            program.Add(ScaleIndex);
            program.Add(LoadTarget);
            const u32 branch = program.AddTo(IndirectBranch);
            program.Add(LoadOtherConstant);
            program.Target(branch, program.Here());
        } else {
            const u32 load = program.Add(LoadOtherConstant);
            if (tail != Tail::TakenOut) {
                program.Target(program.AddTo(tail == Tail::Exits ? BranchIfP0 : Branch), load);
            }
        }
        if (tail != Tail::NeverEnds) {
            program.Add(Exit);
        }
        program.Target(call, program.Here());
        spin(indirect_function);
    }

    const std::vector<u32> words = EmitPair(program.words, {Sched, LoadConstant, Exit});
    // An indirect branch that only goes back has no other way out, unlike a loop, whose iterations
    // the backend limits.
    const bool ends = can_exit || tail == Tail::Reached || !indirect_function;
    CHECK(ReachesReturn(words) == ends);
    CHECK(CountOpcode(words, spv::Op::OpReturn) == 1);
    CHECK_FALSE(HasMissingIds(words));
}

TEST_CASE("An exit in a function of Vertex A is refused", "[shader][unreached_code]") {
    // Vertex A: f(); load; exit(); where f is exit();
    CHECK_THROWS_AS(EmitPair({Sched, Call(8, 40), LoadConstant, Exit, Sched, Exit}, {Sched, Exit}),
                    Shader::NotImplementedException);
}
