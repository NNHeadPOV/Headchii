// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// HEADCHI_BC7: the BC7 block encoder, on the CPU. VideoCommon::Bc7::BlockEncoder is the compute
// shader's own source (host_shaders/bc7_block_encoder.glsl) compiled as C++, so what these tests
// find holds for the card too. Blocks are decoded with the tree's BC7 decoder (bcn::DecodeBc7).
// No graphics card is needed.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include <bc_decoder.h>
#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/texture_cache/bc7_cpu.h"

namespace {

using VideoCommon::Bc7::BlockEncoder;
using Block = std::array<u8, 64>; // 16 texels, RGBA

// The same numbers on every platform (no library distribution, no floating point).
struct Rng {
    u32 state;
    int Below(int n) {
        state = state * 1664525u + 1013904223u;
        return static_cast<int>((state >> 8) % static_cast<u32>(n));
    }
};

Block Decode7(const std::array<u8, 16>& block) {
    Block out;
    bcn::DecodeBc7(block.data(), out.data(), 0, 0, 4, 4);
    return out;
}

u32 SquaredError(const Block& a, const Block& b) {
    u32 total = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        const int d = int{a[i]} - int{b[i]};
        total += static_cast<u32>(d * d);
    }
    return total;
}

int LargestError(const Block& a, const Block& b) {
    int largest = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        largest = (std::max)(largest, std::abs(int{a[i]} - int{b[i]}));
    }
    return largest;
}

double Psnr(u64 squared_error, u64 values) {
    if (squared_error == 0) {
        return 99.0;
    }
    return 10.0 * std::log10(255.0 * 255.0 * static_cast<double>(values) /
                             static_cast<double>(squared_error));
}

// --- The kinds of block --------------------------------------------------------------------------

enum class Kind {
    Flat,       // one colour and one alpha
    Gradient,   // opaque, a ramp between two colours in some direction
    Edge,       // opaque, two colours along a straight edge
    EdgeGrain,  // the same with +-4 of grain on each side
    Grain,      // opaque, one colour with +-16 of grain
    Noise,      // opaque, every value random
    NoiseAlpha, // every value random, alpha too
    Mask,       // a colour ramp with alpha 0 or 255 at random: alpha is data of its own
    AlphaRamp,  // a colour ramp one way, an alpha ramp across it
    UnderZero,  // two colours along an edge, alpha 0 everywhere: colour is data under alpha 0
    Normal,     // (x, x, x, y): a two-channel normal map as ASTC decodes it
    Count,
};

constexpr std::array<const char*, static_cast<size_t>(Kind::Count)> kind_names{
    "flat",          "gradient",   "edge",       "edge + grain",  "grain",          "noise",
    "noise + alpha", "0/255 mask", "alpha ramp", "under alpha 0", "normal x,x,x,y",
};

int Clamp8(int v) {
    return (std::clamp)(v, 0, 255);
}

void Ramp(Block& px, Rng& rng, int channels) {
    int a[4];
    int b[4];
    for (int c = 0; c < 4; ++c) {
        a[c] = rng.Below(256);
        b[c] = rng.Below(256);
    }
    int dx = rng.Below(7) - 3;
    int dy = rng.Below(7) - 3;
    if (dx == 0 && dy == 0) {
        dx = 1;
    }
    const int t_min = (std::min)(0, 3 * dx) + (std::min)(0, 3 * dy);
    const int t_max = (std::max)(0, 3 * dx) + (std::max)(0, 3 * dy);
    for (int i = 0; i < 16; ++i) {
        const int t = (i % 4) * dx + (i / 4) * dy - t_min;
        for (int c = 0; c < channels; ++c) {
            px[i * 4 + c] = static_cast<u8>(a[c] + (b[c] - a[c]) * t / (t_max - t_min));
        }
    }
}

