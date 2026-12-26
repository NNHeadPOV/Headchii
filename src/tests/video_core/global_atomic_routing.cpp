// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/profile.h"

namespace {
using namespace Shader;

class StubEnvironment final : public Environment {
public:
    StubEnvironment() {
        stage = Stage::Compute;
    }
    u64 ReadInstruction(u32) override { return 0; }
    u32 ReadCbufValue(u32, u32) override { return 0; }
    TextureType ReadTextureType(u32) override { return {}; }
    TexturePixelFormat ReadTexturePixelFormat(u32) override { return {}; }
    bool IsTexturePixelFormatInteger(u32) override { return false; }
    u32 ReadViewportTransformState() override { return 0; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return 0; }
    u32 SharedMemorySize() const override { return 0; }
    std::array<u32, 3> WorkgroupSize() const override { return {1, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

// SPIR-V instructions with opcode `opcode`, as their operand words.
std::vector<std::vector<u32>> Instructions(const std::vector<u32>& code, u32 opcode) {
    std::vector<std::vector<u32>> result;
    for (size_t i = 5; i < code.size();) {
        const u32 count = code[i] >> 16;
        REQUIRE(count > 0);
        REQUIRE(i + count <= code.size());
        if ((code[i] & 0xffff) == opcode) {
            result.emplace_back(code.begin() + i + 1, code.begin() + i + count);
        }
        i += count;
    }
    return result;
}

// A compute program whose atomic address comes from global memory, so the storage buffer pass
// tracks the load but not the atomic.
// `tracked_float_add` puts a float add to the tracked storage buffer next to it.
std::vector<u32> EmitUntrackedAtomic(IR::Opcode opcode, bool select, bool native_float_add = false,
                                     bool tracked_float_add = false) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const auto low = ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x110));
    const auto high = ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x114));
    const auto loaded = ir.LoadGlobal64(ir.PackUint2x32(ir.CompositeConstruct(low, high)));
    const IR::U64 address{ir.PackUint2x32(
        ir.CompositeConstruct(ir.CompositeExtract(loaded, 0), ir.CompositeExtract(loaded, 1)))};
    const IR::Value value{opcode == IR::Opcode::GlobalAtomicAddF32 ? IR::Value{ir.Imm32(1.0f)}
                                                                   : IR::Value{ir.Imm32(1)}};
    const IR::Value previous{&*block.PrependNewInst(block.end(), opcode, {address, value})};
    const IR::U32 result{opcode == IR::Opcode::GlobalAtomicAddF32
                             ? IR::U32{ir.BitCast<IR::U32>(IR::F32{previous})}
                             : IR::U32{previous}};
    ir.WriteGlobal32(address, result);

    IR::Program program;
    program.stage = Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    HostTranslateInfo host{};
    host.min_ssbo_alignment = 16;
    StubEnvironment env;
    Optimization::GlobalMemoryToStorageBufferPass(env, program, host);
    REQUIRE(std::ranges::any_of(block.Instructions(), [&](const IR::Inst& inst) {
        return inst.GetOpcode() == opcode;
    }));
    if (tracked_float_add) {
        REQUIRE_FALSE(program.info.storage_buffers_descriptors.empty());
        block.PrependNewInst(block.end(), IR::Opcode::StorageAtomicAddF32,
                             {ir.Imm32(0), ir.Imm32(16), ir.Imm32(1.0f)});
    }
    Optimization::CollectShaderInfoPass(env, program);
    program.info.native_global_bounds = true;
    program.info.constant_buffer_descriptors = {{0, 1}};

    Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.support_int64 = true;
    profile.support_descriptor_aliasing = true;
    profile.unified_descriptor_binding = true;
    profile.min_ssbo_alignment = 16;
    profile.select_global_memory_buffer = select;
    profile.support_float32_atomic_add = native_float_add;
    auto code = Backend::SPIRV::EmitSPIRV(profile, program);
    // To validate the module, the target environment is vulkan1.1.
    const char* const directory = std::getenv("EDEN_ATOMIC_TEST_OUTPUT");
    if (directory != nullptr && opcode == IR::Opcode::GlobalAtomicAddF32) {
        std::filesystem::create_directories(directory);
        const auto name = std::string{"float-add-routed"} + (tracked_float_add ? "-mixed" : "") +
                          (select ? "-select" : "-chain") +
                          (native_float_add ? "-hardware" : "-loop") + "-1.3.spv";
        std::ofstream file{std::filesystem::path{directory} / name, std::ios::binary};
        file.write(reinterpret_cast<const char*>(code.data()),
                   static_cast<std::streamsize>(code.size() * sizeof(u32)));
        REQUIRE(file.good());
    }
    return code;
}

