// SPDX-FileCopyrightText: fabian "ryg" giesen
// SPDX-License-Identifier: GPL-2.0-or-later AND MIT

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

#include <stb_dxt.h>
#include <string.h>
// MSVC has no __SSE4_1__, so the CPU is also checked before the code is used.
#if defined(ARCHITECTURE_x86_64) &&                                                                \
    (defined(__SSE4_1__) || (defined(_MSC_VER) && !defined(__clang__)))
#define BCN_SSE41 1
#include <smmintrin.h>
// AVX2 is selected per function. The translation unit stays at the SSE4.1 baseline.
#if defined(__clang__) || defined(__GNUC__) || defined(_MSC_VER)
#define BCN_AVX2 1
#include <immintrin.h>
#include "common/cpu_features.h"
#endif
#endif

#include "common/alignment.h"
#include "common/scope_exit.h"
#include "video_core/textures/bcn.h"
#include "video_core/textures/workers.h"

namespace Tegra::Texture::BCN {

#ifdef BCN_SSE41
// SSE4.1 form of stb_dxt v1.12 (fabian "ryg" giesen, MIT) at STB_DXT_NORMAL quality, for full
// blocks without BC1 transparency. The same integer and float steps in the same order, so it
// gives the same bytes as stb_compress_bc1_block and stb_compress_bc3_block. Where the compiler
// contracts float operations to FMA, rounding and so some bytes can differ.
namespace FastBC {

static constexpr float MIDPOINTS5[32] = {
    0.015686f, 0.047059f, 0.078431f, 0.111765f, 0.145098f, 0.176471f, 0.207843f, 0.241176f,
    0.274510f, 0.305882f, 0.337255f, 0.370588f, 0.403922f, 0.435294f, 0.466667f, 0.5f,
    0.533333f, 0.564706f, 0.596078f, 0.629412f, 0.662745f, 0.694118f, 0.725490f, 0.758824f,
    0.792157f, 0.823529f, 0.854902f, 0.888235f, 0.921569f, 0.952941f, 0.984314f, 1.0f};
static constexpr float MIDPOINTS6[64] = {
    0.007843f, 0.023529f, 0.039216f, 0.054902f, 0.070588f, 0.086275f, 0.101961f, 0.117647f,
    0.133333f, 0.149020f, 0.164706f, 0.180392f, 0.196078f, 0.211765f, 0.227451f, 0.245098f,
    0.262745f, 0.278431f, 0.294118f, 0.309804f, 0.325490f, 0.341176f, 0.356863f, 0.372549f,
    0.388235f, 0.403922f, 0.419608f, 0.435294f, 0.450980f, 0.466667f, 0.482353f, 0.500000f,
    0.517647f, 0.533333f, 0.549020f, 0.564706f, 0.580392f, 0.596078f, 0.611765f, 0.627451f,
    0.643137f, 0.658824f, 0.674510f, 0.690196f, 0.705882f, 0.721569f, 0.737255f, 0.754902f,
    0.772549f, 0.788235f, 0.803922f, 0.819608f, 0.835294f, 0.850980f, 0.866667f, 0.882353f,
    0.898039f, 0.913725f, 0.929412f, 0.945098f, 0.960784f, 0.976471f, 0.992157f, 1.0f};

// Best endpoint pair for a single colour, read back from the encoder's own solid blocks.
struct SolidColors {
    std::array<std::array<u16, 2>, 256> five;
    std::array<std::array<u16, 2>, 256> six;
};
static const SolidColors SOLID = [] {
    SolidColors table{};
    for (u32 v = 0; v < 256; ++v) {
        std::array<u8, 64> pixels;
        pixels.fill(static_cast<u8>(v));
        for (u32 i = 3; i < 64; i += 4) {
            pixels[i] = 255;
        }
        std::array<u8, 8> block;
        stb_compress_bc1_block(block.data(), pixels.data(), 0, STB_DXT_NORMAL);
        u16 ends[2];
        std::memcpy(ends, block.data(), sizeof(ends));
        if (block[4] == 0xFF) { // The encoder swapped them: index 3 instead of 2
            std::swap(ends[0], ends[1]);
        }
        for (u32 i = 0; i < 2; ++i) {
            table.five[v][i] = static_cast<u16>(ends[i] & 0x1F);
            table.six[v][i] = static_cast<u16>((ends[i] >> 5) & 0x3F);
        }
    }
    return table;
}();

static u32 Solid(u32 r, u32 g, u32 b, u32 end) {
    return (u32{SOLID.five[r][end]} << 11) | (u32{SOLID.six[g][end]} << 5) | SOLID.five[b][end];
}

static s32 HorizontalMin(__m128i v) {
    v = _mm_min_epi32(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(1, 0, 3, 2)));
    v = _mm_min_epi32(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(2, 3, 0, 1)));
    return _mm_cvtsi128_si32(v);
}

struct Block {
    __m128i rows[4];   // R G B A bytes
    __m128i wide[8];   // The same as 16-bit values, two pixels each
    __m128i planes[3]; // R, G and B bytes
    s32 sums[3];

    // r * x + g * y + b * z for each row of pixels
    void Dots(s32 x, s32 y, s32 z, __m128i (&out)[4]) const {
        const __m128i axis = _mm_set1_epi64x(static_cast<s64>(u64{static_cast<u16>(x)} |
                                                              (u64{static_cast<u16>(y)} << 16) |
                                                              (u64{static_cast<u16>(z)} << 32)));
        for (u32 i = 0; i < 4; ++i) {
            out[i] = _mm_hadd_epi32(_mm_madd_epi16(wide[i * 2], axis),
                                    _mm_madd_epi16(wide[i * 2 + 1], axis));
        }
    }
};

// 16 palette indices as bytes. The endpoints must differ.
static __m128i Match(const Block& block, u32 max16, u32 min16) {
    s32 color[4][3];
    const auto expand = [](u32 v, s32(&out)[3]) {
        out[0] = static_cast<s32>(((v >> 11) * 33) >> 2);
        out[1] = static_cast<s32>((((v >> 5) & 0x3F) * 65) >> 4);
        out[2] = static_cast<s32>(((v & 0x1F) * 33) >> 2);
    };
    expand(max16, color[0]);
    expand(min16, color[1]);
    s32 dir[3];
    s32 stops[4]{};
    for (u32 c = 0; c < 3; ++c) {
        color[2][c] = (2 * color[0][c] + color[1][c]) / 3;
        color[3][c] = (2 * color[1][c] + color[0][c]) / 3;
        dir[c] = color[0][c] - color[1][c];
        for (u32 i = 0; i < 4; ++i) {
            stops[i] += color[i][c] * dir[c];
        }
    }
    const __m128i c0_point = _mm_set1_epi32(stops[1] + stops[3]);
    const __m128i half_point = _mm_set1_epi32(stops[3] + stops[2]);
    const __m128i c3_point = _mm_set1_epi32(stops[2] + stops[0]);
    __m128i dots[4];
    block.Dots(dir[0], dir[1], dir[2], dots);
    __m128i index[4];
    for (u32 i = 0; i < 4; ++i) {
        const __m128i dot = _mm_slli_epi32(dots[i], 1);
        const __m128i low_half = _mm_cmplt_epi32(dot, half_point);
        // Lower half: 1 or 3. Upper half: 2 or 0.
        const __m128i high_bit =
            _mm_blendv_epi8(_mm_cmplt_epi32(dot, c3_point),
                            _mm_andnot_si128(_mm_cmplt_epi32(dot, c0_point), low_half), low_half);
        index[i] = _mm_or_si128(_mm_srli_epi32(low_half, 31),
                                _mm_slli_epi32(_mm_srli_epi32(high_bit, 31), 1));
    }
    return _mm_packus_epi16(_mm_packs_epi32(index[0], index[1]),
                            _mm_packs_epi32(index[2], index[3]));
}

