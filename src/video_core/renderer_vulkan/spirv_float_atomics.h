// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <spirv/unified1/spirv.hpp>

#include "common/common_types.h"

/// HEADCHI_FLOAT_ATOMICS: a guest float atomic add on a storage buffer becomes a call of a loop
/// function (EmitContext's CasLoop with Operation::FPAdd): load, add, compare-exchange, again until
/// no other invocation came between. Where a whole workgroup adds to one word, all but one of the
/// invocations start over each time. This replaces such a call, in finished SPIR-V, with one
/// OpAtomicFAddEXT on the same word: a 32-bit float add, whole, at the same scope and with the same
/// (relaxed) ordering, that returns the word from before it.
///
/// Only a loop of exactly the emitter's shape is replaced, and only where the call names its buffer
/// variable. The float view of the buffer is a second variable at the same binding; both are
/// decorated Aliased, as they name the same memory.
///
/// What Vulkan promises for the word in memory is the same for both ("Precision of core SPIR-V
/// Instructions"): correctly rounded, and DenormPreserve / DenormFlushToZero hold for
/// OpAtomicFAddEXT as for OpFAdd. Not named for it: SignedZeroInfNanPreserve, which the emitter
/// declares wherever the driver has it. The sign of a zero sum is therefore up to the driver.
///
/// constexpr throughout: the tests run it while they compile.
namespace Vulkan::FloatAtomics {

/// HEADCHI_FLOAT_ATOMICS (boot, default 0): 1 = on with NVIDIA's own driver, the one its results
/// were looked at on; every other driver keeps the loop. 2 = on with any driver that offers it, to
/// test one. Anything else is off.
constexpr bool Wanted(std::string_view value, bool nvidia_driver) {
    return value == "2" || (value == "1" && nvidia_driver);
}

/// Counts up whenever Rewrite gives other code than before: pipelines prepared with the older code
/// are then prepared once more.
inline constexpr u32 Version = 1;

/// What HEADCHI_FLOAT_ATOMICS adds to the stamps of prepared pipelines, as a number and as a part
/// of a stamp's line. Nothing when off: those stamps stay what they were.
constexpr u32 Stamp(bool on) {
    return on ? Version : 0;
}
inline std::string StampText(u32 stamp) {
    return stamp == 0 ? std::string{} : " float-atomics " + std::to_string(stamp);
}

struct Stats {
    u32 loops{};    ///< Float add loops of the program
    u32 calls{};    ///< Calls of them
    u32 replaced{}; ///< Calls replaced
    u32 other{};    ///< Compare-exchanges outside those loops: left alone
};

namespace Detail {

/// The emitter's loop, instruction by instruction. The numbers are used in FindLoop.
inline constexpr std::array LoopShape{
    spv::OpFunction,              // 0
    spv::OpFunctionParameter,     // 1: the index of the word
    spv::OpFunctionParameter,     // 2: the value to add
    spv::OpFunctionParameter,     // 3: the buffer
    spv::OpLabel,                 // 4
    spv::OpVariable,              // 5: the word this invocation expects
    spv::OpAccessChain,           // 6
    spv::OpLoad,                  // 7
    spv::OpStore,                 // 8
    spv::OpBranch,                // 9
    spv::OpLabel,                 // 10: header
    spv::OpLoopMerge,             // 11
    spv::OpBranch,                // 12
    spv::OpLabel,                 // 13: body
    spv::OpLoad,                  // 14
    spv::OpBitcast,               // 15
    spv::OpFunctionCall,          // 16: the add
    spv::OpBitcast,               // 17
    spv::OpAtomicCompareExchange, // 18
    spv::OpStore,                 // 19
    spv::OpIEqual,                // 20
    spv::OpBranchConditional,     // 21
    spv::OpLabel,                 // 22: merge
    spv::OpBitcast,               // 23
    spv::OpReturnValue,           // 24
    spv::OpFunctionEnd,           // 25
};
/// And the function it adds with.
inline constexpr std::array AddShape{
    spv::OpFunction, spv::OpFunctionParameter, spv::OpFunctionParameter, spv::OpLabel,
    spv::OpFAdd,     spv::OpReturnValue,       spv::OpFunctionEnd,
};

struct Loop {
    u32 id{};      ///< The function
    u32 scope{};   ///< Constant: the exchange's scope
    u32 relaxed{}; ///< Constant: the exchange's memory semantics, 0
    u32 zero{};    ///< Constant 0: the buffer's one member
    u32 block{};   ///< Type of the pointer to the buffer
};

constexpr bool IsType(spv::Op op) {
    return op >= spv::OpTypeVoid && op <= spv::OpTypeFunction;
}

class Module {
public:
    struct Function {
        size_t begin; ///< OpFunction
        size_t end;   ///< OpFunctionEnd
    };

