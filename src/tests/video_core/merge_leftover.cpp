// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <deque>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {
namespace IR = Shader::IR;
using NodeType = IR::AbstractSyntaxNode::Type;

// Compute shader 7c4af840205ee35e of Kirby Air Riders, cut down to the reads of one register:
//   R1 = leftover; R0 = [28]; P0 = [32] != -1; [store to 28;] @!P0 R1 = [28]; @P0 R1 = R0;
struct Reload {
    Shader::ObjectPool<IR::Inst> pool{64};
    std::deque<IR::Block> blocks;
    IR::Program program;
    IR::Value leftover;
    IR::Value first_read;
    IR::Inst* second_read{};
    IR::Inst* inner{};
    IR::Inst* outer{};
    IR::Inst* swapped{};

    IR::Block& Block() {
        IR::Block& block{blocks.emplace_back(pool)};
        block.SetOrder(static_cast<u32>(blocks.size() - 1));
        return block;
    }

    static IR::Inst* Merge(IR::Block& block, IR::Block* skip, const IR::Value& skip_value,
                           IR::Block* body, const IR::Value& body_value) {
        block.AppendNewInst(IR::Opcode::Phi, {});
        IR::Inst* const phi{&block.back()};
        phi->SetFlags(IR::Type::U32);
        phi->AddPhiOperand(skip, skip_value);
        phi->AddPhiOperand(body, body_value);
        return phi;
    }

    explicit Reload(bool same_side = false) {
        IR::Block& entry{Block()};
        IR::Block& reload{Block()};
        IR::Block& inner_merge{Block()};
        IR::Block& move{Block()};
        IR::Block& outer_merge{Block()};
        entry.AddBranch(&reload);
        entry.AddBranch(&inner_merge);
        reload.AddBranch(&inner_merge);
        inner_merge.AddBranch(&move);
        inner_merge.AddBranch(&outer_merge);
        move.AddBranch(&outer_merge);

        IR::IREmitter ir{entry};
        const IR::U32 old{ir.IAdd(ir.LocalInvocationIdX(), ir.Imm32(7))};
        const IR::U32 next{ir.LoadShared(32, false, ir.Imm32(28))};
        const IR::U32 prev{ir.LoadShared(32, false, ir.Imm32(32))};
        const IR::U1 cond{ir.INotEqual(prev, ir.Imm32(0xffffffff))};
        const IR::U1 inner_cond{ir.ConditionRef(same_side ? cond : IR::U1{ir.LogicalNot(cond)})};

        IR::IREmitter in_reload{reload};
        const IR::U32 again{in_reload.LoadShared(32, false, in_reload.Imm32(28))};

        leftover = old;
        first_read = next;
        second_read = again.InstRecursive();
        inner = Merge(inner_merge, &entry, old, &reload, again);
        IR::IREmitter in_merge{inner_merge};
        const IR::U1 outer_cond{in_merge.ConditionRef(cond)};
        outer = Merge(outer_merge, &inner_merge, IR::Value{inner}, &move, next);
        swapped = Merge(outer_merge, &inner_merge, next, &move, IR::Value{inner});

        for (IR::Block& block : blocks) {
            program.blocks.push_back(&block);
        }
        program.post_order_blocks.assign(program.blocks.rbegin(), program.blocks.rend());
        program.stage = Shader::Stage::Compute;
        program.syntax_list = {
            {.data{.block = &entry}, .type = NodeType::Block},
            {.data{.if_node{inner_cond, &reload, &inner_merge}}, .type = NodeType::If},
            {.data{.block = &reload}, .type = NodeType::Block},
            {.data{.end_if{&inner_merge}}, .type = NodeType::EndIf},
            {.data{.block = &inner_merge}, .type = NodeType::Block},
            {.data{.if_node{outer_cond, &move, &outer_merge}}, .type = NodeType::If},
            {.data{.block = &move}, .type = NodeType::Block},
            {.data{.end_if{&outer_merge}}, .type = NodeType::EndIf},
            {.data{.block = &outer_merge}, .type = NodeType::Block},
            {.type = NodeType::Return},
        };
    }
};
} // Anonymous namespace

TEST_CASE("Merge leftovers: the value a condition rules out is gone", "[video_core]") {
    Reload test;
    Shader::Optimization::MergeLeftoverPass(test.program);
    // Skipped, so the reload ran: a copy of the inner merge with zero for the leftover
    const IR::Inst* const copy{test.outer->Arg(0).InstRecursive()};
    REQUIRE(copy != test.inner);
    REQUIRE(copy->GetOpcode() == IR::Opcode::Phi);
    REQUIRE(copy->Arg(0) == IR::Value{u32{0}});
    REQUIRE(copy->Arg(1) == IR::Value{test.second_read});
    // Taken, so the reload was skipped: the leftover itself is meant
    REQUIRE(test.swapped->Arg(1) == test.leftover);
    // Other users of the inner merge still see it as it was
    REQUIRE(test.inner->Arg(0) == test.leftover);
}

TEST_CASE("Merge leftovers: of the constants only zero stays", "[video_core]") {
    for (const u32 constant : {7U, 0U}) {
        Reload test;
        test.inner->SetArg(0, IR::Value{constant});
        Shader::Optimization::MergeLeftoverPass(test.program);
        const IR::Inst* const read{test.outer->Arg(0).InstRecursive()};
        REQUIRE((read == test.inner) == (constant == 0));
        REQUIRE(read->Arg(0) == IR::Value{u32{0}});
        REQUIRE(read->Arg(1) == IR::Value{test.second_read});
        // Taken, so the reload was skipped: the constant itself is meant
        REQUIRE(test.swapped->Arg(1) == IR::Value{constant});
        REQUIRE(test.inner->Arg(0) == IR::Value{constant});
    }
}

TEST_CASE("Merge leftovers: two ifs over the same side", "[video_core]") {
    Reload test{true};
    Shader::Optimization::MergeLeftoverPass(test.program);
    REQUIRE(test.outer->Arg(0) == test.leftover);
    const IR::Inst* const copy{test.swapped->Arg(1).InstRecursive()};
    REQUIRE(copy != test.inner);
    REQUIRE(copy->Arg(0) == IR::Value{u32{0}});
    REQUIRE(copy->Arg(1) == IR::Value{test.second_read});
}

TEST_CASE("Merge leftovers: a way in from outside the if is left alone", "[video_core]") {
    // As the combined demotes leave it: the if ends at a block that an earlier block leads to
    Reload test;
    IR::Inst* const odd{Reload::Merge(test.blocks[4], &test.blocks[2], IR::Value{test.inner},
                                      &test.blocks[0], test.first_read)};
    Shader::Optimization::MergeLeftoverPass(test.program);
    REQUIRE(odd->Arg(0) == IR::Value{test.inner});
    REQUIRE(odd->Arg(1) == test.first_read);
}