static u32 PackIndices(__m128i index) {
    index = _mm_maddubs_epi16(index, _mm_set1_epi16(0x0401));
    index = _mm_madd_epi16(index, _mm_set1_epi32(0x00100001));
    index = _mm_packs_epi32(index, index);
    return static_cast<u32>(_mm_cvtsi128_si32(_mm_packus_epi16(index, index)));
}

// First colours: the pixels furthest apart along the principal axis.
static void Endpoints(const Block& block, __m128i low, __m128i high, u32& max16, u32& min16) {
    __m128i lo[3];
    __m128i hi[3];
    const __m128i zero = _mm_setzero_si128();
    for (u32 c = 0; c < 3; ++c) {
        const __m128i mean = _mm_set1_epi16(static_cast<s16>((block.sums[c] + 8) >> 4));
        lo[c] = _mm_sub_epi16(_mm_unpacklo_epi8(block.planes[c], zero), mean);
        hi[c] = _mm_sub_epi16(_mm_unpackhi_epi8(block.planes[c], zero), mean);
    }
    const auto product = [&](u32 a, u32 b) {
        return _mm_add_epi32(_mm_madd_epi16(lo[a], lo[b]), _mm_madd_epi16(hi[a], hi[b]));
    };
    const __m128i rg = product(0, 1);
    const __m128i rb = product(0, 2);
    const __m128i gb = product(1, 2);
    const __m128 scale = _mm_set1_ps(255.0f);
    // Columns of the symmetric covariance matrix. The last lane is not used.
    const auto column = [&](__m128i a, __m128i b, __m128i c) {
        return _mm_div_ps(
            _mm_cvtepi32_ps(_mm_hadd_epi32(_mm_hadd_epi32(a, b), _mm_hadd_epi32(c, c))), scale);
    };
    const __m128 cov_r = column(product(0, 0), rg, rb);
    const __m128 cov_g = column(rg, product(1, 1), gb);
    const __m128 cov_b = column(rb, gb, product(2, 2));
    __m128 axis = _mm_cvtepi32_ps(_mm_sub_epi32(_mm_cvtepu8_epi32(high), _mm_cvtepu8_epi32(low)));
    for (u32 i = 0; i < 4; ++i) {
        const __m128 r = _mm_mul_ps(_mm_shuffle_ps(axis, axis, _MM_SHUFFLE(0, 0, 0, 0)), cov_r);
        const __m128 g = _mm_mul_ps(_mm_shuffle_ps(axis, axis, _MM_SHUFFLE(1, 1, 1, 1)), cov_g);
        const __m128 b = _mm_mul_ps(_mm_shuffle_ps(axis, axis, _MM_SHUFFLE(2, 2, 2, 2)), cov_b);
        axis = _mm_add_ps(_mm_add_ps(r, g), b);
    }
    alignas(16) float v[4];
    _mm_store_ps(v, axis);
    double magnitude = std::fabs(v[0]);
    magnitude = (std::max)(magnitude, static_cast<double>(std::fabs(v[1])));
    magnitude = (std::max)(magnitude, static_cast<double>(std::fabs(v[2])));
    s32 x = 299; // Nearly flat: use luminance
    s32 y = 587;
    s32 z = 114;
    if (!(magnitude < 4.0)) {
        magnitude = 512.0 / magnitude;
        x = static_cast<s32>(v[0] * magnitude);
        y = static_cast<s32>(v[1] * magnitude);
        z = static_cast<s32>(v[2] * magnitude);
    }
    __m128i dots[4];
    block.Dots(x, y, z, dots);
    // The first pixel wins a tie.
    const auto find = [&](__m128i value) {
        const __m128i a =
            _mm_packs_epi32(_mm_cmpeq_epi32(dots[0], value), _mm_cmpeq_epi32(dots[1], value));
        const __m128i b =
            _mm_packs_epi32(_mm_cmpeq_epi32(dots[2], value), _mm_cmpeq_epi32(dots[3], value));
        return static_cast<u32>(
            std::countr_zero(static_cast<u32>(_mm_movemask_epi8(_mm_packs_epi16(a, b)))));
    };
    const s32 smallest = HorizontalMin(
        _mm_min_epi32(_mm_min_epi32(dots[0], dots[1]), _mm_min_epi32(dots[2], dots[3])));
    const __m128i top =
        _mm_max_epi32(_mm_max_epi32(dots[0], dots[1]), _mm_max_epi32(dots[2], dots[3]));
    const s32 largest = -HorizontalMin(_mm_sub_epi32(zero, top));
    const auto pack = [&](u32 i) {
        alignas(16) u32 row[4];
        _mm_store_si128(reinterpret_cast<__m128i*>(row), block.rows[i / 4]);
        const u32 pixel = row[i % 4];
        const auto scaled = [](u32 a, u32 b) {
            const u32 t = a * b + 128;
            return (t + (t >> 8)) >> 8;
        };
        return (scaled(pixel & 0xFF, 31) << 11) + (scaled((pixel >> 8) & 0xFF, 63) << 5) +
               scaled((pixel >> 16) & 0xFF, 31);
    };
    max16 = pack(find(_mm_set1_epi32(largest)));
    min16 = pack(find(_mm_set1_epi32(smallest)));
    if (min16 < max16) {
        std::swap(min16, max16);
    }
}

