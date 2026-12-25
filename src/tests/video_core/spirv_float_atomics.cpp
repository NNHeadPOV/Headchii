// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp>

#include "video_core/renderer_vulkan/spirv_float_atomics.h"

// HEADCHI_FLOAT_ATOMICS: programs of the emitter's shape, and ones that differ from it in one
// thing. Only the first may change.

namespace {

using namespace Vulkan::FloatAtomics;

enum class Shape {
    Emitted,       ///< As the emitter makes it
    Subtracts,     ///< The loop does not add
    Ordered,       ///< The exchange orders other memory too
    OtherValue,    ///< The loop adds the index instead of the value
    TwoMembers,    ///< The buffer is more than one array
    WideStride,    ///< The array's words are 16 bytes apart
    Restricted,    ///< The buffer variable promises to be the only name of its memory
    TwoEntries,    ///< Two entry points
    AlreadyAliased, ///< The buffer variable says so already
};

/// Ids, fixed: the tests name some of them.
enum : u32 {
    Void = 1, F32, U32, Bool, Array, Block, BlockPointer, WordPointer, LocalPointer, MainType,
    AddType, LoopType, Zero, One, Buffer, Other, Value, Add, Loop, Main, First
};

constexpr std::vector<u32> Program(Shape shape = Shape::Emitted, u32 version = 0x10600) {
    std::vector<u32> words{spv::MagicNumber, version, 0, 0, 0};
    u32 next{First};
    const auto op{[&words](spv::Op opcode, std::initializer_list<u32> operands) {
        words.push_back(static_cast<u32>((operands.size() + 1) << 16) | static_cast<u32>(opcode));
        words.insert(words.end(), operands.begin(), operands.end());
    }};
    op(spv::OpCapability, {spv::CapabilityShader});
    op(spv::OpCapability, {spv::CapabilityVariablePointersStorageBuffer});
    op(spv::OpMemoryModel, {spv::AddressingModelLogical, spv::MemoryModelGLSL450});
    op(spv::OpEntryPoint, {spv::ExecutionModelGLCompute, Main, 0x6e69616d, 0, Buffer, Other});
    if (shape == Shape::TwoEntries) {
        op(spv::OpEntryPoint, {spv::ExecutionModelGLCompute, Main, 0x32, Buffer, Other});
    }
    op(spv::OpDecorate, {Array, spv::DecorationArrayStride, shape == Shape::WideStride ? 16U : 4U});
    op(spv::OpDecorate, {Block, spv::DecorationBlock});
    op(spv::OpMemberDecorate, {Block, 0, spv::DecorationOffset, 0});
    op(spv::OpDecorate, {Buffer, spv::DecorationBinding, 3});
    op(spv::OpDecorate, {Buffer, spv::DecorationDescriptorSet, 0});
    op(spv::OpDecorate, {Other, spv::DecorationBinding, 4});
    if (shape == Shape::Restricted) {
        op(spv::OpDecorate, {Buffer, spv::DecorationRestrict});
    }
    if (shape == Shape::AlreadyAliased) {
        op(spv::OpDecorate, {Buffer, spv::DecorationAliased});
    }
    op(spv::OpTypeVoid, {Void});
    op(spv::OpTypeFloat, {F32, 32});
    op(spv::OpTypeInt, {U32, 32, 0});
    op(spv::OpTypeBool, {Bool});
    op(spv::OpTypeRuntimeArray, {Array, U32});
    if (shape == Shape::TwoMembers) {
        op(spv::OpTypeStruct, {Block, U32, Array});
    } else {
        op(spv::OpTypeStruct, {Block, Array});
    }
    op(spv::OpTypePointer, {BlockPointer, spv::StorageClassStorageBuffer, Block});
    op(spv::OpTypePointer, {WordPointer, spv::StorageClassStorageBuffer, U32});
    op(spv::OpTypePointer, {LocalPointer, spv::StorageClassFunction, U32});
    op(spv::OpTypeFunction, {MainType, Void});
    op(spv::OpTypeFunction, {AddType, F32, F32, F32});
    op(spv::OpTypeFunction, {LoopType, F32, U32, F32, BlockPointer});
    op(spv::OpConstant, {U32, Zero, 0});
    op(spv::OpConstant, {U32, One, 1});
    op(spv::OpConstant, {F32, Value, 0x3f000000});
    op(spv::OpVariable, {BlockPointer, Buffer, spv::StorageClassStorageBuffer});
    op(spv::OpVariable, {BlockPointer, Other, spv::StorageClassStorageBuffer});

    const u32 a{next++}, b{next++}, sum{next++};
    op(spv::OpFunction, {F32, Add, 0, AddType});
    op(spv::OpFunctionParameter, {F32, a});
    op(spv::OpFunctionParameter, {F32, b});
    op(spv::OpLabel, {next++});
    op(shape == Shape::Subtracts ? spv::OpFSub : spv::OpFAdd, {F32, sum, a, b});
    op(spv::OpReturnValue, {sum});
    op(spv::OpFunctionEnd, {});

    const u32 index{next++}, value{next++}, base{next++}, expected{next++}, word{next++};
    const u32 loaded{next++}, header{next++}, body{next++}, merge{next++}, old{next++};
    const u32 old_f{next++}, new_f{next++}, new_word{next++}, seen{next++}, same{next++};
    const u32 result{next++};
    op(spv::OpFunction, {F32, Loop, 0, LoopType});
    op(spv::OpFunctionParameter, {U32, index});
    op(spv::OpFunctionParameter, {F32, value});
    op(spv::OpFunctionParameter, {BlockPointer, base});
    op(spv::OpLabel, {next++});
    op(spv::OpVariable, {LocalPointer, expected, spv::StorageClassFunction});
    op(spv::OpAccessChain, {WordPointer, word, base, Zero, index});
    op(spv::OpLoad, {U32, loaded, word});
    op(spv::OpStore, {expected, loaded});
    op(spv::OpBranch, {header});
    op(spv::OpLabel, {header});
    op(spv::OpLoopMerge, {merge, body, 0});
    op(spv::OpBranch, {body});
    op(spv::OpLabel, {body});
    op(spv::OpLoad, {U32, old, expected});
    op(spv::OpBitcast, {F32, old_f, old});
    op(spv::OpFunctionCall, {F32, new_f, Add, old_f, shape == Shape::OtherValue ? old_f : value});
    op(spv::OpBitcast, {U32, new_word, new_f});
    op(spv::OpAtomicCompareExchange, {U32, seen, word, One, shape == Shape::Ordered ? One : Zero,
                                      Zero, new_word, old});
    op(spv::OpStore, {expected, seen});
    op(spv::OpIEqual, {Bool, same, seen, old});
    op(spv::OpBranchConditional, {same, merge, header});
    op(spv::OpLabel, {merge});
    op(spv::OpBitcast, {F32, result, seen});
    op(spv::OpReturnValue, {result});
    op(spv::OpFunctionEnd, {});

    op(spv::OpFunction, {Void, Main, 0, MainType});
    op(spv::OpLabel, {next++});
    op(spv::OpFunctionCall, {F32, next++, Loop, One, Value, Buffer});
    op(spv::OpFunctionCall, {F32, next++, Loop, Zero, Value, Buffer});
    op(spv::OpFunctionCall, {F32, next++, Loop, Zero, Value, Other});
    op(spv::OpReturn, {});
    op(spv::OpFunctionEnd, {});
    words[3] = next;
    return words;
}

/// The instructions `opcode` of a program, by their first word.
constexpr std::vector<size_t> Find(std::span<const u32> words, spv::Op opcode) {
    std::vector<size_t> found;
    for (size_t at = 5; at < words.size(); at += words[at] >> 16) {
        if ((words[at] & 0xffff) == static_cast<u32>(opcode)) {
            found.push_back(at);
        }
    }
    return found;
}

constexpr bool Unchanged(Shape shape) {
    const std::vector<u32> before{Program(shape)};
    Stats stats;
    return Rewrite(before, stats).empty() && stats.replaced == 0;
}

constexpr bool ReplacesEveryCall() {
    const std::vector<u32> before{Program()};
    Stats stats;
    const std::vector<u32> after{Rewrite(before, stats)};
    if (stats.loops != 1 || stats.calls != 3 || stats.replaced != 3 || stats.other != 0) {
        return false;
    }
    // One call is left: the loop's own, of the function that adds.
    if (Find(after, spv::OpFunctionCall).size() != 1) {
        return false;
    }
    const std::vector<size_t> calls{Find(before, spv::OpFunctionCall)};
    const std::vector<size_t> adds{Find(after, spv::OpAtomicFAddEXT)};
    const std::vector<size_t> chains{Find(after, spv::OpAccessChain)};
    if (adds.size() != 3 || chains.size() != 4) {
        return false;
    }
    for (size_t n = 0; n < 3; ++n) {
        const size_t call{calls[n + 1]};
        const size_t add{adds[n]};
        const size_t chain{chains[n + 1]};
        // The same result id, the word the chain names, the exchange's scope, relaxed, the value.
        if (after[add + 1] != F32 || after[add + 2] != before[call + 2] ||
            after[add + 3] != after[chain + 2] || after[add + 4] != One ||
            after[add + 5] != Zero || after[add + 6] != before[call + 5] ||
            after[chain + 4] != Zero || after[chain + 5] != before[call + 4]) {
            return false;
        }
    }
    // Two calls name one buffer: they share its float view. The third has another.
    const u32 first{after[chains[1] + 3]};
    const u32 third{after[chains[3] + 3]};
    if (after[chains[2] + 3] != first || third == first || first < before[3] ||
        third < before[3] || after[3] <= (std::max)(first, third)) {
        return false;
    }
    // Both views are in the entry point's list and have their buffer's decorations.
    const size_t entry{Find(after, spv::OpEntryPoint).front()};
    const auto list{std::span{after}.subspan(entry + 1, (after[entry] >> 16) - 1)};
    u32 aliased{};
    bool binding{};
    bool set{};
    bool third_binding{};
    for (const size_t at : Find(after, spv::OpDecorate)) {
        aliased += after[at + 2] == spv::DecorationAliased ? 1U : 0U;
        if (after[at + 1] == first && after[at + 2] == spv::DecorationBinding) {
            binding = after[at + 3] == 3;
        } else if (after[at + 1] == first && after[at + 2] == spv::DecorationDescriptorSet) {
            set = after[at + 3] == 0;
        } else if (after[at + 1] == third && after[at + 2] == spv::DecorationBinding) {
            third_binding = after[at + 3] == 4;
        }
    }
    Stats again;
    return std::ranges::count(list, first) == 1 && std::ranges::count(list, third) == 1 &&
           aliased == 4 && binding && set && third_binding && Rewrite(after, again).empty() &&
           again.loops == 1 && again.calls == 0;
}

constexpr bool OldVersionKeepsItsEntryPoint() {
    const std::vector<u32> before{Program(Shape::Emitted, 0x10300)};
    Stats stats;
    const std::vector<u32> after{Rewrite(before, stats)};
    return stats.replaced == 3 && after[Find(after, spv::OpEntryPoint).front()] ==
                                      before[Find(before, spv::OpEntryPoint).front()];
}

constexpr bool AliasedOnlyOnce() {
    const std::vector<u32> before{Program(Shape::AlreadyAliased)};
    Stats stats;
    const std::vector<u32> after{Rewrite(before, stats)};
    u32 count{};
    for (const size_t at : Find(after, spv::OpDecorate)) {
        count += after[at + 1] == Buffer && after[at + 2] == spv::DecorationAliased ? 1U : 0U;
    }
    return stats.replaced == 3 && count == 1;
}

constexpr bool RestrictedBufferKeepsItsLoop() {
    const std::vector<u32> before{Program(Shape::Restricted)};
    Stats stats;
    const std::vector<u32> after{Rewrite(before, stats)};
    return stats.calls == 3 && stats.replaced == 1 &&
           Find(after, spv::OpAtomicFAddEXT).size() == 1 &&
           Find(after, spv::OpFunctionCall).size() == 3;
}

/// Cut anywhere, the program has no whole main and so no call that could be replaced.
bool CutProgramIsLeftAlone() {
    const std::vector<u32> whole{Program()};
    for (size_t size = 0; size < whole.size(); ++size) {
        Stats stats;
        if (!Rewrite(std::span{whole}.first(size), stats).empty() || stats.replaced != 0) {
            return false;
        }
    }
    return true;
}

} // Anonymous namespace