/// What the float add tests look at in a module.
struct FloatAddModule {
    struct Call {
        u32 caller;
        u32 callee;
        u32 result;
    };
    u32 entry{};
    std::vector<Call> calls;
    /// The functions with a compare-exchange in them
    std::vector<u32> loops;
    /// The functions with an OpAtomicFAddEXT in them
    std::vector<u32> adds;
    /// Storage buffer pointer parameters of the functions in `loops`
    std::vector<u32> loop_buffers;

    /// Whether `caller` calls `callee`, directly or through other functions.
    bool Reaches(u32 caller, u32 callee) const {
        std::vector<u32> pending{caller};
        std::vector<u32> seen;
        while (!pending.empty()) {
            const u32 function{pending.back()};
            pending.pop_back();
            if (std::ranges::find(seen, function) != seen.end()) {
                continue;
            }
            seen.push_back(function);
            for (const Call& call : calls) {
                if (call.caller != function) {
                    continue;
                }
                if (call.callee == callee) {
                    return true;
                }
                pending.push_back(call.callee);
            }
        }
        return false;
    }
};

FloatAddModule ParseFloatAdds(const std::vector<u32>& code) {
    FloatAddModule result;
    std::vector<u32> storage_pointers;
    std::vector<std::pair<u32, u32>> parameters;
    u32 function{};
    for (size_t i = 5; i < code.size();) {
        const u32 count = code[i] >> 16;
        REQUIRE(count > 0);
        REQUIRE(i + count <= code.size());
        switch (static_cast<spv::Op>(code[i] & 0xffff)) {
        case spv::Op::OpEntryPoint:
            result.entry = code[i + 2];
            break;
        case spv::Op::OpTypePointer:
            if (code[i + 2] == static_cast<u32>(spv::StorageClass::StorageBuffer)) {
                storage_pointers.push_back(code[i + 1]);
            }
            break;
        case spv::Op::OpFunction:
            function = code[i + 2];
            break;
        case spv::Op::OpFunctionParameter:
            if (std::ranges::find(storage_pointers, code[i + 1]) != storage_pointers.end()) {
                parameters.emplace_back(function, code[i + 2]);
            }
            break;
        case spv::Op::OpFunctionCall:
            result.calls.push_back({function, code[i + 3], code[i + 2]});
            break;
        case spv::Op::OpAtomicCompareExchange:
            result.loops.push_back(function);
            break;
        case spv::Op::OpAtomicFAddEXT:
            result.adds.push_back(function);
            break;
        default:
            break;
        }
        i += count;
    }
    for (const auto& [owner, parameter] : parameters) {
        if (std::ranges::find(result.loops, owner) != result.loops.end()) {
            result.loop_buffers.push_back(parameter);
        }
    }
    return result;
}

/// The ids decorated Aliased.
std::vector<u32> Aliased(const std::vector<u32>& code) {
    std::vector<u32> result;
    for (const auto& words : Instructions(code, static_cast<u32>(spv::Op::OpDecorate))) {
        if (words[1] == static_cast<u32>(spv::Decoration::Aliased)) {
            result.push_back(words[0]);
        }
    }
    return result;
}

bool DeclaresFloatAdd(const std::vector<u32>& code) {
    const auto capabilities = Instructions(code, static_cast<u32>(spv::Op::OpCapability));
    return std::ranges::find(capabilities,
                             std::vector<u32>{static_cast<u32>(
                                 spv::Capability::AtomicFloat32AddEXT)}) != capabilities.end();
}

/// Whether the entry point calls a function that is not the loop but leads to it, and a bitcast
/// takes that call's result: the routed add, whose old value the program goes on with.
bool RoutesToLoop(const std::vector<u32>& code, const FloatAddModule& module, u32 loop) {
    const auto casts = Instructions(code, static_cast<u32>(spv::Op::OpBitcast));
    return std::ranges::any_of(module.calls, [&](const FloatAddModule::Call& call) {
        return call.caller == module.entry && call.callee != loop &&
               module.Reaches(call.callee, loop) &&
               std::ranges::any_of(casts,
                                   [&](const auto& words) { return words[2] == call.result; });
    });
}