// Least squares fit of both colours to the chosen indices. Returns whether they changed.
static bool Refine(const Block& block, __m128i index, u32& max16, u32& min16) {
    const u32 old_max = max16;
    const u32 old_min = min16;
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(index, _mm_shuffle_epi8(index, _mm_setzero_si128()))) ==
        0xFFFF) {
        u32 mean[3];
        for (u32 c = 0; c < 3; ++c) {
            mean[c] = static_cast<u32>(block.sums[c] + 8) >> 4;
        }
        max16 = Solid(mean[0], mean[1], mean[2], 0);
        min16 = Solid(mean[0], mean[1], mean[2], 1);
    } else {
        const __m128i ones = _mm_set1_epi16(1);
        // Thirds of the first colour: 3, 0, 2, 1
        const __m128i weight =
            _mm_shuffle_epi8(_mm_setr_epi8(3, 0, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0), index);
        const auto weighted = [&](__m128i v) {
            return _mm_madd_epi16(_mm_maddubs_epi16(v, weight), ones);
        };
        alignas(16) s32 sums[4];
        _mm_store_si128(
            reinterpret_cast<__m128i*>(sums),
            _mm_hadd_epi32(_mm_hadd_epi32(weighted(block.planes[0]), weighted(block.planes[1])),
                           _mm_hadd_epi32(weighted(block.planes[2]), weighted(weight))));
        const __m128i total = _mm_sad_epu8(weight, _mm_setzero_si128());
        const s32 w = _mm_cvtsi128_si32(total) + _mm_extract_epi16(total, 4);
        const s32 xx = sums[3];
        const s32 xy = 3 * w - xx;
        const s32 yy = 144 - 6 * w + xx;
        const float f = 3.0f / 255.0f / static_cast<float>(xx * yy - xy * xy);
        const auto quantize = [](float x, s32 steps, const float* midpoints) {
            x = x < 0 ? 0 : x > 1 ? 1 : x;
            const u32 q = static_cast<u32>(static_cast<s32>(x * static_cast<float>(steps)));
            return q + (x > midpoints[q] ? 1U : 0U);
        };
        max16 = 0;
        min16 = 0;
        for (u32 c = 0; c < 3; ++c) {
            const s32 at1 = sums[c];
            const s32 at2 = 3 * block.sums[c] - at1;
            const float a = static_cast<float>(at1 * yy - at2 * xy) * f;
            const float b = static_cast<float>(at2 * xx - at1 * xy) * f;
            if (c == 1) {
                max16 |= quantize(a, 63, MIDPOINTS6) << 5;
                min16 |= quantize(b, 63, MIDPOINTS6) << 5;
            } else {
                max16 |= quantize(a, 31, MIDPOINTS5) << (c == 0 ? 11 : 0);
                min16 |= quantize(b, 31, MIDPOINTS5) << (c == 0 ? 11 : 0);
            }
        }
    }
    const bool changed = old_min != min16 || old_max != max16;
    if (min16 < max16) {
        std::swap(min16, max16);
    }
    return changed;
}

static void CompressColor(u8* dest, const __m128i (&rows)[4], __m128i low, __m128i high) {
    u32 max16;
    u32 min16;
    u32 mask;
    if ((_mm_movemask_epi8(_mm_cmpeq_epi8(low, high)) & 7) == 7) {
        const u32 color = static_cast<u32>(_mm_cvtsi128_si32(low));
        max16 = Solid(color & 0xFF, (color >> 8) & 0xFF, (color >> 16) & 0xFF, 0);
        min16 = Solid(color & 0xFF, (color >> 8) & 0xFF, (color >> 16) & 0xFF, 1);
        mask = 0xAAAAAAAA;
    } else {
        Block block;
        const __m128i zero = _mm_setzero_si128();
        const __m128i split = _mm_setr_epi8(0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15);
        __m128i planar[4];
        for (u32 i = 0; i < 4; ++i) {
            block.rows[i] = rows[i];
            block.wide[i * 2] = _mm_unpacklo_epi8(rows[i], zero);
            block.wide[i * 2 + 1] = _mm_unpackhi_epi8(rows[i], zero);
            planar[i] = _mm_shuffle_epi8(rows[i], split);
        }
        const __m128i rg0 = _mm_unpacklo_epi32(planar[0], planar[1]);
        const __m128i rg1 = _mm_unpacklo_epi32(planar[2], planar[3]);
        block.planes[0] = _mm_unpacklo_epi64(rg0, rg1);
        block.planes[1] = _mm_unpackhi_epi64(rg0, rg1);
        block.planes[2] = _mm_unpacklo_epi64(_mm_unpackhi_epi32(planar[0], planar[1]),
                                             _mm_unpackhi_epi32(planar[2], planar[3]));
        for (u32 c = 0; c < 3; ++c) {
            const __m128i sum = _mm_sad_epu8(block.planes[c], zero);
            block.sums[c] = _mm_cvtsi128_si32(sum) + _mm_extract_epi16(sum, 4);
        }
        Endpoints(block, low, high, max16, min16);
        __m128i index = max16 != min16 ? Match(block, max16, min16) : zero;
        if (Refine(block, index, max16, min16)) {
            index = max16 != min16 ? Match(block, max16, min16) : zero;
        }
        mask = PackIndices(index);
    }
    if (max16 < min16) {
        std::swap(max16, min16);
        mask ^= 0x55555555;
    }
    const u32 ends = max16 | (min16 << 16);
    std::memcpy(dest, &ends, sizeof(ends));
    std::memcpy(dest + 4, &mask, sizeof(mask));
}

static void CompressAlpha(u8* dest, const __m128i (&rows)[4], u32 smallest, u32 largest) {
    const s32 mn = static_cast<s32>(smallest);
    const s32 mx = static_cast<s32>(largest);
    const s32 dist = mx - mn;
    const s32 bias = ((dist < 8) ? (dist - 1) : (dist / 2 + 2)) - mn * 7;
    const __m128i lo = _mm_packs_epi32(_mm_srli_epi32(rows[0], 24), _mm_srli_epi32(rows[1], 24));
    const __m128i hi = _mm_packs_epi32(_mm_srli_epi32(rows[2], 24), _mm_srli_epi32(rows[3], 24));
    const auto indices = [&](__m128i alpha) {
        const auto set = [](s32 v) { return _mm_set1_epi16(static_cast<s16>(v)); };
        __m128i a = _mm_add_epi16(_mm_mullo_epi16(alpha, set(7)), set(bias));
        // Linear position 0 to 7 between the smallest and largest value
        const __m128i t4 = _mm_cmpgt_epi16(a, set(dist * 4 - 1));
        a = _mm_sub_epi16(a, _mm_and_si128(t4, set(dist * 4)));
        const __m128i t2 = _mm_cmpgt_epi16(a, set(dist * 2 - 1));
        a = _mm_sub_epi16(a, _mm_and_si128(t2, set(dist * 2)));
        const __m128i t1 = _mm_cmpgt_epi16(a, set(dist - 1));
        const __m128i negative = _mm_add_epi16(
            _mm_add_epi16(_mm_and_si128(t4, set(-4)), _mm_and_si128(t2, set(-2))), t1);
        const __m128i index = _mm_and_si128(negative, set(7));
        return _mm_xor_si128(index, _mm_srli_epi16(_mm_cmplt_epi16(index, set(2)), 15));
    };
    __m128i packed = _mm_packus_epi16(indices(lo), indices(hi));
    packed = _mm_maddubs_epi16(packed, _mm_set1_epi16(0x0801));  // 6 bits per pair
    packed = _mm_madd_epi16(packed, _mm_set1_epi32(0x00400001)); // 12 bits per row
    alignas(16) u32 row[4];
    _mm_store_si128(reinterpret_cast<__m128i*>(row), packed);
    const u64 bits = u64{largest} | (u64{smallest} << 8) | (u64{row[0]} << 16) |
                     (u64{row[1]} << 28) | (u64{row[2]} << 40) | (u64{row[3]} << 52);
    std::memcpy(dest, &bits, sizeof(bits));
}

