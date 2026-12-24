// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <initializer_list>
#include <span>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp>

#include "video_core/renderer_vulkan/spirv_direct_routes.h"

// HEADCHI_ROUTE_DIRECT: programs of the emitter's shape are built here, changed, and run before
// and after the change by a small interpreter. What they store must be the same.

namespace {

using namespace Vulkan::DirectRoutes;

constexpr u32 Alignment = 16;
constexpr u32 Table = 3;   ///< Buffer 3 holds the table of pointers
constexpr u32 Results = 9; ///< Where main stores what it loaded, and the table when it writes it

/// One bound buffer: the pointer in the constant buffer at `offset`, or in the table at `offset`.
struct Buffer {
    bool in_table{};
    u32 offset{};
    u64 pointer{};
};

/// One load of main: `buffer`'s pointer plus `offset`; NoPointer = an address made of constants.
struct Read {
    u32 buffer{};
    u64 offset{};
    static constexpr u32 NoPointer = ~0U;
};

enum class Shape {
    Closest,     ///< As the emitter makes it
    FirstHolder, ///< Something else: the comparison of the distances is missing
    BelowOnly,   ///< The same without a logical and
    Farthest,    ///< The distances are compared the other way round
    LoopHeader,  ///< main's block is a loop's first block
    TableWrite,  ///< Between two loads main writes the table
    ReadsLater,  ///< After the loads the block branches, and a phi names it
};

class Program {
public:
    constexpr Program(std::span<const Buffer> buffers_, std::span<const Read> reads,
                      Shape shape = Shape::Closest, std::span<const u32> unbound = {})
        : buffers{buffers_.begin(), buffers_.end()} {
        words = {spv::MagicNumber, 0x10600, 0, 0, 0};
        type_void = Result1(spv::OpTypeVoid, {});
        type_bool = Result1(spv::OpTypeBool, {});
        type_u32 = Result1(spv::OpTypeInt, {32, 0});
        type_u64 = Result1(spv::OpTypeInt, {64, 0});
        type_words = Result1(spv::OpTypeVector, {type_u32, 2});
        const u32 pair{Result1(spv::OpTypeStruct, {type_u32, type_u32})};
        type_pair = pair;
        const u32 cbuf_struct{Result1(spv::OpTypeStruct, {type_words})};
        const u32 ssbo_struct{Result1(spv::OpTypeStruct, {type_u32})};
        pointer_cbuf = Result1(spv::OpTypePointer, {spv::StorageClassUniform, type_words});
        pointer_ssbo = Result1(spv::OpTypePointer, {spv::StorageClassStorageBuffer, type_u32});
        const u32 cbuf_block{
            Result1(spv::OpTypePointer, {spv::StorageClassUniform, cbuf_struct})};
        const u32 ssbo_block{
            Result1(spv::OpTypePointer, {spv::StorageClassStorageBuffer, ssbo_struct})};
        cbuf = Result(spv::OpVariable, cbuf_block, {spv::StorageClassUniform});
        Op(spv::OpDecorate, {cbuf, spv::DecorationBinding, 0});
        for (u32 binding = 0; binding <= Results; ++binding) {
            ssbos.push_back(
                Result(spv::OpVariable, ssbo_block, {spv::StorageClassStorageBuffer}));
            Op(spv::OpDecorate, {ssbos.back(), spv::DecorationBinding, 100 + binding});
        }
        largest = Result(spv::OpConstant, type_u64, {~0U, ~0U});
        align = Result(spv::OpConstant, type_u64, {~(Alignment - 1), ~0U});
        const u32 null{Const(0xdead)};
        for (u32 value = 0; value < 80; ++value) {
            (void)Const(value);
        }
        for (const Read& read : reads) {
            (void)Const(static_cast<u32>(read.offset));
            (void)Const(static_cast<u32>(read.offset >> 32));
            (void)Const(0x10'0040 + static_cast<u32>(&read - reads.data()) * 0x40);
        }
        (void)Const(~0U);
        (void)Const(~(Alignment - 1));

        std::vector<u32> bound;
        for (u32 index = 0; index < buffers.size(); ++index) {
            if (std::ranges::find(unbound, index) == unbound.end()) {
                bound.push_back(index);
            }
        }
        EmitSearch(bound, shape, null);
        EmitMain(reads, shape);
        words[3] = next;
    }

    std::vector<u32> words;

private:
    constexpr void Op(spv::Op op, std::initializer_list<u32> operands) {
        words.push_back(static_cast<u32>((operands.size() + 1) << 16) | op);
        words.insert(words.end(), operands.begin(), operands.end());
    }
    constexpr u32 Result1(spv::Op op, std::initializer_list<u32> operands) {
        words.push_back(static_cast<u32>((operands.size() + 2) << 16) | op);
        words.push_back(next);
        words.insert(words.end(), operands.begin(), operands.end());
        return next++;
    }
    constexpr u32 Result(spv::Op op, u32 type, std::initializer_list<u32> operands) {
        words.push_back(static_cast<u32>((operands.size() + 3) << 16) | op);
        words.push_back(type);
        words.push_back(next);
        words.insert(words.end(), operands.begin(), operands.end());
        return next++;
    }
    constexpr u32 Const(u32 value) {
        for (const auto& [known, id] : constants) {
            if (known == value) {
                return id;
            }
        }
        const u32 id{Result(spv::OpConstant, type_u32, {value})};
        constants.emplace_back(value, id);
        return id;
    }

    /// The low and the high word of a buffer's pointer.
    constexpr std::pair<u32, u32> PointerHalves(const Buffer& buffer) {
        const u32 words_{PointerWords(buffer)};
        if (buffer.in_table) {
            return table_words;
        }
        const u32 low{Result(spv::OpCompositeExtract, type_u32, {words_, 0})};
        return {low, Result(spv::OpCompositeExtract, type_u32, {words_, 1})};
    }
    /// Both words of a buffer's pointer, as EmitContext's base_address reads them.
    constexpr u32 PointerWords(const Buffer& buffer) {
        const u32 slot{buffer.in_table ? buffers[Table].offset : buffer.offset};
        const u32 chain{
            Result(spv::OpAccessChain, pointer_cbuf, {cbuf, Const(0), Const(slot / 8)})};
        const u32 held{Result(spv::OpLoad, type_words, {chain})};
        if (!buffer.in_table) {
            return held;
        }
        const u32 low{Result(spv::OpCompositeExtract, type_u32, {held, 0})};
        const u32 rest{Result(spv::OpBitwiseAnd, type_u32, {low, Const(Alignment - 1)})};
        const u32 byte{Result(spv::OpIAdd, type_u32, {rest, Const(buffer.offset)})};
        const u32 index{Result(spv::OpShiftRightLogical, type_u32, {byte, Const(2)})};
        const u32 after{Result(spv::OpIAdd, type_u32, {index, Const(1)})};
        const u32 high_word{TableWord(after)};
        const u32 low_word{TableWord(index)};
        table_words = {low_word, high_word};
        return Result(spv::OpCompositeConstruct, type_words, {low_word, high_word});
    }
    constexpr u32 TableWord(u32 index) {
        const u32 chain{
            Result(spv::OpAccessChain, pointer_ssbo, {ssbos[Table], Const(0), index})};
        return Result(spv::OpLoad, type_u32, {chain});
    }

    constexpr void EmitSearch(std::span<const u32> bound, Shape shape, u32 null) {
        search = Result(spv::OpFunction, type_u32, {0, type_u32});
        const u32 address{Result(spv::OpFunctionParameter, type_u64, {})};
        (void)Result1(spv::OpLabel, {});
        std::vector<u32> bases;
        u32 best{Const(~0U)};
        u32 best_distance{largest};
        for (u32 index = 0; index < bound.size(); ++index) {
            const u32 pointer{
                Result(spv::OpBitcast, type_u64, {PointerWords(buffers[bound[index]])})};
            const u32 base{Result(spv::OpBitwiseAnd, type_u64, {pointer, align})};
            bases.push_back(base);
            const u32 distance{Result(spv::OpISub, type_u64, {address, base})};
            const u32 closer{Result(
                shape == Shape::Farthest ? spv::OpUGreaterThanEqual : spv::OpULessThan, type_bool,
                {distance, best_distance})};
            const u32 below{Result(spv::OpUGreaterThanEqual, type_bool, {address, base})};
            const u32 better{
                shape == Shape::BelowOnly ? below
                : shape == Shape::FirstHolder
                    ? Result(spv::OpLogicalAnd, type_bool, {below, below})
                    : Result(spv::OpLogicalAnd, type_bool, {below, closer})};
            best_distance = Result(spv::OpSelect, type_u64, {better, distance, best_distance});
            best = Result(spv::OpSelect, type_u32, {better, Const(index), best});
        }
        for (u32 index = 0; index < bound.size(); ++index) {
            const u32 found{Result(spv::OpIEqual, type_bool, {best, Const(index)})};
            const u32 inside{next++};
            const u32 outside{next++};
            Op(spv::OpSelectionMerge, {outside, 0});
            Op(spv::OpBranchConditional, {found, inside, outside});
            Op(spv::OpLabel, {inside});
            const u32 distance{Result(spv::OpISub, type_u64, {address, bases[index]})};
            const u32 offset{Result(spv::OpUConvert, type_u32, {distance})};
            const u32 element{Result(spv::OpShiftRightLogical, type_u32, {offset, Const(2)})};
            const u32 chain{Result(spv::OpAccessChain, pointer_ssbo,
                                   {ssbos[bound[index]], Const(0), element})};
            const u32 value{Result(spv::OpLoad, type_u32, {chain})};
            Op(spv::OpReturnValue, {value});
            Op(spv::OpLabel, {outside});
        }
        Op(spv::OpReturnValue, {null});
        Op(spv::OpFunctionEnd, {});
    }

    constexpr void Store(u32 buffer, u32 index, u32 value) {
        const u32 chain{
            Result(spv::OpAccessChain, pointer_ssbo, {ssbos[buffer], Const(0), Const(index)})};
        Op(spv::OpStore, {chain, value});
    }

    constexpr void EmitMain(std::span<const Read> reads, Shape shape) {
        (void)Result(spv::OpFunction, type_void, {0, type_void});
        u32 block{Result1(spv::OpLabel, {})};
        const u32 merge{next++};
        const u32 again{next++};
        if (shape == Shape::LoopHeader) {
            const u32 header{next++};
            Op(spv::OpBranch, {header});
            Op(spv::OpLabel, {header});
            block = header;
        }
        u32 last{};
        for (u32 index = 0; index < reads.size(); ++index) {
            const Read& read{reads[index]};
            const u32 low_offset{Const(static_cast<u32>(read.offset))};
            const u32 high_offset{Const(static_cast<u32>(read.offset >> 32))};
            u32 address{};
            if (read.buffer == Read::NoPointer) {
                address = Result(spv::OpBitcast, type_u64,
                                 {Result(spv::OpCompositeConstruct, type_words,
                                         {low_offset, high_offset})});
            } else {
                // A 64-bit addition in 32-bit halves, as the recompiler emits it
                const auto [low, high]{PointerHalves(buffers[read.buffer])};
                const u32 sum{Result(spv::OpIAddCarry, type_pair, {low, low_offset})};
                const u32 sum_low{Result(spv::OpCompositeExtract, type_u32, {sum, 0})};
                const u32 carry{Result(spv::OpCompositeExtract, type_u32, {sum, 1})};
                const u32 with{Result(spv::OpIAdd, type_u32, {high, high_offset})};
                const u32 sum_high{Result(spv::OpIAdd, type_u32, {with, carry})};
                address = Result(
                    spv::OpBitcast, type_u64,
                    {Result(spv::OpCompositeConstruct, type_words, {sum_low, sum_high})});
            }
            last = Result(spv::OpFunctionCall, type_u32, {search, address});
            if (shape == Shape::LoopHeader) {
                continue; // The merge ends the block
            }
            Store(Results, 1000 + index, last);
            if (shape == Shape::TableWrite) {
                // The low word of buffer 4's pointer: a little further than before
                Store(Table, 1, Const(0x10'0040 + index * 0x40));
            }
        }
        if (shape == Shape::LoopHeader) {
            const u32 stop{Result(spv::OpIEqual, type_bool, {Const(1), Const(1)})};
            Op(spv::OpLoopMerge, {merge, again, 0});
            Op(spv::OpBranchConditional, {stop, merge, again});
            Op(spv::OpLabel, {again});
            Op(spv::OpBranch, {block});
            Op(spv::OpLabel, {merge});
            Store(Results, 1000, last);
        } else if (shape == Shape::ReadsLater) {
            const u32 yes{Result(spv::OpIEqual, type_bool, {Const(1), Const(1)})};
            Op(spv::OpSelectionMerge, {merge, 0});
            Op(spv::OpBranchConditional, {yes, merge, again});
            Op(spv::OpLabel, {again});
            Op(spv::OpBranch, {merge});
            Op(spv::OpLabel, {merge});
            const u32 value{Result(spv::OpPhi, type_u32, {last, block, Const(7), again})};
            Store(Results, 2000, value);
        }
        Op(spv::OpReturn, {});
        Op(spv::OpFunctionEnd, {});
    }

    std::vector<Buffer> buffers;
    std::vector<std::pair<u32, u32>> constants;
    std::vector<u32> ssbos;
    std::pair<u32, u32> table_words{}; ///< Of the last pointer read from the table
    u32 next{1};
    u32 cbuf{};
    u32 search{};
    u32 largest{};
    u32 align{};
    u32 type_void{};
    u32 type_bool{};
    u32 type_u32{};
    u32 type_u64{};
    u32 type_words{};
    u32 type_pair{};
    u32 pointer_cbuf{};
    u32 pointer_ssbo{};
};

/// Runs a program. A buffer word that nothing wrote reads as a value naming the buffer and the
/// index, so a load from another place always shows. Two 32-bit words are one 64-bit value.
class Machine {
public:
    constexpr Machine(std::span<const u32> code_, std::span<const Buffer> buffers, u32 bytes)
        : code{code_}, length{bytes}, value(code_[3]), place(code_[3]) {
        const u64 table{buffers[Table].pointer};
        for (const Buffer& buffer : buffers) {
            if (buffer.in_table) {
                const u64 at{((table & (Alignment - 1)) + buffer.offset) / 4};
                Write(100 + Table, at, static_cast<u32>(buffer.pointer));
                Write(100 + Table, at + 1, static_cast<u32>(buffer.pointer >> 32));
            } else {
                cbuf.emplace_back(buffer.offset / 8, buffer.pointer);
            }
        }
        size_t main{};
        for (size_t at = 5; at < code.size(); at += code[at] >> 16) {
            switch (static_cast<spv::Op>(code[at] & 0xffff)) {
            case spv::OpLabel:
                place[code[at + 1]] = at;
                break;
            case spv::OpFunction:
                place[code[at + 2]] = at;
                main = at;
                break;
            case spv::OpConstant:
                value[code[at + 2]] =
                    code[at + 3] | ((code[at] >> 16) == 5 ? u64{code[at + 4]} << 32 : 0);
                break;
            case spv::OpDecorate:
                value[code[at + 1]] = code[at + 3]; // A variable's value is its binding
                break;
            default:
                break;
            }
        }
        memory_before = memory.size();
        (void)Call(main);
    }

    struct Word {
        u64 where;
        u32 value;
        constexpr bool operator==(const Word&) const = default;
    };
    /// Everything main wrote
    [[nodiscard]] constexpr std::vector<Word> Written() const {
        return {memory.begin() + static_cast<ptrdiff_t>(memory_before), memory.end()};
    }
    u32 calls{};

private:
    constexpr void Write(u64 binding, u64 index, u32 word) {
        memory.push_back({binding << 40 | index, word});
    }
    constexpr u32 Read(u64 where) const {
        for (size_t index = memory.size(); index-- > 0;) {
            if (memory[index].where == where) {
                return memory[index].value;
            }
        }
        return static_cast<u32>((where >> 40) * 0x01000193 + where * 16 + 5);
    }

    constexpr u64 Call(size_t at) {
        u32 block{};
        u32 before{};
        for (at += code[at] >> 16;; at += code[at] >> 16) {
            const auto word{[&](size_t index) { return code[at + index]; }};
            const auto operand{[&](size_t index) { return value[code[at + index]]; }};
            const auto jump{[&](u32 label) {
                before = block;
                at = place[label];
                block = label;
            }};
            u64* const result{(code[at] >> 16) > 2 ? &value[word(2) < value.size() ? word(2) : 0]
                                                   : nullptr};
            switch (static_cast<spv::Op>(code[at] & 0xffff)) {
            case spv::OpLabel:
                block = word(1);
                break;
            case spv::OpBranch:
                jump(word(1));
                break;
            case spv::OpBranchConditional:
                jump(operand(1) != 0 ? word(2) : word(3));
                break;
            case spv::OpPhi:
                *result = word(4) == before ? operand(3) : word(6) == before ? operand(5) : ~u64{0};
                break;
            case spv::OpFunctionCall: {
                ++calls;
                const size_t function{place[word(3)]};
                value[code[function + 5 + 2]] = operand(4); // Its parameter
                const u64 returned{Call(function + 5)};
                *result = returned;
                break;
            }
            case spv::OpReturnValue:
                return operand(1);
            case spv::OpReturn:
                return 0;
            case spv::OpAccessChain:
                *result = operand(3) << 40 | (operand(5) & 0xffffffff);
                break;
            case spv::OpLoad:
                *result = operand(3) >> 40 == 0 ? Cbuf(operand(3)) : Read(operand(3));
                break;
            case spv::OpStore:
                memory.push_back({operand(1), static_cast<u32>(operand(2))});
                break;
            case spv::OpArrayLength:
                *result = length / 4;
                break;
            case spv::OpCompositeConstruct:
                *result = operand(3) | operand(4) << 32;
                break;
            case spv::OpCompositeExtract:
                *result = word(4) == 0 ? operand(3) & 0xffffffff : operand(3) >> 32;
                break;
            case spv::OpIAddCarry:
                *result = operand(3) + operand(4); // The sum below, the carry above
                break;
            case spv::OpBitcast:
                *result = operand(3);
                break;
            case spv::OpUConvert:
                *result = operand(3) & 0xffffffff; // Down to 32 bits, or up from them
                break;
            case spv::OpIAdd: // Only 32-bit ones here
                *result = (operand(3) + operand(4)) & 0xffffffff;
                break;
            case spv::OpISub: // Only 64-bit ones here
                *result = operand(3) - operand(4);
                break;
            case spv::OpSNegate:
                *result = 0 - operand(3);
                break;
            case spv::OpNot:
                *result = ~operand(3);
                break;
            case spv::OpBitwiseAnd:
            case spv::OpLogicalAnd:
                *result = operand(3) & operand(4);
                break;
            case spv::OpShiftRightLogical:
                *result = operand(3) >> operand(4);
                break;
            case spv::OpShiftLeftLogical:
                *result = operand(3) << operand(4);
                break;
            case spv::OpULessThan:
                *result = operand(3) < operand(4);
                break;
            case spv::OpUGreaterThanEqual:
                *result = operand(3) >= operand(4);
                break;
            case spv::OpIEqual:
                *result = operand(3) == operand(4);
                break;
            case spv::OpSelect:
                *result = operand(3) != 0 ? operand(4) : operand(5);
                break;
            default:
                break; // Merges
            }
        }
    }
    constexpr u64 Cbuf(u64 index) const {
        for (const auto& [slot, pointer] : cbuf) {
            if (slot == index) {
                return pointer;
            }
        }
        return 0;
    }

    std::span<const u32> code;
    u32 length;
    std::vector<u64> value;
    std::vector<size_t> place;
    std::vector<std::pair<u64, u64>> cbuf;
    std::vector<Word> memory;
    size_t memory_before{};
};

struct Outcome {
    bool changed{};
    bool same{};       ///< Both programs wrote the same
    u32 calls{};       ///< Searches the changed program still ran
    u32 control{};     ///< The search's function control afterwards
    Stats stats;
};

constexpr Outcome Try(std::span<const Buffer> buffers, std::span<const Read> reads,
                      Shape shape = Shape::Closest, Limit limit = Limit::Exact,
                      std::span<const u32> unbound = {}, u32 bytes = 0x1000) {
    const Program program{buffers, reads, shape, unbound};
    Outcome outcome;
    const std::vector<u32> changed{Rewrite(program.words, limit, outcome.stats)};
    outcome.changed = !changed.empty();
    if (!outcome.changed) {
        return outcome;
    }
    const Machine before{program.words, buffers, bytes};
    const Machine after{changed, buffers, bytes};
    outcome.same = before.Written() == after.Written() && !before.Written().empty();
    outcome.calls = after.calls;
    for (size_t at = 5; at < changed.size(); at += changed[at] >> 16) {
        if ((changed[at] & 0xffff) == spv::OpFunction) {
            outcome.control = changed[at + 3];
            break;
        }
    }
    return outcome;
}

/// Buffers 0..2 in the constant buffer, 3 the table, 4..6 in the table.
constexpr std::array<Buffer, 7> Layout(u64 p0, u64 p1, u64 p2, u64 p3, u64 p4, u64 p5, u64 p6) {
    return {{{false, 0x40, p0},
             {false, 0x48, p1},
             {false, 0x50, p2},
             {false, 0x58, p3},
             {true, 0x0, p4},
             {true, 0x8, p5},
             {true, 0x10, p6}}};
}

constexpr auto Apart{Layout(0x21'0000'1000, 0x21'0001'0000, 0x21'0002'0000, 0x21'0003'0004,
                            0x21'0010'0000, 0x21'0020'0000, 0x21'0030'0000)};

constexpr bool NearestBufferNeedsNoSearch() {
    const std::array reads{Read{0, 0}, Read{4, 0x40}, Read{5, 0xfffc}, Read{4, 0x44}, Read{6, 4}};
    const Outcome o{Try(Apart, reads)};
    return o.changed && o.same && o.calls == 0 && o.stats.calls == 5 && o.stats.direct == 5 &&
           (o.control & spv::FunctionControlDontInlineMask) != 0;
}

constexpr bool AnotherBufferBetweenIsStillFound() {
    // Past the next base, below the own one, before every buffer, past 4 GiB
    const std::array reads{Read{0, 0x1'0000}, Read{4, ~u64{0} - 3}, Read{0, ~u64{0} - 0x1fff},
                           Read{6, 0x1'0000'0040}, Read{5, 0x10'0000}};
    const Outcome o{Try(Apart, reads)};
    return o.changed && o.same && o.stats.direct == 5 && o.calls == 4;
}

constexpr bool AnAddressBelowEveryBufferFindsNone() {
    // Buffer 6 has the highest base, so only the wrap past 0 limits it.
    const std::array reads{Read{6, ~u64{0} - 0xffff'ffff}};
    const Outcome o{Try(Apart, reads)};
    return o.changed && o.same && o.calls == 1;
}

constexpr bool OfEqualBasesTheFirstIsDirect() {
    constexpr auto equal{Layout(0x21'0000'1000, 0x21'0000'1000, 0x21'0002'0000, 0x21'0003'0004,
                                0x21'0010'0000, 0x21'0020'0000, 0x21'0030'0000)};
    const std::array first{Read{0, 0x20}};
    const std::array second{Read{1, 0x20}};
    const Outcome a{Try(equal, first)};
    const Outcome b{Try(equal, second)};
    return a.same && a.calls == 0 && b.same && b.calls == 1;
}

/// Every pair of reads over bases that are equal, null, neighbours or at the top of the range.
constexpr bool SameResultOnAwkwardBases(u32 round) {
    constexpr std::array<u64, 7> pool{0,
                                      0x10,
                                      0x21'0000'1000,
                                      0x21'0000'1010,
                                      0x21'0000'1018, // Not aligned: the base is 0x...1010
                                      0x21'0000'2000,
                                      ~u64{0} - 0xfff};
    constexpr std::array<u64, 8> offsets{0,    4,          0xc,           0x10,
                                         0xff0, 0x1000, ~u64{0} - 3, ~u64{0} - 0xf};
    u32 seed{round * 7919 + 1};
    const auto pick{[&seed](size_t count) {
        seed = seed * 1103515245 + 12345;
        return (seed >> 16) % count;
    }};
    const auto buffers{Layout(pool[pick(7)], pool[pick(7)], pool[pick(7)], 0x21'0000'3004,
                              pool[pick(7)], pool[pick(7)], pool[pick(7)])};
    std::array<Read, 6> reads{};
    for (Read& read : reads) {
        read = {static_cast<u32>(pick(7)), offsets[pick(8)]};
    }
    const Outcome o{Try(buffers, reads)};
    return o.changed && o.same && o.stats.direct == 6;
}

constexpr bool AWrittenTableIsReadAgain() {
    const std::array reads{Read{4, 0}, Read{4, 0}, Read{4, 0}};
    const Outcome o{Try(Apart, reads, Shape::TableWrite)};
    return o.changed && o.same && o.stats.direct == 3;
}

constexpr bool APhiFollowsTheSplitBlock() {
    const std::array reads{Read{4, 0}, Read{0, 0x1'0000}};
    const Outcome o{Try(Apart, reads, Shape::ReadsLater)};
    return o.changed && o.same && o.calls == 1;
}

constexpr bool WhatItCannotFollowStays() {
    const std::array none{Read{Read::NoPointer, 0x21'0000'1000}, Read{0, 0}};
    const Outcome no_pointer{Try(Apart, none)};
    const std::array<u32, 1> unbound{2};
    const std::array missing{Read{2, 0}, Read{0, 0}};
    const Outcome no_buffer{Try(Apart, missing, Shape::Closest, Limit::Exact, unbound)};
    const std::array one{Read{0, 0}};
    const Outcome header{Try(Apart, one, Shape::LoopHeader)};
    const auto unknown{[&one](Shape shape) {
        const Outcome other{Try(Apart, one, shape)};
        return !other.changed && other.stats.searches == 0;
    }};
    return no_pointer.same && no_pointer.stats.no_pointer == 1 && no_pointer.stats.direct == 1 &&
           (no_pointer.control & spv::FunctionControlDontInlineMask) == 0 && no_buffer.same &&
           no_buffer.stats.no_buffer == 1 && no_buffer.stats.direct == 1 && !header.changed &&
           header.stats.loop_header == 1 && unknown(Shape::FirstHolder) &&
           unknown(Shape::BelowOnly) && unknown(Shape::Farthest);
}

constexpr bool TheBindingLimitStopsAtItsEnd() {
    // 0x1000 bytes are bound: the first stays in buffer 0, the second is past its end.
    const std::array inside{Read{0, 0xffc}};
    const std::array outside{Read{0, 0x1000}};
    const Outcome a{Try(Apart, inside, Shape::Closest, Limit::Binding)};
    const Outcome b{Try(Apart, outside, Shape::Closest, Limit::Binding)};
    return a.same && a.calls == 0 && b.same && b.calls == 1;
}

} // Anonymous namespace

TEST_CASE("Direct routes: the nearest buffer is loaded without a search", "[video_core]") {
    REQUIRE(NearestBufferNeedsNoSearch());
}

TEST_CASE("Direct routes: a buffer in between is still the one read", "[video_core]") {
    REQUIRE(AnotherBufferBetweenIsStillFound());
}

TEST_CASE("Direct routes: an address below every buffer finds none", "[video_core]") {
    REQUIRE(AnAddressBelowEveryBufferFindsNone());
}

TEST_CASE("Direct routes: of equal bases the first is loaded directly", "[video_core]") {
    REQUIRE(OfEqualBasesTheFirstIsDirect());
}

TEST_CASE("Direct routes: equal, null and wrapping bases give the search's result",
          "[video_core]") {
    for (u32 round = 0; round < 2000; ++round) {
        CAPTURE(round);
        REQUIRE(SameResultOnAwkwardBases(round));
    }
}

TEST_CASE("Direct routes: a table written in between is read again", "[video_core]") {
    REQUIRE(AWrittenTableIsReadAgain());
}

TEST_CASE("Direct routes: a phi names the last part of a split block", "[video_core]") {
    REQUIRE(APhiFollowsTheSplitBlock());
}

TEST_CASE("Direct routes: what cannot be followed keeps its search", "[video_core]") {
    REQUIRE(WhatItCannotFollowStays());
}

TEST_CASE("Direct routes: the binding limit ends with the binding", "[video_core]") {
    REQUIRE(TheBindingLimitStopsAtItsEnd());
}

TEST_CASE("Direct routes: broken or plain SPIR-V is left alone", "[video_core]") {
    Stats stats;
    const std::array<u32, 5> empty{spv::MagicNumber, 0x10600, 0, 1, 0};
    REQUIRE(Rewrite(empty, Limit::Exact, stats).empty());
    REQUIRE(Rewrite({}, Limit::Exact, stats).empty());
    const std::array one{Read{0, 0}};
    std::vector<u32> cut{Program{Apart, one}.words};
    cut.resize(cut.size() - 3);
    REQUIRE(Rewrite(cut, Limit::Exact, stats).empty());
}