void TwoColours(Block& px, Rng& rng) {
    int a[3];
    int b[3];
    for (int c = 0; c < 3; ++c) {
        a[c] = rng.Below(256);
        b[c] = rng.Below(256);
    }
    int nx = rng.Below(7) - 3;
    int ny = rng.Below(7) - 3;
    if (nx == 0 && ny == 0) {
        ny = 1;
    }
    // Twice the distance from the block's middle along (nx, ny), against an offset.
    const int offset = rng.Below(9) - 4;
    for (int i = 0; i < 16; ++i) {
        const bool side = (2 * (i % 4) - 3) * nx + (2 * (i / 4) - 3) * ny > offset;
        for (int c = 0; c < 3; ++c) {
            px[i * 4 + c] = static_cast<u8>(side ? a[c] : b[c]);
        }
    }
}

Block Make(Kind kind, Rng& rng) {
    Block px{};
    for (int i = 0; i < 16; ++i) {
        px[i * 4 + 3] = 255;
    }
    switch (kind) {
    case Kind::Flat: {
        const int colour[4]{rng.Below(256), rng.Below(256), rng.Below(256), rng.Below(256)};
        for (int i = 0; i < 64; ++i) {
            px[i] = static_cast<u8>(colour[i % 4]);
        }
        break;
    }
    case Kind::Gradient:
        Ramp(px, rng, 3);
        break;
    case Kind::Edge:
        TwoColours(px, rng);
        break;
    case Kind::EdgeGrain:
        TwoColours(px, rng);
        for (int i = 0; i < 16; ++i) {
            for (int c = 0; c < 3; ++c) {
                px[i * 4 + c] = static_cast<u8>(Clamp8(px[i * 4 + c] + rng.Below(9) - 4));
            }
        }
        break;
    case Kind::Grain: {
        const int colour[3]{rng.Below(256), rng.Below(256), rng.Below(256)};
        for (int i = 0; i < 16; ++i) {
            for (int c = 0; c < 3; ++c) {
                px[i * 4 + c] = static_cast<u8>(Clamp8(colour[c] + rng.Below(33) - 16));
            }
        }
        break;
    }
    case Kind::Noise:
        for (int i = 0; i < 16; ++i) {
            for (int c = 0; c < 3; ++c) {
                px[i * 4 + c] = static_cast<u8>(rng.Below(256));
            }
        }
        break;
    case Kind::NoiseAlpha:
        for (int i = 0; i < 64; ++i) {
            px[i] = static_cast<u8>(rng.Below(256));
        }
        break;
    case Kind::Mask:
        Ramp(px, rng, 3);
        for (int i = 0; i < 16; ++i) {
            px[i * 4 + 3] = rng.Below(2) != 0 ? 255 : 0;
        }
        break;
    case Kind::AlphaRamp: {
        Ramp(px, rng, 3);
        const int a0 = rng.Below(256);
        const int a1 = rng.Below(256);
        for (int i = 0; i < 16; ++i) {
            px[i * 4 + 3] = static_cast<u8>(a0 + (a1 - a0) * (i % 4) / 3);
        }
        break;
    }
    case Kind::UnderZero:
        TwoColours(px, rng);
        for (int i = 0; i < 16; ++i) {
            px[i * 4 + 3] = 0;
        }
        break;
    case Kind::Normal:
        for (int i = 0; i < 16; ++i) {
            const int x = 128 + rng.Below(5) + (i % 4) * 6;
            const int y = 128 + rng.Below(5) - (i / 4) * 5;
            px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = static_cast<u8>(x);
            px[i * 4 + 3] = static_cast<u8>(y);
        }
        break;
    case Kind::Count:
        break;
    }
    return px;
}

struct Result {
    double psnr;       // over all four channels
    int largest;       // the largest error of one value
    u64 squared_error; // summed
    u32 own_differs;   // blocks whose decoded error is not what the encoder counted
    std::array<u32, 8> modes;
};

constexpr int BlocksPerKind = 2000;

template <typename Encode>
Result Measure(Kind kind, Encode&& encode) {
    Rng rng{0x1234u + static_cast<u32>(kind) * 977u};
    Result result{};
    for (int n = 0; n < BlocksPerKind; ++n) {
        const Block px = Make(kind, rng);
        u32 own = 0;
        int mode = 0;
        const Block out = encode(px, own, mode);
        const u32 error = SquaredError(px, out);
        result.squared_error += error;
        result.largest = (std::max)(result.largest, LargestError(px, out));
        result.own_differs += error != own ? 1 : 0;
        ++result.modes[static_cast<size_t>(mode) & 7];
    }
    result.psnr = Psnr(result.squared_error, u64{BlocksPerKind} * 64);
    return result;
}

