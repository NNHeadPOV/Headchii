// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A handle program is evaluated for each draw with a stack machine. The build puts a program's
// operands on the stack in order, so an expression nested through its last operand keeps values
// waiting at every level. The evaluator dropped the values its stack had no room for and went on
// with the others, which gave another handle without a word. These check, from the instruction
// encodings to the handle the pipelines read, that the handle is the value worked out separately
// from the same instructions (no shader runs), and that the evaluator gives nothing when a program
// doesn't fit its stack.

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/shader_handle_program.h"

namespace {

using Shader::HandleOp;
using Shader::Stage;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 PT = 0x7ULL << 16;
constexpr u64 RZ = 255;

// The constant buffer 0 word with the address of the storage buffer the handles are read from
constexpr u32 PointerOffset = 0x110;
constexpr u64 CbufAddress = 0x8000;
constexpr u64 TableAddress = 0x10000;

// MOV Rdst, c[0][offset]
constexpr u64 MovCbuf0(u64 dst, u64 offset) {
    return 0x4C98000000000000ULL | (0xFULL << 39) | ((offset / 4) << 20) | PT | dst;
}
// MOV Rdst, RZ
constexpr u64 MovZero(u64 dst) {
    return 0x5C98000000000000ULL | (0xFULL << 39) | (RZ << 20) | PT | dst;
}
// LDG.E Rdst, [R4 + offset]
constexpr u64 Load(u64 dst, u64 offset) {
    return 0xEED4000000000000ULL | (1ULL << 45) | (offset << 20) | PT | (4ULL << 8) | dst;
}
// IADD Rdst, Ra, Rb
constexpr u64 Iadd(u64 dst, u64 a, u64 b) {
    return 0x5C10000000000000ULL | (b << 20) | PT | (a << 8) | dst;
}
// ISETP.NE.AND P0, PT, Ra, RZ, PT
constexpr u64 SetP0IfNotZero(u64 a) {
    return 0x5B60000000000000ULL | (5ULL << 49) | (7ULL << 39) | (RZ << 20) | PT | (a << 8) | 7;
}
// SEL Rdst, Ra, Rb, P0
constexpr u64 SelectP0(u64 dst, u64 a, u64 b) {
    return 0x5CA0000000000000ULL | (b << 20) | PT | (a << 8) | dst;
}
// TEX.B R4, [R2:R3], 2D, with the handle in R0
constexpr u64 SampleR0 = 0xDEB80007A0070204ULL;
// SUST.P.2D.RGBA [R2:R3], R12, R0
constexpr u64 StoreR0 =
    0xEB20000000000000ULL | (3ULL << 33) | (0xFULL << 20) | PT | (2ULL << 8) | 12;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(Stage stage_, const std::vector<u64>& instructions) {
        stage = stage_;
        start_address = 0;
        for (const u64 instruction : instructions) {
            if (code.size() % 4 == 0) {
                code.push_back(Sched);
            }
            code.push_back(instruction);
        }
    }

    u64 ReadInstruction(u32 address) override {
        const std::size_t index = address / sizeof(u64);
        return index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32, u32 offset) override {
        return offset == PointerOffset ? static_cast<u32>(TableAddress) : 0;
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
        return 1;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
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

private:
    std::vector<u64> code;
};

// Constant buffer 0 and the storage buffer. Reads outside both give a value no test expects.
struct GuestMemory {
    std::vector<u32> table;

    template <typename T>
    T Read(u64 address) const {
        if constexpr (sizeof(T) == sizeof(u64)) {
            return address == CbufAddress + PointerOffset ? TableAddress : 0;
        } else {
            const u64 word = (address - TableAddress) / sizeof(u32);
            return address >= TableAddress && word < table.size() ? table[word] : 0xBAD00000U;
        }
    }
};

struct Case {
    std::vector<u64> instructions; ///< Leave the handle in R0
    GuestMemory memory;
    u32 handle{}; ///< What they compute from the memory

