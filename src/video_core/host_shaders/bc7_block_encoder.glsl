// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// HEADCHI_BC7: the BC7 encoder of one 4x4 block. One source for two builds:
//   - bc7_encoder.comp includes it as GLSL (the compute shader that runs on the card),
//   - video_core/texture_cache/bc7_cpu.h includes it as C++ (the copy the unit tests run).
// So it uses only what both give the same result for: 32-bit integers, arrays, no float, no
// vector types, unsigned division only, no signed overflow. The same texels give the same 128
// bits on every card and in the tests.
//
// The includer defines:
//   BC7_TABLE(type, name, count) ... BC7_TABLE_END   a constant table
// and, in C++, the names uint, min, max, abs, clamp, findMSB and bitCount as GLSL has them.
//
// Format facts (mode layouts, the 64 two-part shapes, the anchor texels, the weights) are the
// BPTC format's own: Khronos Data Format Specification, "BPTC Compressed Texture Image Formats",
// and ARB_texture_compression_bptc. The shapes below were also read back from the decoder in
// externals/bc_decoder (tests: "BC7 tables").
//
// Ideas, no code taken: fitting a line through the block's colours along their main axis and
// then solving the endpoints from the chosen indices by least squares is the usual way (described
// for example in the documentation of bc7enc and of Intel's ISPC texture compressor); a flat
// block through mode 5 with a table of exact endpoint pairs is bc7enc's idea, the table here was
// computed anew (tests check all 256 values).
//
// How a block is encoded:
//   1. Flat (all 16 texels equal): mode 5, exact.
//   2. Otherwise each candidate below is fitted, and the one with the least squared error over
//      all four channels wins. Channels count the same: colour under alpha 0 is data like any
//      other (the game keeps masks in alpha).
//        mode 6          one line through RGBA, 16 steps
//        mode 5, mode 4  colour and one separate channel (rotation: which channel is separate)
//        mode 3, mode 1  two parts, opaque blocks (hard edges between two colours)
//        mode 7          two parts, blocks with alpha
//   3. A block whose alpha is one value everywhere decodes with exactly that alpha: candidates
//      that could not keep it are not tried.
// quality 0 (a draw is waiting), 1 (prepared ahead), 2 (prepared ahead with time to spare):
// more candidates and more rounds each. The presets are below.

// --- Tables -------------------------------------------------------------------------------------

// Two-part shapes: bit i set = texel i (y * 4 + x) is in part 1.
BC7_TABLE(uint, BC7_PART2, 64)
    0xCCCCu, 0x8888u, 0xEEEEu, 0xECC8u, 0xC880u, 0xFEECu, 0xFEC8u, 0xEC80u,
    0xC800u, 0xFFECu, 0xFE80u, 0xE800u, 0xFFE8u, 0xFF00u, 0xFFF0u, 0xF000u,
    0xF710u, 0x008Eu, 0x7100u, 0x08CEu, 0x008Cu, 0x7310u, 0x3100u, 0x8CCEu,
    0x088Cu, 0x3110u, 0x6666u, 0x366Cu, 0x17E8u, 0x0FF0u, 0x718Eu, 0x399Cu,
    0xAAAAu, 0xF0F0u, 0x5A5Au, 0x33CCu, 0x3C3Cu, 0x55AAu, 0x9696u, 0xA55Au,
    0x73CEu, 0x13C8u, 0x324Cu, 0x3BDCu, 0x6996u, 0xC33Cu, 0x9966u, 0x0660u,
    0x0272u, 0x04E4u, 0x4E40u, 0x2720u, 0xC936u, 0x936Cu, 0x39C6u, 0x639Cu,
    0x9336u, 0x9CC6u, 0x817Eu, 0xE718u, 0xCCF0u, 0x0FCCu, 0x7744u, 0xEE22u
BC7_TABLE_END

// The texel of part 1 whose index is stored with one bit less (part 0's is texel 0).
BC7_TABLE(uint, BC7_ANCHOR2, 64)
    15u, 15u, 15u, 15u, 15u, 15u, 15u, 15u,
    15u, 15u, 15u, 15u, 15u, 15u, 15u, 15u,
    15u,  2u,  8u,  2u,  2u,  8u,  8u, 15u,
     2u,  8u,  2u,  2u,  8u,  8u,  2u,  2u,
    15u, 15u,  6u,  8u,  2u,  8u, 15u, 15u,
     2u,  8u,  2u,  2u,  2u, 15u, 15u,  6u,
     6u,  2u,  6u,  8u, 15u, 15u,  2u,  2u,
    15u, 15u, 15u, 15u, 15u,  2u,  2u, 15u
BC7_TABLE_END

// Interpolation weights of 64 for 2, 3 and 4 bit indices: [0..3], [4..11], [12..27].
BC7_TABLE(uint, BC7_WEIGHTS, 28)
    0u, 21u, 43u, 64u,
    0u, 9u, 18u, 27u, 37u, 46u, 55u, 64u,
    0u, 4u, 9u, 13u, 17u, 21u, 26u, 30u, 34u, 38u, 43u, 47u, 51u, 55u, 60u, 64u
BC7_TABLE_END