    constexpr explicit Module(std::span<const u32> code) : words{code} {
        // Every id takes part in at least one instruction, which bounds a sane bound.
        if (words.size() < 5 || words[0] != spv::MagicNumber || words[3] > words.size() * 4) {
            return;
        }
        ids.resize(words[3]);
        size_t begin{};
        u32 entries{};
        for (size_t at = 5; at < words.size(); at += Count(at)) {
            if (Count(at) == 0 || Count(at) > words.size() - at) {
                return;
            }
            const spv::Op op{OpAt(at)};
            if (op != spv::OpCapability && after_capabilities == 0) {
                after_capabilities = at;
            }
            const bool global{op != spv::OpVariable || begin == 0};
            size_t result{};
            if (IsType(op)) {
                result = 1;
            } else if (op == spv::OpConstant || op == spv::OpFunction ||
                       (op == spv::OpVariable && global)) {
                result = 2;
            }
            if (result != 0) {
                if (Word(at, result) == 0 || Word(at, result) >= ids.size()) {
                    return;
                }
                ids[Word(at, result)].place = at;
                if (first_type == 0 && op != spv::OpFunction) {
                    first_type = at;
                }
            }
            switch (op) {
            case spv::OpEntryPoint:
                entry = at;
                ++entries;
                break;
            case spv::OpDecorate:
                if (Word(at, 1) < ids.size()) {
                    Id& id{ids[Word(at, 1)]};
                    if (Word(at, 2) == spv::DecorationArrayStride) {
                        id.stride = Word(at, 3);
                    } else if (Word(at, 2) == spv::DecorationRestrict) {
                        id.restricted = true;
                    } else if (Word(at, 2) == spv::DecorationAliased) {
                        id.aliased = true;
                    }
                }
                break;
            case spv::OpMemberDecorate:
                if (Word(at, 1) < ids.size()) {
                    Id& id{ids[Word(at, 1)]};
                    id.plain = !id.described && Count(at) == 5 && Word(at, 2) == 0 &&
                               Word(at, 3) == spv::DecorationOffset && Word(at, 4) == 0;
                    id.described = true;
                }
                break;
            case spv::OpTypeFloat:
                if (Count(at) == 3 && Word(at, 2) == 32) {
                    f32 = Word(at, 1);
                }
                break;
            case spv::OpTypeInt:
                if (Word(at, 2) == 32 && Word(at, 3) == 0) {
                    u32_type = Word(at, 1);
                }
                break;
            case spv::OpFunction:
                begin = at;
                break;
            case spv::OpFunctionEnd:
                if (begin == 0) {
                    return;
                }
                functions.push_back({begin, at});
                begin = 0;
                break;
            case spv::OpAtomicCompareExchange:
                ++exchanges;
                break;
            default:
                break;
            }
        }
        valid = entries == 1 && !functions.empty() && begin == 0 && first_type != 0 && f32 != 0 &&
                u32_type != 0;
    }

    [[nodiscard]] constexpr spv::Op OpAt(size_t at) const {
        return static_cast<spv::Op>(words[at] & 0xffff);
    }
    [[nodiscard]] constexpr size_t Count(size_t at) const {
        return words[at] >> 16;
    }
    /// Word `index` of the instruction at `at`, 0 (no id) past its end.
    [[nodiscard]] constexpr u32 Word(size_t at, size_t index) const {
        return index < Count(at) ? words[at + index] : 0;
    }
    /// Word `index` of the type, constant, function or global variable `id`.
    [[nodiscard]] constexpr u32 WordOf(u32 id, size_t index) const {
        return Word(ids[id].place, index);
    }
    [[nodiscard]] constexpr bool Is(u32 id, spv::Op op) const {
        return id < ids.size() && ids[id].place != 0 && OpAt(ids[id].place) == op;
    }
    [[nodiscard]] constexpr bool IsZero(u32 id) const {
        return Is(id, spv::OpConstant) && WordOf(id, 1) == u32_type && WordOf(id, 3) == 0;
    }