// A compute program with two tracked pointers in constant buffer 0 and, through the pointer loaded
// from the first one, untracked accesses of every width, an atomic and a compare-exchange.
std::vector<u32> EmitUntrackedAccesses(bool native, u32 min_ssbo_alignment, bool select) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const auto pointer = [&](u32 offset) {
        return IR::U64{
            ir.PackUint2x32(ir.CompositeConstruct(ir.GetCbuf(ir.Imm32(0), ir.Imm32(offset)),
                                                  ir.GetCbuf(ir.Imm32(0), ir.Imm32(offset + 4))))};
    };
    const auto loaded = ir.LoadGlobal64(pointer(0x110));
    const IR::U32 value{ir.LoadGlobal32(pointer(0x120))};
    const IR::U64 address{ir.PackUint2x32(
        ir.CompositeConstruct(ir.CompositeExtract(loaded, 0), ir.CompositeExtract(loaded, 1)))};
    ir.WriteGlobal32(address, ir.LoadGlobal32(address));
    ir.WriteGlobal64(address, ir.LoadGlobal64(address));
    ir.WriteGlobal128(address, ir.LoadGlobal128(address));
    const IR::U32 sum{
        &*block.PrependNewInst(block.end(), IR::Opcode::GlobalAtomicIAdd32, {address, value})};
    const IR::U32 swapped{&*block.PrependNewInst(
        block.end(), IR::Opcode::GlobalAtomicCompareExchange32, {address, value, sum})};
    ir.WriteGlobal32(address, swapped);

    IR::Program program;
    program.stage = Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    HostTranslateInfo host{};
    host.min_ssbo_alignment = min_ssbo_alignment;
    StubEnvironment env;
    Optimization::GlobalMemoryToStorageBufferPass(env, program, host);
    REQUIRE(std::ranges::any_of(block.Instructions(), [](const IR::Inst& inst) {
        return inst.GetOpcode() == IR::Opcode::LoadGlobal128;
    }));
    Optimization::CollectShaderInfoPass(env, program);
    program.info.native_global_bounds = native;
    program.info.nvn_buffer_base = 0x110;
    program.info.nvn_buffer_used.set(0);
    program.info.nvn_buffer_used.set(1);
    program.info.constant_buffer_descriptors = {{0, 1}};
    REQUIRE(program.info.storage_buffers_descriptors.size() >= 2);

    Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.support_int64 = true;
    profile.support_descriptor_aliasing = true;
    profile.unified_descriptor_binding = true;
    profile.min_ssbo_alignment = min_ssbo_alignment;
    profile.select_global_memory_buffer = select;
    return Backend::SPIRV::EmitSPIRV(profile, program);
}
} // namespace

TEST_CASE("Global memory helpers branch per buffer and return only from their last block",
          "[shader_recompiler][global_memory]") {
    constexpr u32 OpEntryPoint = 15;
    constexpr u32 OpFunction = 54;
    constexpr u32 OpFunctionEnd = 56;
    constexpr u32 OpSwitch = 251;
    constexpr u32 OpReturn = 253;
    constexpr u32 OpReturnValue = 254;
    for (const bool native : {true, false}) {
        for (const u32 alignment : {16U, 4U}) {
            CAPTURE(native, alignment);
            std::vector<u32> code;
            REQUIRE_NOTHROW(code = EmitUntrackedAccesses(native, alignment, false));
            const auto entry_points = Instructions(code, OpEntryPoint);
            REQUIRE(entry_points.size() == 1);
            const u32 main_id = entry_points[0][1];

            size_t helpers{};
            u32 function_id{};
            u32 returns{};
            u32 previous{};
            for (size_t i = 5; i < code.size();) {
                const u32 count = code[i] >> 16;
                const u32 opcode = code[i] & 0xffff;
                REQUIRE(count > 0);
                if (opcode == OpFunction) {
                    function_id = code[i + 2];
                    returns = 0;
                } else if (opcode == OpReturn || opcode == OpReturnValue) {
                    ++returns;
                } else if (opcode == OpFunctionEnd && function_id != main_id) {
                    ++helpers;
                    CAPTURE(function_id);
                    CHECK(returns == 1);
                    CHECK((previous == OpReturn || previous == OpReturnValue));
                }
                previous = opcode;
                i += count;
            }
            CHECK(helpers >= 7);
            CHECK(Instructions(code, OpSwitch).empty());
        }
    }
}

