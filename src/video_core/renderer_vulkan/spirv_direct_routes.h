// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <spirv/unified1/spirv.hpp>

#include "common/common_types.h"

/// HEADCHI_ROUTE_DIRECT: a guest load through a 64-bit address becomes a call of a search function
/// (EmitContext::DefineGlobalMemoryFunctions). It takes the bound storage buffer whose base is the
/// closest one at or below the address, and loads from that one. Where the address starts from a
/// pointer whose buffer is bound (pointer + offset, the pointer in a constant buffer or in a table
/// a constant buffer points at), the buffer to expect is known beforehand. This replaces such a
/// call, in finished SPIR-V, with the load from that buffer behind one compare.
///
/// Limit::Exact: the compare passes exactly when the search would pick that buffer. With B the
/// buffer's base and d = address - B modulo 2^64, the search picks it when B <= address and no
/// other base lies in (B, address], nor an equal one earlier in its list. For a base C, the
/// distance C - B modulo 2^64 is at most d exactly when C lies between B and the address going
/// up, past the wrap at 2^64 included; an address below B has wrapped, and so passed 0, which is
/// why 0 - B is a limit too. So d < min(0 - B, C - B for every other base) is that condition.
/// Otherwise the old call runs. The result is the one the search gives, whatever the addresses.
///
/// constexpr throughout: the tests run it while they compile.
namespace Vulkan::DirectRoutes {

/// Counts up whenever Rewrite gives other code than before: pipelines prepared with the older code
/// are then prepared once more.
inline constexpr u32 Version = 1;

/// What HEADCHI_ROUTE_DIRECT=`mode` adds to the stamps of prepared pipelines, which the driver has
/// to compile again when the code it gets changes. 0 when off: those stamps stay what they were.
constexpr u32 Stamp(u32 mode) {
    return mode == 0 ? 0 : Version * 4 + mode;
}

/// The same as a part of a stamp's line.
inline std::string StampText(u32 stamp) {
    return stamp == 0 ? std::string{} : " route-direct " + std::to_string(stamp);
}

struct Stats {
    u32 searches{};    ///< Search functions of the program
    u32 calls{};       ///< Calls of them
    u32 direct{};      ///< Calls replaced
    u32 no_pointer{};  ///< Kept: the address starts from no pointer this can follow
    u32 no_buffer{};   ///< Kept: its pointer's buffer is not bound, or two pointers fit
    u32 loop_header{}; ///< Kept: its block holds a loop's merge and cannot be split
};

/// Up to where a load may take its pointer's own buffer without the search.
enum class Limit {
    Exact,   ///< Up to the next base: always the buffer the search picks
    Binding, ///< Up to the end of the binding: with another buffer bound between the pointer and
             ///< the address, this one is read where the search reads that one (or, past that
             ///< one's end, zeros). The guest bytes are the same.
};

namespace Detail {

/// Where a 64-bit pointer is held: byte `offset` of the table (storage buffer `table`) that the
/// pointer at byte `cbuf_offset` of uniform buffer `cbuf` points at; without a table, `offset` is
/// 0 and the pointer is the constant buffer's own.
struct Pointer {
    u32 table{~0U};
    u32 cbuf{};
    u32 cbuf_offset{};
    u32 offset{};
    constexpr bool operator==(const Pointer&) const = default;
    [[nodiscard]] constexpr bool InTable() const {
        return table != ~0U;
    }
    /// The same place `bytes` further.
    [[nodiscard]] constexpr Pointer Next(u32 bytes) const {
        Pointer next{*this};
        (InTable() ? next.offset : next.cbuf_offset) += bytes;
        return next;
    }
};

class Module {
public:
    struct Function {
        size_t begin; ///< OpFunction
        size_t end;   ///< OpFunctionEnd
    };