Result MeasureBc7(Kind kind, int quality) {
    BlockEncoder encoder;
    return Measure(kind, [&](const Block& px, u32& own, int& mode) {
        const Block out = Decode7(encoder.Encode(px.data(), quality));
        own = encoder.Error();
        mode = encoder.Mode();
        return out;
    });
}

// --- Today's BC1 / BC3 encoder (host_shaders/bc_encoder.comp), the same steps on the CPU ---------

struct Vec3 {
    float r, g, b;
};

u32 Pack565(Vec3 c) {
    const auto q = [](float v, float top) {
        return static_cast<u32>(std::lround((std::clamp)(v, 0.0f, 1.0f) * top));
    };
    return (q(c.r, 31.0f) << 11) | (q(c.g, 63.0f) << 5) | q(c.b, 31.0f);
}

Vec3 Unpack565(u32 value) {
    const u32 r = (value >> 11) & 31, g = (value >> 5) & 63, b = value & 31;
    return {static_cast<float>((r << 3) | (r >> 2)) / 255.0f,
            static_cast<float>((g << 2) | (g >> 4)) / 255.0f,
            static_cast<float>((b << 3) | (b >> 2)) / 255.0f};
}

// The colour block of bc_encoder.comp without punch-through (as BC3 uses it), decoded again.
void Bc3Colour(const Block& px, Block& out) {
    float lo[3]{1, 1, 1}, hi[3]{0, 0, 0};
    float texels[16][3];
    for (int i = 0; i < 16; ++i) {
        for (int c = 0; c < 3; ++c) {
            texels[i][c] = static_cast<float>(px[i * 4 + c]) / 255.0f;
            lo[c] = (std::min)(lo[c], texels[i][c]);
            hi[c] = (std::max)(hi[c], texels[i][c]);
        }
    }
    const float extent[3]{hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]};
    const int major =
        extent[1] >= extent[0] && extent[1] >= extent[2] ? 1 : (extent[0] >= extent[2] ? 0 : 2);
    float covariance[3]{};
    for (int i = 0; i < 16; ++i) {
        for (int c = 0; c < 3; ++c) {
            covariance[c] += (texels[i][c] - (lo[c] + hi[c]) * 0.5f) *
                             (texels[i][major] - (lo[major] + hi[major]) * 0.5f);
        }
    }
    float e0[3], e1[3];
    for (int c = 0; c < 3; ++c) {
        e0[c] = covariance[c] < 0.0f ? lo[c] : hi[c];
        e1[c] = covariance[c] < 0.0f ? hi[c] : lo[c];
        const float inset = (e0[c] - e1[c]) / 16.0f;
        e0[c] -= inset;
        e1[c] += inset;
    }
    u32 q0 = Pack565({e0[0], e0[1], e0[2]});
    u32 q1 = Pack565({e1[0], e1[1], e1[2]});
    if (q0 < q1) {
        std::swap(q0, q1);
    }
    const Vec3 p0 = Unpack565(q0), p1 = Unpack565(q1);
    Vec3 palette[4]{p0,
                    p1,
                    {(2 * p0.r + p1.r) / 3, (2 * p0.g + p1.g) / 3, (2 * p0.b + p1.b) / 3},
                    {(p0.r + 2 * p1.r) / 3, (p0.g + 2 * p1.g) / 3, (p0.b + 2 * p1.b) / 3}};
    for (int i = 0; i < 16; ++i) {
        int best = 0;
        float best_d = 1e9f;
        for (int p = 0; p < (q0 == q1 ? 1 : 4); ++p) {
            const float dr = texels[i][0] - palette[p].r, dg = texels[i][1] - palette[p].g,
                        db = texels[i][2] - palette[p].b;
            const float d = dr * dr + dg * dg + db * db;
            if (d < best_d) {
                best_d = d;
                best = p;
            }
        }
        out[i * 4] = static_cast<u8>(std::lround(palette[best].r * 255.0f));
        out[i * 4 + 1] = static_cast<u8>(std::lround(palette[best].g * 255.0f));
        out[i * 4 + 2] = static_cast<u8>(std::lround(palette[best].b * 255.0f));
    }
}

