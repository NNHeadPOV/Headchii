// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/vulkan_common/float_atomic_add_policy.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {
using namespace Shader;

constexpr std::string_view FLOAT_ADD_EXTENSION{"SPV_EXT_shader_atomic_float_add"};
constexpr std::string_view FLOAT_MIN_MAX_EXTENSION{"SPV_EXT_shader_atomic_float_min_max"};

struct Instruction {
    spv::Op opcode;
    /// The words after the first one
    std::vector<u32> words;
    /// Result id of the function it is in, zero outside of functions
    u32 function;
};

std::vector<Instruction> Parse(const std::vector<u32>& code) {
    std::vector<Instruction> result;
    u32 function{};
    for (size_t offset = 5; offset < code.size();) {
        const size_t size = code[offset] >> 16;
        REQUIRE(size != 0);
        REQUIRE(offset + size <= code.size());
        const auto opcode = static_cast<spv::Op>(code[offset] & 0xffffU);
        if (opcode == spv::Op::OpFunction) {
            REQUIRE(size == 5);
            function = code[offset + 2];
        }
        result.push_back({opcode,
                          {code.begin() + static_cast<std::ptrdiff_t>(offset + 1),
                           code.begin() + static_cast<std::ptrdiff_t>(offset + size)},
                          function});
        if (opcode == spv::Op::OpFunctionEnd) {
            function = 0;
        }
        offset += size;
    }
    return result;
}

std::vector<Instruction> Of(const std::vector<Instruction>& module, spv::Op opcode) {
    std::vector<Instruction> result;
    std::ranges::copy_if(module, std::back_inserter(result),
                         [=](const Instruction& inst) { return inst.opcode == opcode; });
    return result;
}

/// The instruction that defines `id`, for the kinds that carry a result type first.
const Instruction& Definition(const std::vector<Instruction>& module, u32 id) {
    const auto it = std::ranges::find_if(module, [=](const Instruction& inst) {
        switch (inst.opcode) {
        case spv::Op::OpConstant:
        case spv::Op::OpVariable:
        case spv::Op::OpAccessChain:
        case spv::Op::OpFunctionCall:
        case spv::Op::OpFunctionParameter:
        case spv::Op::OpBitcast:
        case spv::Op::OpShiftRightLogical:
        case spv::Op::OpAtomicIAdd:
        case spv::Op::OpAtomicFAddEXT:
            return inst.words.size() >= 2 && inst.words[1] == id;
        default:
            return false;
        }
    });
    REQUIRE(it != module.end());
    return *it;
}

u32 Constant(const std::vector<Instruction>& module, u32 id) {
    const Instruction& constant{Definition(module, id)};
    REQUIRE(constant.opcode == spv::Op::OpConstant);
    REQUIRE(constant.words.size() == 3);
    return constant.words[2];
}

bool HasDecoration(const std::vector<Instruction>& module, u32 id, spv::Decoration decoration) {
    return std::ranges::any_of(module, [=](const Instruction& inst) {
        return inst.opcode == spv::Op::OpDecorate && inst.words[0] == id &&
               inst.words[1] == static_cast<u32>(decoration);
    });
}

size_t CountDecoration(const std::vector<Instruction>& module, spv::Decoration decoration) {
    return static_cast<size_t>(std::ranges::count_if(module, [=](const Instruction& inst) {
        return inst.opcode == spv::Op::OpDecorate && inst.words[1] == static_cast<u32>(decoration);
    }));
}

u32 DecorationValue(const std::vector<Instruction>& module, u32 id, spv::Decoration decoration) {
    const auto it = std::ranges::find_if(module, [=](const Instruction& inst) {
        return inst.opcode == spv::Op::OpDecorate && inst.words[0] == id &&
               inst.words[1] == static_cast<u32>(decoration);
    });
    REQUIRE(it != module.end());
    REQUIRE(it->words.size() == 3);
    return it->words[2];
}

bool HasCapability(const std::vector<Instruction>& module, spv::Capability capability) {
    return std::ranges::any_of(module, [=](const Instruction& inst) {
        return inst.opcode == spv::Op::OpCapability &&
               inst.words[0] == static_cast<u32>(capability);
    });
}

size_t CountExtension(const std::vector<Instruction>& module, std::string_view name) {
    return static_cast<size_t>(std::ranges::count_if(module, [=](const Instruction& inst) {
        if (inst.opcode != spv::Op::OpExtension) {
            return false;
        }
        std::string text;
        for (const u32 word : inst.words) {
            for (u32 shift = 0; shift < 32; shift += 8) {
                const char character{static_cast<char>((word >> shift) & 0xffU)};
                if (character == '\0') {
                    return text == name;
                }
                text.push_back(character);
            }
        }
        return false;
    }));
}

