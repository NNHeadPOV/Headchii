// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace VtxShader::Ampere {

struct Instruction {
    std::array<u32, 4> words;

    [[nodiscard]] constexpr u32 Bits(u32 offset, u32 count) const noexcept {
        u64 bits = words[offset / 32];
        if (offset / 32 + 1 < words.size()) {
            bits |= u64{words[offset / 32 + 1]} << 32;
        }
        return static_cast<u32>((bits >> (offset % 32)) & ((u64{1} << count) - 1));
    }
};
static_assert(sizeof(Instruction) == 16);

constexpr u32 FirstRootTableBank = 24;
constexpr u32 RootTableCount = 8;
constexpr u32 RootTableBytes = 0x100;
constexpr u32 PackedRootTableBank = 17;

[[nodiscard]] constexpr u32 ConstantBank(const Instruction& insn) noexcept {
    const u32 bank = insn.Bits(54, 5);
    return bank >= FirstRootTableBank ? PackedRootTableBank : bank;
}

[[nodiscard]] constexpr u32 ConstantOffset(const Instruction& insn) noexcept {
    const u32 bank = insn.Bits(54, 5);
    const u32 table_offset =
        bank >= FirstRootTableBank ? (bank - FirstRootTableBank) * RootTableBytes : 0;
    return insn.Bits(38, 16) + table_offset;
}

[[nodiscard]] constexpr u32 IndexedConstantOffset(const Instruction& insn) noexcept {
    const u32 bank = insn.Bits(54, 5);
    const u32 table_offset =
        bank >= FirstRootTableBank ? (bank - FirstRootTableBank) * RootTableBytes : 0;
    return static_cast<u32>(static_cast<s32>(static_cast<s16>(insn.Bits(38, 16)))) + table_offset;
}

enum class TessellationStage : u8 { None, Control, Evaluation };

struct LoweringOptions {
    bool geometry{};
    bool tensor{};
    bool compact_tensor{};
    u64 native_code_address{};
    TessellationStage tessellation_stage{};
    bool register_copies{};
};

struct NativeAmpereView {
    std::span<const Instruction> code;
    LoweringOptions options{};
    bool uses_async_copy{};
    const std::vector<u8>* branch_targets{};
};

inline bool LowerExtended() {
    const char* value = std::getenv("EDEN_NX2_LOWER_EXTENDED");
    return value == nullptr || value[0] != '0';
}

[[nodiscard]] inline std::optional<std::string_view> ResolveTensorMode(
    const LoweringOptions& options) {
    static const std::optional<std::string> forced_mode = []() -> std::optional<std::string> {
        const char* value = std::getenv("EDEN_NX2_TENSOR");
        return value ? std::optional<std::string>{value} : std::nullopt;
    }();
    if (forced_mode) {
        return std::string_view{*forced_mode};
    }
    if (!options.tensor) {
        return std::nullopt;
    }
    return options.compact_tensor ? std::string_view{"compact"} : std::string_view{"1"};
}

inline bool StrongGlobalFence() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_STRONG_GLOBAL_FENCE");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

inline u64 NativeProgramKey(std::span<const Instruction> source) {
    u64 hash = 14695981039346656037ULL;
    for (const auto& instruction : source) {
        for (const u32 word : instruction.words) {
            for (u32 byte = 0; byte < 4; ++byte) {
                hash = (hash ^ ((word >> (byte * 8)) & 255)) * 1099511628211ULL;
            }
        }
    }
    return hash;
}

}