// Mode 5, a flat value v: 7-bit endpoints e0 | e1 << 8 that give exactly v at index 1
// ((43 * x0 + 21 * x1 + 32) >> 6 with x = (e << 1) | (e >> 6)).
BC7_TABLE(uint, BC7_FLAT5, 256)
    0x0000u, 0x0100u, 0x0101u, 0x0201u, 0x0202u, 0x0302u, 0x0303u, 0x0403u,
    0x0404u, 0x0504u, 0x0505u, 0x0605u, 0x0606u, 0x0706u, 0x0707u, 0x0807u,
    0x0808u, 0x0908u, 0x0909u, 0x0A09u, 0x0A0Au, 0x0B0Au, 0x0B0Bu, 0x0C0Bu,
    0x0C0Cu, 0x0D0Cu, 0x0D0Du, 0x0E0Du, 0x0E0Eu, 0x0F0Eu, 0x0F0Fu, 0x100Fu,
    0x1010u, 0x1110u, 0x1111u, 0x1211u, 0x1212u, 0x1312u, 0x1313u, 0x1413u,
    0x1414u, 0x1514u, 0x1515u, 0x1615u, 0x1616u, 0x1716u, 0x1717u, 0x1817u,
    0x1818u, 0x1918u, 0x1919u, 0x1A19u, 0x1A1Au, 0x1B1Au, 0x1B1Bu, 0x1C1Bu,
    0x1C1Cu, 0x1D1Cu, 0x1D1Du, 0x1E1Du, 0x1E1Eu, 0x1F1Eu, 0x1F1Fu, 0x201Fu,
    0x2020u, 0x2120u, 0x2121u, 0x2221u, 0x2222u, 0x2322u, 0x2323u, 0x2423u,
    0x2424u, 0x2524u, 0x2525u, 0x2625u, 0x2626u, 0x2726u, 0x2727u, 0x2827u,
    0x2828u, 0x2928u, 0x2929u, 0x2A29u, 0x2A2Au, 0x2B2Au, 0x2B2Bu, 0x2C2Bu,
    0x2C2Cu, 0x2D2Cu, 0x2D2Du, 0x2E2Du, 0x2E2Eu, 0x2F2Eu, 0x2F2Fu, 0x302Fu,
    0x3030u, 0x3130u, 0x3131u, 0x3231u, 0x3232u, 0x3332u, 0x3333u, 0x3433u,
    0x3434u, 0x3534u, 0x3535u, 0x3635u, 0x3636u, 0x3736u, 0x3737u, 0x3837u,
    0x3838u, 0x3938u, 0x3939u, 0x3A39u, 0x3A3Au, 0x3B3Au, 0x3B3Bu, 0x3C3Bu,
    0x3C3Cu, 0x3D3Cu, 0x3D3Du, 0x3E3Du, 0x3E3Eu, 0x3F3Eu, 0x3F3Fu, 0x403Fu,
    0x3F40u, 0x4040u, 0x4140u, 0x4141u, 0x4241u, 0x4242u, 0x4342u, 0x4343u,
    0x4443u, 0x4444u, 0x4544u, 0x4545u, 0x4645u, 0x4646u, 0x4746u, 0x4747u,
    0x4847u, 0x4848u, 0x4948u, 0x4949u, 0x4A49u, 0x4A4Au, 0x4B4Au, 0x4B4Bu,
    0x4C4Bu, 0x4C4Cu, 0x4D4Cu, 0x4D4Du, 0x4E4Du, 0x4E4Eu, 0x4F4Eu, 0x4F4Fu,
    0x504Fu, 0x5050u, 0x5150u, 0x5151u, 0x5251u, 0x5252u, 0x5352u, 0x5353u,
    0x5453u, 0x5454u, 0x5554u, 0x5555u, 0x5655u, 0x5656u, 0x5756u, 0x5757u,
    0x5857u, 0x5858u, 0x5958u, 0x5959u, 0x5A59u, 0x5A5Au, 0x5B5Au, 0x5B5Bu,
    0x5C5Bu, 0x5C5Cu, 0x5D5Cu, 0x5D5Du, 0x5E5Du, 0x5E5Eu, 0x5F5Eu, 0x5F5Fu,
    0x605Fu, 0x6060u, 0x6160u, 0x6161u, 0x6261u, 0x6262u, 0x6362u, 0x6363u,
    0x6463u, 0x6464u, 0x6564u, 0x6565u, 0x6665u, 0x6666u, 0x6766u, 0x6767u,
    0x6867u, 0x6868u, 0x6968u, 0x6969u, 0x6A69u, 0x6A6Au, 0x6B6Au, 0x6B6Bu,
    0x6C6Bu, 0x6C6Cu, 0x6D6Cu, 0x6D6Du, 0x6E6Du, 0x6E6Eu, 0x6F6Eu, 0x6F6Fu,
    0x706Fu, 0x7070u, 0x7170u, 0x7171u, 0x7271u, 0x7272u, 0x7372u, 0x7373u,
    0x7473u, 0x7474u, 0x7574u, 0x7575u, 0x7675u, 0x7676u, 0x7776u, 0x7777u,
    0x7877u, 0x7878u, 0x7978u, 0x7979u, 0x7A79u, 0x7A7Au, 0x7B7Au, 0x7B7Bu,
    0x7C7Bu, 0x7C7Cu, 0x7D7Cu, 0x7D7Du, 0x7E7Du, 0x7E7Eu, 0x7F7Eu, 0x7F7Fu
BC7_TABLE_END

// --- What is tried ------------------------------------------------------------------------------

// Bits of the configuration (Bc7EncodeWith). The two presets are what the shader's push constant
// chooses between; the single bits exist so the unit tests can show what each one buys.
#define BC7_TRY_MODE5 1        // colour + separate alpha, 2-bit indices each
#define BC7_TRY_MODE4 2        // colour + separate alpha, 2-bit and 3-bit indices
#define BC7_TRY_ROTATIONS 4    // modes 5 / 4 with R, G or B as the separate channel
#define BC7_TRY_TWO 8          // two parts: mode 3 (opaque) or mode 7 (alpha)
#define BC7_TRY_MODE1 16       // two parts, mode 1 (opaque)
#define BC7_SCORE_SHAPES 32    // choose shapes by scoring all 64, not by the axis split
#define BC7_SHAPES_SHIFT 8     // bits 8..9: shapes tried - 1
#define BC7_ROUNDS_SHIFT 12    // bits 12..13: least squares rounds
// bits 16..17: power iterations for the main axis (0: the box's diagonal)
#define BC7_AXIS_SHIFT 16

// quality 0, a draw is waiting for the texture: the box's diagonal as axis, one round, one shape
// by the axis split, no mode 1, no rotations.
#define BC7_PRESET_FAST (BC7_TRY_MODE5 | BC7_TRY_MODE4 | BC7_TRY_TWO | (1 << BC7_ROUNDS_SHIFT))
// quality 1, prepared ahead: mode 1 too, the shape by scoring all 64.
#define BC7_PRESET_GOOD (BC7_PRESET_FAST | BC7_TRY_MODE1 | BC7_SCORE_SHAPES)
// quality 2, prepared ahead with time to spare: everything, three shapes, three rounds (the
// preset before it has one round: its bit and the 2 here make 3), three axis passes.
#define BC7_BEST_WORK ((2 << BC7_SHAPES_SHIFT) | (2 << BC7_ROUNDS_SHIFT) | (3 << BC7_AXIS_SHIFT))
#define BC7_PRESET_BEST (BC7_PRESET_GOOD | BC7_TRY_ROTATIONS | BC7_BEST_WORK)