u32 EntryPoint(const std::vector<Instruction>& module);

struct Access {
    /// The storage buffer variable the pointer leads to
    u32 view;
    /// The id of the access chain's word index
    u32 word;
};

Access AccessOf(const std::vector<Instruction>& module, u32 pointer) {
    const Instruction& chain{Definition(module, pointer)};
    REQUIRE(chain.opcode == spv::Op::OpAccessChain);
    REQUIRE(chain.words.size() == 5);
    const Instruction& variable{Definition(module, chain.words[2])};
    REQUIRE(variable.opcode == spv::Op::OpVariable);
    REQUIRE(variable.words[2] == static_cast<u32>(spv::StorageClass::StorageBuffer));
    return {chain.words[2], chain.words[4]};
}

/// The stores of the entry point that go straight to a storage buffer.
std::vector<Instruction> StorageStores(const std::vector<Instruction>& module) {
    std::vector<Instruction> result;
    for (const Instruction& store : Of(module, spv::Op::OpStore)) {
        const bool is_chain{std::ranges::any_of(module, [&](const Instruction& inst) {
            return inst.opcode == spv::Op::OpAccessChain && inst.words[1] == store.words[0];
        })};
        if (store.function == EntryPoint(module) && is_chain) {
            result.push_back(store);
        }
    }
    return result;
}

/// Whether `variable` is a storage buffer block of 32-bit floats.
bool IsFloatView(const std::vector<Instruction>& module, u32 variable) {
    const auto type = [&](spv::Op opcode, u32 id) -> const Instruction& {
        const auto it = std::ranges::find_if(module, [=](const Instruction& inst) {
            return inst.opcode == opcode && inst.words[0] == id;
        });
        REQUIRE(it != module.end());
        return *it;
    };
    const Instruction& pointer{type(spv::Op::OpTypePointer, Definition(module, variable).words[0])};
    REQUIRE(pointer.words[1] == static_cast<u32>(spv::StorageClass::StorageBuffer));
    const Instruction& block{type(spv::Op::OpTypeStruct, pointer.words[2])};
    REQUIRE(block.words.size() == 2);
    const Instruction& array{type(spv::Op::OpTypeRuntimeArray, block.words[1])};
    const auto floats = Of(module, spv::Op::OpTypeFloat);
    return std::ranges::any_of(floats, [&](const Instruction& inst) {
        return inst.words[0] == array.words[1] && inst.words[1] == 32;
    });
}

u32 EntryPoint(const std::vector<Instruction>& module) {
    const auto entries = Of(module, spv::Op::OpEntryPoint);
    REQUIRE(entries.size() == 1);
    return entries[0].words[1];
}

/// Whether the body of `caller` calls `callee`, directly or through other functions.
bool Reaches(const std::vector<Instruction>& module, u32 caller, u32 callee) {
    std::vector<u32> pending{caller};
    std::vector<u32> seen;
    while (!pending.empty()) {
        const u32 function{pending.back()};
        pending.pop_back();
        if (std::ranges::find(seen, function) != seen.end()) {
            continue;
        }
        seen.push_back(function);
        for (const Instruction& inst : module) {
            if (inst.opcode != spv::Op::OpFunctionCall || inst.function != function) {
                continue;
            }
            if (inst.words[2] == callee) {
                return true;
            }
            pending.push_back(inst.words[2]);
        }
    }
    return false;
}

void CheckNoFloatAddDeclarations(const std::vector<Instruction>& module) {
    CHECK_FALSE(HasCapability(module, spv::Capability::AtomicFloat32AddEXT));
    CHECK_FALSE(HasCapability(module, spv::Capability::AtomicFloat32MinMaxEXT));
    CHECK(CountExtension(module, FLOAT_ADD_EXTENSION) == 0);
    CHECK(CountExtension(module, FLOAT_MIN_MAX_EXTENSION) == 0);
    CHECK(Of(module, spv::Op::OpAtomicFAddEXT).empty());
    CHECK(Of(module, spv::Op::OpAtomicFMaxEXT).empty());
    // A program that keeps the loop is emitted as before: nothing in it is marked as overlapping.
    CHECK(CountDecoration(module, spv::Decoration::Aliased) == 0);
}

