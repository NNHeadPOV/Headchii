// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// HEADCHI_BC7: the BC7 block encoder on the CPU. It is the compute shader's own source
// (host_shaders/bc7_block_encoder.glsl), compiled as C++: the unit tests run this copy, and it
// gives the same 128 bits as the card for the same 16 texels. Not used during play.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>

#include "common/common_types.h"

namespace VideoCommon::Bc7 {

class BlockEncoder {
public:
    /// rgba: 16 texels, 4 bytes each, row by row. quality 0: a draw is waiting, 1: prepared
    /// ahead, 2: prepared ahead with time to spare.
    /// Returns the block, least significant byte first, as a BC7 picture stores it.
    std::array<u8, 16> Encode(const u8* rgba, int quality) {
        for (int i = 0; i < 64; ++i) {
            bc7_px[i] = rgba[i];
        }
        Bc7Encode(quality);
        std::array<u8, 16> block;
        for (int i = 0; i < 16; ++i) {
            block[i] = static_cast<u8>(bc7_out[i / 4] >> (8 * (i % 4)));
        }
        return block;
    }

    /// The same with the candidates given one by one (BC7_TRY_... of bc7_block_encoder.glsl),
    /// for tests that show what each of them buys.
    std::array<u8, 16> EncodeWith(const u8* rgba, int config) {
        for (int i = 0; i < 64; ++i) {
            bc7_px[i] = rgba[i];
        }
        Bc7EncodeWith(config);
        std::array<u8, 16> block;
        for (int i = 0; i < 16; ++i) {
            block[i] = static_cast<u8>(bc7_out[i / 4] >> (8 * (i % 4)));
        }
        return block;
    }

    /// The tables the shader uses, for the tests: bit i of a shape = texel i is in part 1; the
    /// part 1 texel whose index is stored one bit shorter; the mode 5 endpoint pair of a flat
    /// value.
    [[nodiscard]] static constexpr u32 Shape(int shape) {
        return BC7_PART2[shape];
    }
    [[nodiscard]] static constexpr u32 ShapeAnchor(int shape) {
        return BC7_ANCHOR2[shape];
    }
    [[nodiscard]] static constexpr u32 FlatPair(int value) {
        return BC7_FLAT5[value];
    }

    /// The squared error of the last block over 16 texels and four channels, as the encoder
    /// counted it, and the mode it took.
    [[nodiscard]] u32 Error() const {
        return bc7_err;
    }
    [[nodiscard]] int Mode() const {
        return bc7_mode;
    }

private:
    // What the shared source uses of GLSL.
    using uint = u32;
    static int min(int a, int b) {
        return a < b ? a : b;
    }
    static uint min(uint a, uint b) {
        return a < b ? a : b;
    }
    static int max(int a, int b) {
        return a > b ? a : b;
    }
    static int abs(int a) {
        return a < 0 ? -a : a;
    }
    static int clamp(int v, int lo, int hi) {
        return v < lo ? lo : (v > hi ? hi : v);
    }
    static int findMSB(uint v) {
        return static_cast<int>(std::bit_width(v)) - 1;
    }
    static int bitCount(uint v) {
        return std::popcount(v);
    }

// clang-format off
#define BC7_TABLE(type, name, count) static constexpr type name[count] = {
#define BC7_TABLE_END };
// clang-format on
#include "video_core/host_shaders/bc7_block_encoder.glsl"
#undef BC7_TABLE
#undef BC7_TABLE_END
};

} // namespace VideoCommon::Bc7