// --- State (per shader invocation; members of the C++ copy) -------------------------------------

// in: the block, texel i (y * 4 + x), channel c (0 R, 1 G, 2 B, 3 A) at [i * 4 + c]
int bc7_px[64];
uint bc7_out[4];  // out: the block's 128 bits, least significant word first
uint bc7_err;     // out: its squared error, summed over 16 texels and four channels
int bc7_mode;     // out: the mode it took, for statistics and tests

int bc7_w[64];    // the block as the candidate sees it (its rotation applied)
int bc7_rot;      // the rotation bc7_w holds
int bc7_axis_passes; // power iterations of a fit
int bc7_lo[4];    // a line's ends, 8.4 fixed point, by channel
int bc7_hi[4];
int bc7_fit[16];  // fitted lines kept for the candidates that share them: [slot * 8 + end * 4 + c]
int bc7_t[16];    // texel positions along the last fitted main axis
int bc7_q[16];    // endpoint codes as stored: [part * 8 + end * 4 + channel]
int bc7_e[16];    // the same expanded to 8 bits
int bc7_pb[4];    // p bits: [part * 2 + end]
int bc7_idx[32];  // indices: [0..15] the first set, [16..31] the second (modes 4 and 5)
int bc7_kq[16];   // the best try of the part being solved
int bc7_kpb[4];
int bc7_kidx[32];
int bc7_shapes[3]; // the two-part shapes to try, best first
uint bc7_bits[4]; // the block being packed
int bc7_pos;

// --- Small helpers ------------------------------------------------------------------------------

// num / den toward zero, den > 0 (signed division differs between languages for negatives).
int Bc7Div(int num, uint den) {
    if (num >= 0) {
        return int(uint(num) / den);
    }
    return -int(uint(-num) / den);
}

uint Bc7Weight(int index_bits, int index) {
    return BC7_WEIGHTS[(index_bits == 2 ? 0 : (index_bits == 3 ? 4 : 12)) + index];
}

// The 8-bit value of an endpoint code. p < 0: the mode has no p bit.
int Bc7Expand(int q, int bits, int p) {
    int total = bits;
    int u = q;
    if (p >= 0) {
        u = (q << 1) | p;
        total = bits + 1;
    }
    if (total >= 8) {
        return u;
    }
    return (u << (8 - total)) | (u >> (2 * total - 8));
}

// The code nearest to x16 (8.4 fixed point, 0..4080) with the p bit given.
int Bc7Quant(int x16, int bits, int p) {
    const int q_max = (1 << bits) - 1;
    if (p >= 0 && bits == 7) {
        // Eight bits with the p bit: the values are 2 * q + p, the nearest is direct.
        return clamp((x16 - 16 * p + 16) >> 5, 0, q_max);
    }
    if (p < 0 && bits == 8) {
        return (x16 + 8) >> 4;
    }
    const int total = bits + (p >= 0 ? 1 : 0);
    const int top = (1 << total) - 1;
    const int u = int((uint(x16) * uint(top) + 2040u) / 4080u);
    const int q = clamp(p >= 0 ? ((u - p + 1) >> 1) : u, 0, q_max);
    int best = q;
    int best_d = abs(Bc7Expand(q, bits, p) * 16 - x16);
    if (q > 0) {
        const int d = abs(Bc7Expand(q - 1, bits, p) * 16 - x16);
        if (d < best_d) {
            best_d = d;
            best = q - 1;
        }
    }
    if (q < q_max) {
        const int d = abs(Bc7Expand(q + 1, bits, p) * 16 - x16);
        if (d < best_d) {
            best_d = d;
            best = q + 1;
        }
    }
    return best;
}

// bc7_w = the block with channel rotation - 1 and alpha exchanged (0: as it is).
void Bc7SetRotation(int rotation) {
    if (bc7_rot == rotation) {
        return;
    }
    bc7_rot = rotation;
    for (int i = 0; i < 64; ++i) {
        bc7_w[i] = bc7_px[i];
    }
    if (rotation != 0) {
        for (int i = 0; i < 16; ++i) {
            bc7_w[i * 4 + rotation - 1] = bc7_px[i * 4 + 3];
            bc7_w[i * 4 + 3] = bc7_px[i * 4 + rotation - 1];
        }
    }
}

// --- Fitting ------------------------------------------------------------------------------------