void CheckFloatAddDeclarations(const std::vector<Instruction>& module, size_t adds) {
    CHECK(HasCapability(module, spv::Capability::AtomicFloat32AddEXT));
    CHECK_FALSE(HasCapability(module, spv::Capability::AtomicFloat32MinMaxEXT));
    CHECK(CountExtension(module, FLOAT_ADD_EXTENSION) == 1);
    CHECK(CountExtension(module, FLOAT_MIN_MAX_EXTENSION) == 0);
    // Every placeholder became the add. The callers go on to look at each of them.
    REQUIRE(Of(module, spv::Op::OpAtomicFAddEXT).size() == adds);
    CHECK(Of(module, spv::Op::OpAtomicFMaxEXT).empty());
    // Every view of a storage buffer says it overlaps the others, and none denies it.
    for (const Instruction& variable : Of(module, spv::Op::OpVariable)) {
        if (variable.words[2] == static_cast<u32>(spv::StorageClass::StorageBuffer)) {
            CHECK(HasDecoration(module, variable.words[1], spv::Decoration::Aliased));
        }
    }
    CHECK(CountDecoration(module, spv::Decoration::Restrict) == 0);
}

enum class Shape {
    /// Adds 1.0f to the word at byte 16 of buffer 0 and writes the word's old value to byte 32.
    OldValue,
    /// One invocation adds 1.0f to the word at byte 16 of buffer 0, then reads the same word's
    /// bits with an integer atomic and writes them to byte 32.
    SameWord,
    /// Buffer 1: an add at a byte offset read from the buffer whose old value is written back,
    /// an add nobody reads, and a packed two-half add, which has no instruction.
    Neighbors,
    /// Only the packed two-half add.
    PackedOnly,
    /// The program's info says it adds floats, but no add is left in it.
    NoAdd,
};

std::string_view NameOf(Shape shape) {
    switch (shape) {
    case Shape::OldValue:
        return "old-value";
    case Shape::SameWord:
        return "same-word";
    case Shape::Neighbors:
        return "neighbors";
    case Shape::PackedOnly:
        return "packed-only";
    case Shape::NoAdd:
        return "no-add";
    }
    return "";
}

std::vector<Instruction> EmitStorageFloatAdd(Shape shape, bool hardware, bool aliasing,
                                             u32 spirv_version = 0x00010500) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const auto append = [&](IR::Opcode opcode, std::initializer_list<IR::Value> args) {
        return IR::Value{&*block.PrependNewInst(block.end(), opcode, args)};
    };
    IR::Program program;
    auto& info = program.info;
    switch (shape) {
    case Shape::OldValue: {
        const IR::F32 previous{
            append(IR::Opcode::StorageAtomicAddF32, {ir.Imm32(0), ir.Imm32(16), ir.Imm32(1.0f)})};
        append(IR::Opcode::WriteStorage32,
               {ir.Imm32(0), ir.Imm32(32), ir.BitCast<IR::U32>(previous)});
        break;
    }
    case Shape::SameWord: {
        append(IR::Opcode::StorageAtomicAddF32, {ir.Imm32(0), ir.Imm32(16), ir.Imm32(1.0f)});
        const IR::Value bits{
            append(IR::Opcode::StorageAtomicIAdd32, {ir.Imm32(0), ir.Imm32(16), ir.Imm32(0)})};
        append(IR::Opcode::WriteStorage32, {ir.Imm32(0), ir.Imm32(32), bits});
        break;
    }
    case Shape::Neighbors: {
        const IR::Value offset{append(IR::Opcode::LoadStorage32, {ir.Imm32(1), ir.Imm32(0)})};
        const IR::F32 previous{
            append(IR::Opcode::StorageAtomicAddF32, {ir.Imm32(1), offset, ir.Imm32(1.0f)})};
        append(IR::Opcode::WriteStorage32,
               {ir.Imm32(1), ir.Imm32(32), ir.BitCast<IR::U32>(previous)});
        append(IR::Opcode::StorageAtomicAddF32, {ir.Imm32(1), ir.Imm32(20), ir.Imm32(2.0f)});
        append(IR::Opcode::StorageAtomicAddF32x2,
               {ir.Imm32(1), ir.Imm32(24), ir.CompositeConstruct(ir.Imm32(1.0f), ir.Imm32(2.0f))});
        info.uses_atomic_f32x2_add = true;
        break;
    }
    case Shape::PackedOnly:
        append(IR::Opcode::StorageAtomicAddF32x2,
               {ir.Imm32(0), ir.Imm32(24), ir.CompositeConstruct(ir.Imm32(1.0f), ir.Imm32(2.0f))});
        info.uses_atomic_f32x2_add = true;
        break;
    case Shape::NoAdd:
        break;
    }
    program.stage = Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    info.storage_buffers_descriptors = {{0, 0, 1, true}, {0, 16, 1, true}};
    info.used_storage_buffer_types = IR::Type::U32;
    info.uses_atomic_f32_add = shape != Shape::PackedOnly;
    Profile profile;
    profile.supported_spirv = spirv_version;
    profile.support_descriptor_aliasing = aliasing;
    profile.support_float32_atomic_add = hardware;
    const std::vector<u32> code{Backend::SPIRV::EmitSPIRV(profile, program)};
    // To validate the modules, the target environments are vulkan1.1 (1.3), vulkan1.1spv1.4
    // (1.4), vulkan1.2 (1.5) and vulkan1.3 (1.6).
    if (const char* directory = std::getenv("EDEN_ATOMIC_TEST_OUTPUT")) {
        std::filesystem::create_directories(directory);
        const auto name = std::string{"float-add-"} + std::string{NameOf(shape)} +
                          (hardware ? "-hardware" : "-loop") + (aliasing ? "" : "-no-aliasing") +
                          "-1." + std::to_string((spirv_version >> 8) & 0xffU) + ".spv";
        std::ofstream file{std::filesystem::path{directory} / name, std::ios::binary};
        file.write(reinterpret_cast<const char*>(code.data()),
                   static_cast<std::streamsize>(code.size() * sizeof(u32)));
        REQUIRE(file.good());
    }
    return Parse(code);
}