TEST_CASE("Global memory helpers on the NVIDIA path dispatch with OpSwitch without variable pointers",
          "[shader_recompiler][global_memory]") {
    constexpr u32 OpCapability = 17;
    constexpr u32 OpTypePointer = 32;
    constexpr u32 OpEntryPoint = 15;
    constexpr u32 OpFunction = 54;
    constexpr u32 OpFunctionEnd = 56;
    constexpr u32 OpFunctionCall = 57;
    constexpr u32 OpLoad = 61;
    constexpr u32 OpStore = 62;
    constexpr u32 OpSelect = 169;
    constexpr u32 OpAtomicExchange = 229;
    constexpr u32 OpAtomicXor = 242;
    constexpr u32 OpSelectionMerge = 247;
    constexpr u32 OpBranchConditional = 250;
    constexpr u32 OpSwitch = 251;
    constexpr u32 OpReturn = 253;
    constexpr u32 OpReturnValue = 254;
    constexpr u32 VariablePointersStorageBuffer = 4441;
    constexpr u32 VariablePointers = 4442;
    for (const bool native : {true, false}) {
        for (const u32 alignment : {16U, 4U}) {
            CAPTURE(native, alignment);
            std::vector<u32> code;
            REQUIRE_NOTHROW(code = EmitUntrackedAccesses(native, alignment, true));
            const auto has_capability = [&](u32 capability) {
                return std::ranges::any_of(Instructions(code, OpCapability),
                                           [&](const auto& ops) { return ops[0] == capability; });
            };
            CHECK_FALSE(has_capability(VariablePointersStorageBuffer));
            CHECK_FALSE(has_capability(VariablePointers));
            CHECK_FALSE(Instructions(code, OpSwitch).empty());

            std::vector<u32> pointer_types;
            for (const auto& ops : Instructions(code, OpTypePointer)) {
                pointer_types.push_back(ops[0]);
            }
            for (const auto& ops : Instructions(code, OpSelect)) {
                CHECK(std::ranges::find(pointer_types, ops[0]) == pointer_types.end());
            }

            const u32 main_id = Instructions(code, OpEntryPoint)[0][1];
            size_t loads{};
            size_t writes{};
            u32 function_id{};
            u32 branches{};
            u32 switches{};
            u32 merges{};
            u32 returns{};
            u32 search_id{};
            bool accesses_before_switch{};
            bool writes_memory{};
            for (size_t i = 5; i < code.size();) {
                const u32 count = code[i] >> 16;
                const u32 opcode = code[i] & 0xffff;
                REQUIRE(count > 0);
                if (opcode == OpFunction) {
                    function_id = code[i + 2];
                    branches = switches = merges = returns = 0;
                    accesses_before_switch = writes_memory = false;
                } else if (opcode == OpBranchConditional) {
                    ++branches;
                } else if (opcode == OpSwitch) {
                    ++switches;
                } else if (opcode == OpSelectionMerge) {
                    ++merges;
                } else if (opcode == OpReturn || opcode == OpReturnValue) {
                    ++returns;
                } else if (opcode == OpStore ||
                           (opcode == OpFunctionCall && code[i + 3] != search_id) ||
                           (opcode >= OpAtomicExchange && opcode <= OpAtomicXor)) {
                    writes_memory = true;
                    accesses_before_switch |= switches == 0;
                } else if (opcode == OpLoad && switches == 0 && search_id != 0) {
                    accesses_before_switch = true;
                } else if (opcode == OpFunctionEnd && function_id != main_id && switches == 0 &&
                           !writes_memory && search_id == 0) {
                    // The buffer search the helpers call: no access, so no switch.
                    search_id = function_id;
                } else if (opcode == OpFunctionEnd && function_id != main_id) {
                    CAPTURE(function_id);
                    CHECK(returns == 1);
                    CHECK(switches == 1);
                    CHECK(merges == 1);
                    CHECK(branches == 0);
                    CHECK_FALSE(accesses_before_switch);
                    if (writes_memory) {
                        ++writes;
                    } else {
                        ++loads;
                    }
                }
                i += count;
            }
            CHECK(loads == 3);
            CHECK(writes >= 5);
        }
    }
}

TEST_CASE("Untracked 32-bit global atomics route to their storage buffer",
          "[shader_recompiler][global_memory]") {
    constexpr u32 OpFunctionCall = 57;
    constexpr u32 OpAtomicCompareExchange = 230;
    // OpAtomicExchange 229, IAdd 234, SMin 236, UMin 237, SMax 238, UMax 239, And 240, Or 241,
    // Xor 242. INC, DEC and F32 add go through the storage buffer CAS loops.
    const std::array<std::pair<IR::Opcode, u32>, 12> cases{{
        {IR::Opcode::GlobalAtomicIAdd32, 234},
        {IR::Opcode::GlobalAtomicSMin32, 236},
        {IR::Opcode::GlobalAtomicUMin32, 237},
        {IR::Opcode::GlobalAtomicSMax32, 238},
        {IR::Opcode::GlobalAtomicUMax32, 239},
        {IR::Opcode::GlobalAtomicAnd32, 240},
        {IR::Opcode::GlobalAtomicOr32, 241},
        {IR::Opcode::GlobalAtomicXor32, 242},
        {IR::Opcode::GlobalAtomicExchange32, 229},
        {IR::Opcode::GlobalAtomicInc32, OpAtomicCompareExchange},
        {IR::Opcode::GlobalAtomicDec32, OpAtomicCompareExchange},
        {IR::Opcode::GlobalAtomicAddF32, OpAtomicCompareExchange},
    }};
    for (const bool select : {false, true}) {
        for (const auto& [opcode, atomic] : cases) {
            CAPTURE(select, static_cast<u32>(opcode));
            std::vector<u32> code;
            REQUIRE_NOTHROW(code = EmitUntrackedAtomic(opcode, select));
            CHECK_FALSE(Instructions(code, atomic).empty());
            CHECK_FALSE(Instructions(code, OpFunctionCall).empty());
        }
    }
}