// BC3 of bc_encoder.comp: the colour block above and the eight-step alpha block, decoded.
Block Bc3RoundTrip(const Block& px) {
    Block out{};
    Bc3Colour(px, out);
    int lo = 255, hi = 0;
    for (int i = 0; i < 16; ++i) {
        lo = (std::min)(lo, int{px[i * 4 + 3]});
        hi = (std::max)(hi, int{px[i * 4 + 3]});
    }
    for (int i = 0; i < 16; ++i) {
        if (hi == lo) {
            out[i * 4 + 3] = static_cast<u8>(hi);
            continue;
        }
        const float t = static_cast<float>(px[i * 4 + 3] - lo) / static_cast<float>(hi - lo);
        const int q = (std::clamp)(static_cast<int>(std::lround(t * 7.0f)), 0, 7);
        // Step q of 7 between alpha1 (lo) and alpha0 (hi), as BC3 decodes it.
        out[i * 4 + 3] = static_cast<u8>(((7 - q) * lo + q * hi + 3) / 7);
    }
    return out;
}

// BC1 of bc_encoder.comp for an opaque block: the colour block, alpha 255.
Block Bc1RoundTrip(const Block& px) {
    Block out{};
    Bc3Colour(px, out);
    for (int i = 0; i < 16; ++i) {
        out[i * 4 + 3] = 255;
    }
    return out;
}

// Appends the low `bits` bits of value to a block being built by hand.
void Put(std::array<u8, 16>& block, int& position, u32 value, int bits) {
    for (int i = 0; i < bits; ++i) {
        if (((value >> i) & 1) != 0) {
            block[static_cast<size_t>(position + i) >> 3] |=
                static_cast<u8>(1u << ((position + i) & 7));
        }
    }
    position += bits;
}

} // Anonymous namespace

TEST_CASE("BC7 tables: the shapes are the decoder's, flat values are exact", "[video_core][bc7]") {
    // A mode 3 block written by hand: part 0 black, part 1 white, every index 0. What the decoder
    // shows is the shape.
    for (int shape = 0; shape < 64; ++shape) {
        std::array<u8, 16> block{};
        int position = 0;
        Put(block, position, 8, 4);
        Put(block, position, static_cast<u32>(shape), 6);
        for (int c = 0; c < 3; ++c) {
            Put(block, position, 0, 7);
            Put(block, position, 0, 7);
            Put(block, position, 127, 7);
            Put(block, position, 127, 7);
        }
        Put(block, position, 0, 1);
        Put(block, position, 0, 1);
        Put(block, position, 1, 1);
        Put(block, position, 1, 1);
        const Block out = Decode7(block);
        u32 mask = 0;
        for (int i = 0; i < 16; ++i) {
            REQUIRE((out[i * 4] == 0 || out[i * 4] == 255));
            mask |= out[i * 4] == 255 ? 1u << i : 0u;
        }
        REQUIRE(mask == BlockEncoder::Shape(shape));
        // The anchor is a texel of part 1, and texel 0 is always in part 0.
        REQUIRE(((mask >> BlockEncoder::ShapeAnchor(shape)) & 1) == 1);
        REQUIRE((mask & 1) == 0);
    }
    // Every flat value in every channel, alone and together, at every setting.
    BlockEncoder encoder;
    for (int quality = 0; quality < 3; ++quality) {
        for (int value = 0; value < 256; ++value) {
            for (int channel = 0; channel < 5; ++channel) {
                Block px{};
                for (int i = 0; i < 16; ++i) {
                    for (int c = 0; c < 4; ++c) {
                        px[i * 4 + c] = static_cast<u8>(
                            channel == 4 || channel == c ? value : (c * 61 + 7) & 255);
                    }
                }
                const Block out = Decode7(encoder.Encode(px.data(), quality));
                REQUIRE(out == px);
                REQUIRE(encoder.Error() == 0);
            }
        }
    }
}