/// The store whose value is a bitcast of `result`.
bool BitsAreStored(const std::vector<Instruction>& module, u32 result) {
    return std::ranges::any_of(Of(module, spv::Op::OpStore), [&](const Instruction& store) {
        return std::ranges::any_of(Of(module, spv::Op::OpBitcast), [&](const Instruction& cast) {
            return cast.words[1] == store.words[1] && cast.words[2] == result;
        });
    });
}

constexpr u32 GroupSize = 64;
constexpr u32 Groups = 16384;
constexpr u32 AddCount = GroupSize * Groups;
constexpr u32 ArrayBytes = AddCount * sizeof(u32);

// One independent word per invocation. Keep the old value live too, in the second half of
// the same binding. This exercises the tracked add and the aliasing integer store together.
Vulkan::vk::Pipeline ReplayPipeline(const Vulkan::Device& device, VkPipelineLayout layout,
                                    bool native) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const IR::U32 base = ir.IMul(ir.WorkgroupIdX(), ir.Imm32(GroupSize));
    const IR::U32 index = ir.IAdd(base, ir.LocalInvocationIdX());
    const IR::U32 offset = ir.IMul(index, ir.Imm32(4));
    const IR::U32 output = ir.IAdd(offset, ir.Imm32(ArrayBytes));
    const IR::F32 previous{&*block.PrependNewInst(block.end(), IR::Opcode::StorageAtomicAddF32,
                                                 {ir.Imm32(0), offset, ir.Imm32(0.5f)})};
    block.PrependNewInst(block.end(), IR::Opcode::WriteStorage32,
                         {ir.Imm32(0), output, ir.BitCast<IR::U32>(previous)});
    IR::Program program;
    program.stage = Stage::Compute;
    program.workgroup_size = {GroupSize, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    program.info.storage_buffers_descriptors = {{0, 0, 1, true}};
    program.info.used_storage_buffer_types = IR::Type::U32;
    program.info.uses_atomic_f32_add = true;
    program.info.uses_workgroup_id = true;
    program.info.uses_local_invocation_id = true;
    Profile profile{};
    profile.supported_spirv = device.SupportedSpirvVersion();
    profile.unified_descriptor_binding = true;
    profile.support_descriptor_aliasing = device.IsDescriptorAliasingSupported();
    profile.support_float32_atomic_add = native;
    const auto code = Backend::SPIRV::EmitSPIRV(profile, program);
    const auto module = Parse(code);
    REQUIRE(Of(module, spv::Op::OpAtomicFAddEXT).size() == (native ? 1U : 0U));
    REQUIRE(Of(module, spv::Op::OpAtomicCompareExchange).size() == (native ? 0U : 1U));
    const auto& logical = device.GetLogical();
    const auto shader = logical.CreateShaderModule(VkShaderModuleCreateInfo{
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .codeSize = code.size() * sizeof(u32),
        .pCode = code.data(),
    });
    return logical.CreateComputePipeline(VkComputePipelineCreateInfo{
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .stage{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = *shader,
            .pName = "main",
            .pSpecializationInfo = nullptr,
        },
        .layout = layout,
        .basePipelineHandle = VK_NULL_HANDLE,
        .basePipelineIndex = 0,
    });
}
} // Anonymous namespace