// pitch is in bytes. Returns false for a BC1 block with transparent pixels.
template <bool Bc1>
static bool Compress(u8* dest, const u8* src, size_t pitch) {
    __m128i rows[4];
    for (size_t i = 0; i < 4; ++i) {
        rows[i] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i * pitch));
    }
    __m128i low = _mm_min_epu8(_mm_min_epu8(rows[0], rows[1]), _mm_min_epu8(rows[2], rows[3]));
    __m128i high = _mm_max_epu8(_mm_max_epu8(rows[0], rows[1]), _mm_max_epu8(rows[2], rows[3]));
    low = _mm_min_epu8(low, _mm_shuffle_epi32(low, _MM_SHUFFLE(1, 0, 3, 2)));
    low = _mm_min_epu8(low, _mm_shuffle_epi32(low, _MM_SHUFFLE(2, 3, 0, 1)));
    high = _mm_max_epu8(high, _mm_shuffle_epi32(high, _MM_SHUFFLE(1, 0, 3, 2)));
    high = _mm_max_epu8(high, _mm_shuffle_epi32(high, _MM_SHUFFLE(2, 3, 0, 1)));
    const u32 smallest = static_cast<u32>(_mm_cvtsi128_si32(low)) >> 24;
    if constexpr (Bc1) {
        if (smallest < 128) {
            return false;
        }
        CompressColor(dest, rows, low, high);
    } else {
        CompressAlpha(dest, rows, smallest, static_cast<u32>(_mm_cvtsi128_si32(high)) >> 24);
        CompressColor(dest + 8, rows, low, high);
    }
    return true;
}

#ifdef BCN_AVX2
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2"))), apply_to = function)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC target("avx2")
#endif
// Two neighbouring blocks at a time, one in each 128-bit half. The same steps as Compress, so the
// same bytes. No fused multiply-add: it would round differently.
namespace Pair {

struct Block {
    __m256i rows[4];
    __m256i wide[8];
    __m256i planes[3];
    s32 sums[3][2];

    // axis holds x, y, z, 0 as 16-bit values twice in each half
    void Dots(__m256i axis, __m256i (&out)[4]) const {
        for (u32 i = 0; i < 4; ++i) {
            out[i] = _mm256_hadd_epi32(_mm256_madd_epi16(wide[i * 2], axis),
                                       _mm256_madd_epi16(wide[i * 2 + 1], axis));
        }
    }
};

static __m256i Both(__m128i a, __m128i b) {
    return _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 1);
}
static __m256i Set16(s32 a, s32 b) {
    return Both(_mm_set1_epi16(static_cast<s16>(a)), _mm_set1_epi16(static_cast<s16>(b)));
}

// The smallest value of each half, in all its lanes
static __m256i Min32(__m256i v) {
    v = _mm256_min_epi32(v, _mm256_shuffle_epi32(v, _MM_SHUFFLE(1, 0, 3, 2)));
    return _mm256_min_epi32(v, _mm256_shuffle_epi32(v, _MM_SHUFFLE(2, 3, 0, 1)));
}
static __m256i Max32(__m256i v) {
    v = _mm256_max_epi32(v, _mm256_shuffle_epi32(v, _MM_SHUFFLE(1, 0, 3, 2)));
    return _mm256_max_epi32(v, _mm256_shuffle_epi32(v, _MM_SHUFFLE(2, 3, 0, 1)));
}