// The line through the texels of `mask`, channels [cb, ce), into bc7_fit[slot]; the texels'
// positions along it in bc7_t. One channel: the smallest and largest value.
void Bc7Fit(uint mask, int cb, int ce, int slot) {
    int n = 0;
    int sum[4];
    int mn[4];
    int mx[4];
    for (int c = 0; c < 4; ++c) {
        sum[c] = 0;
        mn[c] = 255;
        mx[c] = 0;
    }
    for (int i = 0; i < 16; ++i) {
        bc7_t[i] = 0;
        if (((mask >> uint(i)) & 1u) == 0u) {
            continue;
        }
        ++n;
        for (int c = cb; c < ce; ++c) {
            const int v = bc7_w[i * 4 + c];
            sum[c] += v;
            mn[c] = min(mn[c], v);
            mx[c] = max(mx[c], v);
        }
    }
    int major = cb;
    int range = 0;
    for (int c = cb; c < ce; ++c) {
        if (mx[c] - mn[c] > range) {
            range = mx[c] - mn[c];
            major = c;
        }
    }
    if (range == 0 || ce - cb == 1) {
        for (int c = cb; c < ce; ++c) {
            bc7_fit[slot * 8 + c] = mn[c] * 16;
            bc7_fit[slot * 8 + 4 + c] = mx[c] * 16;
        }
        return;
    }
    // The texels about their mean, times n: |n * v - sum| <= 4080.
    int dev[64];
    for (int i = 0; i < 16; ++i) {
        for (int c = cb; c < ce; ++c) {
            dev[i * 4 + c] = n * bc7_w[i * 4 + c] - sum[c];
        }
    }
    int axis[4];
    for (int c = 0; c < 4; ++c) {
        axis[c] = 0;
    }
    if (bc7_axis_passes == 0) {
        // The box's diagonal, each channel with the sign of its covariance with the widest one.
        for (int c = cb; c < ce; ++c) {
            int with_major = 0;
            for (int i = 0; i < 16; ++i) {
                if (((mask >> uint(i)) & 1u) != 0u) {
                    with_major += dev[i * 4 + c] * dev[i * 4 + major];
                }
            }
            axis[c] = with_major < 0 ? mn[c] - mx[c] : mx[c] - mn[c];
        }
    } else {
        // Covariance times n * n: a sum of 16 products stays below 2^29.
        int cov[16];
        for (int i = 0; i < 16; ++i) {
            cov[i] = 0;
        }
        for (int i = 0; i < 16; ++i) {
            if (((mask >> uint(i)) & 1u) == 0u) {
                continue;
            }
            for (int c = cb; c < ce; ++c) {
                for (int k = c; k < ce; ++k) {
                    cov[c * 4 + k] += dev[i * 4 + c] * dev[i * 4 + k];
                }
            }
        }
        int top = 0;
        for (int c = cb; c < ce; ++c) {
            top = max(top, cov[c * 4 + c]);
        }
        // Entries below 2^13 (an entry is at most the largest of the diagonal).
        const int down = max(findMSB(uint(top)) - 12, 0);
        for (int c = cb; c < ce; ++c) {
            for (int k = c; k < ce; ++k) {
                cov[c * 4 + k] >>= down;
                cov[k * 4 + c] = cov[c * 4 + k];
            }
        }
        // The main axis by power iteration, from the box's diagonal with the covariance's signs.
        for (int c = cb; c < ce; ++c) {
            axis[c] = cov[c * 4 + major] < 0 ? mn[c] - mx[c] : mx[c] - mn[c];
        }
        for (int pass = 0; pass < bc7_axis_passes; ++pass) {
            // Largest component to [1024, 2048).
            int largest = 0;
            for (int c = cb; c < ce; ++c) {
                largest = max(largest, abs(axis[c]));
            }
            const int msb = findMSB(uint(largest));
            int next[4];
            int next_largest = 0;
            for (int c = cb; c < ce; ++c) {
                next[c] = 0;
            }
            for (int k = cb; k < ce; ++k) {
                const int a = msb > 10 ? (axis[k] >> (msb - 10)) : (axis[k] << (10 - msb));
                for (int c = cb; c < ce; ++c) {
                    next[c] += cov[c * 4 + k] * a;
                }
            }
            for (int c = cb; c < ce; ++c) {
                next_largest = max(next_largest, abs(next[c]));
            }
            if (next_largest == 0) {
                break;
            }
            for (int c = cb; c < ce; ++c) {
                axis[c] = next[c];
            }
        }
    }
    // Largest component to [1024, 2048).
    int largest = 0;
    int axis2 = 0;
    for (int c = cb; c < ce; ++c) {
        largest = max(largest, abs(axis[c]));
    }
    const int msb = findMSB(uint(largest));
    for (int c = cb; c < ce; ++c) {
        axis[c] = msb > 10 ? (axis[c] >> (msb - 10)) : (axis[c] << (10 - msb));
        axis2 += axis[c] * axis[c];
    }
    int t_min = 0x7fffffff;
    int t_max = -0x7fffffff;
    for (int i = 0; i < 16; ++i) {
        if (((mask >> uint(i)) & 1u) == 0u) {
            continue;
        }
        int t = 0;
        for (int c = cb; c < ce; ++c) {
            t += axis[c] * dev[i * 4 + c];
        }
        bc7_t[i] = t;
        t_min = min(t_min, t);
        t_max = max(t_max, t);
    }
    // end = mean + axis * t / (n * axis2), in 8.4: 16 * sum / n + axis * (t >> 8) / den.
    const uint den = uint(n * axis2) >> 12u;
    for (int c = cb; c < ce; ++c) {
        const int base = int(uint(16 * sum[c]) / uint(n));
        bc7_fit[slot * 8 + c] = clamp(base + Bc7Div(axis[c] * (t_min >> 8), den), 0, 4080);
        bc7_fit[slot * 8 + 4 + c] = clamp(base + Bc7Div(axis[c] * (t_max >> 8), den), 0, 4080);
    }
}

// Endpoint codes for bc7_lo / bc7_hi of `part`. kind: 0 no p bit, 1 a p bit per endpoint,
// 2 one p bit for both endpoints, 4 + p: the p bit is given (a block whose alpha is one value).
void Bc7Quantize(int part, int cb, int ce, int bits, int kind) {
    const int base = part * 8;
    if (kind == 0 || kind >= 4) {
        const int p = kind == 0 ? -1 : kind - 4;
        for (int c = cb; c < ce; ++c) {
            bc7_q[base + c] = Bc7Quant(bc7_lo[c], bits, p);
            bc7_q[base + 4 + c] = Bc7Quant(bc7_hi[c], bits, p);
            bc7_e[base + c] = Bc7Expand(bc7_q[base + c], bits, p);
            bc7_e[base + 4 + c] = Bc7Expand(bc7_q[base + 4 + c], bits, p);
        }
        if (kind >= 4) {
            bc7_pb[part * 2] = p;
            bc7_pb[part * 2 + 1] = p;
        }
        return;
    }
    // Both p bits for both ends; the one with the smaller distance to the fitted end is kept.
    int code[16];  // [(end * 2 + p) * 4 + c]
    int value[16];
    int cost[4];   // [end * 2 + p]
    for (int end = 0; end < 2; ++end) {
        for (int p = 0; p < 2; ++p) {
            const int at = (end * 2 + p) * 4;
            cost[end * 2 + p] = 0;
            for (int c = cb; c < ce; ++c) {
                const int x = end == 0 ? bc7_lo[c] : bc7_hi[c];
                code[at + c] = Bc7Quant(x, bits, p);
                value[at + c] = Bc7Expand(code[at + c], bits, p);
                const int d = (value[at + c] * 16 - x) >> 2;
                cost[end * 2 + p] += d * d;
            }
        }
    }
    int p0 = cost[1] < cost[0] ? 1 : 0;
    int p1 = cost[3] < cost[2] ? 1 : 0;
    if (kind == 2) {
        p0 = cost[1] + cost[3] < cost[0] + cost[2] ? 1 : 0;
        p1 = p0;
    }
    bc7_pb[part * 2] = p0;
    bc7_pb[part * 2 + 1] = p1;
    for (int c = cb; c < ce; ++c) {
        bc7_q[base + c] = code[p0 * 4 + c];
        bc7_q[base + 4 + c] = code[(2 + p1) * 4 + c];
        bc7_e[base + c] = value[p0 * 4 + c];
        bc7_e[base + 4 + c] = value[(2 + p1) * 4 + c];
    }
}