TEST_CASE("Time and check a tracked float addition on NVIDIA",
          "[.][video_core][vulkan][atomic_float_add][atomic_float_replay]") {
    VideoCore::Tests::VulkanTestDevice test;
    const auto& device = *test.device;
    if (device.GetDriverID() != VK_DRIVER_ID_NVIDIA_PROPRIETARY ||
        !device.IsFloat32AtomicAddSupported()) {
        SKIP("Requires the NVIDIA driver with native storage float32 addition enabled");
    }
    const auto families = device.GetPhysical().GetQueueFamilyProperties();
    const auto& family = families.at(device.GetGraphicsFamily());
    if (family.timestampValidBits == 0 || !(family.queueFlags & VK_QUEUE_COMPUTE_BIT)) {
        SKIP("Requires compute and timestamps on the graphics queue");
    }
    const double period_ns = device.GetPhysical().GetProperties().limits.timestampPeriod;
    const u64 mask = ~u64{0} >> (64 - family.timestampValidBits);
    const auto& logical = device.GetLogical();
    Vulkan::MemoryAllocator allocator{device};
    const auto make_buffer = [&](VkBufferUsageFlags usage, Vulkan::MemoryUsage memory) {
        return allocator.CreateBuffer(VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = 2 * ArrayBytes,
            .usage = usage,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        }, memory);
    };
    const auto storage = make_buffer(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                         VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                         VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                     Vulkan::MemoryUsage::DeviceLocal);
    const auto download =
        make_buffer(VK_BUFFER_USAGE_TRANSFER_DST_BIT, Vulkan::MemoryUsage::Download);
    REQUIRE(storage);
    REQUIRE(download.Mapped().size() >= 2 * ArrayBytes);
    constexpr VkDescriptorSetLayoutBinding binding{
        0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    const auto set_layout = logical.CreateDescriptorSetLayout(VkDescriptorSetLayoutCreateInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &binding});
    const VkDescriptorSetLayout set_handle = *set_layout;
    const auto layout = logical.CreatePipelineLayout(VkPipelineLayoutCreateInfo{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &set_handle, 0, nullptr});
    constexpr VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    const auto pool = logical.CreateDescriptorPool(VkDescriptorPoolCreateInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr,
        VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 1, 1, &pool_size});
    const auto sets = pool.Allocate(VkDescriptorSetAllocateInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, *pool, 1, &set_handle});
    REQUIRE(sets.size() == 1);
    const VkDescriptorBufferInfo buffer_info{*storage, 0, VK_WHOLE_SIZE};
    logical.UpdateDescriptorSets(VkWriteDescriptorSet{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 0, 0, 1,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffer_info, nullptr}, {});

    const auto loop = ReplayPipeline(device, *layout, false);
    const auto native = ReplayPipeline(device, *layout, true);
    const auto queries = logical.CreateQueryPool(VkQueryPoolCreateInfo{
        VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0});
    const auto commands = logical.CreateCommandPool(VkCommandPoolCreateInfo{
        VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, device.GetGraphicsFamily()});
    const auto buffers = commands.Allocate(2);
    REQUIRE(buffers.size() == 2);
    for (const u32 arm : {0U, 1U}) {
        const Vulkan::vk::CommandBuffer cmd{buffers[arm], device.GetDispatchLoader()};
        cmd.Begin({VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr});
        cmd.ResetQueryPool(*queries, 0, 2);
        cmd.FillBuffer(*storage, 0, ArrayBytes, std::bit_cast<u32>(2.0f));
        cmd.FillBuffer(*storage, ArrayBytes, ArrayBytes, 0);
        cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, arm == 0 ? *loop : *native);
        cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, sets[0], {});
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                            VkMemoryBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                            VK_ACCESS_TRANSFER_WRITE_BIT,
                                            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT});
        cmd.WriteTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, *queries, 0);
        cmd.Dispatch(Groups, 1, 1);
        cmd.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *queries, 1);
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                            VkMemoryBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT});
        cmd.CopyBuffer(*storage, *download, VkBufferCopy{0, 0, 2 * ArrayBytes});
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                            VkMemoryBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT});
        cmd.End();
    }

    std::vector<u32> words(2 * AddCount);
    std::array<double, 2> total_us{};
    constexpr u32 Rounds = 4;
    std::cout << "Tracked float add: " << device.GetModelName() << " " << device.GetDriverName()
              << " " << device.GetDriverVersion() << ", independent adds per dispatch=" << AddCount
              << ", timestamp period (ns)=" << period_ns << '\n';
    for (u32 round = 0; round < Rounds; ++round) {
        for (const u32 arm : {0U, 1U, 1U, 0U}) {
            CAPTURE(round, arm);
            const VkCommandBuffer handle = buffers[arm];
            const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr,
                                      1, &handle, 0, nullptr};
            Vulkan::vk::Check(device.GetGraphicsQueue().Submit(submit));
            Vulkan::vk::Check(logical.WaitIdle());
            std::array<u64, 2> ticks{};
            REQUIRE(logical.GetQueryResults(*queries, 0, 2, sizeof(ticks), ticks.data(), sizeof(u64),
                                            VK_QUERY_RESULT_64_BIT) == VK_SUCCESS);
            const auto elapsed = (ticks[1] - ticks[0]) & mask;
            REQUIRE(elapsed > 0);
            const double us = static_cast<double>(elapsed) * period_ns / 1000.0;
            download.Invalidate();
            std::memcpy(words.data(), download.Mapped().data(), 2 * ArrayBytes);
            const auto middle = words.begin() + AddCount;
            REQUIRE(std::all_of(words.begin(), middle,
                                [](u32 word) { return word == std::bit_cast<u32>(2.5f); }));
            REQUIRE(std::all_of(middle, words.end(),
                                [](u32 word) { return word == std::bit_cast<u32>(2.0f); }));
            total_us[arm] += us;
            std::cout << (arm == 0 ? "CAS" : "native") << " GPU us=" << us
                      << " all sums and old values correct\n";
        }
    }
    std::cout << "Mean GPU us per dispatch: CAS=" << total_us[0] / (2 * Rounds)
              << " native=" << total_us[1] / (2 * Rounds) << '\n';
}

