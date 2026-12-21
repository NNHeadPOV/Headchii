// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>

#include "common/common_types.h"

namespace VideoCommon {

struct CbWordBatch {
    static constexpr u32 Capacity = 64;
    std::array<u32, Capacity> methods;
    std::array<u32, Capacity> arguments;

    // Only a successful decode makes the first count slots available for dispatch.
    [[nodiscard]] bool Decode(const u64* words, u32 count, u32 cb_data, u64 method_kind,
                              u64 forbidden_flags) {
        if (count == 0 || count > Capacity) {
            return false;
        }
        for (u32 i = 0; i < count; ++i) {
            const u64 word = words[i];
            const u32 method = static_cast<u32>((word >> 8) & 0xffff);
            if ((word & (0xf | forbidden_flags)) != method_kind || method - cb_data >= 16) {
                return false;
            }
            methods[i] = method;
            arguments[i] = static_cast<u32>(word >> 32);
        }
        return true;
    }
};

} // namespace VideoCommon