// Palette indices as bytes. Equal endpoints make every stop and dot zero, so every index too.
static __m256i Match(const Block& block, const u32 (&max16)[2], const u32 (&min16)[2]) {
    // The top bits of the first three 16-bit values are red, green and blue.
    constexpr u64 spread = 1 | (u64{1} << 21) | (u64{1} << 43);
    __m256i c01 = _mm256_setr_epi64x(
        static_cast<s64>(max16[0] * spread), static_cast<s64>(min16[0] * spread),
        static_cast<s64>(max16[1] * spread), static_cast<s64>(min16[1] * spread));
    c01 = _mm256_mulhi_epu16(c01, _mm256_set1_epi64x(0x0000'0020'0040'0020)); // 5, 6, 5 bits
    // (v * 33) >> 2 and (v * 65) >> 4
    c01 = _mm256_srli_epi16(
        _mm256_mullo_epi16(c01, _mm256_set1_epi64x(0x0000'0084'0041'0084)), 4);
    const __m256i c10 = _mm256_shuffle_epi32(c01, _MM_SHUFFLE(1, 0, 3, 2));
    // x * 21846 >> 16 is x / 3 for every x here (up to 765)
    const __m256i c23 = _mm256_mulhi_epu16(
        _mm256_add_epi16(_mm256_add_epi16(c01, c01), c10), _mm256_set1_epi16(21846));
    const __m256i difference = _mm256_sub_epi16(c01, c10);
    const __m256i dir = _mm256_unpacklo_epi64(difference, difference);
    const __m256i stops = _mm256_hadd_epi32(_mm256_madd_epi16(c01, dir), _mm256_madd_epi16(c23, dir));
    const auto point = [&]<int A, int B>() {
        return _mm256_add_epi32(_mm256_shuffle_epi32(stops, _MM_SHUFFLE(A, A, A, A)),
                                _mm256_shuffle_epi32(stops, _MM_SHUFFLE(B, B, B, B)));
    };
    const __m256i c0_point = point.template operator()<1, 3>();
    const __m256i half_point = point.template operator()<3, 2>();
    const __m256i c3_point = point.template operator()<2, 0>();
    __m256i dots[4];
    block.Dots(dir, dots);
    __m256i index[4];
    for (u32 i = 0; i < 4; ++i) {
        const __m256i dot = _mm256_slli_epi32(dots[i], 1);
        const __m256i low_half = _mm256_cmpgt_epi32(half_point, dot);
        const __m256i high_bit = _mm256_blendv_epi8(
            _mm256_cmpgt_epi32(c3_point, dot),
            _mm256_andnot_si256(_mm256_cmpgt_epi32(c0_point, dot), low_half), low_half);
        index[i] = _mm256_or_si256(_mm256_srli_epi32(low_half, 31),
                                   _mm256_slli_epi32(_mm256_srli_epi32(high_bit, 31), 1));
    }
    return _mm256_packus_epi16(_mm256_packs_epi32(index[0], index[1]),
                               _mm256_packs_epi32(index[2], index[3]));
}

// The principal axis of the colours of each block: x, y, z and a lane that is not used.
static __m256 Axis(const Block& block, __m256i low, __m256i high) {
    __m256i lo[3];
    __m256i hi[3];
    const __m256i zero = _mm256_setzero_si256();
    for (u32 c = 0; c < 3; ++c) {
        const __m256i mean = Set16((block.sums[c][0] + 8) >> 4, (block.sums[c][1] + 8) >> 4);
        lo[c] = _mm256_sub_epi16(_mm256_unpacklo_epi8(block.planes[c], zero), mean);
        hi[c] = _mm256_sub_epi16(_mm256_unpackhi_epi8(block.planes[c], zero), mean);
    }
    const auto product = [&](u32 a, u32 b) {
        return _mm256_add_epi32(_mm256_madd_epi16(lo[a], lo[b]), _mm256_madd_epi16(hi[a], hi[b]));
    };
    const __m256i rg = product(0, 1);
    const __m256i rb = product(0, 2);
    const __m256i gb = product(1, 2);
    const __m256 scale = _mm256_set1_ps(255.0f);
    const auto column = [&](__m256i a, __m256i b, __m256i c) {
        return _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_hadd_epi32(_mm256_hadd_epi32(a, b),
                                                                  _mm256_hadd_epi32(c, c))),
                             scale);
    };
    const __m256 cov_r = column(product(0, 0), rg, rb);
    const __m256 cov_g = column(rg, product(1, 1), gb);
    const __m256 cov_b = column(rb, gb, product(2, 2));
    const auto widen = [&](__m256i v) {
        return _mm256_unpacklo_epi16(_mm256_unpacklo_epi8(v, zero), zero);
    };
    __m256 axis = _mm256_cvtepi32_ps(_mm256_sub_epi32(widen(high), widen(low)));
    for (u32 i = 0; i < 4; ++i) {
        const __m256 r = _mm256_mul_ps(_mm256_shuffle_ps(axis, axis, _MM_SHUFFLE(0, 0, 0, 0)), cov_r);
        const __m256 g = _mm256_mul_ps(_mm256_shuffle_ps(axis, axis, _MM_SHUFFLE(1, 1, 1, 1)), cov_g);
        const __m256 b = _mm256_mul_ps(_mm256_shuffle_ps(axis, axis, _MM_SHUFFLE(2, 2, 2, 2)), cov_b);
        axis = _mm256_add_ps(_mm256_add_ps(r, g), b);
    }
    return axis;
}

// First colours: the pixels furthest apart along the axis. v is the stored result of Axis.
static void Endpoints(const Block& block, const float* v, u32 (&max16)[2], u32 (&min16)[2]) {
    u64 axes[2];
    for (u32 n = 0; n < 2; ++n) {
        const float* const a = v + n * 4;
        double magnitude = std::fabs(a[0]);
        const double abs1 = std::fabs(a[1]);
        const double abs2 = std::fabs(a[2]);
        if (abs1 > magnitude) {
            magnitude = abs1;
        }
        if (abs2 > magnitude) {
            magnitude = abs2;
        }
        s32 x = 299;
        s32 y = 587;
        s32 z = 114;
        if (!(magnitude < 4.0)) {
            magnitude = 512.0 / magnitude;
            x = static_cast<s32>(a[0] * magnitude);
            y = static_cast<s32>(a[1] * magnitude);
            z = static_cast<s32>(a[2] * magnitude);
        }
        axes[n] = u64{static_cast<u16>(x)} | (u64{static_cast<u16>(y)} << 16) |
                  (u64{static_cast<u16>(z)} << 32);
    }
    __m256i dots[4];
    block.Dots(Both(_mm_set1_epi64x(static_cast<s64>(axes[0])),
                    _mm_set1_epi64x(static_cast<s64>(axes[1]))),
               dots);
    // One bit for each pixel that has the value, 16 for each block
    const auto find = [&](__m256i value) {
        const __m256i a = _mm256_packs_epi32(_mm256_cmpeq_epi32(dots[0], value),
                                             _mm256_cmpeq_epi32(dots[1], value));
        const __m256i b = _mm256_packs_epi32(_mm256_cmpeq_epi32(dots[2], value),
                                             _mm256_cmpeq_epi32(dots[3], value));
        return static_cast<u32>(_mm256_movemask_epi8(_mm256_packs_epi16(a, b)));
    };
    const u32 smallest = find(Min32(_mm256_min_epi32(_mm256_min_epi32(dots[0], dots[1]),
                                                     _mm256_min_epi32(dots[2], dots[3]))));
    const u32 largest = find(Max32(_mm256_max_epi32(_mm256_max_epi32(dots[0], dots[1]),
                                                    _mm256_max_epi32(dots[2], dots[3]))));
    alignas(32) u32 pixels[4][8];
    for (u32 i = 0; i < 4; ++i) {
        _mm256_store_si256(reinterpret_cast<__m256i*>(pixels[i]), block.rows[i]);
    }
    const auto pack = [&](u32 n, u32 mask) {
        // The first pixel wins a tie.
        const u32 i = static_cast<u32>(std::countr_zero(mask));
        const u32 pixel = pixels[i / 4][n * 4 + i % 4];
        const auto scaled = [](u32 a, u32 b) {
            const u32 t = a * b + 128;
            return (t + (t >> 8)) >> 8;
        };
        return (scaled(pixel & 0xFF, 31) << 11) + (scaled((pixel >> 8) & 0xFF, 63) << 5) +
               scaled((pixel >> 16) & 0xFF, 31);
    };
    for (u32 n = 0; n < 2; ++n) {
        max16[n] = pack(n, (largest >> (n * 16)) & 0xFFFF);
        min16[n] = pack(n, (smallest >> (n * 16)) & 0xFFFF);
        if (min16[n] < max16[n]) {
            std::swap(min16[n], max16[n]);
        }
    }
}

// Returns whether the colours of either block changed.
static bool Refine(const Block& block, __m256i index, u32 (&max16)[2], u32 (&min16)[2]) {
    const __m256i zero = _mm256_setzero_si256();
    const u32 same = static_cast<u32>(
        _mm256_movemask_epi8(_mm256_cmpeq_epi8(index, _mm256_shuffle_epi8(index, zero))));
    const __m256i ones = _mm256_set1_epi16(1);
    const __m256i weight = _mm256_shuffle_epi8(_mm256_set1_epi32(0x01020003), index);
    const auto weighted = [&](__m256i v) {
        return _mm256_madd_epi16(_mm256_maddubs_epi16(v, weight), ones);
    };
    alignas(32) s32 sums[8];
    _mm256_store_si256(
        reinterpret_cast<__m256i*>(sums),
        _mm256_hadd_epi32(_mm256_hadd_epi32(weighted(block.planes[0]), weighted(block.planes[1])),
                          _mm256_hadd_epi32(weighted(block.planes[2]), weighted(weight))));
    alignas(32) u64 totals[4];
    _mm256_store_si256(reinterpret_cast<__m256i*>(totals), _mm256_sad_epu8(weight, zero));
    bool changed = false;
    for (u32 n = 0; n < 2; ++n) {
        const u32 old_max = max16[n];
        const u32 old_min = min16[n];
        if (((same >> (n * 16)) & 0xFFFF) == 0xFFFF) {
            u32 mean[3];
            for (u32 c = 0; c < 3; ++c) {
                mean[c] = static_cast<u32>(block.sums[c][n] + 8) >> 4;
            }
            max16[n] = Solid(mean[0], mean[1], mean[2], 0);
            min16[n] = Solid(mean[0], mean[1], mean[2], 1);
        } else {
            const s32 w = static_cast<s32>(totals[n * 2] + totals[n * 2 + 1]);
            const s32 xx = sums[n * 4 + 3];
            const s32 xy = 3 * w - xx;
            const s32 yy = 144 - 6 * w + xx;
            const float f = 3.0f / 255.0f / static_cast<float>(xx * yy - xy * xy);
            const __m128i at1 = _mm_load_si128(reinterpret_cast<const __m128i*>(sums + n * 4));
            const __m128i all = _mm_setr_epi32(block.sums[0][n], block.sums[1][n], block.sums[2][n], 0);
            const __m128i at2 = _mm_sub_epi32(_mm_mullo_epi32(all, _mm_set1_epi32(3)), at1);
            const __m128i vxy = _mm_set1_epi32(xy);
            const auto fit = [&](__m128i p, s32 q, __m128i r) {
                const __m128i e = _mm_sub_epi32(_mm_mullo_epi32(p, _mm_set1_epi32(q)),
                                                _mm_mullo_epi32(r, vxy));
                const __m128 x = _mm_mul_ps(_mm_cvtepi32_ps(e), _mm_set1_ps(f));
                return _mm_min_ps(_mm_max_ps(x, _mm_setzero_ps()), _mm_set1_ps(1.0f));
            };
            const auto quantize = [](__m128 x) {
                const __m128i q = _mm_cvttps_epi32(_mm_mul_ps(x, _mm_setr_ps(31.0f, 63.0f, 31.0f, 0.0f)));
                const u32 r = static_cast<u32>(_mm_cvtsi128_si32(q));
                const u32 g = static_cast<u32>(_mm_extract_epi32(q, 1));
                const u32 b = static_cast<u32>(_mm_extract_epi32(q, 2));
                const __m128 mid = _mm_setr_ps(MIDPOINTS5[r], MIDPOINTS6[g], MIDPOINTS5[b], 2.0f);
                const u32 up = static_cast<u32>(_mm_movemask_ps(_mm_cmpgt_ps(x, mid)));
                return ((r + (up & 1)) << 11) | ((g + ((up >> 1) & 1)) << 5) | (b + (up >> 2));
            };
            max16[n] = quantize(fit(at1, yy, at2));
            min16[n] = quantize(fit(at2, xx, at1));
        }
        changed |= old_min != min16[n] || old_max != max16[n];
        if (min16[n] < max16[n]) {
            std::swap(min16[n], max16[n]);
        }
    }
    return changed;
}

static void Load(Block& block, const __m256i (&rows)[4]) {
    const __m256i zero = _mm256_setzero_si256();
    const __m256i split = _mm256_broadcastsi128_si256(
        _mm_setr_epi8(0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15));
    __m256i planar[4];
    for (u32 i = 0; i < 4; ++i) {
        block.rows[i] = rows[i];
        block.wide[i * 2] = _mm256_unpacklo_epi8(rows[i], zero);
        block.wide[i * 2 + 1] = _mm256_unpackhi_epi8(rows[i], zero);
        planar[i] = _mm256_shuffle_epi8(rows[i], split);
    }
    const __m256i rg0 = _mm256_unpacklo_epi32(planar[0], planar[1]);
    const __m256i rg1 = _mm256_unpacklo_epi32(planar[2], planar[3]);
    block.planes[0] = _mm256_unpacklo_epi64(rg0, rg1);
    block.planes[1] = _mm256_unpackhi_epi64(rg0, rg1);
    block.planes[2] = _mm256_unpacklo_epi64(_mm256_unpackhi_epi32(planar[0], planar[1]),
                                            _mm256_unpackhi_epi32(planar[2], planar[3]));
    for (u32 c = 0; c < 3; ++c) {
        alignas(32) u64 sum[4];
        _mm256_store_si256(reinterpret_cast<__m256i*>(sum), _mm256_sad_epu8(block.planes[c], zero));
        block.sums[c][0] = static_cast<s32>(sum[0] + sum[1]);
        block.sums[c][1] = static_cast<s32>(sum[2] + sum[3]);
    }
}

// The colours and indices of both blocks, `stride` bytes apart.
static void Store(u8* dest, size_t stride, __m256i index, const u32 (&max16)[2],
                  const u32 (&min16)[2]) {
    index = _mm256_maddubs_epi16(index, _mm256_set1_epi16(0x0401));
    index = _mm256_madd_epi16(index, _mm256_set1_epi32(0x00100001));
    index = _mm256_packs_epi32(index, index);
    index = _mm256_packus_epi16(index, index);
    const u32 masks[2]{static_cast<u32>(_mm256_cvtsi256_si32(index)),
                       static_cast<u32>(_mm_cvtsi128_si32(_mm256_extracti128_si256(index, 1)))};
    for (u32 n = 0; n < 2; ++n) {
        const bool swapped = max16[n] < min16[n];
        const u32 first = swapped ? min16[n] : max16[n];
        const u32 second = swapped ? max16[n] : min16[n];
        const u64 bits = u64{first | (second << 16)} | (u64{masks[n] ^ (swapped ? 0x55555555U : 0U)} << 32);
        std::memcpy(dest + n * stride, &bits, sizeof(bits));
    }
}

static void CompressColor(u8* dest, size_t stride, const __m256i (&rows)[4], __m256i low, __m256i high) {
    Block block;
    Load(block, rows);
    alignas(32) float axis[8];
    _mm256_store_ps(axis, Axis(block, low, high));
    u32 max16[2];
    u32 min16[2];
    Endpoints(block, axis, max16, min16);
    __m256i index = Match(block, max16, min16);
    // A block whose colours did not change gets the same indices again.
    if (Refine(block, index, max16, min16)) {
        index = Match(block, max16, min16);
    }
    Store(dest, stride, index, max16, min16);
}

static void CompressAlpha(u8* dest, const __m256i (&rows)[4], const u32 (&smallest)[2],
                          const u32 (&largest)[2]) {
    s32 dist[2];
    s32 bias[2];
    for (u32 n = 0; n < 2; ++n) {
        dist[n] = static_cast<s32>(largest[n] - smallest[n]);
        bias[n] = ((dist[n] < 8) ? (dist[n] - 1) : (dist[n] / 2 + 2)) - static_cast<s32>(smallest[n]) * 7;
    }
    const __m256i ones = _mm256_set1_epi16(-1);
    const __m256i d1 = Set16(dist[0], dist[1]);
    const __m256i d2 = _mm256_slli_epi16(d1, 1);
    const __m256i d4 = _mm256_slli_epi16(d1, 2);
    const __m256i base = Set16(bias[0], bias[1]);
    const __m256i seven = _mm256_set1_epi16(7);
    const auto indices = [&](__m256i a) {
        a = _mm256_add_epi16(_mm256_mullo_epi16(a, seven), base);
        // At least d: greater than d - 1
        const __m256i t4 = _mm256_cmpgt_epi16(a, _mm256_add_epi16(d4, ones));
        a = _mm256_sub_epi16(a, _mm256_and_si256(t4, d4));
        const __m256i t2 = _mm256_cmpgt_epi16(a, _mm256_add_epi16(d2, ones));
        a = _mm256_sub_epi16(a, _mm256_and_si256(t2, d2));
        const __m256i t1 = _mm256_cmpgt_epi16(a, _mm256_add_epi16(d1, ones));
        const __m256i negative = _mm256_add_epi16(
            _mm256_add_epi16(_mm256_slli_epi16(t4, 2), _mm256_slli_epi16(t2, 1)), t1);
        const __m256i index = _mm256_and_si256(negative, seven);
        return _mm256_xor_si256(
            index, _mm256_srli_epi16(_mm256_cmpgt_epi16(_mm256_set1_epi16(2), index), 15));
    };
    const __m256i lo = _mm256_packs_epi32(_mm256_srli_epi32(rows[0], 24), _mm256_srli_epi32(rows[1], 24));
    const __m256i hi = _mm256_packs_epi32(_mm256_srli_epi32(rows[2], 24), _mm256_srli_epi32(rows[3], 24));
    __m256i packed = _mm256_packus_epi16(indices(lo), indices(hi));
    packed = _mm256_maddubs_epi16(packed, _mm256_set1_epi16(0x0801));
    packed = _mm256_madd_epi16(packed, _mm256_set1_epi32(0x00400001));
    alignas(32) u32 row[8];
    _mm256_store_si256(reinterpret_cast<__m256i*>(row), packed);
    for (u32 n = 0; n < 2; ++n) {
        const u32* const r = row + n * 4;
        const u64 bits = u64{largest[n]} | (u64{smallest[n]} << 8) | (u64{r[0]} << 16) |
                         (u64{r[1]} << 28) | (u64{r[2]} << 40) | (u64{r[3]} << 52);
        std::memcpy(dest + n * 16, &bits, sizeof(bits));
    }
}

static void Alphas(__m256i v, u32 (&out)[2]) {
    out[0] = static_cast<u32>(_mm256_cvtsi256_si32(v)) >> 24;
    out[1] = static_cast<u32>(_mm_cvtsi128_si32(_mm256_extracti128_si256(v, 1))) >> 24;
}

// Two blocks side by side in src. pitch is in bytes. low and high get the smallest and largest
// value of each channel of a block, in every pixel of its half. Returns false when either block
// needs a path of its own: one flat colour, or BC1 with transparent pixels.
template <bool Bc1>
static bool Read(const u8* src, size_t pitch, __m256i (&rows)[4], __m256i& low, __m256i& high) {
    for (size_t i = 0; i < 4; ++i) {
        rows[i] = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i * pitch));
    }
    low = _mm256_min_epu8(_mm256_min_epu8(rows[0], rows[1]), _mm256_min_epu8(rows[2], rows[3]));
    high = _mm256_max_epu8(_mm256_max_epu8(rows[0], rows[1]), _mm256_max_epu8(rows[2], rows[3]));
    low = _mm256_min_epu8(low, _mm256_shuffle_epi32(low, _MM_SHUFFLE(1, 0, 3, 2)));
    low = _mm256_min_epu8(low, _mm256_shuffle_epi32(low, _MM_SHUFFLE(2, 3, 0, 1)));
    high = _mm256_max_epu8(high, _mm256_shuffle_epi32(high, _MM_SHUFFLE(1, 0, 3, 2)));
    high = _mm256_max_epu8(high, _mm256_shuffle_epi32(high, _MM_SHUFFLE(2, 3, 0, 1)));
    const u32 equal = static_cast<u32>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(low, high)));
    if ((equal & 7) == 7 || ((equal >> 16) & 7) == 7) {
        return false;
    }
    if constexpr (Bc1) {
        u32 smallest[2];
        Alphas(low, smallest);
        if (smallest[0] < 128 || smallest[1] < 128) {
            return false;
        }
    }
    return true;
}