    u64 Word(u32 value) {
        memory.table.push_back(value);
        return (memory.table.size() - 1) * sizeof(u32);
    }
};

// R0 = word, then `steps` times R0 = another word + R0
Case SumOntoLast(u32 steps) {
    Case result;
    result.handle = 0x123;
    result.instructions.push_back(Load(0, result.Word(result.handle)));
    for (u32 step = 1; step <= steps; ++step) {
        result.instructions.push_back(Load(10, result.Word(step)));
        result.instructions.push_back(Iadd(0, 10, 0));
        result.handle += step;
    }
    return result;
}

// The same sum with the operands the other way round, which keeps no value waiting
Case SumOntoFirst(u32 steps) {
    Case result{SumOntoLast(steps)};
    for (u64& instruction : result.instructions) {
        if (instruction == Iadd(0, 10, 0)) {
            instruction = Iadd(0, 0, 10);
        }
    }
    return result;
}

// R0 = word, then `steps` times: if a flag is set, R0 = another word. Only the flag of step `set`
// is, or none.
Case Choices(u32 steps, u32 set = ~0U) {
    Case result;
    result.handle = 0x123;
    result.instructions.push_back(Load(0, result.Word(result.handle)));
    for (u32 step = 0; step < steps; ++step) {
        result.instructions.push_back(Load(10, result.Word(step == set ? 1 : 0)));
        result.instructions.push_back(Load(11, result.Word(0x200 + step)));
        result.instructions.push_back(SetP0IfNotZero(10));
        result.instructions.push_back(SelectP0(0, 11, 0));
        if (step == set) {
            result.handle = 0x200 + step;
        }
    }
    return result;
}

struct Computed {
    std::size_t stack_need{};
    std::array<u32, 4> handles{}; ///< By each way the pipelines have of evaluating a program
};

// Translates the instructions and a use of the handle, and evaluates the handle program of the
// descriptor the use took.
Computed Compute(Stage stage, const Case& handle_case, u64 use, bool int64) {
    std::vector<u64> instructions{MovCbuf0(4, PointerOffset), MovCbuf0(5, PointerOffset + 4)};
    instructions.insert(instructions.end(), handle_case.instructions.begin(),
                        handle_case.instructions.end());
    instructions.insert(instructions.end(), {MovZero(2), MovZero(3), use, Exit});
    HandWrittenEnvironment env{stage, instructions};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    Shader::HostTranslateInfo host_info{};
    host_info.min_ssbo_alignment = 16;
    host_info.support_int64 = int64;
    const Shader::IR::Program program{
        Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host_info)};
    const Shader::Info& info{program.info};

    u32 index{~0U};
    if (use == StoreR0) {
        REQUIRE(info.texture_descriptors.empty());
        REQUIRE(info.image_descriptors.size() == 1);
        REQUIRE(info.image_descriptors[0].is_written);
        index = info.image_descriptors[0].handle_program;
    } else {
        REQUIRE(info.image_descriptors.empty());
        REQUIRE(info.texture_descriptors.size() == 1);
        index = info.texture_descriptors[0].handle_program;
    }
    REQUIRE(index < info.handle_programs.size());

    const GuestMemory& memory{handle_case.memory};
    const auto cbuf = [](u32 bank) -> u64 { return bank == 0 ? CbufAddress : 0; };
    const auto read = [&](u64 address) { return memory.Read<u32>(address); };
    const auto base = [&](u32 binding) {
        return VideoCommon::StorageBufferBase(info, binding, memory, cbuf, 16);
    };
    Computed computed{.stack_need = Shader::HandleProgramStackNeed(info.handle_programs[index])};
    computed.handles[0] = VideoCommon::EvaluateTextureHandle(info, index, memory, cbuf, 16);
    computed.handles[1] = VideoCommon::EvaluateTextureHandleCached(info, index, cbuf, read, base);
    VideoCommon::EvaluateTextureHandles(info, index, memory, cbuf, 16, 1,
                                        [&](u32, u32 handle) { computed.handles[2] = handle; });
    VideoCommon::EvaluateTextureHandlesCached(
        info, index, cbuf, read, base, 1, [&](u32, u32 handle) { computed.handles[3] = handle; });
    return computed;
}

void CheckHandle(Stage stage, const Case& handle_case, u64 use, std::size_t stack_need,
                 bool int64 = false) {
    const Computed computed{Compute(stage, handle_case, use, int64)};
    CHECK(computed.stack_need == stack_need);
    for (const u32 handle : computed.handles) {
        CHECK(handle == handle_case.handle);
    }
}

std::optional<u32> Evaluate(const std::vector<u32>& code, u32 element = 0) {
    return Shader::EvaluateHandleProgram(
        code, [](u32, u32) { return 0U; }, [](u32, u32) { return 0U; }, element);
}