TEST_CASE("BC7 every shape: two flat colours along it are exact", "[video_core][bc7]") {
    // Colours whose three channels have the same low bit: mode 3 holds them exactly, mode 6 (its
    // p bits are 1 in an opaque block) can not hold the even ones. So the encoder has to find the
    // shape, and a wrong shape table, anchor or bit position shows as an error.
    BlockEncoder encoder;
    Rng rng{42};
    for (int quality = 0; quality < 3; ++quality) {
        for (int shape = 0; shape < 64; ++shape) {
            for (int round = 0; round < 8; ++round) {
                const int low0 = rng.Below(2), low1 = round < 4 ? 0 : rng.Below(2);
                int a[3], b[3];
                for (int c = 0; c < 3; ++c) {
                    a[c] = (rng.Below(128) << 1) | low0;
                    b[c] = (rng.Below(128) << 1) | low1;
                }
                Block px{};
                for (int i = 0; i < 16; ++i) {
                    const bool part1 = ((BlockEncoder::Shape(shape) >> i) & 1) != 0;
                    for (int c = 0; c < 3; ++c) {
                        px[i * 4 + c] = static_cast<u8>(part1 ? b[c] : a[c]);
                    }
                    px[i * 4 + 3] = 255;
                }
                const Block out = Decode7(encoder.Encode(px.data(), quality));
                INFO("quality " << quality << " shape " << shape << " round " << round);
                REQUIRE(out == px);
            }
        }
    }
}

TEST_CASE("BC7 the error the encoder counts is the decoder's", "[video_core][bc7]") {
    // Holds only if every field of every mode is written where the format has it.
    for (int quality = 0; quality < 3; ++quality) {
        std::array<u32, 8> modes{};
        for (int kind = 0; kind < static_cast<int>(Kind::Count); ++kind) {
            const Result result = MeasureBc7(static_cast<Kind>(kind), quality);
            INFO("quality " << quality << " kind " << kind_names[static_cast<size_t>(kind)]);
            REQUIRE(result.own_differs == 0);
            for (size_t mode = 0; mode < 8; ++mode) {
                modes[mode] += result.modes[mode];
            }
        }
        // Every mode the encoder has was used, so every mode was checked.
        for (const int mode : {1, 3, 4, 5, 6, 7}) {
            INFO("quality " << quality << " mode " << mode);
            REQUIRE((modes[static_cast<size_t>(mode)] > 0 || (quality == 0 && mode == 1)));
        }
        REQUIRE(modes[0] == 0);
        REQUIRE(modes[2] == 0);
    }
}

TEST_CASE("BC7 one alpha value stays exactly that value", "[video_core][bc7]") {
    // Opaque stays opaque, alpha 0 stays 0, and any other single value too, whatever the colours.
    BlockEncoder encoder;
    Rng rng{7};
    for (int quality = 0; quality < 3; ++quality) {
        for (int n = 0; n < 6000; ++n) {
            const Kind kind = static_cast<Kind>(1 + n % 5); // gradient .. noise
            Block px = Make(kind, rng);
            const int alpha = n % 3 == 0 ? 255 : (n % 3 == 1 ? 0 : rng.Below(256));
            for (int i = 0; i < 16; ++i) {
                px[i * 4 + 3] = static_cast<u8>(alpha);
            }
            const Block out = Decode7(encoder.Encode(px.data(), quality));
            for (int i = 0; i < 16; ++i) {
                REQUIRE(out[i * 4 + 3] == alpha);
            }
        }
    }
}