// Two blocks side by side in src. Returns false, with nothing written, when Read does.
template <bool Bc1>
static bool Compress(u8* dest, const u8* src, size_t pitch) {
    __m256i rows[4];
    __m256i low;
    __m256i high;
    if (!Read<Bc1>(src, pitch, rows, low, high)) {
        _mm256_zeroupper();
        return false;
    }
    if constexpr (Bc1) {
        CompressColor(dest, 8, rows, low, high);
    } else {
        u32 smallest[2];
        u32 largest[2];
        Alphas(low, smallest);
        Alphas(high, largest);
        CompressAlpha(dest, rows, smallest, largest);
        CompressColor(dest + 8, 16, rows, low, high);
    }
    _mm256_zeroupper();
    return true;
}

// One pair of blocks between the steps of CompressRun.
struct Pending {
    Block block;
    __m256i low;
    __m256i high;
    __m256i index;
    alignas(32) float axis[8];
    u32 max16[2];
    u32 min16[2];
    u8* dest; // Of the colours
    bool changed;
};

constexpr u32 RUN_PAIRS = 8;

// Up to RUN_PAIRS pairs of whole blocks from the start of a row of `blocks`, at least two. Blocks
// pair up as in CompressTile: where Read refuses a pair, its first block is left to the caller (a
// bit in `left`) and the next pair starts one block later. Returns the number of blocks passed, at
// most 32.
// CompressColor finishes one pair before it starts the next, and each of its steps waits for the
// one before. Here every step runs over all pairs before the next step starts, so the processor
// can work on several pairs at a time. The same statements for each pair, so the same bytes.
template <bool Bc1>
static u32 CompressRun(u8* dest, const u8* src, size_t pitch, u32 blocks, u32& left) {
    constexpr size_t stride = Bc1 ? 8 : 16;
    Pending pending[RUN_PAIRS];
    u32 pairs = 0;
    u32 at = 0;
    left = 0;
    while (pairs < RUN_PAIRS && at < 31 && blocks - at >= 2) {
        Pending& pair = pending[pairs];
        __m256i rows[4];
        if (!Read<Bc1>(src + size_t{at} * 16, pitch, rows, pair.low, pair.high)) {
            left |= 1U << at;
            ++at;
            continue;
        }
        u8* const out = dest + at * stride;
        if constexpr (Bc1) {
            pair.dest = out;
        } else {
            u32 smallest[2];
            u32 largest[2];
            Alphas(pair.low, smallest);
            Alphas(pair.high, largest);
            if (smallest[0] == largest[0] && smallest[1] == largest[1]) {
                // One alpha value in each block. CompressAlpha gives every pixel index 1 then.
                for (u32 n = 0; n < 2; ++n) {
                    const u64 bits = u64{largest[n]} * 0x0101 | 0x2492'4924'9249'0000ULL;
                    std::memcpy(out + n * 16, &bits, sizeof(bits));
                }
            } else {
                CompressAlpha(out, rows, smallest, largest);
            }
            pair.dest = out + 8;
        }
        Load(pair.block, rows);
        ++pairs;
        at += 2;
    }
    for (u32 i = 0; i < pairs; ++i) {
        Pending& pair = pending[i];
        _mm256_store_ps(pair.axis, Axis(pair.block, pair.low, pair.high));
    }
    for (u32 i = 0; i < pairs; ++i) {
        Pending& pair = pending[i];
        Endpoints(pair.block, pair.axis, pair.max16, pair.min16);
    }
    for (u32 i = 0; i < pairs; ++i) {
        Pending& pair = pending[i];
        pair.index = Match(pair.block, pair.max16, pair.min16);
    }
    for (u32 i = 0; i < pairs; ++i) {
        Pending& pair = pending[i];
        pair.changed = Refine(pair.block, pair.index, pair.max16, pair.min16);
    }
    for (u32 i = 0; i < pairs; ++i) {
        Pending& pair = pending[i];
        if (pair.changed) {
            pair.index = Match(pair.block, pair.max16, pair.min16);
        }
        Store(pair.dest, stride, pair.index, pair.max16, pair.min16);
    }
    _mm256_zeroupper();
    return at;
}

} // namespace Pair
#if defined(__clang__)
#pragma clang attribute pop
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif
#endif

} // namespace FastBC
#endif