TEST_CASE("Untracked float atomic adds keep the compare-exchange loop on devices with the add",
          "[shader_recompiler][global_memory][atomic_float_add]") {
    for (const bool select : {false, true}) {
        CAPTURE(select);
        std::vector<u32> code;
        REQUIRE_NOTHROW(code =
                            EmitUntrackedAtomic(IR::Opcode::GlobalAtomicAddF32, select, true));
        // No add to a tracked buffer: the program is the one a device without the instruction
        // gets, with nothing declared for it.
        CHECK(code == EmitUntrackedAtomic(IR::Opcode::GlobalAtomicAddF32, select, false));
        CHECK_FALSE(DeclaresFloatAdd(code));
        CHECK(Instructions(code, static_cast<u32>(spv::Op::OpAtomicFMaxEXT)).empty());
        CHECK(Aliased(code).empty());
        const FloatAddModule module{ParseFloatAdds(code)};
        CHECK(module.adds.empty());
        // The entry point reaches the one loop through the routing function.
        REQUIRE(module.loops.size() == 1);
        CHECK(RoutesToLoop(code, module, module.loops[0]));
    }
}

TEST_CASE("A tracked float atomic add uses the instruction next to an untracked one's loop",
          "[shader_recompiler][global_memory][atomic_float_add]") {
    for (const bool select : {false, true}) {
        CAPTURE(select);
        std::vector<u32> code;
        REQUIRE_NOTHROW(
            code = EmitUntrackedAtomic(IR::Opcode::GlobalAtomicAddF32, select, true, true));
        CHECK(DeclaresFloatAdd(code));
        CHECK(Instructions(code, static_cast<u32>(spv::Op::OpAtomicFMaxEXT)).empty());
        const FloatAddModule module{ParseFloatAdds(code)};
        // The tracked add is the instruction, in the entry point itself.
        REQUIRE(module.adds.size() == 1);
        CHECK(module.adds[0] == module.entry);
        // The untracked one still reaches the loop through its routing function, and nothing
        // else calls the loop.
        REQUIRE(module.loops.size() == 1);
        const u32 loop{module.loops[0]};
        CHECK(RoutesToLoop(code, module, loop));
        CHECK(std::ranges::none_of(module.calls, [&](const FloatAddModule::Call& call) {
            return call.caller == module.entry && call.callee == loop;
        }));
        // The instruction writes through a float view, so every view of a storage buffer and the
        // loop's buffer parameter say they may overlap.
        const auto aliased = Aliased(code);
        size_t views{};
        for (const auto& words : Instructions(code, static_cast<u32>(spv::Op::OpVariable))) {
            if (words[2] == static_cast<u32>(spv::StorageClass::StorageBuffer)) {
                ++views;
                CHECK(std::ranges::find(aliased, words[1]) != aliased.end());
            }
        }
        CHECK(views >= 2);
        REQUIRE(module.loop_buffers.size() == 1);
        CHECK(std::ranges::find(aliased, module.loop_buffers[0]) != aliased.end());

        // Without the instruction both adds call the loop, the tracked one directly.
        REQUIRE_NOTHROW(
            code = EmitUntrackedAtomic(IR::Opcode::GlobalAtomicAddF32, select, false, true));
        CHECK_FALSE(DeclaresFloatAdd(code));
        CHECK(Aliased(code).empty());
        const FloatAddModule fallback{ParseFloatAdds(code)};
        CHECK(fallback.adds.empty());
        REQUIRE(fallback.loops.size() == 1);
        CHECK(RoutesToLoop(code, fallback, fallback.loops[0]));
        CHECK(std::ranges::any_of(fallback.calls, [&](const FloatAddModule::Call& call) {
            return call.caller == fallback.entry && call.callee == fallback.loops[0];
        }));
    }
}