    /// Whether `pointer` is the type of a pointer to a storage buffer that is one array of u32.
    [[nodiscard]] constexpr bool IsWordsBlock(u32 pointer) const {
        if (!Is(pointer, spv::OpTypePointer) ||
            WordOf(pointer, 2) != spv::StorageClassStorageBuffer) {
            return false;
        }
        const u32 block{WordOf(pointer, 3)};
        if (!Is(block, spv::OpTypeStruct) || Count(ids[block].place) != 3 || !ids[block].plain) {
            return false;
        }
        const u32 array{WordOf(block, 2)};
        return Is(array, spv::OpTypeRuntimeArray) && WordOf(array, 2) == u32_type &&
               ids[array].stride == 4;
    }

    /// Whether `variable` is a buffer variable of the pointer type `block` that may be aliased.
    [[nodiscard]] constexpr bool IsBuffer(u32 variable, u32 block) const {
        return Is(variable, spv::OpVariable) && WordOf(variable, 1) == block &&
               WordOf(variable, 3) == spv::StorageClassStorageBuffer && !ids[variable].restricted;
    }

    /// Whether `f` holds exactly the instructions of `shape`; their places in `at`.
    template <size_t Size>
    [[nodiscard]] constexpr bool Matches(const Function& f, const std::array<spv::Op, Size>& shape,
                                         std::array<size_t, Size>& at) const {
        size_t next{f.begin};
        for (size_t index = 0; index < Size; ++index) {
            if (next > f.end || OpAt(next) != shape[index]) {
                return false;
            }
            at[index] = next;
            next += Count(next);
        }
        return at.back() == f.end;
    }

    /// Whether the function `id` returns the sum of its two floats.
    [[nodiscard]] constexpr bool Adds(u32 id) const {
        for (const Function& f : functions) {
            if (Word(f.begin, 2) != id) {
                continue;
            }
            std::array<size_t, AddShape.size()> at{};
            return Matches(f, AddShape, at) && Word(at[0], 1) == f32 && Word(at[4], 1) == f32 &&
                   Word(at[4], 3) == Word(at[1], 2) && Word(at[4], 4) == Word(at[2], 2) &&
                   Word(at[5], 1) == Word(at[4], 2);
        }
        return false;
    }

    /// The float add loop `f` is, or one with id 0.
    [[nodiscard]] constexpr Loop FindLoop(const Function& f) const {
        std::array<size_t, LoopShape.size()> at{};
        if (!Matches(f, LoopShape, at)) {
            return {};
        }
        const auto w{[&](size_t instruction, size_t n) { return Word(at[instruction], n); }};
        const auto count{[&](size_t instruction) { return Count(at[instruction]); }};
        const u32 index{w(1, 2)};
        const u32 value{w(2, 2)};
        const u32 base{w(3, 2)};
        const u32 expected{w(5, 2)};
        const u32 word{w(6, 2)};
        const u32 old{w(14, 2)};
        const u32 seen{w(18, 2)};
        const bool parameters{w(0, 1) == f32 && w(1, 1) == u32_type && w(2, 1) == f32 &&
                              IsWordsBlock(w(3, 1))};
        const bool first_load{
            count(5) == 4 && w(5, 3) == spv::StorageClassFunction && count(6) == 6 &&
            w(6, 3) == base && IsZero(w(6, 4)) && w(6, 5) == index && count(7) == 4 &&
            w(7, 3) == word && count(8) == 3 && w(8, 1) == expected && w(8, 2) == w(7, 2)};
        const bool blocks{w(9, 1) == w(10, 1) && w(11, 1) == w(22, 1) && w(11, 2) == w(13, 1) &&
                          w(12, 1) == w(13, 1) && w(21, 1) == w(20, 2) && w(21, 2) == w(22, 1) &&
                          w(21, 3) == w(10, 1)};
        const bool add{count(14) == 4 && w(14, 1) == u32_type && w(14, 3) == expected &&
                       w(15, 1) == f32 && w(15, 3) == old && count(16) == 6 &&
                       w(16, 4) == w(15, 2) && w(16, 5) == value && Adds(w(16, 3)) &&
                       w(17, 1) == u32_type && w(17, 3) == w(16, 2)};
        const bool exchange{w(18, 1) == u32_type && w(18, 3) == word && IsZero(w(18, 5)) &&
                            IsZero(w(18, 6)) && w(18, 7) == w(17, 2) && w(18, 8) == old &&
                            count(19) == 3 && w(19, 1) == expected && w(19, 2) == seen &&
                            w(20, 3) == seen && w(20, 4) == old};
        const bool result{w(23, 1) == f32 && w(23, 3) == seen && w(24, 1) == w(23, 2)};
        if (!parameters || !first_load || !blocks || !add || !exchange || !result) {
            return {};
        }
        return {w(0, 2), w(18, 4), w(18, 5), w(6, 4), w(3, 1)};
    }