#ifdef BCN_AVX2
static bool HasAvx2() {
    return Common::g_cpu_caps.avx2;
}
#endif
using BCNCompressor = void(u8* block_output, const u8* block_input, bool any_alpha);

// Texels past the right and bottom edge count as zero.
template <u32 BytesPerBlock, bool ThresholdAlpha>
static void CompressTile(const u8* data, size_t pitch, u32 width, u32 height, u8* output,
                         size_t output_pitch, BCNCompressor f) {
    constexpr u8 alpha_threshold = 128;
    constexpr u32 bytes_per_px = 4;
#ifdef BCN_AVX2
    const bool pair = HasAvx2();
#endif
    for (u32 y = 0; y < height; y += 4) {
        for (u32 x = 0; x < width; x += 4) {
            u8* const block_output = output + (y / 4) * output_pitch + (x / 4) * BytesPerBlock;
#ifdef BCN_SSE41
            const u8* const texels = data + y * pitch + size_t{x} * bytes_per_px;
#ifdef BCN_AVX2
            // Two full blocks. width - x and height - y do not wrap: the loops keep x < width and
            // y < height.
            if (pair && width - x >= 8 && height - y >= 4 &&
                FastBC::Pair::Compress<ThresholdAlpha>(block_output, texels, pitch)) {
                x += 4;
                continue;
            }
#endif
            if (Common::g_cpu_caps.sse4_1 && width - x >= 4 && height - y >= 4 &&
                FastBC::Compress<ThresholdAlpha>(block_output, texels, pitch)) {
                continue;
            }
#endif
            // Gather 4x4 block of RGBA texels
            u8 input_colors[4][4][4]{};
            bool any_alpha = false;
            for (u32 j = 0; j < 4 && y + j < height; j++) {
                for (u32 i = 0; i < 4 && x + i < width; i++) {
                    const u8* const texel = data + (y + j) * pitch + size_t{x + i} * bytes_per_px;
                    if constexpr (ThresholdAlpha) {
                        if (texel[3] < alpha_threshold) {
                            any_alpha = true;
                            continue;
                        }
                        std::memcpy(input_colors[j][i], texel, 3);
                        input_colors[j][i][3] = 255;
                    } else {
                        std::memcpy(input_colors[j][i], texel, bytes_per_px);
                    }
                }
            }
            f(block_output, reinterpret_cast<u8*>(input_colors), any_alpha);
        }
    }
}