TEST_CASE("SPIR-V storage float adds use the hardware instruction where the device has it",
          "[video_core][spirv][atomic_float_add]") {
    for (const u32 version : {0x00010300U, 0x00010400U, 0x00010500U, 0x00010600U}) {
        CAPTURE(version);
        const auto module = EmitStorageFloatAdd(Shape::OldValue, true, true, version);
        CheckFloatAddDeclarations(module, 1);
        // Type, result, pointer, scope, semantics, value
        const Instruction add{Of(module, spv::Op::OpAtomicFAddEXT).at(0)};
        REQUIRE(add.words.size() == 6);
        CHECK(add.function == EntryPoint(module));
        const auto floats = Of(module, spv::Op::OpTypeFloat);
        CHECK(std::ranges::any_of(floats, [&](const Instruction& inst) {
            return inst.words[0] == add.words[0] && inst.words[1] == 32;
        }));
        CHECK(Constant(module, add.words[3]) == static_cast<u32>(spv::Scope::Device));
        CHECK(Constant(module, add.words[4]) == 0U);
        CHECK(Constant(module, add.words[5]) == 0x3f800000U);

        // The fifth word of the buffer, through a float view
        const Access added{AccessOf(module, add.words[2])};
        CHECK(Constant(module, added.word) == 4U);
        CHECK(IsFloatView(module, added.view));
        // at the binding of the integer view the write uses.
        const auto stores = StorageStores(module);
        REQUIRE(stores.size() == 1);
        const Access written{AccessOf(module, stores[0].words[0])};
        CHECK(Constant(module, written.word) == 8U);
        CHECK(written.view != added.view);
        CHECK_FALSE(IsFloatView(module, written.view));
        CHECK(DecorationValue(module, added.view, spv::Decoration::DescriptorSet) == 0U);
        CHECK(DecorationValue(module, written.view, spv::Decoration::DescriptorSet) == 0U);
        CHECK(DecorationValue(module, added.view, spv::Decoration::Binding) ==
              DecorationValue(module, written.view, spv::Decoration::Binding));

        // The old value is what the program goes on with.
        CHECK(BitsAreStored(module, add.words[1]));
        // Nothing here needs the loop or what it is built from.
        CHECK(Of(module, spv::Op::OpAtomicCompareExchange).empty());
        CHECK_FALSE(HasCapability(module, spv::Capability::VariablePointersStorageBuffer));
    }
}