TEST_CASE("FloatAtomics: every call of the emitter's loop becomes one add",
          "[video_core][float_atomics]") {
    STATIC_REQUIRE(ReplacesEveryCall());
    STATIC_REQUIRE(OldVersionKeepsItsEntryPoint());
    STATIC_REQUIRE(AliasedOnlyOnce());
    STATIC_REQUIRE(RestrictedBufferKeepsItsLoop());
}

TEST_CASE("FloatAtomics: anything else is left alone", "[video_core][float_atomics]") {
    STATIC_REQUIRE(Unchanged(Shape::Subtracts));
    STATIC_REQUIRE(Unchanged(Shape::Ordered));
    STATIC_REQUIRE(Unchanged(Shape::OtherValue));
    STATIC_REQUIRE(Unchanged(Shape::TwoMembers));
    STATIC_REQUIRE(Unchanged(Shape::WideStride));
    STATIC_REQUIRE(Unchanged(Shape::TwoEntries));
    REQUIRE(CutProgramIsLeftAlone());
}

TEST_CASE("FloatAtomics: other drivers than NVIDIA's keep the loop unless they are tested",
          "[video_core][float_atomics]") {
    STATIC_REQUIRE(Wanted("1", true));
    STATIC_REQUIRE(!Wanted("1", false));
    STATIC_REQUIRE(Wanted("2", true));
    STATIC_REQUIRE(Wanted("2", false));
    for (const bool nvidia_driver : {false, true}) {
        for (const char* const value : {"", "0", "3", "11", "21", "on"}) {
            REQUIRE(!Wanted(value, nvidia_driver));
        }
    }
}

TEST_CASE("FloatAtomics: the stamps are what they were when it is off",
          "[video_core][float_atomics]") {
    STATIC_REQUIRE(Stamp(false) == 0);
    STATIC_REQUIRE(Stamp(true) == Version);
    REQUIRE(StampText(Stamp(false)).empty());
    REQUIRE(StampText(Stamp(true)) == " float-atomics 1");
}