    constexpr explicit Module(std::span<const u32> code) : words{code} {
        if (words.size() < 5 || words[0] != spv::MagicNumber || words[3] > words.size()) {
            return;
        }
        place.resize(words[3]);
        binding.resize(words[3], ~0U);
        size_t begin{};
        for (size_t at = 5; at < words.size(); at += Count(at)) {
            if (Count(at) == 0 || Count(at) > words.size() - at) {
                return;
            }
            const size_t result{ResultWord(OpAt(at))};
            if (result != 0) {
                if (Count(at) <= result || words[at + result] >= place.size()) {
                    return;
                }
                place[words[at + result]] = at;
            }
            switch (OpAt(at)) {
            case spv::OpDecorate:
                if (Count(at) == 4 && words[at + 2] == spv::DecorationBinding &&
                    words[at + 1] < binding.size()) {
                    binding[words[at + 1]] = words[at + 3];
                }
                break;
            case spv::OpFunction:
                begin = at;
                break;
            case spv::OpFunctionEnd:
                functions.push_back({begin, at});
                break;
            default:
                break;
            }
        }
        valid = !functions.empty();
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
    /// Where `id` is defined; 0 for an id that ResultWord does not list.
    [[nodiscard]] constexpr size_t Place(u32 id) const {
        return id < place.size() ? place[id] : 0;
    }
    [[nodiscard]] constexpr bool Is(u32 id, spv::Op op) const {
        return Place(id) != 0 && OpAt(Place(id)) == op;
    }
    /// Operand `index` after the type and the result.
    [[nodiscard]] constexpr u32 Operand(u32 id, size_t index) const {
        return Word(Place(id), index + 3);
    }
    [[nodiscard]] constexpr size_t Operands(u32 id) const {
        return Count(Place(id)) - 3;
    }
    [[nodiscard]] constexpr std::optional<u32> Constant(u32 id) const {
        if (!Is(id, spv::OpConstant) || Operands(id) != 1) {
            return std::nullopt;
        }
        return Operand(id, 0);
    }
    /// The binding of the buffer an access chain is into, if it is a plain element of the buffer's
    /// one array and the buffer is of that storage class.
    [[nodiscard]] constexpr std::optional<u32> BufferOf(u32 chain, spv::StorageClass storage) const {
        if (!Is(chain, spv::OpAccessChain) || Operands(chain) != 3) {
            return std::nullopt;
        }
        const u32 variable{Operand(chain, 0)};
        if (!Is(variable, spv::OpVariable) || Operand(variable, 0) != static_cast<u32>(storage) ||
            binding[variable] == ~0U) {
            return std::nullopt;
        }
        return binding[variable];
    }
    /// Size of the scalar or vector an access chain points at.
    [[nodiscard]] constexpr u32 ElementBytes(u32 chain) const {
        const size_t pointer{Place(Word(Place(chain), 1))};
        u32 type{pointer != 0 ? Word(pointer, 3) : 0};
        u32 components{1};
        if (Is(type, spv::OpTypeVector)) {
            components = Word(Place(type), 3);
            type = Word(Place(type), 2);
        }
        return Is(type, spv::OpTypeInt) || Is(type, spv::OpTypeFloat)
                   ? Word(Place(type), 2) / 8 * components
                   : 0;
    }

    /// The word of the result id, for the instructions this has to know. The others stay unknown,
    /// and an address made with them keeps its search.
    [[nodiscard]] static constexpr size_t ResultWord(spv::Op op) {
        switch (op) {
        case spv::OpTypeBool:
        case spv::OpTypeInt:
        case spv::OpTypeFloat:
        case spv::OpTypeVector:
        case spv::OpTypePointer:
            return 1;
        case spv::OpConstant:
        case spv::OpVariable:
        case spv::OpFunction:
        case spv::OpLoad:
        case spv::OpAccessChain:
        case spv::OpCompositeConstruct:
        case spv::OpCompositeExtract:
        case spv::OpUConvert:
        case spv::OpBitcast:
        case spv::OpIAdd:
        case spv::OpISub:
        case spv::OpIAddCarry:
        case spv::OpBitwiseAnd:
        case spv::OpShiftRightLogical:
        case spv::OpLogicalAnd:
        case spv::OpSelect:
        case spv::OpIEqual:
        case spv::OpUGreaterThanEqual:
        case spv::OpULessThan:
            return 2;
        default:
            return 0;
        }
    }

    std::span<const u32> words;
    std::vector<size_t> place;
    std::vector<u32> binding; ///< By variable
    std::vector<Function> functions;
    bool valid{};
};

/// `id` = x + constant: x and the constant.
constexpr std::pair<u32, u32> SplitConstant(const Module& m, u32 id) {
    if (m.Is(id, spv::OpIAdd)) {
        if (const auto value{m.Constant(m.Operand(id, 1))}) {
            return {m.Operand(id, 0), *value};
        }
        if (const auto value{m.Constant(m.Operand(id, 0))}) {
            return {m.Operand(id, 1), *value};
        }
    }
    return {id, 0};
}

/// The access chain a 32-bit value is loaded through, and which word of the loaded vector it is.
constexpr std::optional<std::pair<u32, u32>> LoadedWord(const Module& m, u32 id) {
    u32 component{};
    if (m.Is(id, spv::OpCompositeExtract) && m.Operands(id) == 2) {
        component = m.Operand(id, 1);
        id = m.Operand(id, 0);
        if (m.Is(id, spv::OpLoad) && m.ElementBytes(m.Operand(id, 0)) < (component + 1) * 4) {
            return std::nullopt;
        }
    } else if (!m.Is(id, spv::OpLoad) || m.ElementBytes(m.Operand(id, 0)) != 4) {
        return std::nullopt;
    }
    if (!m.Is(id, spv::OpLoad)) {
        return std::nullopt;
    }
    return std::pair{m.Operand(id, 0), component};
}

/// `id` as a word of a constant buffer.
constexpr std::optional<Pointer> CbufWord(const Module& m, u32 id) {
    const auto word{LoadedWord(m, id)};
    if (!word) {
        return std::nullopt;
    }
    const auto cbuf{m.BufferOf(word->first, spv::StorageClassUniform)};
    const auto index{cbuf ? m.Constant(m.Operand(word->first, 2)) : std::nullopt};
    if (!index) {
        return std::nullopt;
    }
    return Pointer{.cbuf = *cbuf,
                   .cbuf_offset = *index * m.ElementBytes(word->first) + word->second * 4};
}

/// `id` as a word of a table. `mask`: what the buffers' bases are aligned down with. The index is
/// one of the two forms the emitter makes for byte `offset` behind the pointer:
/// ((pointer + offset) - (pointer & mask)) >> n, or ((pointer & ~mask) + offset) >> n.
constexpr std::optional<Pointer> TableWord(const Module& m, u32 id, u32 mask) {
    const auto word{LoadedWord(m, id)};
    if (!word) {
        return std::nullopt;
    }
    const auto table{m.BufferOf(word->first, spv::StorageClassStorageBuffer)};
    if (!table) {
        return std::nullopt;
    }
    const u32 size{m.ElementBytes(word->first)};
    const auto [index, elements]{SplitConstant(m, m.Operand(word->first, 2))};
    if (!m.Is(index, spv::OpShiftRightLogical)) {
        return std::nullopt;
    }
    const auto shift{m.Constant(m.Operand(index, 1))};
    if (!shift || *shift > 4 || (1U << *shift) != size) {
        return std::nullopt;
    }
    const u32 bytes{m.Operand(index, 0)};
    std::optional<Pointer> pointer;
    u32 offset{};
    if (m.Is(bytes, spv::OpISub)) {
        const auto [low, constant]{SplitConstant(m, m.Operand(bytes, 0))};
        const u32 base{m.Operand(bytes, 1)};
        if (!m.Is(base, spv::OpBitwiseAnd) || m.Constant(m.Operand(base, 1)) != mask) {
            return std::nullopt;
        }
        pointer = CbufWord(m, low);
        if (pointer != CbufWord(m, m.Operand(base, 0))) {
            return std::nullopt;
        }
        offset = constant;
    } else {
        const auto [low, constant]{SplitConstant(m, bytes)};
        if (!m.Is(low, spv::OpBitwiseAnd) || m.Constant(m.Operand(low, 1)) != ~mask) {
            return std::nullopt;
        }
        pointer = CbufWord(m, m.Operand(low, 0));
        offset = constant;
    }
    if (!pointer) {
        return std::nullopt;
    }
    pointer->table = *table;
    pointer->offset = offset + elements * size + word->second * 4;
    return pointer;
}

constexpr std::optional<Pointer> PointerWord(const Module& m, u32 id, u32 mask) {
    const auto word{CbufWord(m, id)};
    return word ? word : TableWord(m, id, mask);
}

/// (std::ranges::find does not build for a 16-byte type with this standard library.)
constexpr bool Contains(const std::vector<Pointer>& pointers, const Pointer& pointer) {
    return std::ranges::any_of(pointers, [&](const Pointer& other) { return other == pointer; });
}

/// Every pointer word among the 32-bit values that add up to `id`.
constexpr void AddedWords(const Module& m, u32 id, u32 mask, std::vector<Pointer>& out,
                          u32 depth = 0) {
    if (depth > 12) {
        return;
    }
    if (m.Is(id, spv::OpIAdd)) {
        AddedWords(m, m.Operand(id, 0), mask, out, depth + 1);
        AddedWords(m, m.Operand(id, 1), mask, out, depth + 1);
        return;
    }
    if (m.Is(id, spv::OpCompositeExtract) && m.Operands(id) == 2 && m.Operand(id, 1) == 0 &&
        m.Is(m.Operand(id, 0), spv::OpIAddCarry)) {
        const u32 sum{m.Operand(id, 0)};
        AddedWords(m, m.Operand(sum, 0), mask, out, depth + 1);
        AddedWords(m, m.Operand(sum, 1), mask, out, depth + 1);
        return;
    }
    if (const auto word{PointerWord(m, id, mask)}) {
        out.push_back(*word);
    }
}

/// The pointers a 64-bit address starts from, each once.
constexpr void PointersOf(const Module& m, u32 address, u32 mask, std::vector<Pointer>& out,
                          u32 depth = 0) {
    const auto add{[&out](const Pointer& pointer) {
        if (!Contains(out, pointer)) {
            out.push_back(pointer);
        }
    }};
    if (depth > 8) {
        return;
    }
    if (m.Is(address, spv::OpIAdd)) {
        PointersOf(m, m.Operand(address, 0), mask, out, depth + 1);
        PointersOf(m, m.Operand(address, 1), mask, out, depth + 1);
        return;
    }
    if (!m.Is(address, spv::OpBitcast)) {
        return;
    }
    const u32 value{m.Operand(address, 0)};
    if (m.Is(value, spv::OpCompositeConstruct) && m.Operands(value) == 2) {
        std::vector<Pointer> low;
        std::vector<Pointer> high;
        AddedWords(m, m.Operand(value, 0), mask, low);
        AddedWords(m, m.Operand(value, 1), mask, high);
        for (const Pointer& word : low) {
            if (Contains(high, word.Next(4))) {
                add(word);
            }
        }
        return;
    }
    if (m.Is(value, spv::OpLoad) && m.ElementBytes(m.Operand(value, 0)) == 8) {
        const u32 chain{m.Operand(value, 0)};
        const auto cbuf{m.BufferOf(chain, spv::StorageClassUniform)};
        const auto index{cbuf ? m.Constant(m.Operand(chain, 2)) : std::nullopt};
        if (index) {
            add({.cbuf = *cbuf, .cbuf_offset = *index * 8});
        }
    }
}

/// One buffer a search can load from, with the search's own instructions for it.
struct Candidate {
    Pointer pointer;
    u32 base{};     ///< The aligned base address
    u32 variable{};
    u32 shift{};    ///< The id of log2 of the element size
    u32 distance{}; ///< address - base
    u32 chain{};    ///< The access chain of the load
};

struct Search {
    u32 id{};
    u32 type{};
    u32 address{};
    size_t begin{};
    u32 mask{};
    std::vector<Candidate> candidates; ///< In the search's order: of equal bases the first wins
};

/// Whether `base` is one pointer aligned down; fills in the pointer and the alignment's mask.
constexpr bool ParseBase(const Module& m, u32 base, Pointer& pointer, u32& mask) {
    if (!m.Is(base, spv::OpBitwiseAnd)) {
        return false;
    }
    const u32 address{m.Operand(base, 0)};
    const u32 constant{m.Operand(base, 1)};
    if (!m.Is(constant, spv::OpConstant) || m.Operands(constant) != 2 ||
        m.Operand(constant, 1) != ~0U || !m.Is(address, spv::OpBitcast)) {
        return false;
    }
    mask = m.Operand(constant, 0);
    // Exactly one pointer, nothing added to it: then the copied instructions are ones clone knows.
    const u32 words{m.Operand(address, 0)};
    if (m.Is(words, spv::OpCompositeConstruct)) {
        const auto low{PointerWord(m, m.Operand(words, 0), mask)};
        const auto high{PointerWord(m, m.Operand(words, 1), mask)};
        if (m.Operands(words) != 2 || !low || !high || low->Next(4) != *high) {
            return false;
        }
        pointer = *low;
        return true;
    }
    std::vector<Pointer> found;
    PointersOf(m, address, mask, found);
    if (found.size() != 1) {
        return false;
    }
    pointer = found.front();
    return true;
}

/// Reads the function at `f` as a load from the closest base, instruction by instruction; false if
/// it is anything else (the search by NVN sizes, the shared search, stores, atomics).
constexpr bool ParseSearch(const Module& m, const Module::Function& f, Search& search) {
    search.id = m.Word(f.begin, 2);
    search.type = m.Word(f.begin, 1);
    search.begin = f.begin;
    size_t at{f.begin + m.Count(f.begin)};
    const auto next{[&](spv::Op op) {
        const size_t here{at};
        if (at >= f.end || m.OpAt(at) != op) {
            return size_t{0};
        }
        at += m.Count(at);
        return here;
    }};
    const size_t parameter{next(spv::OpFunctionParameter)};
    if (parameter == 0 || next(spv::OpLabel) == 0) {
        return false;
    }
    search.address = m.Word(parameter, 2);
    // The bases and the selection: only instructions without a side effect, up to the branches.
    size_t branch{};
    for (; at < f.end && branch == 0; at += m.Count(at)) {
        if (m.OpAt(at) == spv::OpSelectionMerge) {
            branch = at;
        } else if (Module::ResultWord(m.OpAt(at)) != 2) {
            return false;
        }
    }
    if (branch == 0) {
        return false;
    }
    at = branch;
    // if (best == 0) { load from buffer 0 } if (best == 1) ...
    u32 best{};
    while (at < f.end && m.OpAt(at) != spv::OpReturnValue) {
        const size_t merge{next(spv::OpSelectionMerge)};
        const size_t conditional{next(spv::OpBranchConditional)};
        const size_t inside{next(spv::OpLabel)};
        const size_t distance{next(spv::OpISub)};
        const size_t offset{next(spv::OpUConvert)};
        const size_t index{next(spv::OpShiftRightLogical)};
        const size_t chain{next(spv::OpAccessChain)};
        const size_t load{next(spv::OpLoad)};
        const size_t result{next(spv::OpReturnValue)};
        const size_t outside{next(spv::OpLabel)};
        if (merge == 0 || conditional == 0 || inside == 0 || distance == 0 || offset == 0 ||
            index == 0 || chain == 0 || load == 0 || result == 0 || outside == 0) {
            return false;
        }
        const u32 condition{m.Word(conditional, 1)};
        if (!m.Is(condition, spv::OpIEqual) ||
            m.Constant(m.Operand(condition, 1)) != static_cast<u32>(search.candidates.size()) ||
            (!search.candidates.empty() && m.Operand(condition, 0) != best) ||
            m.Word(conditional, 2) != m.Word(inside, 1) ||
            m.Word(conditional, 3) != m.Word(outside, 1) ||
            m.Word(merge, 1) != m.Word(outside, 1) || m.Word(distance, 3) != search.address ||
            m.Word(offset, 3) != m.Word(distance, 2) || m.Word(index, 3) != m.Word(offset, 2) ||
            m.Word(chain, 5) != m.Word(index, 2) || m.Count(chain) != 6 ||
            m.Word(load, 3) != m.Word(chain, 2) || m.Count(load) != 4 ||
            m.Word(result, 1) != m.Word(load, 2) || !m.Constant(m.Word(index, 4))) {
            return false;
        }
        best = m.Operand(condition, 0);
        Candidate buffer{.base = m.Word(distance, 4),
                         .variable = m.Word(chain, 3),
                         .shift = m.Word(index, 4),
                         .distance = m.Word(distance, 2),
                         .chain = m.Word(chain, 2)};
        u32 mask{};
        if (!m.BufferOf(buffer.chain, spv::StorageClassStorageBuffer) ||
            !ParseBase(m, buffer.base, buffer.pointer, mask) ||
            (!search.candidates.empty() && mask != search.mask)) {
            return false;
        }
        search.mask = mask;
        search.candidates.push_back(buffer);
        if (at < f.end && m.OpAt(at) == spv::OpIEqual) {
            at += m.Count(at);
        }
    }
    if (next(spv::OpReturnValue) == 0 || at != f.end) {
        return false;
    }
    // `best` from the last buffer back to the first:
    // better = address >= base && address - base < distance so far
    // distance so far = better ? address - base : distance so far; best = better ? index : best
    u32 distance_so_far{};
    for (size_t index = search.candidates.size(); index-- > 0;) {
        if (!m.Is(best, spv::OpSelect) || m.Constant(m.Operand(best, 1)) != static_cast<u32>(index)) {
            return false;
        }
        const u32 better{m.Operand(best, 0)};
        if (!m.Is(better, spv::OpLogicalAnd)) {
            return false;
        }
        const u32 below{m.Operand(better, 0)};
        const u32 closer{m.Operand(better, 1)};
        const u32 base{search.candidates[index].base};
        if (!m.Is(below, spv::OpUGreaterThanEqual) || !m.Is(closer, spv::OpULessThan) ||
            m.Operand(below, 0) != search.address || m.Operand(below, 1) != base) {
            return false;
        }
        const u32 distance{m.Operand(closer, 0)};
        if (!m.Is(distance, spv::OpISub) || m.Operand(distance, 0) != search.address ||
            m.Operand(distance, 1) != base) {
            return false;
        }
        if (index + 1 < search.candidates.size() &&
            (!m.Is(distance_so_far, spv::OpSelect) || m.Operand(distance_so_far, 0) != better ||
             m.Operand(distance_so_far, 1) != distance)) {
            return false;
        }
        distance_so_far = index + 1 < search.candidates.size() ? m.Operand(distance_so_far, 2)
                                                               : m.Operand(closer, 1);
        if (m.Operand(closer, 1) != distance_so_far) {
            return false;
        }
        best = m.Operand(best, 2);
    }
    // Before the first buffer: no index, the largest distance.
    return !search.candidates.empty() && m.Constant(best) == ~0U &&
           m.Is(distance_so_far, spv::OpConstant) && m.Operands(distance_so_far) == 2 &&
           m.Operand(distance_so_far, 0) == ~0U && m.Operand(distance_so_far, 1) == ~0U;
}

/// Whether the instruction at `at` may write a storage buffer or order such writes.
constexpr bool MayWrite(const Module& m, size_t at) {
    const spv::Op op{m.OpAt(at)};
    if (op == spv::OpStore) {
        u32 pointer{m.Word(at, 1)};
        while (m.Is(pointer, spv::OpAccessChain)) {
            pointer = m.Operand(pointer, 0);
        }
        const u32 storage{m.Is(pointer, spv::OpVariable) ? m.Operand(pointer, 0) : ~0U};
        return storage != spv::StorageClassOutput && storage != spv::StorageClassFunction &&
               storage != spv::StorageClassPrivate;
    }
    return op == spv::OpCopyMemory || op == spv::OpCopyMemorySized || op == spv::OpFunctionCall ||
           op == spv::OpControlBarrier || op == spv::OpMemoryBarrier || op == spv::OpImageWrite ||
           (op >= spv::OpAtomicLoad && op <= spv::OpAtomicXor) || op == spv::OpAtomicFAddEXT ||
           op == spv::OpAtomicFMinEXT || op == spv::OpAtomicFMaxEXT;
}

} // namespace Detail

/// The program with its searches replaced where the buffer is known; empty when nothing changes.
[[nodiscard]] constexpr std::vector<u32> Rewrite(std::span<const u32> code, Limit limit,
                                                 Stats& stats) {
    using namespace Detail;
    const Module m{code};
    if (!m.valid) {
        return {};
    }
    std::vector<Search> searches;
    std::vector<u32> search_of(m.place.size(), ~0U); // By function id
    for (const Module::Function& f : m.functions) {
        Search search;
        if (!ParseSearch(m, f, search)) {
            continue;
        }
        // Every type's search goes through the same buffers; one that does not stays as it is,
        // because a block shares the bases and limits between its loads.
        if (!searches.empty() &&
            (search.mask != searches.front().mask ||
             !std::ranges::equal(search.candidates, searches.front().candidates, {},
                                 &Candidate::pointer, &Candidate::pointer))) {
            continue;
        }
        search_of[search.id] = static_cast<u32>(searches.size());
        searches.push_back(std::move(search));
    }
    stats.searches = static_cast<u32>(searches.size());
    if (searches.empty()) {
        return {};
    }
    u32 type_bool{};
    u32 type_u32{};
    u32 type_u64{};
    for (size_t at = 5; at < m.functions.front().begin; at += m.Count(at)) {
        if (m.OpAt(at) == spv::OpTypeBool) {
            type_bool = m.Word(at, 1);
        } else if (m.OpAt(at) == spv::OpTypeInt && m.Word(at, 3) == 0) {
            if (m.Word(at, 2) == 32) {
                type_u32 = m.Word(at, 1);
            } else if (m.Word(at, 2) == 64) {
                type_u64 = m.Word(at, 1);
            }
        }
    }
    if (type_bool == 0 || type_u32 == 0 || type_u64 == 0) {
        return {};
    }

    std::vector<u32> out(code.begin(), code.begin() + static_cast<ptrdiff_t>(
                                                          m.functions.front().begin));
    out.reserve(code.size() + code.size() / 2);
    u32 bound{code[3]};
    std::vector<size_t> control(searches.size()); // Word of each search's function control
    std::vector<u32> kept(searches.size());       // Calls left as they were
    const auto op{[&out](spv::Op opcode, auto... operands) {
        out.insert(out.end(), {static_cast<u32>((sizeof...(operands) + 1) << 16) | opcode,
                               static_cast<u32>(operands)...});
    }};
    std::vector<std::pair<u32, u32>> copied; // This load's copies: the id in the search, the new
    const auto clone{[&](const auto& self, const Search& search, u32 id) -> u32 {
        for (const auto& [from, to] : copied) {
            if (from == id) {
                return to;
            }
        }
        const size_t at{m.Place(id)};
        if (at < search.begin) {
            return id; // A constant, a type or a variable
        }
        const spv::Op opcode{m.OpAt(at)};
        std::vector<u32> copy(code.begin() + static_cast<ptrdiff_t>(at),
                              code.begin() + static_cast<ptrdiff_t>(at + m.Count(at)));
        // The words after a load's pointer and an extract's composite are literals.
        const size_t ids{opcode == spv::OpLoad || opcode == spv::OpCompositeExtract ? 4
                                                                                    : copy.size()};
        for (size_t index = 3; index < ids; ++index) {
            copy[index] = self(self, search, copy[index]);
        }
        copy[2] = bound++;
        out.insert(out.end(), copy.begin(), copy.end());
        copied.emplace_back(id, copy[2]);
        return copy[2];
    }};

    for (const Module::Function& f : m.functions) {
        const size_t function_end{f.end + m.Count(f.end)};
        if (const u32 search{search_of[m.Word(f.begin, 2)]}; search != ~0U) {
            control[search] = out.size() + 3;
            out.insert(out.end(), code.begin() + static_cast<ptrdiff_t>(f.begin),
                       code.begin() + static_cast<ptrdiff_t>(function_end));
            continue;
        }
        std::vector<u32> loop_headers;
        for (size_t at = f.begin, label = 0; at < f.end; at += m.Count(at)) {
            if (m.OpAt(at) == spv::OpLabel) {
                label = m.Word(at, 1);
            } else if (m.OpAt(at) == spv::OpLoopMerge) {
                loop_headers.push_back(static_cast<u32>(label));
            }
        }
        std::vector<size_t> phi_parents;           // Words in out
        std::vector<std::pair<u32, u32>> split;    // A block's label, the label of its last part
        std::vector<u32> bases;                    // The buffers' bases, once this block has them
        std::vector<std::pair<u32, u32>> limits;   // By buffer (Exact) or variable (Binding)
        const auto forget{[&] {
            bases.assign(searches.front().candidates.size(), 0);
            limits.clear();
        }};
        u32 block{};                               // The block's own label
        u32 part{};                                // The label of its current part
        for (size_t at = f.begin; at < function_end; at += m.Count(at)) {
            const spv::Op opcode{m.OpAt(at)};
            const u32 index{opcode == spv::OpFunctionCall ? search_of[m.Word(at, 3)] : ~0U};
            if (index == ~0U) {
                if (opcode == spv::OpLabel) {
                    block = part = m.Word(at, 1);
                    forget();
                } else if (MayWrite(m, at)) {
                    forget(); // It may have changed a table
                } else if (opcode == spv::OpPhi) {
                    for (size_t word = 4; word < m.Count(at); word += 2) {
                        phi_parents.push_back(out.size() + word);
                    }
                }
                out.insert(out.end(), code.begin() + static_cast<ptrdiff_t>(at),
                           code.begin() + static_cast<ptrdiff_t>(at + m.Count(at)));
                continue;
            }
            const Search& search{searches[index]};
            const u32 address{m.Word(at, 4)};
            const u32 result{m.Word(at, 2)};
            ++stats.calls;
            std::vector<Pointer> pointers;
            PointersOf(m, address, search.mask, pointers);
            const auto fits{[&](const Candidate& c) {
                return pointers.size() == 1 && c.pointer == pointers.front();
            }};
            const auto buffer{std::ranges::find_if(search.candidates, fits)};
            const bool one_buffer{std::ranges::count_if(search.candidates, fits) == 1};
            const bool splits_header{one_buffer &&
                                     std::ranges::find(loop_headers, block) != loop_headers.end()};
            if (!one_buffer || splits_header) {
                ++(pointers.empty() ? stats.no_pointer
                   : !one_buffer    ? stats.no_buffer
                                    : stats.loop_header);
                ++kept[index];
                out.insert(out.end(), code.begin() + static_cast<ptrdiff_t>(at),
                           code.begin() + static_cast<ptrdiff_t>(at + m.Count(at)));
                continue;
            }
            ++stats.direct;
            copied.assign(1, {search.address, address});
            const size_t own{static_cast<size_t>(buffer - search.candidates.begin())};
            const auto base{[&](size_t candidate) {
                const u32 id{search.candidates[candidate].base};
                if (bases[candidate] == 0) {
                    bases[candidate] = clone(clone, search, id);
                } else {
                    copied.emplace_back(id, bases[candidate]);
                }
                return bases[candidate];
            }};
            const u32 own_base{base(own)};
            const u32 limit_key{limit == Limit::Exact ? static_cast<u32>(own) : buffer->variable};
            const auto known{std::ranges::find(limits, limit_key, &std::pair<u32, u32>::first)};
            u32 end{known != limits.end() ? known->second : 0};
            if (end == 0 && limit == Limit::Exact) {
                end = bound++;
                op(spv::OpSNegate, type_u64, end, own_base);
                for (size_t other = 0; other < search.candidates.size(); ++other) {
                    if (other == own) {
                        continue;
                    }
                    const u32 other_base{base(other)};
                    u32 room{bound++};
                    if (other < own) {
                        op(spv::OpISub, type_u64, room, other_base, own_base);
                    } else {
                        // An equal base later in the list does not win: distance - 1, so that 0
                        // becomes no limit. The byte this gives up goes through the call.
                        const u32 back{room};
                        op(spv::OpISub, type_u64, back, own_base, other_base);
                        room = bound++;
                        op(spv::OpNot, type_u64, room, back);
                    }
                    const u32 nearer{bound++};
                    const u32 nearest{bound++};
                    op(spv::OpULessThan, type_bool, nearer, room, end);
                    op(spv::OpSelect, type_u64, nearest, nearer, room, end);
                    end = nearest;
                }
                limits.emplace_back(limit_key, end);
            } else if (end == 0) {
                const u32 length{bound++};
                const u32 length64{bound++};
                end = bound++;
                op(spv::OpArrayLength, type_u32, length, buffer->variable, 0);
                op(spv::OpUConvert, type_u64, length64, length);
                op(spv::OpShiftLeftLogical, type_u64, end, length64, buffer->shift);
                limits.emplace_back(limit_key, end);
            }
            const u32 distance{clone(clone, search, buffer->distance)};
            const u32 inside{bound++};
            const u32 inside_label{bound++};
            const u32 value{bound++};
            const u32 searched{bound++};
            const u32 outside_label{bound++};
            const u32 merge_label{bound++};
            op(spv::OpULessThan, type_bool, inside, distance, end);
            op(spv::OpSelectionMerge, merge_label, 0);
            op(spv::OpBranchConditional, inside, inside_label, outside_label);
            // Only here, so that no buffer is read that the search would not have read.
            op(spv::OpLabel, inside_label);
            op(spv::OpLoad, search.type, value, clone(clone, search, buffer->chain));
            op(spv::OpBranch, merge_label);
            op(spv::OpLabel, outside_label);
            op(spv::OpFunctionCall, search.type, searched, search.id, address);
            op(spv::OpBranch, merge_label);
            op(spv::OpLabel, merge_label);
            op(spv::OpPhi, search.type, result, value, inside_label, searched, outside_label);
            part = merge_label;
            const auto entry{std::ranges::find(split, block, &std::pair<u32, u32>::first)};
            if (entry != split.end()) {
                entry->second = part;
            } else {
                split.emplace_back(block, part);
            }
        }
        for (const size_t word : phi_parents) {
            const auto entry{std::ranges::find(split, out[word], &std::pair<u32, u32>::first)};
            if (entry != split.end()) {
                out[word] = entry->second;
            }
        }
    }
    if (stats.direct == 0) {
        return {};
    }
    for (size_t index = 0; index < searches.size(); ++index) {
        if (kept[index] == 0) {
            // Only the compares' other side calls it: once in the program, not at every load.
            out[control[index]] |= spv::FunctionControlDontInlineMask;
        }
    }
    out[3] = bound;
    return out;
}

} // namespace Vulkan::DirectRoutes