// 1 + (1 + (1 + ...)), with every value on the stack before the first addition
std::vector<u32> Ones(std::size_t count) {
    std::vector<u32> code;
    for (std::size_t value = 0; value < count; ++value) {
        code.insert(code.end(), {static_cast<u32>(HandleOp::Immediate), 1U});
    }
    code.insert(code.end(), count - 1, static_cast<u32>(HandleOp::Add));
    return code;
}

} // Anonymous namespace

// 64 entries is what the stack had.
TEST_CASE("A texture handle summed onto its last operand is the shader's",
          "[shader][texture_handle_program_stack]") {
    CheckHandle(Stage::Fragment, SumOntoLast(61), SampleR0, 64);
    CheckHandle(Stage::Fragment, SumOntoLast(62), SampleR0, 65);
    CheckHandle(Stage::Fragment, SumOntoLast(250), SampleR0, 253);
}

TEST_CASE("A texture handle summed onto its first operand is the shader's",
          "[shader][texture_handle_program_stack]") {
    CheckHandle(Stage::Fragment, SumOntoFirst(62), SampleR0, 4);
    CheckHandle(Stage::Fragment, SumOntoFirst(250), SampleR0, 4);
}

TEST_CASE("A texture handle chosen by a chain of conditions is the shader's",
          "[shader][texture_handle_program_stack]") {
    CheckHandle(Stage::Fragment, Choices(30), SampleR0, 63);
    CheckHandle(Stage::Fragment, Choices(31), SampleR0, 65);
    CheckHandle(Stage::Fragment, Choices(31, 7), SampleR0, 65);
    // Below the 4,096 values a build may visit, which a longer chain reaches before 256 levels
    CheckHandle(Stage::Fragment, Choices(200), SampleR0, 403);
    CheckHandle(Stage::Fragment, Choices(200, 100), SampleR0, 403);
}

TEST_CASE("A compute program's texture handle is the shader's",
          "[shader][texture_handle_program_stack]") {
    CheckHandle(Stage::Compute, SumOntoLast(62), SampleR0, 65);
    CheckHandle(Stage::Compute, SumOntoLast(250), SampleR0, 253);
    CheckHandle(Stage::Compute, Choices(31, 7), SampleR0, 65);
}

TEST_CASE("The handle of an image a program writes is the shader's",
          "[shader][texture_handle_program_stack]") {
    for (const Stage stage : {Stage::Fragment, Stage::Compute}) {
        CheckHandle(stage, SumOntoLast(61), StoreR0, 64);
        CheckHandle(stage, SumOntoLast(62), StoreR0, 65);
        CheckHandle(stage, Choices(31, 7), StoreR0, 65);
    }
}

// Most hosts have 64-bit integers, which the addresses of the loads are then computed with.
TEST_CASE("A handle read with 64-bit addresses is the shader's",
          "[shader][texture_handle_program_stack]") {
    for (const Stage stage : {Stage::Fragment, Stage::Compute}) {
        for (const u64 use : {SampleR0, StoreR0}) {
            CheckHandle(stage, SumOntoLast(61), use, 64, true);
            CheckHandle(stage, SumOntoLast(62), use, 65, true);
            CheckHandle(stage, Choices(31, 7), use, 65, true);
        }
    }
}

// The deepest build allowed, 256 levels, through the operand with two values waiting
TEST_CASE("The deepest chain of choices the build allows is evaluated",
          "[shader][texture_handle_program_stack]") {
    namespace IR = Shader::IR;
    HandWrittenEnvironment env{Stage::Compute, {}};
    Shader::ObjectPool<IR::Inst> inst_pool{1024};
    IR::Block block{inst_pool};
    IR::Program program;
    program.stage = Stage::Compute;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    IR::IREmitter ir{block};
    IR::U32 handle{ir.Imm32(0x456)};
    for (u32 level = 0; level < 256; ++level) {
        block.AppendNewInst(IR::Opcode::SelectU32,
                            {IR::Value{false}, IR::Value{level}, IR::Value{handle}});
        handle = IR::U32{IR::Value{&block.back()}};
    }
    IR::TextureInstInfo flags{};
    flags.type.Assign(Shader::TextureType::Color2D);
    static_cast<void>(ir.ImageSampleExplicitLod(
        handle, ir.CompositeConstruct(ir.Imm32(0.0f), ir.Imm32(0.0f)), ir.Imm32(0.0f), {}, flags));
    Shader::Optimization::TexturePass(env, program, Shader::HostTranslateInfo{});
    REQUIRE(program.info.handle_programs.size() == 1);
    const std::vector<u32>& code{program.info.handle_programs[0]};
    CHECK(Shader::HandleProgramStackNeed(code) == 513);
    CHECK(Evaluate(code) == 0x456U);
}