TEST_CASE("BC7 colour under alpha 0 is kept like any other colour", "[video_core][bc7]") {
    // The game keeps masks in alpha: a texel with alpha 0 still has a colour that is used.
    // The same colours with alpha 0 and with alpha 255 must come out equally well.
    BlockEncoder encoder;
    for (int quality = 0; quality < 3; ++quality) {
        Rng rng{99};
        u64 opaque_error = 0, hidden_error = 0;
        int hidden_largest = 0;
        for (int n = 0; n < 2000; ++n) {
            Block px = Make(n % 2 == 0 ? Kind::Edge : Kind::Gradient, rng);
            const Block opaque_out = Decode7(encoder.Encode(px.data(), quality));
            opaque_error += SquaredError(px, opaque_out);
            for (int i = 0; i < 16; ++i) {
                px[i * 4 + 3] = 0;
            }
            const Block hidden_out = Decode7(encoder.Encode(px.data(), quality));
            hidden_error += SquaredError(px, hidden_out);
            hidden_largest = (std::max)(hidden_largest, LargestError(px, hidden_out));
        }
        INFO("quality " << quality << " opaque " << opaque_error << " under 0 " << hidden_error);
        // Not the same bits (two-part modes differ with alpha), but the same class of error.
        REQUIRE(Psnr(hidden_error, 2000 * 64) > Psnr(opaque_error, 2000 * 64) - 3.0);
        REQUIRE(hidden_largest <= 12);
    }
}

namespace {

// What each kind has to reach: PSNR in dB over all four channels (at least), the largest error of
// one value (at most). Set a little under what the encoder gives (the hidden test at the end of
// this file prints the numbers), so a change that costs quality fails here. Noise can not be
// compressed 4:1 by anything: its limits only say that the encoder does not break on it.
struct Limit {
    double psnr[3]; // quality 0, 1, 2
    int largest[3];
};

constexpr std::array<Limit, static_cast<size_t>(Kind::Count)> limits{{
    /* flat          */ {{99.0, 99.0, 99.0}, {0, 0, 0}},
    /* gradient      */ {{45.9, 46.2, 47.6}, {11, 12, 10}},
    /* edge          */ {{55.0, 55.0, 55.0}, {2, 3, 3}},
    /* edge + grain  */ {{43.8, 43.9, 44.2}, {9, 9, 9}},
    /* grain         */ {{33.9, 34.3, 34.8}, {26, 25, 25}},
    /* noise         */ {{15.9, 16.6, 17.1}, {255, 255, 255}},
    /* noise + alpha */ {{14.6, 14.8, 15.3}, {255, 255, 255}},
    /* 0/255 mask    */ {{37.2, 37.2, 37.3}, {21, 21, 22}},
    /* alpha ramp    */ {{38.0, 38.0, 38.1}, {28, 21, 28}},
    /* under alpha 0 */ {{53.4, 53.4, 53.4}, {2, 2, 2}},
    /* normal        */ {{45.0, 45.0, 45.1}, {5, 5, 5}},
}};

} // Anonymous namespace

TEST_CASE("BC7 each kind of block stays within its limit", "[video_core][bc7]") {
    for (int kind = 0; kind < static_cast<int>(Kind::Count); ++kind) {
        for (int quality = 0; quality < 3; ++quality) {
            const Result result = MeasureBc7(static_cast<Kind>(kind), quality);
            const Limit& limit = limits[static_cast<size_t>(kind)];
            INFO(kind_names[static_cast<size_t>(kind)] << " quality " << quality << ": psnr "
                                                       << result.psnr << " largest "
                                                       << result.largest);
            REQUIRE(result.psnr >= limit.psnr[quality]);
            REQUIRE(result.largest <= limit.largest[quality]);
        }
    }
}

TEST_CASE("BC7 more work gives a better texture", "[video_core][bc7]") {
    // Prepared ahead (1) against the fast setting (0), and with time to spare (2) against 1.
    // Over everything that can be compressed the squared error must fall. Kind by kind a setting
    // may lose a little to the one before it (it chooses its two-part shape another way), but
    // never more than 0.1 dB.
    u64 total[3]{};
    for (int kind = 0; kind < static_cast<int>(Kind::Count); ++kind) {
        Result results[3];
        for (int quality = 0; quality < 3; ++quality) {
            results[quality] = MeasureBc7(static_cast<Kind>(kind), quality);
            if (static_cast<Kind>(kind) != Kind::Noise &&
                static_cast<Kind>(kind) != Kind::NoiseAlpha) {
                total[quality] += results[quality].squared_error;
            }
        }
        INFO(kind_names[static_cast<size_t>(kind)] << ": " << results[0].psnr << " "
                                                   << results[1].psnr << " " << results[2].psnr);
        REQUIRE(results[1].psnr >= results[0].psnr - 0.1);
        REQUIRE(results[2].psnr >= results[1].psnr - 0.1);
    }
    REQUIRE(total[1] < total[0]);
    REQUIRE(total[2] < total[1]);
}