TEST_CASE("SPIR-V storage float adds declare both views of a word they share as aliased",
          "[video_core][spirv][atomic_float_add]") {
    for (const u32 version : {0x00010300U, 0x00010400U, 0x00010500U, 0x00010600U}) {
        CAPTURE(version);
        const auto module = EmitStorageFloatAdd(Shape::SameWord, true, true, version);
        CheckFloatAddDeclarations(module, 1);
        const Instruction add{Of(module, spv::Op::OpAtomicFAddEXT).at(0)};
        const auto integer_adds = Of(module, spv::Op::OpAtomicIAdd);
        REQUIRE(integer_adds.size() == 1);
        const Access as_float{AccessOf(module, add.words[2])};
        const Access as_integer{AccessOf(module, integer_adds[0].words[2])};
        // Two declarations of the same memory, and the same word of it
        CHECK(as_float.view != as_integer.view);
        CHECK(IsFloatView(module, as_float.view));
        CHECK_FALSE(IsFloatView(module, as_integer.view));
        CHECK(DecorationValue(module, as_float.view, spv::Decoration::DescriptorSet) == 0U);
        CHECK(DecorationValue(module, as_integer.view, spv::Decoration::DescriptorSet) == 0U);
        CHECK(DecorationValue(module, as_float.view, spv::Decoration::Binding) ==
              DecorationValue(module, as_integer.view, spv::Decoration::Binding));
        CHECK(Constant(module, as_float.word) == 4U);
        CHECK(Constant(module, as_integer.word) == 4U);
        // so both have to say so: a write through one with an access through the other is
        // undefined otherwise (SPIR-V 2.18.2). Static validation cannot tell that the two overlap.
        CHECK(HasDecoration(module, as_float.view, spv::Decoration::Aliased));
        CHECK(HasDecoration(module, as_integer.view, spv::Decoration::Aliased));
        CHECK_FALSE(HasDecoration(module, as_float.view, spv::Decoration::Restrict));
        CHECK_FALSE(HasDecoration(module, as_integer.view, spv::Decoration::Restrict));
    }
}

TEST_CASE("SPIR-V storage float adds keep the loop without the hardware instruction",
          "[video_core][spirv][atomic_float_add]") {
    for (const auto& [hardware, aliasing] :
         {std::pair{false, true}, std::pair{true, false}, std::pair{false, false}}) {
        for (const Shape shape : {Shape::OldValue, Shape::SameWord}) {
            CAPTURE(hardware, aliasing, NameOf(shape));
            const auto module = EmitStorageFloatAdd(shape, hardware, aliasing);
            CheckNoFloatAddDeclarations(module);
            // One loop, in a function the entry point calls
            const auto exchanges = Of(module, spv::Op::OpAtomicCompareExchange);
            REQUIRE(exchanges.size() == 1);
            const u32 loop{exchanges[0].function};
            const u32 entry{EntryPoint(module)};
            CHECK(loop != 0U);
            CHECK(loop != entry);
            const auto calls = Of(module, spv::Op::OpFunctionCall);
            const auto call = std::ranges::find_if(calls, [=](const Instruction& inst) {
                return inst.function == entry && inst.words[2] == loop;
            });
            REQUIRE(call != calls.end());
            if (shape == Shape::OldValue) {
                // and its result, the old value, is what the program goes on with.
                CHECK(BitsAreStored(module, call->words[1]));
            }
        }
    }
}