// The best index of each texel of `mask` for the part's endpoints, into index set `iset`.
// Returns the squared error over channels [cb, ce). A texel's index is the one nearest to its
// place along the line between the endpoints, or a neighbour of it: all three are measured.
uint Bc7Assign(uint mask, int part, int cb, int ce, int index_bits, int iset) {
    const int steps = (1 << index_bits) - 1;
    const int base = part * 8;
    int palette[64];
    for (int k = 0; k <= steps; ++k) {
        const int w = int(Bc7Weight(index_bits, k));
        for (int c = cb; c < ce; ++c) {
            palette[k * 4 + c] = ((64 - w) * bc7_e[base + c] + w * bc7_e[base + 4 + c] + 32) >> 6;
        }
    }
    int dir[4];
    int length2 = 0;
    for (int c = cb; c < ce; ++c) {
        dir[c] = bc7_e[base + 4 + c] - bc7_e[base + c];
        length2 += dir[c] * dir[c];
    }
    uint total = 0u;
    for (int i = 0; i < 16; ++i) {
        if (((mask >> uint(i)) & 1u) == 0u) {
            continue;
        }
        int along = 0;
        for (int c = cb; c < ce; ++c) {
            along += (bc7_w[i * 4 + c] - bc7_e[base + c]) * dir[c];
        }
        int k = 0;
        if (along > 0 && length2 > 0) {
            k = min(int((uint(along) * uint(steps) + uint(length2 >> 1)) / uint(length2)), steps);
        }
        const int first = max(k - 1, 0);
        const int last = min(k + 1, steps);
        int best = first;
        int best_d = 0x7fffffff;
        for (int j = first; j <= last; ++j) {
            int d = 0;
            for (int c = cb; c < ce; ++c) {
                const int diff = bc7_w[i * 4 + c] - palette[j * 4 + c];
                d += diff * diff;
            }
            if (d < best_d) {
                best_d = d;
                best = j;
            }
        }
        bc7_idx[iset * 16 + i] = best;
        total += uint(best_d);
    }
    return total;
}

// 16 * steps * num / det, 0..4080 (an endpoint in 8.4 from the least squares fractions).
int Bc7Ratio(int num, int det, int steps) {
    if (num <= 0) {
        return 0;
    }
    const uint q = uint(num) / uint(det);
    if (q >= 256u) {
        return 4080;
    }
    const uint r = uint(num) - q * uint(det);
    const uint scale = 16u * uint(steps);
    return int(min(scale * q + (scale * r) / uint(det), 4080u));
}

// The ends that fit the texels best for the indices they have now (least squares, with index k
// taken as k / (levels - 1)). False: the indices do not span a line.
bool Bc7Refine(uint mask, int cb, int ce, int index_bits, int iset) {
    const int steps = (1 << index_bits) - 1;
    int saa = 0;
    int sab = 0;
    int sbb = 0;
    int sap[4];
    int sbp[4];
    for (int c = 0; c < 4; ++c) {
        sap[c] = 0;
        sbp[c] = 0;
    }
    for (int i = 0; i < 16; ++i) {
        if (((mask >> uint(i)) & 1u) == 0u) {
            continue;
        }
        const int b = bc7_idx[iset * 16 + i];
        const int a = steps - b;
        saa += a * a;
        sab += a * b;
        sbb += b * b;
        for (int c = cb; c < ce; ++c) {
            sap[c] += a * bc7_w[i * 4 + c];
            sbp[c] += b * bc7_w[i * 4 + c];
        }
    }
    // saa + sbb <= 16 * 225, so det < 2^22 and the products below stay under 2^28.
    const int det = saa * sbb - sab * sab;
    if (det <= 0) {
        return false;
    }
    for (int c = cb; c < ce; ++c) {
        bc7_lo[c] = Bc7Ratio(sbb * sap[c] - sab * sbp[c], det, steps);
        bc7_hi[c] = Bc7Ratio(saa * sbp[c] - sab * sap[c], det, steps);
    }
    return true;
}

// Solves one part from the line in bc7_fit[slot]: codes, indices, then `rounds` times ends from
// indices and again. The best try stays in bc7_q / bc7_pb / bc7_idx. Returns its squared error.
uint Bc7Solve(uint mask, int part, int cb, int ce, int bits, int kind, int index_bits, int iset,
              int rounds, int slot) {
    const int base = part * 8;
    for (int c = cb; c < ce; ++c) {
        bc7_lo[c] = bc7_fit[slot * 8 + c];
        bc7_hi[c] = bc7_fit[slot * 8 + 4 + c];
    }
    uint best = 0xffffffffu;
    for (int pass = 0; pass <= rounds; ++pass) {
        Bc7Quantize(part, cb, ce, bits, kind);
        const uint err = Bc7Assign(mask, part, cb, ce, index_bits, iset);
        if (err < best) {
            best = err;
            for (int c = cb; c < ce; ++c) {
                bc7_kq[base + c] = bc7_q[base + c];
                bc7_kq[base + 4 + c] = bc7_q[base + 4 + c];
            }
            bc7_kpb[part * 2] = bc7_pb[part * 2];
            bc7_kpb[part * 2 + 1] = bc7_pb[part * 2 + 1];
            for (int i = 0; i < 16; ++i) {
                bc7_kidx[iset * 16 + i] = bc7_idx[iset * 16 + i];
            }
        }
        if (err == 0u || pass == rounds) {
            break;
        }
        if (!Bc7Refine(mask, cb, ce, index_bits, iset)) {
            break;
        }
    }
    for (int c = cb; c < ce; ++c) {
        bc7_q[base + c] = bc7_kq[base + c];
        bc7_q[base + 4 + c] = bc7_kq[base + 4 + c];
    }
    bc7_pb[part * 2] = bc7_kpb[part * 2];
    bc7_pb[part * 2 + 1] = bc7_kpb[part * 2 + 1];
    for (int i = 0; i < 16; ++i) {
        if (((mask >> uint(i)) & 1u) != 0u) {
            bc7_idx[iset * 16 + i] = bc7_kidx[iset * 16 + i];
        }
    }
    return best;
}