    struct Id {
        size_t place{};     ///< Where it is defined, for types, constants, functions, globals
        u32 stride{};       ///< ArrayStride
        bool described{};   ///< It has a member decoration
        bool plain{};       ///< That one is "member 0 at offset 0", and it is the only one
        bool restricted{};
        bool aliased{};
    };

    std::span<const u32> words;
    std::vector<Id> ids;
    std::vector<Function> functions;
    size_t after_capabilities{}; ///< The first instruction that is no OpCapability
    size_t first_type{};         ///< The first type, constant or variable: decorations end before
    size_t entry{};              ///< The one OpEntryPoint
    u32 exchanges{};
    u32 f32{};
    u32 u32_type{};
    bool valid{};
};

constexpr const Loop* LoopCalled(const Module& m, std::span<const Loop> loops, size_t at) {
    if (m.OpAt(at) != spv::OpFunctionCall) {
        return nullptr;
    }
    for (const Loop& loop : loops) {
        if (loop.id == m.Word(at, 3)) {
            return &loop;
        }
    }
    return nullptr;
}

constexpr bool Replaceable(const Module& m, const Loop& loop, size_t at) {
    return m.Count(at) == 7 && m.IsBuffer(m.Word(at, 6), loop.block);
}

/// Whether there is anything to look at: almost no program has a compare-exchange, and those that
/// have none are done here.
constexpr bool HasExchange(std::span<const u32> code) {
    for (size_t at = 5; at < code.size() && (code[at] >> 16) != 0; at += code[at] >> 16) {
        if ((code[at] & 0xffff) == spv::OpAtomicCompareExchange) {
            return true;
        }
    }
    return false;
}

} // namespace Detail

/// The program with its float add loops replaced, or nothing when there is nothing to replace.
constexpr std::vector<u32> Rewrite(std::span<const u32> code, Stats& stats) {
    using namespace Detail;
    stats = {};
    if (!HasExchange(code)) {
        return {};
    }
    const Module m{code};
    if (!m.valid) {
        return {};
    }
    std::vector<Loop> loops;
    for (const Module::Function& f : m.functions) {
        if (const Loop loop{m.FindLoop(f)}; loop.id != 0) {
            loops.push_back(loop);
        }
    }
    stats.loops = static_cast<u32>(loops.size());
    stats.other = m.exchanges - stats.loops;
    if (loops.empty()) {
        return {};
    }

    u32 bound{code[3]};
    std::vector<std::pair<u32, u32>> views; // A buffer variable, its float view
    const auto view_of{[&views](u32 variable) {
        for (const auto& [words, floats] : views) {
            if (words == variable) {
                return floats;
            }
        }
        return u32{};
    }};
    for (const Module::Function& f : m.functions) {
        for (size_t at = f.begin; at < f.end; at += m.Count(at)) {
            const Loop* const loop{LoopCalled(m, loops, at)};
            if (loop == nullptr) {
                continue;
            }
            ++stats.calls;
            if (Replaceable(m, *loop, at)) {
                ++stats.replaced;
                if (view_of(m.Word(at, 6)) == 0) {
                    views.emplace_back(m.Word(at, 6), bound++);
                }
            }
        }
    }
    if (stats.replaced == 0) {
        return {};
    }
    const u32 array{bound++};
    const u32 block{bound++};
    const u32 block_pointer{bound++};
    const u32 word_pointer{bound++};

    std::vector<u32> out(code.begin(), code.begin() + 5);
    out.reserve(code.size() + 64 + 16 * views.size() + 8 * stats.replaced);
    const auto op{[&out](spv::Op opcode, std::initializer_list<u32> operands) {
        out.push_back(static_cast<u32>((operands.size() + 1) << 16) | static_cast<u32>(opcode));
        out.insert(out.end(), operands.begin(), operands.end());
    }};
    const auto copy{[&](size_t from, size_t to) {
        out.insert(out.end(), code.begin() + static_cast<ptrdiff_t>(from),
                   code.begin() + static_cast<ptrdiff_t>(to));
    }};
    for (size_t at = 5; at < code.size(); at += m.Count(at)) {
        const size_t next{at + m.Count(at)};
        if (at == m.after_capabilities) {
            op(spv::OpCapability, {spv::CapabilityAtomicFloat32AddEXT});
            // A string takes its characters and a zero, in whole words, low byte first.
            constexpr std::string_view name{"SPV_EXT_shader_atomic_float_add"};
            constexpr size_t name_words{name.size() / 4 + 1};
            out.push_back(static_cast<u32>((name_words + 1) << 16) |
                          static_cast<u32>(spv::OpExtension));
            for (size_t index = 0; index < name_words * 4; index += 4) {
                u32 word{};
                for (size_t byte = 0; byte < 4 && index + byte < name.size(); ++byte) {
                    word |= static_cast<u32>(static_cast<u8>(name[index + byte])) << (8 * byte);
                }
                out.push_back(word);
            }
        }
        if (at == m.first_type) {
            op(spv::OpDecorate, {array, spv::DecorationArrayStride, 4});
            op(spv::OpDecorate, {block, spv::DecorationBlock});
            op(spv::OpMemberDecorate, {block, 0, spv::DecorationOffset, 0});
            for (const auto& [words, floats] : views) {
                if (!m.ids[words].aliased) {
                    op(spv::OpDecorate, {words, spv::DecorationAliased});
                }
                op(spv::OpDecorate, {floats, spv::DecorationAliased});
                for (size_t from = m.after_capabilities; from < m.first_type;
                     from += m.Count(from)) {
                    if (m.OpAt(from) == spv::OpDecorate && m.Word(from, 1) == words &&
                        m.Word(from, 2) != spv::DecorationAliased) {
                        out.push_back(code[from]);
                        out.push_back(floats);
                        copy(from + 2, from + m.Count(from));
                    }
                }
            }
        }
        if (at == m.functions.front().begin) {
            op(spv::OpTypeRuntimeArray, {array, m.f32});
            op(spv::OpTypeStruct, {block, array});
            op(spv::OpTypePointer, {block_pointer, spv::StorageClassStorageBuffer, block});
            op(spv::OpTypePointer, {word_pointer, spv::StorageClassStorageBuffer, m.f32});
            for (const auto& [words, floats] : views) {
                op(spv::OpVariable, {block_pointer, floats, spv::StorageClassStorageBuffer});
            }
        }
        const Loop* const loop{LoopCalled(m, loops, at)};
        if (loop != nullptr && Replaceable(m, *loop, at)) {
            const u32 word{bound++};
            op(spv::OpAccessChain,
               {word_pointer, word, view_of(m.Word(at, 6)), loop->zero, m.Word(at, 4)});
            op(spv::OpAtomicFAddEXT,
               {m.f32, m.Word(at, 2), word, loop->scope, loop->relaxed, m.Word(at, 5)});
        } else if (at == m.entry && code[1] >= 0x10400) {
            // From SPIR-V 1.4 on the entry point names every global variable it uses.
            out.push_back(code[at] + static_cast<u32>(views.size() << 16));
            copy(at + 1, next);
            for (const auto& [words, floats] : views) {
                out.push_back(floats);
            }
        } else {
            copy(at, next);
        }
    }
    out[3] = bound;
    return out;
}

} // namespace Vulkan::FloatAtomics