template <u32 BytesPerBlock, bool ThresholdAlpha = false>
void CompressBCN(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                 std::span<uint8_t> output, BCNCompressor f) {
    const size_t pitch = size_t{width} * 4;
    const size_t output_pitch = size_t{BytesPerBlock} * Common::DivideUp(width, 4U);
    const size_t output_plane = output_pitch * Common::DivideUp(height, 4U);

    Common::ThreadWorker& workers{GetThreadWorkers()};

    for (u32 z = 0; z < depth; z++) {
        // Also when queueing a row throws: the rows already queued use the caller's buffers.
        SCOPE_EXIT {
            workers.WaitForRequests();
        };
        for (u32 y = 0; y < height; y += 4) {
            workers.QueueWork([z, y, width, height, pitch, output_pitch, output_plane, f, data,
                               output] {
                CompressTile<BytesPerBlock, ThresholdAlpha>(
                    data.data() + (size_t{z} * height + y) * pitch, pitch, width,
                    (std::min)(height - y, 4U),
                    output.data() + z * output_plane + (y / 4) * output_pitch, output_pitch, f);
            });
        }
    }
}

static void CompressBlockBC1(u8* block_output, const u8* block_input, bool any_alpha) {
    stb_compress_bc1_block(block_output, block_input, any_alpha, STB_DXT_NORMAL);
}

static void CompressBlockBC3(u8* block_output, const u8* block_input, bool) {
    stb_compress_bc3_block(block_output, block_input, STB_DXT_NORMAL);
}

void CompressBC1(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                 std::span<uint8_t> output) {
    CompressBCN<8, true>(data, width, height, depth, output, CompressBlockBC1);
}

void CompressBC3(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                 std::span<uint8_t> output) {
    CompressBCN<16, false>(data, width, height, depth, output, CompressBlockBC3);
}

#ifdef BCN_AVX2
// CompressTile with the paired encoder taking each row in runs of pairs. CompressTile converts
// what the runs leave, so every block gets the bytes CompressTile gives it.
template <u32 BytesPerBlock, bool ThresholdAlpha>
static void CompressTileRuns(const u8* data, size_t pitch, u32 width, u32 height, u8* output,
                             size_t output_pitch, BCNCompressor f) {
    const auto rest = [&](u32 x, u32 y, u32 rest_width, u32 rest_height) {
        CompressTile<BytesPerBlock, ThresholdAlpha>(
            data + y * pitch + size_t{x} * 4, pitch, rest_width, rest_height,
            output + (y / 4) * output_pitch + (x / 4) * BytesPerBlock, output_pitch, f);
    };
    for (u32 y = 0; y < height; y += 4) {
        u32 x = 0;
        // Pairs are two whole blocks. width - x does not wrap: a run passes whole blocks only.
        while (height - y >= 4 && width - x >= 8) {
            u32 left;
            const u32 blocks = FastBC::Pair::CompressRun<ThresholdAlpha>(
                output + (y / 4) * output_pitch + (x / 4) * BytesPerBlock,
                data + y * pitch + size_t{x} * 4, pitch, (width - x) / 4, left);
            for (; left != 0; left &= left - 1) {
                rest(x + static_cast<u32>(std::countr_zero(left)) * 4, y, 4, 4);
            }
            x += blocks * 4;
        }
        if (x < width) {
            rest(x, y, width - x, (std::min)(height - y, 4U));
        }
    }
}
#endif

void CompressTileBC1(const u8* data, size_t pitch, u32 width, u32 height, u8* output,
                     size_t output_pitch) {
#ifdef BCN_AVX2
    if (HasAvx2()) {
        CompressTileRuns<8, true>(data, pitch, width, height, output, output_pitch,
                                  CompressBlockBC1);
        return;
    }
#endif
    CompressTile<8, true>(data, pitch, width, height, output, output_pitch, CompressBlockBC1);
}

void CompressTileBC3(const u8* data, size_t pitch, u32 width, u32 height, u8* output,
                     size_t output_pitch) {
#ifdef BCN_AVX2
    if (HasAvx2()) {
        CompressTileRuns<16, false>(data, pitch, width, height, output, output_pitch,
                                    CompressBlockBC3);
        return;
    }
#endif
    CompressTile<16, false>(data, pitch, width, height, output, output_pitch, CompressBlockBC3);
}

} // namespace Tegra::Texture::BCN