// --- Packing ------------------------------------------------------------------------------------

void Bc7Begin() {
    for (int i = 0; i < 4; ++i) {
        bc7_bits[i] = 0u;
    }
    bc7_pos = 0;
}

// Appends the low `bits` bits of value (value < 2^bits, bits 1..31).
void Bc7Put(uint value, int bits) {
    const int word = bc7_pos >> 5;
    const int offset = bc7_pos & 31;
    bc7_bits[word] |= value << uint(offset);
    if (offset + bits > 32) {
        bc7_bits[word + 1] |= value >> uint(32 - offset);
    }
    bc7_pos += bits;
}

// The anchor texel's index must have its top bit clear: if not, the part's endpoints change
// places and its indices are mirrored (the weights are symmetric, the colours stay).
void Bc7Anchor(uint mask, int anchor, int part, int cb, int ce, int index_bits, int iset) {
    if ((bc7_idx[iset * 16 + anchor] >> (index_bits - 1)) == 0) {
        return;
    }
    const int base = part * 8;
    for (int c = cb; c < ce; ++c) {
        const int q = bc7_q[base + c];
        bc7_q[base + c] = bc7_q[base + 4 + c];
        bc7_q[base + 4 + c] = q;
    }
    if (cb == 0) {
        const int p = bc7_pb[part * 2];
        bc7_pb[part * 2] = bc7_pb[part * 2 + 1];
        bc7_pb[part * 2 + 1] = p;
    }
    const int top = (1 << index_bits) - 1;
    for (int i = 0; i < 16; ++i) {
        if (((mask >> uint(i)) & 1u) != 0u) {
            bc7_idx[iset * 16 + i] = top - bc7_idx[iset * 16 + i];
        }
    }
}

// The 16 indices of a set; texel 0 and `anchor` (16: none) with one bit less.
void Bc7PutIndices(int iset, int index_bits, int anchor) {
    for (int i = 0; i < 16; ++i) {
        const bool short_one = i == 0 || i == anchor;
        Bc7Put(uint(bc7_idx[iset * 16 + i]), short_one ? index_bits - 1 : index_bits);
    }
}

// Channels [cb, ce) of every endpoint, channel by channel: part 0 end 0, part 0 end 1, ...
void Bc7PutEndpoints(int parts, int cb, int ce, int bits) {
    for (int c = cb; c < ce; ++c) {
        for (int part = 0; part < parts; ++part) {
            Bc7Put(uint(bc7_q[part * 8 + c]), bits);
            Bc7Put(uint(bc7_q[part * 8 + 4 + c]), bits);
        }
    }
}

void Bc7Keep(uint err, int mode) {
    bc7_err = err;
    bc7_mode = mode;
    for (int i = 0; i < 4; ++i) {
        bc7_out[i] = bc7_bits[i];
    }
}

// --- Candidates ---------------------------------------------------------------------------------

// Mode 6: RGBA 7 bits + a p bit per endpoint, 4-bit indices. p_kind: Bc7Quantize's kind.
// Leaves bc7_t for the block's main axis.
void Bc7TryMode6(int p_kind, int rounds) {
    Bc7SetRotation(0);
    Bc7Fit(0xffffu, 0, 4, 0);
    const uint err = Bc7Solve(0xffffu, 0, 0, 4, 7, p_kind, 4, 0, rounds, 0);
    if (err >= bc7_err) {
        return;
    }
    Bc7Anchor(0xffffu, 0, 0, 0, 4, 4, 0);
    Bc7Begin();
    Bc7Put(1u << 6u, 7);
    Bc7PutEndpoints(1, 0, 4, 7);
    Bc7Put(uint(bc7_pb[0]), 1);
    Bc7Put(uint(bc7_pb[1]), 1);
    Bc7PutIndices(0, 4, 16);
    Bc7Keep(err, 6);
}

// Mode 5: colour 7 bits and a separate channel 8 bits, 2-bit indices each. The lines are in
// bc7_fit[0] (Bc7TrySeparate).
void Bc7TryMode5(int rotation, int rounds) {
    uint err = Bc7Solve(0xffffu, 0, 0, 3, 7, 0, 2, 0, rounds, 0);
    if (err >= bc7_err) {
        return;
    }
    err += Bc7Solve(0xffffu, 0, 3, 4, 8, 0, 2, 1, rounds, 0);
    if (err >= bc7_err) {
        return;
    }
    Bc7Anchor(0xffffu, 0, 0, 0, 3, 2, 0);
    Bc7Anchor(0xffffu, 0, 0, 3, 4, 2, 1);
    Bc7Begin();
    Bc7Put(1u << 5u, 6);
    Bc7Put(uint(rotation), 2);
    Bc7PutEndpoints(1, 0, 3, 7);
    Bc7PutEndpoints(1, 3, 4, 8);
    Bc7PutIndices(0, 2, 16);
    Bc7PutIndices(1, 2, 16);
    Bc7Keep(err, 5);
}