TEST_CASE("A handle program that fills the stack is evaluated, and one over it gives nothing",
          "[shader][texture_handle_program_stack]") {
    constexpr std::size_t Max = Shader::MAX_HANDLE_PROGRAM_STACK;
    for (const std::size_t count : {std::size_t{1}, std::size_t{64}, std::size_t{65}, Max}) {
        CHECK(Shader::HandleProgramStackNeed(Ones(count)) == count);
        CHECK(Evaluate(Ones(count)) == static_cast<u32>(count));
    }
    for (const std::size_t count : {Max + 1, Max + 2, 2 * Max}) {
        CHECK(Shader::HandleProgramStackNeed(Ones(count)) == count);
        CHECK_FALSE(Evaluate(Ones(count)).has_value());
    }
    // An operation short of operands takes zeros and leaves its result.
    for (const std::vector<u32>& code : {std::vector<u32>{static_cast<u32>(HandleOp::Neg)},
                                         std::vector<u32>{static_cast<u32>(HandleOp::Storage), 0},
                                         std::vector<u32>{static_cast<u32>(HandleOp::Add)},
                                         std::vector<u32>{static_cast<u32>(HandleOp::Select)}}) {
        CHECK(Shader::HandleProgramStackNeed(code) == 1);
        CHECK(Evaluate(code) == 0U);
    }
    // Each operation that adds a value
    for (const std::vector<u32>& last : {std::vector<u32>{static_cast<u32>(HandleOp::Cbuf), 0, 0},
                                         std::vector<u32>{static_cast<u32>(HandleOp::Load), 0},
                                         std::vector<u32>{static_cast<u32>(HandleOp::Index)}}) {
        for (const std::size_t count : {Max - 1, Max}) {
            std::vector<u32> code;
            for (std::size_t value = 0; value < count; ++value) {
                code.insert(code.end(), {static_cast<u32>(HandleOp::Immediate), 1U});
            }
            code.insert(code.end(), last.begin(), last.end());
            code.insert(code.end(), count, static_cast<u32>(HandleOp::Add));
            CHECK(Shader::HandleProgramStackNeed(code) == count + 1);
            CHECK(Evaluate(code).has_value() == (count < Max));
        }
    }
}

// Programs up to SHORT_HANDLE_PROGRAM_WORDS run on a stack that is not checked. Index puts a value
// on it for a single word, the most any operation does.
TEST_CASE("A handle program as long as the short stack can't overflow it",
          "[shader][texture_handle_program_stack]") {
    constexpr std::size_t Short = Shader::SHORT_HANDLE_PROGRAM_WORDS;
    constexpr u32 Element = 7;
    for (const std::size_t words : {Short - 1, Short, Short + 1}) {
        // Every word a value: as full as the stack gets, with too many left for a result
        const std::vector<u32> full(words, static_cast<u32>(HandleOp::Index));
        CHECK(Shader::HandleProgramStackNeed(full) == words);
        CHECK_FALSE(Evaluate(full, Element).has_value());
        // The most values a program of this length can add up
        const std::size_t values = (words + 1) / 2;
        std::vector<u32> sum(values, static_cast<u32>(HandleOp::Index));
        sum.insert(sum.end(), values - 1, static_cast<u32>(HandleOp::Add));
        const bool negated = sum.size() < words;
        if (negated) {
            sum.push_back(static_cast<u32>(HandleOp::Neg));
        }
        REQUIRE(sum.size() == words);
        const u32 total = static_cast<u32>(values) * Element;
        CHECK(Shader::HandleProgramStackNeed(sum) == values);
        CHECK(Evaluate(sum, Element) == (negated ? 0U - total : total));
        // Cut before the operand of its last operation, which is then zero
        for (const HandleOp last : {HandleOp::Immediate, HandleOp::Cbuf, HandleOp::Load}) {
            std::vector<u32> cut(words - 1, static_cast<u32>(HandleOp::Index));
            cut.push_back(static_cast<u32>(last));
            CHECK(Shader::HandleProgramStackNeed(cut) == words);
            CHECK_FALSE(Evaluate(cut, Element).has_value());
        }
    }
}