TEST_CASE("SPIR-V storage float adds at a runtime offset next to an add with no instruction",
          "[video_core][spirv][atomic_float_add]") {
    for (const u32 version : {0x00010300U, 0x00010400U, 0x00010500U, 0x00010600U}) {
        CAPTURE(version);
        const auto module = EmitStorageFloatAdd(Shape::Neighbors, true, true, version);
        CheckFloatAddDeclarations(module, 2);
        const auto adds = Of(module, spv::Op::OpAtomicFAddEXT);
        const Access first{AccessOf(module, adds[0].words[2])};
        const Access second{AccessOf(module, adds[1].words[2])};
        // Both through the float view of the second buffer, one binding after the first buffer
        CHECK(first.view == second.view);
        CHECK(IsFloatView(module, first.view));
        const auto variables = Of(module, spv::Op::OpVariable);
        const auto other = std::ranges::find_if(variables, [&](const Instruction& variable) {
            return variable.words[1] != first.view &&
                   variable.words[2] == static_cast<u32>(spv::StorageClass::StorageBuffer) &&
                   IsFloatView(module, variable.words[1]);
        });
        REQUIRE(other != variables.end());
        CHECK(DecorationValue(module, first.view, spv::Decoration::Binding) ==
              DecorationValue(module, other->words[1], spv::Decoration::Binding) + 1U);
        // The first at the byte offset the program read, as a word index
        CHECK(Definition(module, first.word).opcode == spv::Op::OpShiftRightLogical);
        CHECK(BitsAreStored(module, adds[0].words[1]));
        // the second, which nobody reads, at the sixth word.
        CHECK(Constant(module, second.word) == 5U);
        CHECK(Constant(module, adds[1].words[5]) == 0x40000000U);

        // The packed add still calls its loop, the only one left, and the loop's buffer
        // parameter may overlap the views too.
        const auto exchanges = Of(module, spv::Op::OpAtomicCompareExchange);
        REQUIRE(exchanges.size() == 1);
        const u32 loop{exchanges[0].function};
        CHECK(Reaches(module, EntryPoint(module), loop));
        CHECK(HasCapability(module, spv::Capability::VariablePointersStorageBuffer));
        const auto parameters = Of(module, spv::Op::OpFunctionParameter);
        const auto buffer = std::ranges::find_if(parameters, [&](const Instruction& parameter) {
            return parameter.function == loop &&
                   std::ranges::any_of(Of(module, spv::Op::OpTypePointer),
                                       [&](const Instruction& type) {
                                           return type.words[0] == parameter.words[0];
                                       });
        });
        REQUIRE(buffer != parameters.end());
        CHECK(HasDecoration(module, buffer->words[1], spv::Decoration::Aliased));
    }
}

TEST_CASE("SPIR-V programs without a storage float add declare nothing for it",
          "[video_core][spirv][atomic_float_add]") {
    for (const Shape shape : {Shape::PackedOnly, Shape::NoAdd}) {
        CAPTURE(NameOf(shape));
        const auto module = EmitStorageFloatAdd(shape, true, true);
        CheckNoFloatAddDeclarations(module);
        // Only the integer views exist.
        for (const Instruction& variable : Of(module, spv::Op::OpVariable)) {
            if (variable.words[2] == static_cast<u32>(spv::StorageClass::StorageBuffer)) {
                CHECK_FALSE(IsFloatView(module, variable.words[1]));
            }
        }
    }
}

TEST_CASE("Float atomic adds use the instruction on tested drivers that can",
          "[video_core][vulkan][atomic_float_add]") {
    using Vulkan::ShouldUseFloat32AtomicAdd;
    CHECK(ShouldUseFloat32AtomicAdd(VK_DRIVER_ID_NVIDIA_PROPRIETARY, true, true));
    // The device does not offer the add, or the float view of the buffer cannot be used
    CHECK_FALSE(ShouldUseFloat32AtomicAdd(VK_DRIVER_ID_NVIDIA_PROPRIETARY, false, true));
    CHECK_FALSE(ShouldUseFloat32AtomicAdd(VK_DRIVER_ID_NVIDIA_PROPRIETARY, true, false));
    CHECK_FALSE(ShouldUseFloat32AtomicAdd(VK_DRIVER_ID_NVIDIA_PROPRIETARY, false, false));
    // Drivers it has not run on keep the loop, whatever they offer.
    for (const VkDriverId driver :
         {VK_DRIVER_ID_AMD_PROPRIETARY, VK_DRIVER_ID_AMD_OPEN_SOURCE, VK_DRIVER_ID_MESA_RADV,
          VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA,
          VK_DRIVER_ID_MESA_NVK, VK_DRIVER_ID_MESA_TURNIP, VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
          VK_DRIVER_ID_ARM_PROPRIETARY, VK_DRIVER_ID_MOLTENVK, VK_DRIVER_ID_MESA_LLVMPIPE}) {
        CAPTURE(static_cast<u32>(driver));
        CHECK_FALSE(ShouldUseFloat32AtomicAdd(driver, true, true));
    }
    static_assert(ShouldUseFloat32AtomicAdd(VK_DRIVER_ID_NVIDIA_PROPRIETARY, true, true));
    static_assert(!ShouldUseFloat32AtomicAdd(VK_DRIVER_ID_QUALCOMM_PROPRIETARY, true, false));
}