// Mode 4: colour 5 bits and a separate channel 6 bits; one of them has 2-bit indices, the other
// 3-bit ones. selector 0: colour 2 bits, 1: colour 3 bits.
void Bc7TryMode4(int rotation, int selector, int rounds) {
    const int colour_bits = selector == 0 ? 2 : 3;
    const int alpha_bits = selector == 0 ? 3 : 2;
    const int colour_set = selector; // the 2-bit indices are the first set
    const int alpha_set = 1 - selector;
    uint err = Bc7Solve(0xffffu, 0, 0, 3, 5, 0, colour_bits, colour_set, rounds, 0);
    if (err >= bc7_err) {
        return;
    }
    err += Bc7Solve(0xffffu, 0, 3, 4, 6, 0, alpha_bits, alpha_set, rounds, 0);
    if (err >= bc7_err) {
        return;
    }
    Bc7Anchor(0xffffu, 0, 0, 0, 3, colour_bits, colour_set);
    Bc7Anchor(0xffffu, 0, 0, 3, 4, alpha_bits, alpha_set);
    Bc7Begin();
    Bc7Put(1u << 4u, 5);
    Bc7Put(uint(rotation), 2);
    Bc7Put(uint(selector), 1);
    Bc7PutEndpoints(1, 0, 3, 5);
    Bc7PutEndpoints(1, 3, 4, 6);
    Bc7PutIndices(0, 2, 16);
    Bc7PutIndices(1, 3, 16);
    Bc7Keep(err, 4);
}

// Colour and one separate channel (rotation: which), modes 5 and 4 from the same two lines.
void Bc7TrySeparate(int rotation, bool mode5, bool mode4, int rounds) {
    Bc7SetRotation(rotation);
    Bc7Fit(0xffffu, 0, 3, 0);
    Bc7Fit(0xffffu, 3, 4, 0);
    if (mode5) {
        Bc7TryMode5(rotation, rounds);
    }
    if (mode4) {
        Bc7TryMode4(rotation, 0, rounds);
        Bc7TryMode4(rotation, 1, rounds);
    }
}

// One two-part mode from the lines in bc7_fit[0] and [1]. mode 1: RGB 6 bits + a p bit per part,
// 3-bit indices. mode 3: RGB 7 bits + a p bit per endpoint, 2-bit indices. mode 7: RGBA 5 bits +
// a p bit per endpoint, 2-bit indices. Modes 1 and 3 decode alpha as 255: only for opaque
// blocks. p_kind: Bc7Quantize's kind.
void Bc7TryTwoMode(int mode, int shape, int p_kind, int rounds) {
    const uint mask1 = BC7_PART2[shape];
    const uint mask0 = mask1 ^ 0xffffu;
    const int ce = mode == 7 ? 4 : 3;
    const int bits = mode == 1 ? 6 : (mode == 3 ? 7 : 5);
    const int index_bits = mode == 1 ? 3 : 2;
    uint err = Bc7Solve(mask0, 0, 0, ce, bits, p_kind, index_bits, 0, rounds, 0);
    if (err >= bc7_err) {
        return;
    }
    err += Bc7Solve(mask1, 1, 0, ce, bits, p_kind, index_bits, 0, rounds, 1);
    if (err >= bc7_err) {
        return;
    }
    const int anchor = int(BC7_ANCHOR2[shape]);
    Bc7Anchor(mask0, 0, 0, 0, ce, index_bits, 0);
    Bc7Anchor(mask1, anchor, 1, 0, ce, index_bits, 0);
    Bc7Begin();
    Bc7Put(1u << uint(mode), mode + 1);
    Bc7Put(uint(shape), 6);
    Bc7PutEndpoints(2, 0, ce, bits);
    if (mode == 1) {
        Bc7Put(uint(bc7_pb[0]), 1);
        Bc7Put(uint(bc7_pb[2]), 1);
    } else {
        for (int i = 0; i < 4; ++i) {
            Bc7Put(uint(bc7_pb[i]), 1);
        }
    }
    Bc7PutIndices(0, index_bits, anchor);
    Bc7Keep(err, mode);
}

// A flat block: mode 5, colour by the exact pairs at index 1, alpha as it is.
void Bc7PackFlat() {
    Bc7Begin();
    Bc7Put(1u << 5u, 6);
    Bc7Put(0u, 2);
    for (int c = 0; c < 3; ++c) {
        const uint pair = BC7_FLAT5[bc7_px[c]];
        Bc7Put(pair & 127u, 7);
        Bc7Put(pair >> 8u, 7);
    }
    Bc7Put(uint(bc7_px[3]), 8);
    Bc7Put(uint(bc7_px[3]), 8);
    Bc7Put(1u, 1); // texel 0's colour index 1, its top bit not stored
    for (int i = 1; i < 16; ++i) {
        Bc7Put(1u, 2);
    }
    // The alpha indices are 0: both alpha endpoints are the value.
    Bc7Keep(0u, 5);
}