TEST_CASE("BC7 against today's BC1 and BC3 encoder", "[video_core][bc7]") {
    // bc_encoder.comp's steps on the CPU: BC3 for everything, BC1 for the opaque kinds (what the
    // "astc_opaque" scan sends there). BC7's fast setting has to beat them by 6 dB (a quarter of
    // the squared error) where BC1/BC3 show their banding and blocks: ramps, edges, alpha that is
    // data. On grain and on a two-channel normal map BC3 is already near what 8 bits a pixel can
    // hold, and BC7 only has to be at least 1 dB better.
    for (const Kind kind : {Kind::Flat, Kind::Gradient, Kind::Edge, Kind::EdgeGrain, Kind::Grain,
                            Kind::Mask, Kind::AlphaRamp, Kind::UnderZero, Kind::Normal}) {
        const double margin = kind == Kind::Grain || kind == Kind::Normal ? 1.0 : 6.0;
        const Result bc7 = MeasureBc7(kind, 0);
        const Result bc3 = Measure(kind, [](const Block& px, u32& own, int&) {
            const Block out = Bc3RoundTrip(px);
            own = SquaredError(px, out);
            return out;
        });
        INFO(kind_names[static_cast<size_t>(kind)] << ": BC7 " << bc7.psnr << " dB, BC3 "
                                                   << bc3.psnr << " dB");
        REQUIRE(bc7.psnr >= bc3.psnr + margin);
        REQUIRE(bc7.largest <= bc3.largest + 1);
        if (kind == Kind::Gradient || kind == Kind::Edge || kind == Kind::EdgeGrain ||
            kind == Kind::Grain) {
            const Result bc1 = Measure(kind, [](const Block& px, u32& own, int&) {
                const Block out = Bc1RoundTrip(px);
                own = SquaredError(px, out);
                return out;
            });
            REQUIRE(bc7.psnr >= bc1.psnr + margin);
        }
    }
}

TEST_CASE("BC7 the same texels give the same block, whatever came before", "[video_core][bc7]") {
    // The shader starts every block from nothing; the CPU copy keeps its fields. A block must not
    // depend on them.
    Rng rng{5};
    for (int quality = 0; quality < 3; ++quality) {
        for (int n = 0; n < 1500; ++n) {
            const Block px = Make(static_cast<Kind>(n % static_cast<int>(Kind::Count)), rng);
            BlockEncoder fresh{};
            BlockEncoder used{};
            for (int k = 0; k < 3; ++k) {
                const Block other = Make(static_cast<Kind>((n + k) % 7 + 1), rng);
                (void)used.Encode(other.data(), 2);
            }
            REQUIRE(fresh.Encode(px.data(), quality) == used.Encode(px.data(), quality));
        }
    }
}

// tests "[.bc7_numbers]": the table the limits above were taken from, and BC3 beside it.
TEST_CASE("BC7 numbers by kind", "[.bc7_numbers]") {
    std::printf("%-16s %-18s %-18s %-18s %-14s\n", "kind", "quality 0", "quality 1", "quality 2",
                "BC3 today");
    for (int kind = 0; kind < static_cast<int>(Kind::Count); ++kind) {
        std::printf("%-16s", kind_names[static_cast<size_t>(kind)]);
        for (int quality = 0; quality < 3; ++quality) {
            const Result result = MeasureBc7(static_cast<Kind>(kind), quality);
            std::printf(" %6.2f dB max %3d ", result.psnr, result.largest);
        }
        const Result bc3 = Measure(static_cast<Kind>(kind), [](const Block& px, u32& own, int&) {
            const Block out = Bc3RoundTrip(px);
            own = SquaredError(px, out);
            return out;
        });
        std::printf(" %6.2f dB max %3d\n", bc3.psnr, bc3.largest);
    }
    SUCCEED();
}