// Keeps the best three of the 64 shapes by `score` (larger is better), best first.
// Returns how many are held, at most `wanted`.
// by_split: the texels fall into two groups along the block's main axis (bc7_t, split at the
// middle); a shape scores by how many texels it puts on the same side as that split.
// Otherwise: the squared distance of the texels to their part's mean, which is the texels' own
// squares (the same for every shape) minus sum1^2 / n1 + sum0^2 / n0 over the channels; a hard
// edge between two colours gives the largest score to the shape that follows it.
int Bc7Shapes(int wanted, bool by_split, int cb, int ce) {
    uint split = 0u;
    int sum[4];
    for (int c = 0; c < 4; ++c) {
        sum[c] = 0;
    }
    // Sums of the texels of each row for the 16 ways to choose among its four:
    // [row * 64 + m * 4 + c].
    int rows[256];
    if (by_split) {
        int t_min = 0x7fffffff;
        int t_max = -0x7fffffff;
        for (int i = 0; i < 16; ++i) {
            t_min = min(t_min, bc7_t[i]);
            t_max = max(t_max, bc7_t[i]);
        }
        const int middle = (t_min >> 1) + (t_max >> 1);
        for (int i = 0; i < 16; ++i) {
            if (bc7_t[i] > middle) {
                split |= 1u << uint(i);
            }
        }
    } else {
        for (int row = 0; row < 4; ++row) {
            for (int c = cb; c < ce; ++c) {
                rows[row * 64 + c] = 0;
            }
            for (int m = 1; m < 16; ++m) {
                const int low = findMSB(uint(m));
                for (int c = cb; c < ce; ++c) {
                    rows[row * 64 + m * 4 + c] = rows[row * 64 + (m ^ (1 << low)) * 4 + c] +
                                                 bc7_w[(row * 4 + low) * 4 + c];
                }
            }
            for (int c = cb; c < ce; ++c) {
                sum[c] += rows[row * 64 + 15 * 4 + c];
            }
        }
    }
    uint best_score[3];
    for (int i = 0; i < 3; ++i) {
        best_score[i] = 0u;
        bc7_shapes[i] = 0;
    }
    int count = 0;
    for (int shape = 0; shape < 64; ++shape) {
        const uint mask = BC7_PART2[shape];
        uint score = 0u;
        if (by_split) {
            const int same = bitCount(mask ^ split);
            score = uint(max(same, 16 - same));
        } else {
            const uint n1 = uint(bitCount(mask));
            // 4096 / n, rounded: the two parts' sums squared stay below 2^32 with it.
            const uint r1 = (4096u + (n1 >> 1u)) / n1;
            const uint r0 = (4096u + ((16u - n1) >> 1u)) / (16u - n1);
            for (int c = cb; c < ce; ++c) {
                int part1 = 0;
                for (int row = 0; row < 4; ++row) {
                    part1 += rows[row * 64 + int((mask >> uint(row * 4)) & 15u) * 4 + c];
                }
                const uint s1 = uint(part1);
                const uint s0 = uint(sum[c] - part1);
                score += ((s1 * s1) >> 4u) * r1 + ((s0 * s0) >> 4u) * r0;
            }
        }
        int at = 3;
        for (int i = 2; i >= 0; --i) {
            if (score > best_score[i]) {
                at = i;
            }
        }
        if (at < 3) {
            for (int i = 2; i > at; --i) {
                best_score[i] = best_score[i - 1];
                bc7_shapes[i] = bc7_shapes[i - 1];
            }
            best_score[at] = score;
            bc7_shapes[at] = shape;
            count = min(count + 1, 3);
        }
    }
    return min(count, wanted);
}

// --- The block ----------------------------------------------------------------------------------

// Encodes bc7_px into bc7_out with the candidates `config` names (BC7_TRY_...).
void Bc7EncodeWith(int config) {
    bool is_flat = true;
    bool alpha_same = true;
    for (int i = 1; i < 16; ++i) {
        for (int c = 0; c < 4; ++c) {
            if (bc7_px[i * 4 + c] != bc7_px[c]) {
                is_flat = false;
                if (c == 3) {
                    alpha_same = false;
                }
            }
        }
    }
    bc7_rot = -1;
    for (int i = 0; i < 16; ++i) {
        bc7_q[i] = 0;
        bc7_e[i] = 0;
        bc7_fit[i] = 0;
        bc7_idx[i] = 0;
        bc7_idx[16 + i] = 0;
    }
    for (int i = 0; i < 4; ++i) {
        bc7_pb[i] = 0;
    }
    if (is_flat) {
        Bc7PackFlat();
        return;
    }
    const int alpha = bc7_px[3];
    const bool opaque = alpha_same && alpha == 255;
    const int rounds = (config >> BC7_ROUNDS_SHIFT) & 3;
    bc7_axis_passes = (config >> BC7_AXIS_SHIFT) & 3;
    bc7_err = 0xffffffffu;
    bc7_mode = -1;

    // One line through all four channels. With one alpha value the p bits are that value's low
    // bit, so alpha stays exact.
    Bc7TryMode6(alpha_same ? 4 + (alpha & 1) : 1, rounds);

    // The shapes for the two-part modes (the axis split needs bc7_t of the fit just made).
    int shape_count = 0;
    if ((config & BC7_TRY_TWO) != 0 && (opaque || !alpha_same || alpha == 0)) {
        shape_count = Bc7Shapes(((config >> BC7_SHAPES_SHIFT) & 3) + 1,
                                (config & BC7_SCORE_SHAPES) == 0, 0, opaque ? 3 : 4);
    }

    // Colour and a separate channel. Alpha separate keeps one alpha value exact in mode 5; other
    // rotations and mode 4 store it with fewer bits, so they are for blocks whose alpha varies.
    if (!opaque && (config & BC7_TRY_MODE5) != 0) {
        Bc7TrySeparate(0, true, !alpha_same && (config & BC7_TRY_MODE4) != 0, rounds);
    }
    if (!alpha_same && (config & BC7_TRY_ROTATIONS) != 0) {
        for (int rotation = 1; rotation < 4; ++rotation) {
            Bc7TrySeparate(rotation, (config & BC7_TRY_MODE5) != 0, (config & BC7_TRY_MODE4) != 0,
                           rounds);
        }
    }

    // Two parts. Mode 7's alpha has 6 bits: with one alpha value it is tried only for 0, which
    // p bit 0 keeps exact (255 is the opaque case; other values are left to modes 6 and 5).
    Bc7SetRotation(0);
    for (int i = 0; i < shape_count; ++i) {
        const uint mask1 = BC7_PART2[bc7_shapes[i]];
        const int ce = opaque ? 3 : 4;
        Bc7Fit(mask1 ^ 0xffffu, 0, ce, 0);
        Bc7Fit(mask1, 0, ce, 1);
        if (opaque) {
            Bc7TryTwoMode(3, bc7_shapes[i], 1, rounds);
            if ((config & BC7_TRY_MODE1) != 0) {
                Bc7TryTwoMode(1, bc7_shapes[i], 2, rounds);
            }
        } else {
            Bc7TryTwoMode(7, bc7_shapes[i], alpha_same ? 4 : 1, rounds);
        }
    }
}

// Encodes bc7_px into bc7_out. quality 0: a draw is waiting. 1: prepared ahead. 2: prepared
// ahead with time to spare.
void Bc7Encode(int quality) {
    Bc7EncodeWith(quality == 0 ? BC7_PRESET_FAST
                               : (quality == 1 ? BC7_PRESET_GOOD : BC7_PRESET_BEST));
}
