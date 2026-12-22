// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 The University of North Carolina at Chapel Hill
// SPDX-License-Identifier: Apache-2.0

// Please send all BUG REPORTS to <pavel@cs.unc.edu>.
// <http://gamma.cs.unc.edu/FasTC/>

#include <algorithm>
#include <atomic>
#include <latch>
#include <numeric>
#include <system_error>
#include <stb_dxt.h>
#include "video_core/textures/astc_v2.h"

#include <bit>
#include <cassert>
#include <cmath>
#include <cstring>
#include <span>
#include <vector>

#if defined(ARCHITECTURE_x86_64)
#include <immintrin.h>
#include "common/cpu_features.h"
#endif

#include <boost/container/static_vector.hpp>

#include "common/alignment.h"
#include "common/common_types.h"
#include "common/lowend_sim.h"
#include "common/scope_exit.h"
#include <ranges>
#include "video_core/textures/workers.h"

namespace {

class InputBitStream {
public:
    constexpr explicit InputBitStream(std::span<const u8> data, size_t start_offset = 0)
        : cur_byte{data.data()}, total_bits{data.size()}, next_bit{start_offset % 8} {}

    constexpr size_t GetBitsRead() const {
        return bits_read;
    }

    constexpr bool ReadBit() {
        if (bits_read >= total_bits * 8) {
            return 0;
        }
        const bool bit = ((*cur_byte >> next_bit) & 1) != 0;
        ++next_bit;
        while (next_bit >= 8) {
            next_bit -= 8;
            ++cur_byte;
        }
        ++bits_read;
        return bit;
    }

    constexpr u32 ReadBits(std::size_t nBits) {
        u32 ret = 0;
        for (std::size_t i = 0; i < nBits; ++i) {
            ret |= (ReadBit() & 1) << i;
        }
        return ret;
    }

    template <std::size_t nBits>
    constexpr u32 ReadBits() {
        u32 ret = 0;
        for (std::size_t i = 0; i < nBits; ++i) {
            ret |= (ReadBit() & 1) << i;
        }
        return ret;
    }

private:
    const u8* cur_byte;
    size_t total_bits = 0;
    size_t next_bit = 0;
    size_t bits_read = 0;
};

class OutputBitStream {
public:
    constexpr explicit OutputBitStream(u8* ptr, std::size_t bits = 0, std::size_t start_offset = 0)
        : cur_byte{ptr}, num_bits{bits}, next_bit{start_offset % 8} {}

    constexpr std::size_t GetBitsWritten() const {
        return bits_written;
    }

    constexpr void WriteBitsR(u32 val, u32 nBits) {
        for (u32 i = 0; i < nBits; i++) {
            WriteBit((val >> (nBits - i - 1)) & 1);
        }
    }

    constexpr void WriteBits(u32 val, u32 nBits) {
        for (u32 i = 0; i < nBits; i++) {
            WriteBit((val >> i) & 1);
        }
    }

private:
    constexpr void WriteBit(bool b) {
        if (bits_written >= num_bits) {
            return;
        }

        const u32 mask = 1 << next_bit++;

        // clear the bit
        *cur_byte &= static_cast<u8>(~mask);

        // Write the bit, if necessary
        if (b)
            *cur_byte |= static_cast<u8>(mask);

        // Next byte?
        if (next_bit >= 8) {
            cur_byte += 1;
            next_bit = 0;
        }
    }

    u8* cur_byte;
    std::size_t num_bits;
    std::size_t bits_written = 0;
    std::size_t next_bit = 0;
};

template <typename IntType>
class Bits {
public:
    explicit Bits(const IntType& v) : m_Bits(v) {}

    Bits(const Bits&) = delete;
    Bits& operator=(const Bits&) = delete;

    u8 operator[](u32 bitPos) const {
        return static_cast<u8>((m_Bits >> bitPos) & 1);
    }

    IntType operator()(u32 start, u32 end) const {
        if (start == end) {
            return (*this)[start];
        } else if (start > end) {
            u32 t = start;
            start = end;
            end = t;
        }

        u64 mask = (1 << (end - start + 1)) - 1;
        return (m_Bits >> start) & static_cast<IntType>(mask);
    }

private:
    const IntType& m_Bits;
};

enum class IntegerEncoding { JustBits, Quint, Trit };

struct IntegerEncodedValue {
    constexpr IntegerEncodedValue() = default;

    constexpr IntegerEncodedValue(IntegerEncoding encoding_, u32 num_bits_)
        : encoding{encoding_}, num_bits{num_bits_} {}

    constexpr bool MatchesEncoding(const IntegerEncodedValue& other) const {
        return encoding == other.encoding && num_bits == other.num_bits;
    }

    // Returns the number of bits required to encode num_vals values.
    constexpr u32 GetBitLength(u32 num_vals) const {
        u32 total_bits = num_bits * num_vals;
        if (encoding == IntegerEncoding::Trit) {
            total_bits += (num_vals * 8 + 4) / 5;
        } else if (encoding == IntegerEncoding::Quint) {
            total_bits += (num_vals * 7 + 2) / 3;
        }
        return total_bits;
    }

    IntegerEncoding encoding{};
    u32 num_bits = 0;
    u32 bit_value = 0;
    union {
        u32 quint_value = 0;
        u32 trit_value;
    };
};

// Returns a new instance of this struct that corresponds to the
// can take no more than mav_value values
static constexpr IntegerEncodedValue CreateEncoding(u32 mav_value) {
    while (mav_value > 0) {
        u32 check = mav_value + 1;

        // Is mav_value a power of two?
        if (!(check & (check - 1))) {
            return IntegerEncodedValue(IntegerEncoding::JustBits, std::popcount(mav_value));
        }

        // Is mav_value of the type 3*2^n - 1?
        if ((check % 3 == 0) && !((check / 3) & ((check / 3) - 1))) {
            return IntegerEncodedValue(IntegerEncoding::Trit, std::popcount(check / 3 - 1));
        }

        // Is mav_value of the type 5*2^n - 1?
        if ((check % 5 == 0) && !((check / 5) & ((check / 5) - 1))) {
            return IntegerEncodedValue(IntegerEncoding::Quint, std::popcount(check / 5 - 1));
        }

        // Apparently it can't be represented with a bounded integer sequence...
        // just iterate.
        mav_value--;
    }
    return IntegerEncodedValue(IntegerEncoding::JustBits, 0);
}

static constexpr std::array<IntegerEncodedValue, 256> MakeEncodedValues() {
    std::array<IntegerEncodedValue, 256> encodings{};
    for (std::size_t i = 0; i < encodings.size(); ++i) {
        encodings[i] = CreateEncoding(static_cast<u32>(i));
    }
    return encodings;
}

static constexpr std::array<IntegerEncodedValue, 256> ASTC_ENCODINGS_VALUES = MakeEncodedValues();

} // Anonymous namespace

namespace Tegra::Texture::ASTC {
namespace {
using IntegerEncodedVector = boost::container::static_vector<
    IntegerEncodedValue, 256,
    boost::container::static_vector_options<
        boost::container::inplace_alignment<alignof(IntegerEncodedValue)>,
        boost::container::throw_on_overflow<false>>::type>;

static void DecodeTritBlock(InputBitStream& bits, IntegerEncodedVector& result, u32 nBitsPerValue) {
    // Implement the algorithm in section C.2.12
    std::array<u32, 5> m;
    std::array<u32, 5> t;
    u32 T;

    // Read the trit encoded block according to
    // table C.2.14
    m[0] = bits.ReadBits(nBitsPerValue);
    T = bits.ReadBits<2>();
    m[1] = bits.ReadBits(nBitsPerValue);
    T |= bits.ReadBits<2>() << 2;
    m[2] = bits.ReadBits(nBitsPerValue);
    T |= bits.ReadBit() << 4;
    m[3] = bits.ReadBits(nBitsPerValue);
    T |= bits.ReadBits<2>() << 5;
    m[4] = bits.ReadBits(nBitsPerValue);
    T |= bits.ReadBit() << 7;

    u32 C = 0;

    Bits<u32> Tb(T);
    if (Tb(2, 4) == 7) {
        C = (Tb(5, 7) << 2) | Tb(0, 1);
        t[4] = t[3] = 2;
    } else {
        C = Tb(0, 4);
        if (Tb(5, 6) == 3) {
            t[4] = 2;
            t[3] = Tb[7];
        } else {
            t[4] = Tb[7];
            t[3] = Tb(5, 6);
        }
    }

    Bits<u32> Cb(C);
    if (Cb(0, 1) == 3) {
        t[2] = 2;
        t[1] = Cb[4];
        t[0] = (Cb[3] << 1) | (Cb[2] & ~Cb[3]);
    } else if (Cb(2, 3) == 3) {
        t[2] = 2;
        t[1] = 2;
        t[0] = Cb(0, 1);
    } else {
        t[2] = Cb[4];
        t[1] = Cb(2, 3);
        t[0] = (Cb[1] << 1) | (Cb[0] & ~Cb[1]);
    }

    for (std::size_t i = 0; i < 5; ++i) {
        IntegerEncodedValue& val = result.emplace_back(IntegerEncoding::Trit, nBitsPerValue);
        val.bit_value = m[i];
        val.trit_value = t[i];
    }
}

static void DecodeQuintBlock(InputBitStream& bits, IntegerEncodedVector& result,
                             u32 nBitsPerValue) {
    // Implement the algorithm in section C.2.12
    u32 m[3];
    u32 q[3];
    u32 Q;

    // Read the trit encoded block according to
    // table C.2.15
    m[0] = bits.ReadBits(nBitsPerValue);
    Q = bits.ReadBits<3>();
    m[1] = bits.ReadBits(nBitsPerValue);
    Q |= bits.ReadBits<2>() << 3;
    m[2] = bits.ReadBits(nBitsPerValue);
    Q |= bits.ReadBits<2>() << 5;

    Bits<u32> Qb(Q);
    if (Qb(1, 2) == 3 && Qb(5, 6) == 0) {
        q[0] = q[1] = 4;
        q[2] = (Qb[0] << 2) | ((Qb[4] & ~Qb[0]) << 1) | (Qb[3] & ~Qb[0]);
    } else {
        u32 C = 0;
        if (Qb(1, 2) == 3) {
            q[2] = 4;
            C = (Qb(3, 4) << 3) | ((~Qb(5, 6) & 3) << 1) | Qb[0];
        } else {
            q[2] = Qb(5, 6);
            C = Qb(0, 4);
        }

        Bits<u32> Cb(C);
        if (Cb(0, 2) == 5) {
            q[1] = 4;
            q[0] = Cb(3, 4);
        } else {
            q[1] = Cb(3, 4);
            q[0] = Cb(0, 2);
        }
    }

    for (std::size_t i = 0; i < 3; ++i) {
        IntegerEncodedValue& val = result.emplace_back(IntegerEncoding::Quint, nBitsPerValue);
        val.bit_value = m[i];
        val.quint_value = q[i];
    }
}

// Fills result with the values that are encoded in the given
// bitstream. We must know beforehand what the maximum possible
// value is, and how many values we're decoding.
static void DecodeIntegerSequence(IntegerEncodedVector& result, InputBitStream& bits, u32 maxRange,
                                  u32 nValues) {
    // Determine encoding parameters
    IntegerEncodedValue val = ASTC_ENCODINGS_VALUES[maxRange];

    // Start decoding
    u32 nValsDecoded = 0;
    while (nValsDecoded < nValues) {
        switch (val.encoding) {
        case IntegerEncoding::Quint:
            DecodeQuintBlock(bits, result, val.num_bits);
            nValsDecoded += 3;
            break;

        case IntegerEncoding::Trit:
            DecodeTritBlock(bits, result, val.num_bits);
            nValsDecoded += 5;
            break;

        case IntegerEncoding::JustBits:
            val.bit_value = bits.ReadBits(val.num_bits);
            result.push_back(val);
            nValsDecoded++;
            break;
        }
    }
}

struct TexelWeightParams {
    u32 m_Width = 0;
    u32 m_Height = 0;
    bool m_bDualPlane = false;
    u32 m_MaxWeight = 0;
    bool m_bError = false;
    bool m_bVoidExtentLDR = false;
    bool m_bVoidExtentHDR = false;

    u32 GetPackedBitSize() const {
        // How many indices do we have?
        u32 nIdxs = m_Height * m_Width;
        if (m_bDualPlane) {
            nIdxs *= 2;
        }

        return ASTC_ENCODINGS_VALUES[m_MaxWeight].GetBitLength(nIdxs);
    }

    u32 GetNumWeightValues() const {
        u32 ret = m_Width * m_Height;
        if (m_bDualPlane) {
            ret *= 2;
        }
        return ret;
    }
};

static TexelWeightParams DecodeBlockInfo(InputBitStream& strm) {
    TexelWeightParams params;

    // Read the entire block mode all at once
    u16 modeBits = static_cast<u16>(strm.ReadBits<11>());

    // Does this match the void extent block mode?
    if ((modeBits & 0x01FF) == 0x1FC) {
        if (modeBits & 0x200) {
            params.m_bVoidExtentHDR = true;
        } else {
            params.m_bVoidExtentLDR = true;
        }

        // Next two bits must be one.
        if (!(modeBits & 0x400) || !strm.ReadBit()) {
            params.m_bError = true;
        }

        return params;
    }

    // First check if the last four bits are zero
    if ((modeBits & 0xF) == 0) {
        params.m_bError = true;
        return params;
    }

    // If the last two bits are zero, then if bits
    // [6-8] are all ones, this is also reserved.
    if ((modeBits & 0x3) == 0 && (modeBits & 0x1C0) == 0x1C0) {
        params.m_bError = true;
        return params;
    }

    // Otherwise, there is no error... Figure out the layout
    // of the block mode. Layout is determined by a number
    // between 0 and 9 corresponding to table C.2.8 of the
    // ASTC spec.
    u32 layout = 0;

    if ((modeBits & 0x1) || (modeBits & 0x2)) {
        // layout is in [0-4]
        if (modeBits & 0x8) {
            // layout is in [2-4]
            if (modeBits & 0x4) {
                // layout is in [3-4]
                if (modeBits & 0x100) {
                    layout = 4;
                } else {
                    layout = 3;
                }
            } else {
                layout = 2;
            }
        } else {
            // layout is in [0-1]
            if (modeBits & 0x4) {
                layout = 1;
            } else {
                layout = 0;
            }
        }
    } else {
        // layout is in [5-9]
        if (modeBits & 0x100) {
            // layout is in [7-9]
            if (modeBits & 0x80) {
                // layout is in [7-8]
                assert((modeBits & 0x40) == 0U);
                if (modeBits & 0x20) {
                    layout = 8;
                } else {
                    layout = 7;
                }
            } else {
                layout = 9;
            }
        } else {
            // layout is in [5-6]
            if (modeBits & 0x80) {
                layout = 6;
            } else {
                layout = 5;
            }
        }
    }

    assert(layout < 10);

    // Determine R
    u32 R = !!(modeBits & 0x10);
    if (layout < 5) {
        R |= (modeBits & 0x3) << 1;
    } else {
        R |= (modeBits & 0xC) >> 1;
    }
    assert(2 <= R && R <= 7);

    // Determine width & height
    switch (layout) {
    case 0: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 7) & 0x3;
        params.m_Width = B + 4;
        params.m_Height = A + 2;
        break;
    }

    case 1: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 7) & 0x3;
        params.m_Width = B + 8;
        params.m_Height = A + 2;
        break;
    }

    case 2: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 7) & 0x3;
        params.m_Width = A + 2;
        params.m_Height = B + 8;
        break;
    }

    case 3: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 7) & 0x1;
        params.m_Width = A + 2;
        params.m_Height = B + 6;
        break;
    }

    case 4: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 7) & 0x1;
        params.m_Width = B + 2;
        params.m_Height = A + 2;
        break;
    }

    case 5: {
        u32 A = (modeBits >> 5) & 0x3;
        params.m_Width = 12;
        params.m_Height = A + 2;
        break;
    }

    case 6: {
        u32 A = (modeBits >> 5) & 0x3;
        params.m_Width = A + 2;
        params.m_Height = 12;
        break;
    }

    case 7: {
        params.m_Width = 6;
        params.m_Height = 10;
        break;
    }

    case 8: {
        params.m_Width = 10;
        params.m_Height = 6;
        break;
    }

    case 9: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 9) & 0x3;
        params.m_Width = A + 6;
        params.m_Height = B + 6;
        break;
    }

    default:
        assert(false && "Don't know this layout...");
        params.m_bError = true;
        break;
    }

    // Determine whether or not we're using dual planes
    // and/or high precision layouts.
    bool D = (layout != 9) && (modeBits & 0x400);
    bool H = (layout != 9) && (modeBits & 0x200);

    if (H) {
        const u32 maxWeights[6] = {9, 11, 15, 19, 23, 31};
        params.m_MaxWeight = maxWeights[R - 2];
    } else {
        const u32 maxWeights[6] = {1, 2, 3, 4, 5, 7};
        params.m_MaxWeight = maxWeights[R - 2];
    }

    params.m_bDualPlane = D;

    return params;
}

// Replicates low num_bits such that [(to_bit - 1):(to_bit - 1 - from_bit)]
// is the same as [(num_bits - 1):0] and repeats all the way down.
template <typename IntType>
static constexpr IntType Replicate(IntType val, u32 num_bits, u32 to_bit) {
    if (num_bits == 0 || to_bit == 0) {
        return 0;
    }
    const IntType v = val & static_cast<IntType>((1 << num_bits) - 1);
    IntType res = v;
    u32 reslen = num_bits;
    while (reslen < to_bit) {
        u32 comp = 0;
        if (num_bits > to_bit - reslen) {
            u32 newshift = to_bit - reslen;
            comp = num_bits - newshift;
            num_bits = newshift;
        }
        res = static_cast<IntType>(res << num_bits);
        res = static_cast<IntType>(res | (v >> comp));
        reslen += num_bits;
    }
    return res;
}

static constexpr std::size_t NumReplicateEntries(u32 num_bits) {
    return std::size_t(1) << num_bits;
}

template <typename IntType, u32 num_bits, u32 to_bit>
static constexpr auto MakeReplicateTable() {
    std::array<IntType, NumReplicateEntries(num_bits)> table{};
    for (IntType value = 0; value < static_cast<IntType>(std::size(table)); ++value) {
        table[value] = Replicate(value, num_bits, to_bit);
    }
    return table;
}

static constexpr auto REPLICATE_BYTE_TO_16_TABLE = MakeReplicateTable<u32, 8, 16>();
static constexpr u32 ReplicateByteTo16(std::size_t value) {
    return REPLICATE_BYTE_TO_16_TABLE[value];
}

static constexpr auto REPLICATE_BIT_TO_7_TABLE = MakeReplicateTable<u32, 1, 7>();
static constexpr u32 ReplicateBitTo7(std::size_t value) {
    return REPLICATE_BIT_TO_7_TABLE[value];
}

static constexpr auto REPLICATE_BIT_TO_9_TABLE = MakeReplicateTable<u32, 1, 9>();
static constexpr u32 ReplicateBitTo9(std::size_t value) {
    return REPLICATE_BIT_TO_9_TABLE[value];
}

static constexpr auto REPLICATE_1_BIT_TO_8_TABLE = MakeReplicateTable<u32, 1, 8>();
static constexpr auto REPLICATE_2_BIT_TO_8_TABLE = MakeReplicateTable<u32, 2, 8>();
static constexpr auto REPLICATE_3_BIT_TO_8_TABLE = MakeReplicateTable<u32, 3, 8>();
static constexpr auto REPLICATE_4_BIT_TO_8_TABLE = MakeReplicateTable<u32, 4, 8>();
static constexpr auto REPLICATE_5_BIT_TO_8_TABLE = MakeReplicateTable<u32, 5, 8>();
static constexpr auto REPLICATE_6_BIT_TO_8_TABLE = MakeReplicateTable<u32, 6, 8>();
static constexpr auto REPLICATE_7_BIT_TO_8_TABLE = MakeReplicateTable<u32, 7, 8>();
static constexpr auto REPLICATE_8_BIT_TO_8_TABLE = MakeReplicateTable<u32, 8, 8>();
/// Use a precompiled table with the most common usages, if it's not in the expected range, fallback
/// to the runtime implementation
static constexpr u32 FastReplicateTo8(u32 value, u32 num_bits) {
    switch (num_bits) {
    case 1:
        return REPLICATE_1_BIT_TO_8_TABLE[value];
    case 2:
        return REPLICATE_2_BIT_TO_8_TABLE[value];
    case 3:
        return REPLICATE_3_BIT_TO_8_TABLE[value];
    case 4:
        return REPLICATE_4_BIT_TO_8_TABLE[value];
    case 5:
        return REPLICATE_5_BIT_TO_8_TABLE[value];
    case 6:
        return REPLICATE_6_BIT_TO_8_TABLE[value];
    case 7:
        return REPLICATE_7_BIT_TO_8_TABLE[value];
    case 8:
        return REPLICATE_8_BIT_TO_8_TABLE[value];
    default:
        return Replicate(value, num_bits, 8);
    }
}

static constexpr auto REPLICATE_1_BIT_TO_6_TABLE = MakeReplicateTable<u32, 1, 6>();
static constexpr auto REPLICATE_2_BIT_TO_6_TABLE = MakeReplicateTable<u32, 2, 6>();
static constexpr auto REPLICATE_3_BIT_TO_6_TABLE = MakeReplicateTable<u32, 3, 6>();
static constexpr auto REPLICATE_4_BIT_TO_6_TABLE = MakeReplicateTable<u32, 4, 6>();
static constexpr auto REPLICATE_5_BIT_TO_6_TABLE = MakeReplicateTable<u32, 5, 6>();
static constexpr u32 FastReplicateTo6(u32 value, u32 num_bits) {
    switch (num_bits) {
    case 1:
        return REPLICATE_1_BIT_TO_6_TABLE[value];
    case 2:
        return REPLICATE_2_BIT_TO_6_TABLE[value];
    case 3:
        return REPLICATE_3_BIT_TO_6_TABLE[value];
    case 4:
        return REPLICATE_4_BIT_TO_6_TABLE[value];
    case 5:
        return REPLICATE_5_BIT_TO_6_TABLE[value];
    default:
        return Replicate(value, num_bits, 6);
    }
}

class Pixel {
protected:
    using ChannelType = s16;
    u8 m_BitDepth[4] = {8, 8, 8, 8};
    s16 color[4] = {};

public:
    Pixel() = default;
    Pixel(u32 a, u32 r, u32 g, u32 b, u32 bitDepth = 8)
        : m_BitDepth{u8(bitDepth), u8(bitDepth), u8(bitDepth), u8(bitDepth)},
          color{static_cast<ChannelType>(a), static_cast<ChannelType>(r),
                static_cast<ChannelType>(g), static_cast<ChannelType>(b)} {}

    // Changes the depth of each pixel. This scales the values to
    // the appropriate bit depth by either truncating the least
    // significant bits when going from larger to smaller bit depth
    // or by repeating the most significant bits when going from
    // smaller to larger bit depths.
    void ChangeBitDepth() {
        for (u32 i = 0; i < 4; i++) {
            Component(i) = ChangeBitDepth(Component(i), m_BitDepth[i]);
            m_BitDepth[i] = 8;
        }
    }

    template <typename IntType>
    static float ConvertChannelToFloat(IntType channel, u8 bitDepth) {
        float denominator = static_cast<float>((1 << bitDepth) - 1);
        return static_cast<float>(channel) / denominator;
    }

    // Changes the bit depth of a single component. See the comment
    // above for how we do this.
    static ChannelType ChangeBitDepth(Pixel::ChannelType val, u8 oldDepth) {
        assert(oldDepth <= 8);

        if (oldDepth == 8) {
            // Do nothing
            return val;
        } else if (oldDepth == 0) {
            return static_cast<ChannelType>((1 << 8) - 1);
        } else if (8 > oldDepth) {
            return static_cast<ChannelType>(FastReplicateTo8(static_cast<u32>(val), oldDepth));
        } else {
            // oldDepth > newDepth
            const u8 bitsWasted = static_cast<u8>(oldDepth - 8);
            u16 v = static_cast<u16>(val);
            v = static_cast<u16>((v + (1 << (bitsWasted - 1))) >> bitsWasted);
            v = ::std::min<u16>(::std::max<u16>(0, v), static_cast<u16>((1 << 8) - 1));
            return static_cast<u8>(v);
        }

        assert(false && "We shouldn't get here.");
        return 0;
    }

    const ChannelType& A() const {
        return color[0];
    }
    ChannelType& A() {
        return color[0];
    }
    const ChannelType& R() const {
        return color[1];
    }
    ChannelType& R() {
        return color[1];
    }
    const ChannelType& G() const {
        return color[2];
    }
    ChannelType& G() {
        return color[2];
    }
    const ChannelType& B() const {
        return color[3];
    }
    ChannelType& B() {
        return color[3];
    }
    const ChannelType& Component(u32 idx) const {
        return color[idx];
    }
    ChannelType& Component(u32 idx) {
        return color[idx];
    }

    void GetBitDepth(u8 (&outDepth)[4]) const {
        for (s32 i = 0; i < 4; i++) {
            outDepth[i] = m_BitDepth[i];
        }
    }

    // Take all of the components, transform them to their 8-bit variants,
    // and then pack each channel into an R8G8B8A8 32-bit integer. We assume
    // that the architecture is little-endian, so the alpha channel will end
    // up in the most-significant byte.
    u32 Pack() const {
        Pixel eightBit(*this);
        eightBit.ChangeBitDepth();

        u32 r = 0;
        r |= eightBit.A();
        r <<= 8;
        r |= eightBit.B();
        r <<= 8;
        r |= eightBit.G();
        r <<= 8;
        r |= eightBit.R();
        return r;
    }

    // Clamps the pixel to the range [0,255]
    void ClampByte() {
        for (u32 i = 0; i < 4; i++) {
            color[i] = (color[i] < 0) ? 0 : ((color[i] > 255) ? 255 : color[i]);
        }
    }

    void MakeOpaque() {
        A() = 255;
    }
};

static void DecodeColorValues(u32* out, std::span<u8> data, const u32* modes, const u32 nPartitions,
                              const u32 nBitsForColorData) {
    // First figure out how many color values we have
    u32 nValues = 0;
    for (u32 i = 0; i < nPartitions; i++) {
        nValues += ((modes[i] >> 2) + 1) << 1;
    }

    // Then based on the number of values and the remaining number of bits,
    // figure out the max value for each of them...
    u32 range = 256;
    while (--range > 0) {
        IntegerEncodedValue val = ASTC_ENCODINGS_VALUES[range];
        u32 bitLength = val.GetBitLength(nValues);
        if (bitLength <= nBitsForColorData) {
            // Find the smallest possible range that matches the given encoding
            while (--range > 0) {
                IntegerEncodedValue newval = ASTC_ENCODINGS_VALUES[range];
                if (!newval.MatchesEncoding(val)) {
                    break;
                }
            }

            // Return to last matching range.
            range++;
            break;
        }
    }

    // We now have enough to decode our integer sequence.
    IntegerEncodedVector decodedColorValues;

    InputBitStream colorStream(data, 0);
    DecodeIntegerSequence(decodedColorValues, colorStream, range, nValues);

    // Once we have the decoded values, we need to dequantize them to the 0-255 range
    // This procedure is outlined in ASTC spec C.2.13
    u32 outIdx = 0;
    for (auto itr = decodedColorValues.begin(); itr != decodedColorValues.end(); ++itr) {
        // Have we already decoded all that we need?
        if (outIdx >= nValues) {
            break;
        }

        const IntegerEncodedValue& val = *itr;
        u32 bitlen = val.num_bits;
        u32 bitval = val.bit_value;

        assert(bitlen >= 1);

        u32 A = 0, B = 0, C = 0, D = 0;
        // A is just the lsb replicated 9 times.
        A = ReplicateBitTo9(bitval & 1);

        switch (val.encoding) {
        // Replicate bits
        case IntegerEncoding::JustBits:
            out[outIdx++] = FastReplicateTo8(bitval, bitlen);
            break;

        // Use algorithm in C.2.13
        case IntegerEncoding::Trit: {

            D = val.trit_value;

            switch (bitlen) {
            case 1: {
                C = 204;
            } break;

            case 2: {
                C = 93;
                // B = b000b0bb0
                u32 b = (bitval >> 1) & 1;
                B = (b << 8) | (b << 4) | (b << 2) | (b << 1);
            } break;

            case 3: {
                C = 44;
                // B = cb000cbcb
                u32 cb = (bitval >> 1) & 3;
                B = (cb << 7) | (cb << 2) | cb;
            } break;

            case 4: {
                C = 22;
                // B = dcb000dcb
                u32 dcb = (bitval >> 1) & 7;
                B = (dcb << 6) | dcb;
            } break;

            case 5: {
                C = 11;
                // B = edcb000ed
                u32 edcb = (bitval >> 1) & 0xF;
                B = (edcb << 5) | (edcb >> 2);
            } break;

            case 6: {
                C = 5;
                // B = fedcb000f
                u32 fedcb = (bitval >> 1) & 0x1F;
                B = (fedcb << 4) | (fedcb >> 4);
            } break;

            default:
                assert(false && "Unsupported trit encoding for color values!");
                break;
            } // switch(bitlen)
        }     // case IntegerEncoding::Trit
        break;

        case IntegerEncoding::Quint: {

            D = val.quint_value;

            switch (bitlen) {
            case 1: {
                C = 113;
            } break;

            case 2: {
                C = 54;
                // B = b0000bb00
                u32 b = (bitval >> 1) & 1;
                B = (b << 8) | (b << 3) | (b << 2);
            } break;

            case 3: {
                C = 26;
                // B = cb0000cbc
                u32 cb = (bitval >> 1) & 3;
                B = (cb << 7) | (cb << 1) | (cb >> 1);
            } break;

            case 4: {
                C = 13;
                // B = dcb0000dc
                u32 dcb = (bitval >> 1) & 7;
                B = (dcb << 6) | (dcb >> 1);
            } break;

            case 5: {
                C = 6;
                // B = edcb0000e
                u32 edcb = (bitval >> 1) & 0xF;
                B = (edcb << 5) | (edcb >> 3);
            } break;

            default:
                assert(false && "Unsupported quint encoding for color values!");
                break;
            } // switch(bitlen)
        }     // case IntegerEncoding::Quint
        break;
        } // switch(val.encoding)

        if (val.encoding != IntegerEncoding::JustBits) {
            u32 T = D * C + B;
            T ^= A;
            T = (A & 0x80) | (T >> 2);
            out[outIdx++] = T;
        }
    }

    // Make sure that each of our values is in the proper range...
    for (u32 i = 0; i < nValues; i++) {
        assert(out[i] <= 255);
    }
}

static constexpr u32 UnquantizeTexelWeight(const IntegerEncodedValue& val) {
    u32 bitval = val.bit_value;
    u32 bitlen = val.num_bits;

    u32 A = ReplicateBitTo7(bitval & 1);
    u32 B = 0, C = 0, D = 0;

    u32 result = 0;
    switch (val.encoding) {
    case IntegerEncoding::JustBits:
        result = FastReplicateTo6(bitval, bitlen);
        break;

    case IntegerEncoding::Trit: {
        D = val.trit_value;
        assert(D < 3);

        switch (bitlen) {
        case 0: {
            u32 results[3] = {0, 32, 63};
            result = results[D];
        } break;

        case 1: {
            C = 50;
        } break;

        case 2: {
            C = 23;
            u32 b = (bitval >> 1) & 1;
            B = (b << 6) | (b << 2) | b;
        } break;

        case 3: {
            C = 11;
            u32 cb = (bitval >> 1) & 3;
            B = (cb << 5) | cb;
        } break;

        default:
            assert(false && "Invalid trit encoding for texel weight");
            break;
        }
    } break;

    case IntegerEncoding::Quint: {
        D = val.quint_value;
        assert(D < 5);

        switch (bitlen) {
        case 0: {
            u32 results[5] = {0, 16, 32, 47, 63};
            result = results[D];
        } break;

        case 1: {
            C = 28;
        } break;

        case 2: {
            C = 13;
            u32 b = (bitval >> 1) & 1;
            B = (b << 6) | (b << 1);
        } break;

        default:
            assert(false && "Invalid quint encoding for texel weight");
            break;
        }
    } break;
    }

    if (val.encoding != IntegerEncoding::JustBits && bitlen > 0) {
        // Decode the value...
        result = D * C + B;
        result ^= A;
        result = (A & 0x20) | (result >> 2);
    }

    assert(result < 64);

    // Change from [0,63] to [0,64]
    if (result > 32) {
        result += 1;
    }

    return result;
}

static void UnquantizeTexelWeights(u32 out[2][144], const IntegerEncodedVector& weights,
                                   const TexelWeightParams& params, const u32 blockWidth,
                                   const u32 blockHeight) {
    u32 weightIdx = 0;
    u32 unquantized[2][144];

    for (auto itr = weights.begin(); itr != weights.end(); ++itr) {
        unquantized[0][weightIdx] = UnquantizeTexelWeight(*itr);

        if (params.m_bDualPlane) {
            ++itr;
            unquantized[1][weightIdx] = UnquantizeTexelWeight(*itr);
            if (itr == weights.end()) {
                break;
            }
        }

        if (++weightIdx >= (params.m_Width * params.m_Height))
            break;
    }

    // Do infill if necessary (Section C.2.18) ...
    u32 Ds = (1024 + (blockWidth / 2)) / (blockWidth - 1);
    u32 Dt = (1024 + (blockHeight / 2)) / (blockHeight - 1);

    const u32 kPlaneScale = params.m_bDualPlane ? 2U : 1U;
    for (u32 plane = 0; plane < kPlaneScale; plane++)
        for (u32 t = 0; t < blockHeight; t++)
            for (u32 s = 0; s < blockWidth; s++) {
                u32 cs = Ds * s;
                u32 ct = Dt * t;

                u32 gs = (cs * (params.m_Width - 1) + 32) >> 6;
                u32 gt = (ct * (params.m_Height - 1) + 32) >> 6;

                u32 js = gs >> 4;
                u32 fs = gs & 0xF;

                u32 jt = gt >> 4;
                u32 ft = gt & 0x0F;

                u32 w11 = (fs * ft + 8) >> 4;
                u32 w10 = ft - w11;
                u32 w01 = fs - w11;
                u32 w00 = 16 - fs - ft + w11;

                u32 v0 = js + jt * params.m_Width;

#define FIND_TEXEL(tidx, bidx)                                                                     \
    u32 p##bidx = 0;                                                                               \
    do {                                                                                           \
        if ((tidx) < (params.m_Width * params.m_Height)) {                                         \
            p##bidx = unquantized[plane][(tidx)];                                                  \
        }                                                                                          \
    } while (0)

                FIND_TEXEL(v0, 00);
                FIND_TEXEL(v0 + 1, 01);
                FIND_TEXEL(v0 + params.m_Width, 10);
                FIND_TEXEL(v0 + params.m_Width + 1, 11);

#undef FIND_TEXEL

                out[plane][t * blockWidth + s] =
                    (p00 * w00 + p01 * w01 + p10 * w10 + p11 * w11 + 8) >> 4;
            }
}

// Transfers a bit as described in C.2.14
static inline void BitTransferSigned(int& a, int& b) {
    b >>= 1;
    b |= a & 0x80;
    a >>= 1;
    a &= 0x3F;
    if (a & 0x20)
        a -= 0x40;
}

// Adds more precision to the blue channel as described
// in C.2.14
static inline Pixel BlueContract(s32 a, s32 r, s32 g, s32 b) {
    return Pixel(static_cast<s16>(a), static_cast<s16>((r + b) >> 1),
                 static_cast<s16>((g + b) >> 1), static_cast<s16>(b));
}

// Partition selection functions as specified in
// C.2.21
static inline u32 hash52(u32 p) {
    p ^= p >> 15;
    p -= p << 17;
    p += p << 7;
    p += p << 4;
    p ^= p >> 5;
    p += p << 16;
    p ^= p >> 7;
    p ^= p >> 3;
    p ^= p << 6;
    p ^= p >> 17;
    return p;
}

static u32 SelectPartition(s32 seed, s32 x, s32 y, s32 z, s32 partitionCount, s32 smallBlock) {
    if (1 == partitionCount)
        return 0;

    if (smallBlock) {
        x <<= 1;
        y <<= 1;
        z <<= 1;
    }

    seed += (partitionCount - 1) * 1024;

    u32 rnum = hash52(static_cast<u32>(seed));
    u8 seed1 = static_cast<u8>(rnum & 0xF);
    u8 seed2 = static_cast<u8>((rnum >> 4) & 0xF);
    u8 seed3 = static_cast<u8>((rnum >> 8) & 0xF);
    u8 seed4 = static_cast<u8>((rnum >> 12) & 0xF);
    u8 seed5 = static_cast<u8>((rnum >> 16) & 0xF);
    u8 seed6 = static_cast<u8>((rnum >> 20) & 0xF);
    u8 seed7 = static_cast<u8>((rnum >> 24) & 0xF);
    u8 seed8 = static_cast<u8>((rnum >> 28) & 0xF);
    u8 seed9 = static_cast<u8>((rnum >> 18) & 0xF);
    u8 seed10 = static_cast<u8>((rnum >> 22) & 0xF);
    u8 seed11 = static_cast<u8>((rnum >> 26) & 0xF);
    u8 seed12 = static_cast<u8>(((rnum >> 30) | (rnum << 2)) & 0xF);

    seed1 = static_cast<u8>(seed1 * seed1);
    seed2 = static_cast<u8>(seed2 * seed2);
    seed3 = static_cast<u8>(seed3 * seed3);
    seed4 = static_cast<u8>(seed4 * seed4);
    seed5 = static_cast<u8>(seed5 * seed5);
    seed6 = static_cast<u8>(seed6 * seed6);
    seed7 = static_cast<u8>(seed7 * seed7);
    seed8 = static_cast<u8>(seed8 * seed8);
    seed9 = static_cast<u8>(seed9 * seed9);
    seed10 = static_cast<u8>(seed10 * seed10);
    seed11 = static_cast<u8>(seed11 * seed11);
    seed12 = static_cast<u8>(seed12 * seed12);

    s32 sh1, sh2, sh3;
    if (seed & 1) {
        sh1 = (seed & 2) ? 4 : 5;
        sh2 = (partitionCount == 3) ? 6 : 5;
    } else {
        sh1 = (partitionCount == 3) ? 6 : 5;
        sh2 = (seed & 2) ? 4 : 5;
    }
    sh3 = (seed & 0x10) ? sh1 : sh2;

    seed1 = static_cast<u8>(seed1 >> sh1);
    seed2 = static_cast<u8>(seed2 >> sh2);
    seed3 = static_cast<u8>(seed3 >> sh1);
    seed4 = static_cast<u8>(seed4 >> sh2);
    seed5 = static_cast<u8>(seed5 >> sh1);
    seed6 = static_cast<u8>(seed6 >> sh2);
    seed7 = static_cast<u8>(seed7 >> sh1);
    seed8 = static_cast<u8>(seed8 >> sh2);
    seed9 = static_cast<u8>(seed9 >> sh3);
    seed10 = static_cast<u8>(seed10 >> sh3);
    seed11 = static_cast<u8>(seed11 >> sh3);
    seed12 = static_cast<u8>(seed12 >> sh3);

    s32 a = seed1 * x + seed2 * y + seed11 * z + (rnum >> 14);
    s32 b = seed3 * x + seed4 * y + seed12 * z + (rnum >> 10);
    s32 c = seed5 * x + seed6 * y + seed9 * z + (rnum >> 6);
    s32 d = seed7 * x + seed8 * y + seed10 * z + (rnum >> 2);

    a &= 0x3F;
    b &= 0x3F;
    c &= 0x3F;
    d &= 0x3F;

    if (partitionCount < 4)
        d = 0;
    if (partitionCount < 3)
        c = 0;

    if (a >= b && a >= c && a >= d)
        return 0;
    else if (b >= c && b >= d)
        return 1;
    else if (c >= d)
        return 2;
    return 3;
}

static inline u32 Select2DPartition(s32 seed, s32 x, s32 y, s32 partitionCount, s32 smallBlock) {
    return SelectPartition(seed, x, y, 0, partitionCount, smallBlock);
}

static constexpr bool IsHDRColorEndpointMode(u32 cem) {
    switch (cem) {
    case 2:
    case 3:
    case 7:
    case 11:
    case 14:
    case 15:
        return true;
    default:
        return false;
    }
}

static constexpr s32 SignExtend(s32 value, u32 nbits) {
    const s32 sign_bit = 1 << (nbits - 1);
    return (value ^ sign_bit) - sign_bit;
}

struct HDREndpointRGB {
    s32 r0, g0, b0;
    s32 r1, g1, b1;
};

static void DecodeHDREndpointMode7(u32 v0, u32 v1, u32 v2, u32 v3, s32& r0, s32& g0, s32& b0,
                                    s32& r1, s32& g1, s32& b1) {
    const u32 modeval = ((v0 & 0xC0) >> 6) | ((v1 & 0x80) >> 5) | ((v2 & 0x80) >> 4);

    u32 majcomp;
    u32 mode;
    if ((modeval & 0xC) != 0xC) {
        majcomp = modeval >> 2;
        mode = modeval & 3;
    } else if (modeval != 0xF) {
        majcomp = modeval & 3;
        mode = 4;
    } else {
        majcomp = 0;
        mode = 5;
    }

    s32 red = static_cast<s32>(v0 & 0x3f);
    s32 green = static_cast<s32>(v1 & 0x1f);
    s32 blue = static_cast<s32>(v2 & 0x1f);
    s32 scale = static_cast<s32>(v3 & 0x1f);

    const u32 x0 = (v1 >> 6) & 1;
    const u32 x1 = (v1 >> 5) & 1;
    const u32 x2 = (v2 >> 6) & 1;
    const u32 x3 = (v2 >> 5) & 1;
    const u32 x4 = (v3 >> 7) & 1;
    const u32 x5 = (v3 >> 6) & 1;
    const u32 x6 = (v3 >> 5) & 1;

    const u32 ohm = 1u << mode;
    if (ohm & 0x30)
        green |= static_cast<s32>(x0 << 6);
    if (ohm & 0x3A)
        green |= static_cast<s32>(x1 << 5);
    if (ohm & 0x30)
        blue |= static_cast<s32>(x2 << 6);
    if (ohm & 0x3A)
        blue |= static_cast<s32>(x3 << 5);
    if (ohm & 0x3D)
        scale |= static_cast<s32>(x6 << 5);
    if (ohm & 0x2D)
        scale |= static_cast<s32>(x5 << 6);
    if (ohm & 0x04)
        scale |= static_cast<s32>(x4 << 7);
    if (ohm & 0x3B)
        red |= static_cast<s32>(x4 << 6);
    if (ohm & 0x04)
        red |= static_cast<s32>(x3 << 6);
    if (ohm & 0x10)
        red |= static_cast<s32>(x5 << 7);
    if (ohm & 0x0F)
        red |= static_cast<s32>(x2 << 7);
    if (ohm & 0x05)
        red |= static_cast<s32>(x1 << 8);
    if (ohm & 0x0A)
        red |= static_cast<s32>(x0 << 8);
    if (ohm & 0x05)
        red |= static_cast<s32>(x0 << 9);
    if (ohm & 0x02)
        red |= static_cast<s32>(x6 << 9);
    if (ohm & 0x01)
        red |= static_cast<s32>(x3 << 10);
    if (ohm & 0x02)
        red |= static_cast<s32>(x5 << 10);

    static constexpr int shamts[6] = {1, 1, 2, 3, 4, 5};
    const s32 shamt = shamts[mode];
    red <<= shamt;
    green <<= shamt;
    blue <<= shamt;
    scale <<= shamt;

    if (mode != 5) {
        green = red - green;
        blue = red - blue;
    }

    if (majcomp == 1)
        std::swap(red, green);
    if (majcomp == 2)
        std::swap(red, blue);

    r1 = std::clamp(red, 0, 0xFFF);
    g1 = std::clamp(green, 0, 0xFFF);
    b1 = std::clamp(blue, 0, 0xFFF);

    r0 = std::clamp(red - scale, 0, 0xFFF);
    g0 = std::clamp(green - scale, 0, 0xFFF);
    b0 = std::clamp(blue - scale, 0, 0xFFF);
}

static HDREndpointRGB DecodeHDREndpointMode11(u32 v0, u32 v1, u32 v2, u32 v3, u32 v4, u32 v5) {
    const u32 majcomp = ((v4 & 0x80) >> 7) | ((v5 & 0x80) >> 6);
    if (majcomp == 3) {
        HDREndpointRGB result;
        result.r0 = static_cast<s32>(v0 << 4);
        result.g0 = static_cast<s32>(v2 << 4);
        result.b0 = static_cast<s32>((v4 & 0x7f) << 5);
        result.r1 = static_cast<s32>(v1 << 4);
        result.g1 = static_cast<s32>(v3 << 4);
        result.b1 = static_cast<s32>((v5 & 0x7f) << 5);
        return result;
    }

    const u32 mode = ((v1 & 0x80) >> 7) | ((v2 & 0x80) >> 6) | ((v3 & 0x80) >> 5);
    s32 va = static_cast<s32>(v0 | ((v1 & 0x40) << 2));
    s32 vb0 = static_cast<s32>(v2 & 0x3f);
    s32 vb1 = static_cast<s32>(v3 & 0x3f);
    s32 vc = static_cast<s32>(v1 & 0x3f);
    s32 vd0 = static_cast<s32>(v4 & 0x7f);
    s32 vd1 = static_cast<s32>(v5 & 0x7f);

    static constexpr int dbitstab[8] = {7, 6, 7, 6, 5, 6, 5, 6};
    vd0 = SignExtend(vd0, dbitstab[mode]);
    vd1 = SignExtend(vd1, dbitstab[mode]);

    const u32 x0 = (v2 >> 6) & 1;
    const u32 x1 = (v3 >> 6) & 1;
    const u32 x2 = (v4 >> 6) & 1;
    const u32 x3 = (v5 >> 6) & 1;
    const u32 x4 = (v4 >> 5) & 1;
    const u32 x5 = (v5 >> 5) & 1;

    const u32 ohm = 1u << mode;
    if (ohm & 0xA4)
        va |= static_cast<s32>(x0 << 9);
    if (ohm & 0x08)
        va |= static_cast<s32>(x2 << 9);
    if (ohm & 0x50)
        va |= static_cast<s32>(x4 << 9);
    if (ohm & 0x50)
        va |= static_cast<s32>(x5 << 10);
    if (ohm & 0xA0)
        va |= static_cast<s32>(x1 << 10);
    if (ohm & 0xC0)
        va |= static_cast<s32>(x2 << 11);
    if (ohm & 0x04)
        vc |= static_cast<s32>(x1 << 6);
    if (ohm & 0xE8)
        vc |= static_cast<s32>(x3 << 6);
    if (ohm & 0x20)
        vc |= static_cast<s32>(x2 << 7);
    if (ohm & 0x5B)
        vb0 |= static_cast<s32>(x0 << 6);
    if (ohm & 0x5B)
        vb1 |= static_cast<s32>(x1 << 6);
    if (ohm & 0x12)
        vb0 |= static_cast<s32>(x2 << 7);
    if (ohm & 0x12)
        vb1 |= static_cast<s32>(x3 << 7);

    const s32 shamt = (static_cast<s32>(mode) >> 1) ^ 3;
    va <<= shamt;
    vb0 <<= shamt;
    vb1 <<= shamt;
    vc <<= shamt;
    vd0 <<= shamt;
    vd1 <<= shamt;

    HDREndpointRGB result;
    result.r1 = std::clamp(va, 0, 0xFFF);
    result.g1 = std::clamp(va - vb0, 0, 0xFFF);
    result.b1 = std::clamp(va - vb1, 0, 0xFFF);

    result.r0 = std::clamp(va - vc, 0, 0xFFF);
    result.g0 = std::clamp(va - vb0 - vc - vd0, 0, 0xFFF);
    result.b0 = std::clamp(va - vb1 - vc - vd1, 0, 0xFFF);

    if (majcomp == 1) {
        std::swap(result.r0, result.g0);
        std::swap(result.r1, result.g1);
    } else if (majcomp == 2) {
        std::swap(result.r0, result.b0);
        std::swap(result.r1, result.b1);
    }
    return result;
}

// Section C.2.14
static void ComputeEndpoints(Pixel& ep1, Pixel& ep2, const u32*& colorValues,
                             u32 colorEndpointMode) {
#define READ_UINT_VALUES(N)                                                                        \
    u32 v[N];                                                                                      \
    for (u32 i = 0; i < N; i++) {                                                                  \
        v[i] = *(colorValues++);                                                                   \
    }

#define READ_INT_VALUES(N)                                                                         \
    s32 v[N];                                                                                      \
    for (u32 i = 0; i < N; i++) {                                                                  \
        v[i] = static_cast<int>(*(colorValues++));                                                 \
    }

    switch (colorEndpointMode) {
    case 0: {
        READ_UINT_VALUES(2)
        ep1 = Pixel(0xFF, v[0], v[0], v[0]);
        ep2 = Pixel(0xFF, v[1], v[1], v[1]);
    } break;

    case 1: {
        READ_UINT_VALUES(2)
        u32 L0 = (v[0] >> 2) | (v[1] & 0xC0);
        u32 L1 = (std::min)(L0 + (v[1] & 0x3F), 0xFFU);
        ep1 = Pixel(0xFF, L0, L0, L0);
        ep2 = Pixel(0xFF, L1, L1, L1);
    } break;

    case 4: {
        READ_UINT_VALUES(4)
        ep1 = Pixel(v[2], v[0], v[0], v[0]);
        ep2 = Pixel(v[3], v[1], v[1], v[1]);
    } break;

    case 5: {
        READ_INT_VALUES(4)
        BitTransferSigned(v[1], v[0]);
        BitTransferSigned(v[3], v[2]);
        ep1 = Pixel(v[2], v[0], v[0], v[0]);
        ep2 = Pixel(v[2] + v[3], v[0] + v[1], v[0] + v[1], v[0] + v[1]);
        ep1.ClampByte();
        ep2.ClampByte();
    } break;

    case 6: {
        READ_UINT_VALUES(4)
        ep1 = Pixel(0xFF, v[0] * v[3] >> 8, v[1] * v[3] >> 8, v[2] * v[3] >> 8);
        ep2 = Pixel(0xFF, v[0], v[1], v[2]);
    } break;

    case 8: {
        READ_UINT_VALUES(6)
        if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) {
            ep1 = Pixel(0xFF, v[0], v[2], v[4]);
            ep2 = Pixel(0xFF, v[1], v[3], v[5]);
        } else {
            ep1 = BlueContract(0xFF, v[1], v[3], v[5]);
            ep2 = BlueContract(0xFF, v[0], v[2], v[4]);
        }
    } break;

    case 9: {
        READ_INT_VALUES(6)
        BitTransferSigned(v[1], v[0]);
        BitTransferSigned(v[3], v[2]);
        BitTransferSigned(v[5], v[4]);
        if (v[1] + v[3] + v[5] >= 0) {
            ep1 = Pixel(0xFF, v[0], v[2], v[4]);
            ep2 = Pixel(0xFF, v[0] + v[1], v[2] + v[3], v[4] + v[5]);
        } else {
            ep1 = BlueContract(0xFF, v[0] + v[1], v[2] + v[3], v[4] + v[5]);
            ep2 = BlueContract(0xFF, v[0], v[2], v[4]);
        }
        ep1.ClampByte();
        ep2.ClampByte();
    } break;

    case 10: {
        READ_UINT_VALUES(6)
        ep1 = Pixel(v[4], v[0] * v[3] >> 8, v[1] * v[3] >> 8, v[2] * v[3] >> 8);
        ep2 = Pixel(v[5], v[0], v[1], v[2]);
    } break;

    case 12: {
        READ_UINT_VALUES(8)
        if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) {
            ep1 = Pixel(v[6], v[0], v[2], v[4]);
            ep2 = Pixel(v[7], v[1], v[3], v[5]);
        } else {
            ep1 = BlueContract(v[7], v[1], v[3], v[5]);
            ep2 = BlueContract(v[6], v[0], v[2], v[4]);
        }
    } break;

    case 13: {
        READ_INT_VALUES(8)
        BitTransferSigned(v[1], v[0]);
        BitTransferSigned(v[3], v[2]);
        BitTransferSigned(v[5], v[4]);
        BitTransferSigned(v[7], v[6]);
        if (v[1] + v[3] + v[5] >= 0) {
            ep1 = Pixel(v[6], v[0], v[2], v[4]);
            ep2 = Pixel(v[7] + v[6], v[0] + v[1], v[2] + v[3], v[4] + v[5]);
        } else {
            ep1 = BlueContract(v[6] + v[7], v[0] + v[1], v[2] + v[3], v[4] + v[5]);
            ep2 = BlueContract(v[6], v[0], v[2], v[4]);
        }
        ep1.ClampByte();
        ep2.ClampByte();
    } break;

    case 2: {
        READ_UINT_VALUES(2)
        u32 y0, y1;
        if (v[1] >= v[0]) {
            y0 = v[0] << 4;
            y1 = v[1] << 4;
        } else {
            y0 = (v[1] << 4) + 8;
            y1 = (v[0] << 4) - 8;
        }
        ep1 = Pixel(0x780, y0, y0, y0);
        ep2 = Pixel(0x780, y1, y1, y1);
    } break;

    case 3: {
        READ_UINT_VALUES(2)
        u32 y0, d;
        if (v[0] & 0x80) {
            y0 = ((v[1] & 0xE0) << 4) | ((v[0] & 0x7F) << 2);
            d = (v[1] & 0x1F) << 2;
        } else {
            y0 = ((v[1] & 0xF0) << 4) | ((v[0] & 0x7F) << 1);
            d = (v[1] & 0x0F) << 1;
        }
        const u32 y1 = (std::min)(y0 + d, 0xFFFU);
        ep1 = Pixel(0x780, y0, y0, y0);
        ep2 = Pixel(0x780, y1, y1, y1);
    } break;

    case 7: {
        READ_UINT_VALUES(4)
        s32 r0, g0, b0, r1, g1, b1;
        DecodeHDREndpointMode7(v[0], v[1], v[2], v[3], r0, g0, b0, r1, g1, b1);
        ep1 = Pixel(0x780, r0, g0, b0);
        ep2 = Pixel(0x780, r1, g1, b1);
    } break;

    case 11: {
        READ_UINT_VALUES(6)
        const HDREndpointRGB rgb = DecodeHDREndpointMode11(v[0], v[1], v[2], v[3], v[4], v[5]);
        ep1 = Pixel(0x780, rgb.r0, rgb.g0, rgb.b0);
        ep2 = Pixel(0x780, rgb.r1, rgb.g1, rgb.b1);
    } break;

    case 14: {
        READ_UINT_VALUES(8)
        const HDREndpointRGB rgb = DecodeHDREndpointMode11(v[0], v[1], v[2], v[3], v[4], v[5]);
        ep1 = Pixel(v[6], rgb.r0, rgb.g0, rgb.b0);
        ep2 = Pixel(v[7], rgb.r1, rgb.g1, rgb.b1);
    } break;

    case 15: {
        READ_UINT_VALUES(8)
        const HDREndpointRGB rgb = DecodeHDREndpointMode11(v[0], v[1], v[2], v[3], v[4], v[5]);
        const u32 mode = ((v[6] >> 7) & 1) | ((v[7] >> 6) & 2);
        s32 a6 = static_cast<s32>(v[6] & 0x7F);
        s32 a7 = static_cast<s32>(v[7] & 0x7F);
        s32 alpha0, alpha1;
        if (mode == 3) {
            alpha0 = a6 << 5;
            alpha1 = a7 << 5;
        } else {
            a6 |= (a7 << (mode + 1)) & 0x780;
            a7 &= (0x3F >> mode);
            a7 ^= 0x20 >> mode;
            a7 -= 0x20 >> mode;
            a6 <<= (4 - mode);
            a7 <<= (4 - mode);
            a7 += a6;
            alpha0 = a6;
            alpha1 = std::clamp(a7, 0, 0xFFF);
        }
        ep1 = Pixel(alpha0, rgb.r0, rgb.g0, rgb.b0);
        ep2 = Pixel(alpha1, rgb.r1, rgb.g1, rgb.b1);
    } break;

    default:
        assert(false && "Unsupported color endpoint mode");
        break;
    }

#undef READ_UINT_VALUES
#undef READ_INT_VALUES
}

static void FillVoidExtentLDR(InputBitStream& strm, std::span<u32> outBuf, u32 blockWidth,
                              u32 blockHeight) {
    // Don't actually care about the void extent, just read the bits...
    for (s32 i = 0; i < 4; ++i) {
        strm.ReadBits<13>();
    }

    // Decode the RGBA components and renormalize them to the range [0, 255]
    u16 r = static_cast<u16>(strm.ReadBits<16>());
    u16 g = static_cast<u16>(strm.ReadBits<16>());
    u16 b = static_cast<u16>(strm.ReadBits<16>());
    u16 a = static_cast<u16>(strm.ReadBits<16>());

    u32 rgba = (r >> 8) | (g & 0xFF00) | (static_cast<u32>(b) & 0xFF00) << 8 |
               (static_cast<u32>(a) & 0xFF00) << 16;

    for (u32 j = 0; j < blockHeight; j++) {
        for (u32 i = 0; i < blockWidth; i++) {
            outBuf[j * blockWidth + i] = rgba;
        }
    }
}

static float HalfToFloat(u16 h) {
    const u32 sign = static_cast<u32>(h & 0x8000) << 16;
    u32 exp = (h & 0x7C00) >> 10;
    u32 mant = h & 0x3FF;
    u32 bits;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            s32 e = 127 - 15 + 1;
            while ((mant & 0x400) == 0) {
                mant <<= 1;
                --e;
            }
            mant &= 0x3FF;
            bits = sign | (static_cast<u32>(e) << 23) | (mant << 13);
        }
    } else if (exp == 0x1F) {
        bits = sign | 0x7F800000 | (mant << 13);
    } else {
        bits = sign | ((exp - 15 + 127) << 23) | (mant << 13);
    }
    float result;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

static u16 HalfToClampedByte(u16 half_bits) {
    const float value = HalfToFloat(half_bits);
    const float clamped = std::clamp(value, 0.0f, 1.0f);
    return static_cast<u16>(clamped * 255.0f + 0.5f);
}

static void FillError(std::span<u32> outBuf, u32 blockWidth, u32 blockHeight) {
    for (u32 j = 0; j < blockHeight; j++) {
        for (u32 i = 0; i < blockWidth; i++) {
            outBuf[j * blockWidth + i] = 0x00000000;
        }
    }
}

static void DecompressBlock(std::span<const u8, 16> inBuf, const u32 blockWidth,
                            const u32 blockHeight, std::span<u32, 12 * 12> outBuf) {
    InputBitStream strm(inBuf);
    TexelWeightParams weightParams = DecodeBlockInfo(strm);

    // Was there an error?
    if (weightParams.m_bError) {
        assert(false && "Invalid block mode");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    if (weightParams.m_bVoidExtentLDR) {
        FillVoidExtentLDR(strm, outBuf, blockWidth, blockHeight);
        return;
    }

    if (weightParams.m_bVoidExtentHDR) {
        assert(false && "HDR void extent blocks are unsupported!");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    if (weightParams.m_Width > blockWidth) {
        assert(false && "Texel weight grid width should be smaller than block width");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    if (weightParams.m_Height > blockHeight) {
        assert(false && "Texel weight grid height should be smaller than block height");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    if (weightParams.GetNumWeightValues() > 64) {
        assert(false && "Too many weights in the weight grid");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    // Read num partitions
    u32 nPartitions = strm.ReadBits<2>() + 1;
    assert(nPartitions <= 4);

    if (nPartitions == 4 && weightParams.m_bDualPlane) {
        assert(false && "Dual plane mode is incompatible with four partition blocks");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    // Based on the number of partitions, read the color endpoint mode for
    // each partition.

    // Determine partitions, partition index, and color endpoint modes
    u32 planeIdx{UINT32_MAX};
    u32 partitionIndex{};
    u32 colorEndpointMode[4] = {0, 0, 0, 0};

    // Define color data.
    u8 colorEndpointData[16];
    memset(colorEndpointData, 0, sizeof(colorEndpointData));
    OutputBitStream colorEndpointStream(colorEndpointData, 16 * 8, 0);

    // Read extra config data...
    u32 baseCEM = 0;
    if (nPartitions == 1) {
        colorEndpointMode[0] = strm.ReadBits<4>();
        partitionIndex = 0;
    } else {
        partitionIndex = strm.ReadBits<10>();
        baseCEM = strm.ReadBits<6>();
    }
    u32 baseMode = (baseCEM & 3);

    // Remaining bits are color endpoint data...
    u32 nWeightBits = weightParams.GetPackedBitSize();
    if (nWeightBits < 24 || nWeightBits > 96) {
        assert(false && "Invalid weight bit count");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }
    s32 remainingBits = 128 - nWeightBits - static_cast<int>(strm.GetBitsRead());

    // Consider extra bits prior to texel data...
    u32 extraCEMbits = 0;
    if (baseMode) {
        switch (nPartitions) {
        case 2:
            extraCEMbits += 2;
            break;
        case 3:
            extraCEMbits += 5;
            break;
        case 4:
            extraCEMbits += 8;
            break;
        default:
            assert(false);
            break;
        }
    }
    remainingBits -= extraCEMbits;

    // Do we have a dual plane situation?
    u32 planeSelectorBits = 0;
    if (weightParams.m_bDualPlane) {
        planeSelectorBits = 2;
    }
    remainingBits -= planeSelectorBits;

    // Read color data...
    u32 colorDataBits = remainingBits;
    while (remainingBits > 0) {
        u32 nb = (std::min)(remainingBits, 8);
        u32 b = strm.ReadBits(nb);
        colorEndpointStream.WriteBits(b, nb);
        remainingBits -= 8;
    }

    // Read the plane selection bits
    planeIdx = strm.ReadBits(planeSelectorBits);

    // Read the rest of the CEM
    if (baseMode) {
        u32 extraCEM = strm.ReadBits(extraCEMbits);
        u32 CEM = (extraCEM << 6) | baseCEM;
        CEM >>= 2;

        bool C[4] = {0};
        for (u32 i = 0; i < nPartitions; i++) {
            C[i] = CEM & 1;
            CEM >>= 1;
        }

        u8 M[4] = {0};
        for (u32 i = 0; i < nPartitions; i++) {
            M[i] = CEM & 3;
            CEM >>= 2;
            assert(M[i] <= 3);
        }

        for (u32 i = 0; i < nPartitions; i++) {
            colorEndpointMode[i] = baseMode;
            if (!(C[i]))
                colorEndpointMode[i] -= 1;
            colorEndpointMode[i] <<= 2;
            colorEndpointMode[i] |= M[i];
        }
    } else if (nPartitions > 1) {
        u32 CEM = baseCEM >> 2;
        for (u32 i = 0; i < nPartitions; i++) {
            colorEndpointMode[i] = CEM;
        }
    }

    // Make sure everything up till here is sane.
    for (u32 i = 0; i < nPartitions; i++) {
        assert(colorEndpointMode[i] < 16);
    }
    assert(strm.GetBitsRead() + weightParams.GetPackedBitSize() == 128);

    // Decode both color data and texel weight data
    u32 colorValues[32]; // Four values, two endpoints, four maximum partitions
    DecodeColorValues(colorValues, colorEndpointData, colorEndpointMode, nPartitions,
                      colorDataBits);

    Pixel endpoints[4][2];
    const u32* colorValuesPtr = colorValues;
    for (u32 i = 0; i < nPartitions; i++) {
        ComputeEndpoints(endpoints[i][0], endpoints[i][1], colorValuesPtr, colorEndpointMode[i]);
    }

    // Read the texel weight data..
    std::array<u8, 16> texelWeightData;
    std::ranges::copy(inBuf, texelWeightData.begin());

    // Reverse everything
    for (u32 i = 0; i < 8; i++) {
// Taken from http://graphics.stanford.edu/~seander/bithacks.html#ReverseByteWith64Bits
#define REVERSE_BYTE(b) (((b)*0x80200802ULL) & 0x0884422110ULL) * 0x0101010101ULL >> 32
        u8 a = static_cast<u8>(REVERSE_BYTE(texelWeightData[i]));
        u8 b = static_cast<u8>(REVERSE_BYTE(texelWeightData[15 - i]));
#undef REVERSE_BYTE

        texelWeightData[i] = b;
        texelWeightData[15 - i] = a;
    }

    // Make sure that higher non-texel bits are set to zero
    const u32 clearByteStart = (weightParams.GetPackedBitSize() >> 3) + 1;
    if (clearByteStart > 0 && clearByteStart <= texelWeightData.size()) {
        texelWeightData[clearByteStart - 1] &=
            static_cast<u8>((1 << (weightParams.GetPackedBitSize() % 8)) - 1);
        std::memset(texelWeightData.data() + clearByteStart, 0,
                    (std::min)(16U - clearByteStart, 16U));
    }

    IntegerEncodedVector texelWeightValues;

    InputBitStream weightStream(texelWeightData);

    DecodeIntegerSequence(texelWeightValues, weightStream, weightParams.m_MaxWeight,
                          weightParams.GetNumWeightValues());

    // Blocks can be at most 12x12, so we can have as many as 144 weights
    u32 weights[2][144];
    UnquantizeTexelWeights(weights, texelWeightValues, weightParams, blockWidth, blockHeight);

    // Now that we have endpoints and weights, we can interpolate and generate
    // the proper decoding...
    // The endpoints don't change per texel: expand them once per partition and channel.
    struct ChannelEndpoints {
        u32 c0;
        u32 c1;
        bool is_hdr;
    };
    ChannelEndpoints channel_endpoints[4][4];
    for (u32 part = 0; part < nPartitions; part++) {
        for (u32 c = 0; c < 4; c++) {
            const u32 C0 = endpoints[part][0].Component(c);
            const u32 C1 = endpoints[part][1].Component(c);
            const bool is_hdr = IsHDRColorEndpointMode(colorEndpointMode[part]) &&
                                !(colorEndpointMode[part] == 14 && c == 0);
            channel_endpoints[part][c] =
                is_hdr ? ChannelEndpoints{C0 << 4, C1 << 4, true}
                       : ChannelEndpoints{ReplicateByteTo16(C0), ReplicateByteTo16(C1), false};
        }
    }
    // Pixel::Pack puts the components A, R, G, B at these bits.
    static constexpr u32 component_shift[4] = {24, 0, 8, 16};
    const bool small_block = (blockHeight * blockWidth) < 32;
    for (u32 j = 0; j < blockHeight; j++)
        for (u32 i = 0; i < blockWidth; i++) {
            const u32 partition = nPartitions == 1
                                      ? 0
                                      : Select2DPartition(partitionIndex, i, j, nPartitions,
                                                          small_block);
            assert(partition < nPartitions);

            u32 packed = 0;
            for (u32 c = 0; c < 4; c++) {
                const ChannelEndpoints& ep = channel_endpoints[partition][c];
                u32 plane = 0;
                if (weightParams.m_bDualPlane && (((planeIdx + 1) & 3) == c)) {
                    plane = 1;
                }
                const u32 weight = weights[plane][j * blockWidth + i];
                const u32 C = (ep.c0 * (64 - weight) + ep.c1 * weight + 32) / 64;

                u32 value;
                if (ep.is_hdr) {
                    const u32 E = (C & 0xF800) >> 11;
                    const u32 M = C & 0x7FF;
                    u32 Mt;
                    if (M < 512) {
                        Mt = 3 * M;
                    } else if (M >= 1536) {
                        Mt = 5 * M - 2048;
                    } else {
                        Mt = 4 * M - 512;
                    }
                    const u32 Cf = (E << 10) + (Mt >> 3);
                    const u16 half_bits = (Cf >= 0x7C00) ? u16{0x7BFF} : static_cast<u16>(Cf);
                    value = HalfToClampedByte(half_bits);
                } else {
                    // Exactly floor(255 * (C / 65536.0) + 0.5): C * 255 fits a double without
                    // rounding, so this integer form gives the same byte (65535 gives 255 too).
                    value = (C * 255 + 32768) >> 16;
                }
                packed |= (value & 0xFF) << component_shift[c];
            }

            outBuf[j * blockWidth + i] = packed;
        }
}

#if defined(ARCHITECTURE_x86_64)
#if defined(__clang__)
#define ASTC_V2_AVX2 1
#define ASTC_V2_INLINE [[gnu::always_inline]] inline
#else
#define ASTC_V2_INLINE inline
#endif
#ifdef ASTC_V2_AVX2
// AVX2 code only runs where the processor and the system support it.
static bool HasAvx2() {
    return Common::g_cpu_caps.avx2;
}

// Also bit gather and scatter in hardware. AMD processors before Zen 4 are left out, because the
// oldest of them do it in slow microcode.
static bool HasFastBits() {
    const auto& caps = Common::g_cpu_caps;
    return caps.avx2 && caps.bmi2 &&
           (caps.manufacturer == Common::CPUCaps::Manufacturer::Intel || caps.avx512f);
}
#endif

// Fast path for LDR blocks. It returns false for every block it does not cover (void extents,
// HDR endpoints, reserved or malformed encodings), which then takes DecompressBlock. Both give
// the same bytes: whole trit and quint groups are read as there, including unused bits.
namespace FastLDR {

struct Mode {
    u8 width;
    u8 height;
    u8 weight_bits; // Total for both planes. Zero: not covered here.
    u8 count;       // Weights in both planes
    u8 max_weight;
    bool dual;
};

static std::array<Mode, 2048> MakeModes() {
    std::array<Mode, 2048> modes{};
    for (u32 i = 0; i < modes.size(); ++i) {
        const std::array<u8, 16> block{static_cast<u8>(i), static_cast<u8>(i >> 8)};
        InputBitStream strm(block);
        const TexelWeightParams params = DecodeBlockInfo(strm);
        if (params.m_bError || params.m_bVoidExtentLDR || params.m_bVoidExtentHDR ||
            params.GetNumWeightValues() > 64) {
            continue;
        }
        const u32 bits = params.GetPackedBitSize();
        if (bits < 24 || bits > 96) {
            continue;
        }
        modes[i] = {static_cast<u8>(params.m_Width), static_cast<u8>(params.m_Height),
                    static_cast<u8>(bits), static_cast<u8>(params.GetNumWeightValues()),
                    static_cast<u8>(params.m_MaxWeight), params.m_bDualPlane};
    }
    return modes;
}
static const std::array<Mode, 2048> MODES = MakeModes();

// Five trits (two bits each) for every 8-bit group, ASTC C.2.12.
static constexpr std::array<u16, 256> TRITS = [] {
    std::array<u16, 256> table{};
    for (u32 T = 0; T < 256; ++T) {
        u32 t[5]{};
        u32 C = 0;
        if (((T >> 2) & 7) == 7) {
            C = ((T >> 5) << 2) | (T & 3);
            t[4] = t[3] = 2;
        } else {
            C = T & 0x1F;
            if (((T >> 5) & 3) == 3) {
                t[4] = 2;
                t[3] = T >> 7;
            } else {
                t[4] = T >> 7;
                t[3] = (T >> 5) & 3;
            }
        }
        const u32 c0 = C & 1, c1 = (C >> 1) & 1, c2 = (C >> 2) & 1, c3 = (C >> 3) & 1;
        if ((C & 3) == 3) {
            t[2] = 2;
            t[1] = (C >> 4) & 1;
            t[0] = (c3 << 1) | (c2 & ~c3);
        } else if (((C >> 2) & 3) == 3) {
            t[2] = 2;
            t[1] = 2;
            t[0] = C & 3;
        } else {
            t[2] = (C >> 4) & 1;
            t[1] = (C >> 2) & 3;
            t[0] = (c1 << 1) | (c0 & ~c1);
        }
        table[T] = static_cast<u16>(t[0] | (t[1] << 2) | (t[2] << 4) | (t[3] << 6) | (t[4] << 8));
    }
    return table;
}();

// Three quints (three bits each) for every 7-bit group.
static constexpr std::array<u16, 128> QUINTS = [] {
    std::array<u16, 128> table{};
    for (u32 Q = 0; Q < 128; ++Q) {
        u32 q[3]{};
        const u32 q0 = Q & 1, q3 = (Q >> 3) & 1, q4 = (Q >> 4) & 1;
        if (((Q >> 1) & 3) == 3 && ((Q >> 5) & 3) == 0) {
            q[0] = q[1] = 4;
            q[2] = (q0 << 2) | ((q4 & ~q0) << 1) | (q3 & ~q0);
        } else {
            u32 C = 0;
            if (((Q >> 1) & 3) == 3) {
                q[2] = 4;
                C = (((Q >> 3) & 3) << 3) | ((~(Q >> 5) & 3) << 1) | q0;
            } else {
                q[2] = (Q >> 5) & 3;
                C = Q & 0x1F;
            }
            if ((C & 7) == 5) {
                q[1] = 4;
                q[0] = (C >> 3) & 3;
            } else {
                q[1] = (C >> 3) & 3;
                q[0] = C & 7;
            }
        }
        table[Q] = static_cast<u16>(q[0] | (q[1] << 3) | (q[2] << 6));
    }
    return table;
}();

static constexpr u32 EncodingId(IntegerEncoding encoding, u32 bits) {
    return static_cast<u32>(encoding) * 9 + bits;
}

// Encoding of the endpoint values, by value count and available bits. Zero: none fits.
static constexpr u32 MaxColorValues = 18;
static constexpr auto COLOR_ENCODINGS = [] {
    std::array<std::array<u8, 112>, MaxColorValues + 1> table{};
    for (u32 range = 1; range < 256; ++range) {
        const IntegerEncodedValue val = ASTC_ENCODINGS_VALUES[range];
        if (range > 1 && val.MatchesEncoding(ASTC_ENCODINGS_VALUES[range - 1])) {
            continue;
        }
        for (u32 n = 1; n <= MaxColorValues; ++n) {
            for (u32 bits = val.GetBitLength(n); bits < 112; ++bits) {
                table[n][bits] = static_cast<u8>(EncodingId(val.encoding, val.num_bits));
            }
        }
    }
    return table;
}();

// Unquantized endpoint for each encoding, indexed by (trit or quint << bits) | bits, C.2.13.
static constexpr auto COLOR_VALUES = [] {
    std::array<std::array<u8, 256>, 27> table{};
    constexpr u32 trit_c[7]{0, 204, 93, 44, 22, 11, 5};
    constexpr u32 quint_c[6]{0, 113, 54, 26, 13, 6};
    for (u32 bits = 1; bits <= 8; ++bits) {
        for (u32 m = 0; m < (1U << bits); ++m) {
            table[EncodingId(IntegerEncoding::JustBits, bits)][m] =
                static_cast<u8>(Replicate(m, bits, 8));
            const u32 A = (m & 1) ? 0x1FF : 0;
            const u32 x = m >> 1;
            if (bits <= 6) {
                constexpr auto b = [](u32 n, u32 v) -> u32 {
                    switch (n) {
                    case 2: return (v << 8) | (v << 4) | (v << 2) | (v << 1);
                    case 3: return (v << 7) | (v << 2) | v;
                    case 4: return (v << 6) | v;
                    case 5: return (v << 5) | (v >> 2);
                    case 6: return (v << 4) | (v >> 4);
                    default: return 0;
                    }
                };
                for (u32 d = 0; d < 3; ++d) {
                    const u32 T = (d * trit_c[bits] + b(bits, x)) ^ A;
                    table[EncodingId(IntegerEncoding::Trit, bits)][(d << bits) | m] =
                        static_cast<u8>((A & 0x80) | (T >> 2));
                }
            }
            if (bits <= 5) {
                constexpr auto b = [](u32 n, u32 v) -> u32 {
                    switch (n) {
                    case 2: return (v << 8) | (v << 3) | (v << 2);
                    case 3: return (v << 7) | (v << 1) | (v >> 1);
                    case 4: return (v << 6) | (v >> 1);
                    case 5: return (v << 5) | (v >> 3);
                    default: return 0;
                    }
                };
                for (u32 d = 0; d < 5; ++d) {
                    const u32 T = (d * quint_c[bits] + b(bits, x)) ^ A;
                    table[EncodingId(IntegerEncoding::Quint, bits)][(d << bits) | m] =
                        static_cast<u8>((A & 0x80) | (T >> 2));
                }
            }
        }
    }
    return table;
}();

// Weights 0-64 by maximum weight, same index.
static constexpr auto WEIGHT_VALUES = [] {
    std::array<std::array<u8, 32>, 32> table{};
    for (const u32 max : {1, 2, 3, 4, 5, 7, 9, 11, 15, 19, 23, 31}) {
        IntegerEncodedValue val = ASTC_ENCODINGS_VALUES[max];
        for (u32 i = 0; i <= max; ++i) {
            val.bit_value = i & ((1U << val.num_bits) - 1);
            const u32 d = i >> val.num_bits;
            if (val.encoding == IntegerEncoding::Trit) {
                val.trit_value = d;
            } else {
                val.quint_value = d;
            }
            table[max][i] = static_cast<u8>(UnquantizeTexelWeight(val));
        }
    }
    return table;
}();

// Weight grid position for each texel of an axis, C.2.18: whole part and sixteenths.
struct Axis {
    alignas(16) std::array<u8, 16> index;
    alignas(16) std::array<u8, 16> fraction;
};
static constexpr auto AXES = [] {
    std::array<std::array<Axis, 13>, 13> table{};
    for (const u32 size : {4, 5, 6, 8, 10, 12}) {
        const u32 D = (1024 + size / 2) / (size - 1);
        for (u32 grid = 2; grid <= size; ++grid) {
            for (u32 i = 0; i < size; ++i) {
                const u32 g = (D * i * (grid - 1) + 32) >> 6;
                table[size][grid].index[i] = static_cast<u8>(g >> 4);
                table[size][grid].fraction[i] = static_cast<u8>(g & 0xF);
            }
        }
    }
    return table;
}();
// A grid as large as the block holds each texel's own weight.
static_assert([] {
    for (const u32 size : {4, 5, 6, 8, 10, 12}) {
        for (u32 i = 0; i < size; ++i) {
            if (AXES[size][size].index[i] != i || AXES[size][size].fraction[i] != 0) {
                return false;
            }
        }
    }
    return true;
}());

struct Bits128 {
    u64 lo;
    u64 hi;

    // 1 to 63 bits
    u64 Take(u32 n) {
        const u64 value = lo & ((u64{1} << n) - 1);
        lo = (lo >> n) | (hi << (64 - n));
        hi >>= n;
        return value;
    }
    void Skip(u32 n) {
        lo = (lo >> n) | (hi << (64 - n));
        hi >>= n;
    }
    void Keep(u32 n) {
        if (n < 64) {
            lo &= (u64{1} << n) - 1;
            hi = 0;
        } else if (n < 128) {
            hi &= (u64{1} << (n - 64)) - 1;
        }
    }
};

// Reads whole groups, so out needs room for four values past count.
static void DecodeValues(Bits128 bits, IntegerEncoding encoding, u32 num_bits, u32 count,
                         const u8* values, u8* out) {
    const u32 mask = (1U << num_bits) - 1;
    switch (encoding) {
    case IntegerEncoding::JustBits:
        for (u32 i = 0; i < count; ++i) {
            out[i] = values[bits.Take(num_bits)];
        }
        break;
    case IntegerEncoding::Trit:
        for (u32 i = 0; i < count; i += 5) {
            const u64 v = bits.Take(num_bits * 5 + 8);
            const u32 n = num_bits;
            const u32 T = static_cast<u32>(((v >> n) & 3) | (((v >> (2 * n + 2)) & 3) << 2) |
                                           (((v >> (3 * n + 4)) & 1) << 4) |
                                           (((v >> (4 * n + 5)) & 3) << 5) |
                                           (((v >> (5 * n + 7)) & 1) << 7));
            const u32 t = TRITS[T];
            out[i] = values[((t & 3) << n) | (v & mask)];
            out[i + 1] = values[(((t >> 2) & 3) << n) | ((v >> (n + 2)) & mask)];
            out[i + 2] = values[(((t >> 4) & 3) << n) | ((v >> (2 * n + 4)) & mask)];
            out[i + 3] = values[(((t >> 6) & 3) << n) | ((v >> (3 * n + 5)) & mask)];
            out[i + 4] = values[((t >> 8) << n) | ((v >> (4 * n + 7)) & mask)];
        }
        break;
    case IntegerEncoding::Quint:
        for (u32 i = 0; i < count; i += 3) {
            const u64 v = bits.Take(num_bits * 3 + 7);
            const u32 n = num_bits;
            const u32 Q = static_cast<u32>(((v >> n) & 7) | (((v >> (2 * n + 3)) & 3) << 3) |
                                           (((v >> (3 * n + 5)) & 3) << 5));
            const u32 q = QUINTS[Q];
            out[i] = values[((q & 7) << n) | (v & mask)];
            out[i + 1] = values[(((q >> 3) & 7) << n) | ((v >> (n + 3)) & mask)];
            out[i + 2] = values[((q >> 6) << n) | ((v >> (2 * n + 5)) & mask)];
        }
        break;
    }
}

ASTC_V2_INLINE static __m128i ReverseBits(__m128i v) {
    const __m128i nibble = _mm_set1_epi8(0xF);
    const __m128i low = _mm_setr_epi8(0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15);
    const __m128i high = _mm_slli_epi16(low, 4);
    v = _mm_shuffle_epi8(v, _mm_setr_epi8(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0));
    return _mm_or_si128(_mm_shuffle_epi8(high, _mm_and_si128(v, nibble)),
                        _mm_shuffle_epi8(low, _mm_and_si128(_mm_srli_epi16(v, 4), nibble)));
}

// Bilinear weight infill, C.2.18. Rows are written 16 bytes at a time.
ASTC_V2_INLINE static void Infill(const u8* grid, u32 grid_width, u32 grid_height, u32 bw, u32 bh, u8* out) {
    const Axis& xs = AXES[bw][grid_width];
    const Axis& ys = AXES[bh][grid_height];
    const __m128i left = _mm_load_si128(reinterpret_cast<const __m128i*>(xs.index.data()));
    const __m128i right = _mm_add_epi8(left, _mm_set1_epi8(1));
    const __m128i fs = _mm_load_si128(reinterpret_cast<const __m128i*>(xs.fraction.data()));
    const __m128i round = _mm_set1_epi16(8);
    for (u32 t = 0; t < bh; ++t) {
        const u8* row = grid + ys.index[t] * grid_width;
        const __m128i g0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row));
        const __m128i g1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + grid_width));
        const __m128i ft = _mm_set1_epi8(static_cast<char>(ys.fraction[t]));
        // w11 = (fs * ft + 8) >> 4 is at most 14; the four weights add up to 16.
        const __m128i zero = _mm_setzero_si128();
        const auto product = [&](__m128i f) {
            return _mm_srli_epi16(_mm_add_epi16(_mm_maddubs_epi16(f, _mm_unpacklo_epi8(ft, zero)), round), 4);
        };
        const __m128i w11 = _mm_packus_epi16(product(_mm_unpacklo_epi8(fs, zero)),
                                             product(_mm_unpackhi_epi8(fs, zero)));
        const __m128i w10 = _mm_sub_epi8(ft, w11);
        const __m128i w01 = _mm_sub_epi8(fs, w11);
        const __m128i w00 = _mm_sub_epi8(_mm_sub_epi8(_mm_set1_epi8(16), fs), w10);
        const __m128i p00 = _mm_shuffle_epi8(g0, left), p01 = _mm_shuffle_epi8(g0, right);
        const __m128i p10 = _mm_shuffle_epi8(g1, left), p11 = _mm_shuffle_epi8(g1, right);
        const __m128i lo = _mm_add_epi16(
            _mm_maddubs_epi16(_mm_unpacklo_epi8(p00, p01), _mm_unpacklo_epi8(w00, w01)),
            _mm_maddubs_epi16(_mm_unpacklo_epi8(p10, p11), _mm_unpacklo_epi8(w10, w11)));
        const __m128i hi = _mm_add_epi16(
            _mm_maddubs_epi16(_mm_unpackhi_epi8(p00, p01), _mm_unpackhi_epi8(w00, w01)),
            _mm_maddubs_epi16(_mm_unpackhi_epi8(p10, p11), _mm_unpackhi_epi8(w10, w11)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + t * bw),
                         _mm_packus_epi16(_mm_srli_epi16(_mm_add_epi16(lo, round), 4),
                                          _mm_srli_epi16(_mm_add_epi16(hi, round), 4)));
    }
}

// SelectPartition for a whole block. Only the low six bits of each sum matter.
ASTC_V2_INLINE static void Partitions(u32 seed, u32 count, u32 bw, u32 bh, u8* out) {
    const u32 scale = bw * bh < 32 ? 2 : 1;
    const u32 rnum = hash52(seed + (count - 1) * 1024);
    const auto square = [rnum](u32 shift) {
        const u32 v = (rnum >> shift) & 0xF;
        return v * v;
    };
    u32 sh1 = (seed & 2) ? 4 : 5;
    u32 sh2 = count == 3 ? 6 : 5;
    if (!(seed & 1)) {
        std::swap(sh1, sh2);
    }
    const __m128i x0 = _mm_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7);
    const __m128i x1 = _mm_setr_epi16(8, 9, 10, 11, 12, 13, 14, 15);
    const __m128i low = _mm_set1_epi16(0xFF);
    const __m128i six = _mm_set1_epi8(0x3F);
    __m128i sums[4];
    __m128i steps[4];
    for (u32 i = 0; i < 4; ++i) {
        const __m128i dx = _mm_set1_epi16(static_cast<s16>((square(i * 8) >> sh1) * scale));
        const u32 dy = (square(i * 8 + 4) >> sh2) * scale;
        const __m128i x = _mm_packus_epi16(_mm_and_si128(_mm_mullo_epi16(x0, dx), low),
                                           _mm_and_si128(_mm_mullo_epi16(x1, dx), low));
        // Offsets are rnum >> 14, 10, 6 and 2.
        sums[i] = _mm_add_epi8(x, _mm_set1_epi8(static_cast<char>(rnum >> (14 - 4 * i))));
        steps[i] = _mm_set1_epi8(static_cast<char>(dy));
    }
    const __m128i use2 = _mm_set1_epi8(count >= 3 ? 0x3F : 0);
    const __m128i use3 = _mm_set1_epi8(count >= 4 ? 0x3F : 0);
    for (u32 y = 0; y < bh; ++y) {
        const __m128i a = _mm_and_si128(sums[0], six);
        const __m128i b = _mm_and_si128(sums[1], six);
        const __m128i c = _mm_and_si128(sums[2], use2);
        const __m128i d = _mm_and_si128(sums[3], use3);
        const __m128i cd = _mm_max_epu8(c, d);
        const __m128i bcd = _mm_max_epu8(b, cd);
        const __m128i not0 = _mm_cmpgt_epi8(bcd, a);
        const __m128i not1 = _mm_cmpgt_epi8(cd, b);
        const __m128i not2 = _mm_cmpgt_epi8(d, c);
        // 0, 1, 2 or 3: each mask that holds after the previous ones adds one.
        const __m128i m1 = _mm_and_si128(not0, not1);
        const __m128i m2 = _mm_and_si128(m1, not2);
        const __m128i index = _mm_sub_epi8(_mm_setzero_si128(), _mm_add_epi8(not0, _mm_add_epi8(m1, m2)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + y * bw), index);
        for (u32 i = 0; i < 4; ++i) {
            sums[i] = _mm_add_epi8(sums[i], steps[i]);
        }
    }
}

struct Header {
    const Mode* mode;
    u32 low;
    u32 parts;
    u32 start;      // First bit of the endpoint values
    u32 color_bits; // Their size
    u32 count;      // Their number
    u32 endpoint_modes[4];
};

// Returns false for blocks not covered here.
ASTC_V2_INLINE static bool Parse(const Bits128& block, u32 bw, u32 bh, Header& header) {
    const u32 low = static_cast<u32>(block.lo);
    const Mode& mode = MODES[low & 0x7FF];
    if (mode.weight_bits == 0 || mode.width > bw || mode.height > bh) {
        return false;
    }
    const u32 parts = ((low >> 11) & 3) + 1;
    if (parts == 4 && mode.dual) {
        return false;
    }

    // Endpoint modes. Bits between the endpoint values and the weights hold the plane
    // selector, then the rest of the endpoint modes.
    constexpr u32 HdrModes = (1U << 2) | (1U << 3) | (1U << 7) | (1U << 11) | (1U << 14) | (1U << 15);
    auto& endpoint_modes = header.endpoint_modes;
    u32 start = 17;
    u32 count = 0;
    s32 color_bits = 128 - mode.weight_bits - (mode.dual ? 2 : 0);
    if (parts == 1) {
        const u32 cem = (low >> 13) & 0xF;
        endpoint_modes[0] = cem;
        if ((HdrModes >> cem) & 1) {
            return false;
        }
        count = ((cem >> 2) + 1) * 2;
    } else {
        start = 29;
        const u32 base_cem = (low >> 23) & 0x3F;
        const u32 base = base_cem & 3;
        u32 cem = base_cem >> 2;
        if (base != 0) {
            const u32 extra_bits = parts * 3 - 4;
            const u32 offset = 128 - mode.weight_bits - extra_bits;
            color_bits -= extra_bits;
            Bits128 tail = block;
            if (offset >= 64) {
                tail = {block.hi, 0};
            }
            if (offset & 63) {
                tail.Skip(offset & 63);
            }
            cem |= static_cast<u32>(tail.lo & ((1U << extra_bits) - 1)) << 4;
        }
        for (u32 i = 0; i < parts; ++i) {
            const u32 m = base == 0 ? cem
                                    : ((base - 1 + ((cem >> i) & 1)) << 2) |
                                          ((cem >> (parts + 2 * i)) & 3);
            endpoint_modes[i] = m;
            if ((HdrModes >> m) & 1) {
                return false;
            }
            count += ((m >> 2) + 1) * 2;
        }
    }
    color_bits -= start;
    if (count > MaxColorValues || color_bits < static_cast<s32>((13 * count + 4) / 5)) {
        return false;
    }
    header.mode = &mode;
    header.low = low;
    header.parts = parts;
    header.start = start;
    header.color_bits = static_cast<u32>(color_bits);
    header.count = count;
    return true;
}

static bool Decode(std::span<const u8, 16> in, u32 bw, u32 bh, std::span<u32, 12 * 12> out) {
    Bits128 block;
    std::memcpy(&block, in.data(), sizeof(block));
    Header header;
    if (!Parse(block, bw, bh, header)) {
        return false;
    }
    const auto& [mode_ptr, low, parts, start, color_bits, count, endpoint_modes] = header;
    const Mode& mode = *mode_ptr;

    std::array<u8, MaxColorValues + 4> colors;
    {
        Bits128 bits = block;
        bits.Skip(start);
        bits.Keep(color_bits);
        const u32 id = COLOR_ENCODINGS[count][color_bits];
        DecodeValues(bits, static_cast<IntegerEncoding>(id / 9), id % 9, count,
                     COLOR_VALUES[id].data(), colors.data());
    }
    // R0 R1 G0 G1 B0 B1 A0 A1
    alignas(16) u8 endpoints[4][8];
    std::array<u32, 8> wide;
    const u8* next = colors.data();
    for (u32 i = 0; i < parts; ++i) {
        const u32 n = ((endpoint_modes[i] >> 2) + 1) * 2;
        for (u32 j = 0; j < n; ++j) {
            wide[j] = next[j];
        }
        next += n;
        const u32* values = wide.data();
        Pixel e0, e1;
        ComputeEndpoints(e0, e1, values, endpoint_modes[i]);
        for (u32 c = 0; c < 4; ++c) {
            // Pixel keeps A, R, G, B.
            endpoints[i][c * 2] = static_cast<u8>(e0.Component((c + 1) & 3));
            endpoints[i][c * 2 + 1] = static_cast<u8>(e1.Component((c + 1) & 3));
        }
    }

    // Weights are stored from the top bit down. Both stores below may run past a row or grid.
    // Zero the unused lanes when the last group has fewer than four texels.
    alignas(16) u8 weights[2][144 + 16]{};
    {
        Bits128 bits;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&bits),
                         ReverseBits(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in.data()))));
        bits.Keep(mode.weight_bits);
        const IntegerEncodedValue encoding = ASTC_ENCODINGS_VALUES[mode.max_weight];
        const bool full = mode.width == bw && mode.height == bh;
        // Infill reads up to one row and 16 bytes past the last row, with zero weight.
        alignas(16) u8 grid[2][64 + 32]{};
        u8* const first = full && !mode.dual ? weights[0] : grid[0];
        DecodeValues(bits, encoding.encoding, encoding.num_bits, mode.count,
                     WEIGHT_VALUES[mode.max_weight].data(), first);
        if (mode.dual) {
            const __m128i even = _mm_set1_epi16(0xFF);
            for (u32 i = 0; i < mode.count; i += 32) {
                const __m128i a = _mm_load_si128(reinterpret_cast<const __m128i*>(grid[0] + i));
                const __m128i b = _mm_load_si128(reinterpret_cast<const __m128i*>(grid[0] + i + 16));
                _mm_store_si128(reinterpret_cast<__m128i*>(grid[0] + i / 2),
                                _mm_packus_epi16(_mm_and_si128(a, even), _mm_and_si128(b, even)));
                _mm_store_si128(reinterpret_cast<__m128i*>(grid[1] + i / 2),
                                _mm_packus_epi16(_mm_srli_epi16(a, 8), _mm_srli_epi16(b, 8)));
            }
        }
        for (u32 plane = 0; plane < (mode.dual ? 2U : 1U); ++plane) {
            if (!full) {
                Infill(grid[plane], mode.width, mode.height, bw, bh, weights[plane]);
            } else if (mode.dual) {
                std::memcpy(weights[plane], grid[plane], 32);
            }
        }
    }

    u8 partition[144 + 16];
    if (parts > 1) {
        Partitions((low >> 13) & 0x3FF, parts, bw, bh, partition);
    }
    __m128i second_plane = _mm_setzero_si128();
    if (mode.dual) {
        const u32 offset = start + color_bits;
        const u32 channel = ((in[offset / 8] | (u32{in[offset / 8 + 1]} << 8)) >> (offset % 8)) & 3;
        second_plane = _mm_set1_epi64x(static_cast<s64>(u64{0xFFFF} << (channel * 16)));
    }

    // With 8-bit endpoints and S = e0 * (64 - w) + e1 * w, DecompressBlock's 16-bit
    // interpolation and rounding equal (S + 32 - (S >> 13)) >> 6 for every S up to 255 * 64.
    const u32 texels = bw * bh;
    const __m128i sixty_four = _mm_set1_epi8(64);
    const auto interpolate = [](__m128i ends, __m128i w) {
        const __m128i s = _mm_maddubs_epi16(ends, w);
        return _mm_srli_epi16(
            _mm_add_epi16(_mm_sub_epi16(s, _mm_srli_epi16(s, 13)), _mm_set1_epi16(32)), 6);
    };
    const __m128i pair0 = _mm_setr_epi8(0, 1, 0, 1, 0, 1, 0, 1, 2, 3, 2, 3, 2, 3, 2, 3);
    const __m128i pair1 = _mm_add_epi8(pair0, _mm_set1_epi8(4));
    __m128i ends0 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(endpoints[0]));
    ends0 = _mm_unpacklo_epi64(ends0, ends0);
    __m128i ends1 = ends0;
    const auto weight_pairs = [&](const u8* w) {
        s32 four;
        std::memcpy(&four, w, sizeof(four));
        const __m128i v = _mm_cvtsi32_si128(four);
        return _mm_unpacklo_epi8(_mm_sub_epi8(sixty_four, v), v);
    };
    for (u32 i = 0; i < texels; i += 4) {
        const __m128i w = weight_pairs(weights[0] + i);
        __m128i w0 = _mm_shuffle_epi8(w, pair0);
        __m128i w1 = _mm_shuffle_epi8(w, pair1);
        if (mode.dual) {
            const __m128i v = weight_pairs(weights[1] + i);
            w0 = _mm_blendv_epi8(w0, _mm_shuffle_epi8(v, pair0), second_plane);
            w1 = _mm_blendv_epi8(w1, _mm_shuffle_epi8(v, pair1), second_plane);
        }
        if (parts > 1) {
            const auto load = [&](u32 a, u32 b) {
                return _mm_unpacklo_epi64(
                    _mm_loadl_epi64(reinterpret_cast<const __m128i*>(endpoints[partition[a]])),
                    _mm_loadl_epi64(reinterpret_cast<const __m128i*>(endpoints[partition[b]])));
            };
            // The last group of a 5-wide block may run past it: rows leave valid indices there.
            ends0 = load(i, i + 1);
            ends1 = load(i + 2, i + 3);
        }
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out.data() + i), _mm_packus_epi16(interpolate(ends0, w0), interpolate(ends1, w1)));
    }
    return true;
}

#ifdef ASTC_V2_AVX2
#pragma clang attribute push(__attribute__((target("avx2,bmi,bmi2"))), apply_to = function)
// The same blocks as Decode with the same bytes, using tables where Decode branches on the
// encoding and the endpoint mode.
namespace Wide {

// One group of packed values: five with a shared trit byte, three with shared quint bits, or up to
// eight plain ones. Each value becomes a byte, (trit or quint << bits) | bits.
struct Layout {
    u64 low_mask;    // Plain bits of the whole group
    u64 digit_mask;  // Trit or quint bits of the whole group
    u64 spread;      // Where the plain bits go
    u8 bits;         // Plain bits of one value
    u8 values;       // Values in a group
    u8 size;         // Bits in a group
    bool quints;
};
static constexpr auto LAYOUTS = [] {
    std::array<Layout, 27> table{};
    const auto ones = [](u32 n) { return n == 0 ? u64{0} : ~u64{0} >> (64 - n); };
    for (u32 bits = 0; bits <= 8; ++bits) {
        for (const auto encoding : {IntegerEncoding::JustBits, IntegerEncoding::Trit, IntegerEncoding::Quint}) {
            // Shared bits after each value, C.2.12
            constexpr u32 none[8]{};
            constexpr u32 trit[8]{2, 2, 1, 2, 1};
            constexpr u32 quint[8]{3, 2, 2};
            const bool trits = encoding == IntegerEncoding::Trit;
            const bool quints = encoding == IntegerEncoding::Quint;
            const u32* const shared = trits ? trit : quints ? quint : none;
            Layout& layout = table[EncodingId(encoding, bits)];
            layout.values = trits ? 5 : quints ? 3 : bits == 8 ? 4 : 8;
            layout.bits = static_cast<u8>(bits);
            layout.quints = quints;
            u32 at = 0;
            for (u32 i = 0; i < layout.values; ++i) {
                layout.low_mask |= ones(bits) << at;
                at += bits;
                layout.digit_mask |= ones(shared[i]) << at;
                at += shared[i];
                layout.spread |= ones(bits) << (8 * i);
            }
            layout.size = static_cast<u8>(at);
        }
    }
    return table;
}();

// Trits, then quints, of a group with one digit in each byte.
static constexpr auto DIGITS = [] {
    std::array<std::array<u64, 256>, 2> table{};
    for (u32 i = 0; i < 256; ++i) {
        for (u32 j = 0; j < 5; ++j) {
            table[0][i] |= u64{(TRITS[i] >> (2 * j)) & 3U} << (8 * j);
        }
        for (u32 j = 0; j < 3; ++j) {
            table[1][i] |= u64{(QUINTS[i & 127] >> (3 * j)) & 7U} << (8 * j);
        }
    }
    return table;
}();

// Writes eight bytes per group, so out needs room for seven values past count.
static void ReadValues(Bits128 data, const Layout& layout, u32 count, u8* out) {
    const auto& digits = DIGITS[layout.quints];
    for (u32 i = 0; i < count; i += layout.values) {
        const u64 value = _pdep_u64(_pext_u64(data.lo, layout.low_mask), layout.spread) |
                          (digits[_pext_u64(data.lo, layout.digit_mask)] << layout.bits);
        std::memcpy(out + i, &value, sizeof(value));
        data.Skip(layout.size);
    }
}

// C.2.14 for the LDR modes except 1. The first half of each vector is the first endpoint, R G B A.
struct EndpointLayout {
    alignas(16) std::array<s8, 16> order; // Value for each channel
    alignas(16) std::array<s8, 16> scale; // Value to scale by, if any
    alignas(16) std::array<s16, 8> scaled;
    alignas(16) std::array<s16, 8> delta;
    alignas(16) std::array<s16, 8> contract;
    alignas(16) std::array<u8, 16> opaque;
};
static constexpr auto ENDPOINT_LAYOUTS = [] {
    std::array<EndpointLayout, 16> table{};
    for (const u32 mode : {0, 4, 5, 6, 8, 9, 10, 12, 13}) {
        EndpointLayout& layout = table[mode];
        layout.order.fill(-1);
        layout.scale.fill(-1);
        const bool scaled = mode == 6 || mode == 10;
        const bool alpha = mode == 4 || mode == 5 || mode == 10 || mode == 12 || mode == 13;
        for (u32 end = 0; end < 2; ++end) {
            for (u32 c = 0; c < 3; ++c) {
                const u32 value = scaled ? c : (mode < 8 ? 0 : 2 * c) + end;
                layout.order[end * 8 + c * 2] = static_cast<s8>(value);
            }
            if (alpha) {
                const u32 first = mode < 8 ? 2 : mode == 10 ? 4 : 6;
                layout.order[end * 8 + 6] = static_cast<s8>(first + end);
            } else {
                layout.opaque[6 + end] = 0xFF;
            }
        }
        if (scaled) {
            for (u32 c = 0; c < 3; ++c) {
                layout.scale[c * 2] = 3;
                layout.scaled[c] = -1;
            }
        }
        layout.delta.fill(mode == 5 || mode == 9 || mode == 13 ? -1 : 0);
        layout.contract.fill(mode == 8 || mode == 9 || mode == 12 || mode == 13 ? -1 : 0);
    }
    return table;
}();

// values: eight bytes. Writes R0 R1 G0 G1 B0 B1 A0 A1.
static void Endpoints(const u8* values, u32 mode, u8* out) {
    const EndpointLayout& layout = ENDPOINT_LAYOUTS[mode];
    const auto load = [](const auto& a) { return _mm_load_si128(reinterpret_cast<const __m128i*>(a.data())); };
    const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(values));
    const __m128i raw = _mm_shuffle_epi8(v, load(layout.order));
    const __m128i product = _mm_srli_epi16(_mm_mullo_epi16(raw, _mm_shuffle_epi8(v, load(layout.scale))), 8);
    // Base and offset: the offset lends its top bit to the base and keeps six bits with a sign.
    const __m128i first = _mm_unpacklo_epi64(raw, raw);
    const __m128i second = _mm_unpackhi_epi64(raw, raw);
    const __m128i base = _mm_or_si128(_mm_srli_epi16(first, 1), _mm_and_si128(second, _mm_set1_epi16(0x80)));
    const __m128i offset = _mm_slli_si128(_mm_srai_epi16(_mm_slli_epi16(second, 9), 10), 8);
    __m128i ends = _mm_blendv_epi8(raw, product, load(layout.scaled));
    ends = _mm_blendv_epi8(ends, _mm_add_epi16(base, offset), load(layout.delta));
    // A darker second endpoint: swap them and contract towards blue.
    __m128i sum = _mm_madd_epi16(ends, _mm_setr_epi16(-1, -1, -1, 0, 1, 1, 1, 0));
    sum = _mm_add_epi32(sum, _mm_shuffle_epi32(sum, _MM_SHUFFLE(1, 0, 3, 2)));
    sum = _mm_add_epi32(sum, _mm_shuffle_epi32(sum, _MM_SHUFFLE(2, 3, 0, 1)));
    const __m128i darker = _mm_and_si128(_mm_srai_epi32(sum, 31), load(layout.contract));
    const __m128i blue = _mm_shufflehi_epi16(_mm_shufflelo_epi16(ends, _MM_SHUFFLE(3, 2, 2, 2)), _MM_SHUFFLE(3, 2, 2, 2));
    const __m128i contracted = _mm_srai_epi16(_mm_add_epi16(ends, blue), 1);
    ends = _mm_blendv_epi8(ends, _mm_shuffle_epi32(contracted, _MM_SHUFFLE(1, 0, 3, 2)), darker);
    ends = _mm_shuffle_epi8(_mm_packus_epi16(ends, ends), _mm_setr_epi8(0, 4, 1, 5, 2, 6, 3, 7, -1, -1, -1, -1, -1, -1, -1, -1));
    _mm_storel_epi64(reinterpret_cast<__m128i*>(out), _mm_or_si128(ends, load(layout.opaque)));
}

// Infill's grid positions and weights for 5x5 blocks, by grid width and height less two.
struct Row5 {
    alignas(16) std::array<u8, 16> near_row; // Left and right weight of each texel
    alignas(16) std::array<u8, 16> far_row;
    alignas(16) std::array<s8, 16> order;
    u32 offset;
};
static constexpr auto ROWS5 = [] {
    std::array<std::array<std::array<Row5, 5>, 4>, 4> table{};
    for (u32 width = 2; width <= 5; ++width) {
        for (u32 height = 2; height <= 5; ++height) {
            const Axis& xs = AXES[5][width];
            const Axis& ys = AXES[5][height];
            for (u32 t = 0; t < 5; ++t) {
                Row5& row = table[width - 2][height - 2][t];
                row.order.fill(-1);
                row.offset = ys.index[t] * width;
                for (u32 s = 0; s < 5; ++s) {
                    const u32 fs = xs.fraction[s];
                    const u32 ft = ys.fraction[t];
                    const u32 w11 = (fs * ft + 8) >> 4;
                    row.near_row[s * 2] = static_cast<u8>(16 - fs - ft + w11);
                    row.near_row[s * 2 + 1] = static_cast<u8>(fs - w11);
                    row.far_row[s * 2] = static_cast<u8>(ft - w11);
                    row.far_row[s * 2 + 1] = static_cast<u8>(w11);
                    row.order[s * 2] = static_cast<s8>(xs.index[s]);
                    row.order[s * 2 + 1] = static_cast<s8>(xs.index[s] + 1);
                }
            }
        }
    }
    return table;
}();

static void Infill5(const u8* grid, u32 width, u32 height, u8* out) {
    const auto load = [](const auto& a) { return _mm_load_si128(reinterpret_cast<const __m128i*>(a.data())); };
    const auto& rows = ROWS5[width - 2][height - 2];
    for (u32 t = 0; t < 5; ++t) {
        const Row5& row = rows[t];
        const u8* const at = grid + row.offset;
        const __m128i order = load(row.order);
        const __m128i g0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(at)), order);
        const __m128i g1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(at + width)), order);
        const __m128i sum = _mm_add_epi16(_mm_maddubs_epi16(g0, load(row.near_row)), _mm_maddubs_epi16(g1, load(row.far_row)));
        const __m128i w = _mm_srli_epi16(_mm_add_epi16(sum, _mm_set1_epi16(8)), 4);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + t * 5), _mm_packus_epi16(w, w));
    }
}

static bool Decode(std::span<const u8, 16> in, u32 bw, u32 bh, std::span<u32, 12 * 12> out) {
    Bits128 block;
    std::memcpy(&block, in.data(), sizeof(block));
    Header header;
    if (!Parse(block, bw, bh, header)) {
        return false;
    }
    const Mode& mode = *header.mode;
    const u32 parts = header.parts;

    alignas(16) std::array<u8, MaxColorValues + 14> colors;
    {
        Bits128 bits = block;
        bits.Skip(header.start);
        bits.Keep(header.color_bits);
        const u32 id = COLOR_ENCODINGS[header.count][header.color_bits];
        ReadValues(bits, LAYOUTS[id], header.count, colors.data());
        const auto& values = COLOR_VALUES[id];
        // Always eight: most blocks have no more, and a fixed count does not mispredict.
        for (u32 i = 0; i < 8; ++i) {
            colors[i] = values[colors[i]];
        }
        for (u32 i = 8; i < header.count; ++i) {
            colors[i] = values[colors[i]];
        }
    }
    alignas(32) u8 endpoints[4][8]{};
    const u8* next = colors.data();
    for (u32 i = 0; i < parts; ++i) {
        const u32 cem = header.endpoint_modes[i];
        if (cem == 1) {
            const u32 first = (next[0] >> 2) | (next[1] & 0xC0U);
            const u32 last = (std::min)(first + (next[1] & 0x3FU), 0xFFU);
            for (u32 c = 0; c < 3; ++c) {
                endpoints[i][c * 2] = static_cast<u8>(first);
                endpoints[i][c * 2 + 1] = static_cast<u8>(last);
            }
            endpoints[i][6] = endpoints[i][7] = 0xFF;
        } else {
            Endpoints(next, cem, endpoints[i]);
        }
        next += ((cem >> 2) + 1) * 2;
    }

    // Reads past the last weight get zeros, or bytes that never reach a texel.
    alignas(32) u8 grid[2][64 + 32]{};
    {
        Bits128 bits;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&bits),
                         ReverseBits(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in.data()))));
        bits.Keep(mode.weight_bits);
        const IntegerEncodedValue encoding = ASTC_ENCODINGS_VALUES[mode.max_weight];
        ReadValues(bits, LAYOUTS[EncodingId(encoding.encoding, encoding.num_bits)], mode.count, grid[0]);
        const auto& values = WEIGHT_VALUES[mode.max_weight];
        const __m256i low = _mm256_broadcastsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(values.data())));
        const __m256i high = _mm256_broadcastsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(values.data() + 16)));
        const auto lookup = [&](const u8* p) {
            const __m256i index = _mm256_load_si256(reinterpret_cast<const __m256i*>(p));
            return _mm256_blendv_epi8(_mm256_shuffle_epi8(low, index), _mm256_shuffle_epi8(high, index),
                                      _mm256_slli_epi16(index, 3));
        };
        const __m256i a = lookup(grid[0]);
        const __m256i b = lookup(grid[0] + 32);
        if (mode.dual) {
            const __m256i even = _mm256_set1_epi16(0xFF);
            const auto join = [](__m256i x, __m256i y) {
                return _mm256_permute4x64_epi64(_mm256_packus_epi16(x, y), _MM_SHUFFLE(3, 1, 2, 0));
            };
            _mm256_store_si256(reinterpret_cast<__m256i*>(grid[0]),
                               join(_mm256_and_si256(a, even), _mm256_and_si256(b, even)));
            _mm256_store_si256(reinterpret_cast<__m256i*>(grid[1]),
                               join(_mm256_srli_epi16(a, 8), _mm256_srli_epi16(b, 8)));
        } else {
            _mm256_store_si256(reinterpret_cast<__m256i*>(grid[0]), a);
            _mm256_store_si256(reinterpret_cast<__m256i*>(grid[0] + 32), b);
        }
    }
    alignas(32) u8 filled[2][144 + 16];
    const u8* weights[2]{grid[0], grid[1]};
    if (mode.width != bw || mode.height != bh) {
        for (u32 plane = 0; plane < (mode.dual ? 2U : 1U); ++plane) {
            if (bw == 5 && bh == 5) {
                Infill5(grid[plane], mode.width, mode.height, filled[plane]);
            } else {
                Infill(grid[plane], mode.width, mode.height, bw, bh, filled[plane]);
            }
            weights[plane] = filled[plane];
        }
    }

    u8 partition[144 + 16];
    if (parts > 1) {
        Partitions((header.low >> 13) & 0x3FF, parts, bw, bh, partition);
    }
    __m256i second_plane = _mm256_setzero_si256();
    if (mode.dual) {
        const u32 offset = header.start + header.color_bits;
        const u32 channel = ((in[offset / 8] | (u32{in[offset / 8 + 1]} << 8)) >> (offset % 8)) & 3;
        second_plane = _mm256_set1_epi64x(static_cast<s64>(u64{0xFFFF} << (channel * 16)));
    }

    // Decode's interpolation, eight texels at a time.
    const __m128i sixty_four = _mm_set1_epi8(64);
    const auto interpolate = [](__m256i ends, __m256i w) {
        const __m256i s = _mm256_maddubs_epi16(ends, w);
        return _mm256_srli_epi16(
            _mm256_add_epi16(_mm256_sub_epi16(s, _mm256_srli_epi16(s, 13)), _mm256_set1_epi16(32)), 6);
    };
    // Texels 0 1 4 5 and 2 3 6 7, which the final pack puts in order.
    const __m256i pair0 = _mm256_setr_epi8(0, 1, 0, 1, 0, 1, 0, 1, 2, 3, 2, 3, 2, 3, 2, 3,
                                           8, 9, 8, 9, 8, 9, 8, 9, 10, 11, 10, 11, 10, 11, 10, 11);
    const __m256i pair1 = _mm256_add_epi8(pair0, _mm256_set1_epi8(4));
    const auto weight_pairs = [&](const u8* w) {
        const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(w));
        return _mm256_broadcastsi128_si256(_mm_unpacklo_epi8(_mm_sub_epi8(sixty_four, v), v));
    };
    const __m256i all_ends = _mm256_load_si256(reinterpret_cast<const __m256i*>(endpoints));
    __m256i ends0 = _mm256_broadcastq_epi64(_mm256_castsi256_si128(all_ends));
    __m256i ends1 = ends0;
    const u32 texels = bw * bh;
    for (u32 i = 0; i < texels; i += 8) {
        const __m256i w = weight_pairs(weights[0] + i);
        __m256i w0 = _mm256_shuffle_epi8(w, pair0);
        __m256i w1 = _mm256_shuffle_epi8(w, pair1);
        if (mode.dual) {
            const __m256i v = weight_pairs(weights[1] + i);
            w0 = _mm256_blendv_epi8(w0, _mm256_shuffle_epi8(v, pair0), second_plane);
            w1 = _mm256_blendv_epi8(w1, _mm256_shuffle_epi8(v, pair1), second_plane);
        }
        if (parts > 1) {
            const __m256i p = _mm256_slli_epi32(
                _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(partition + i))), 1);
            const __m256i halves = _mm256_set1_epi64x(s64{1} << 32);
            ends0 = _mm256_permutevar8x32_epi32(all_ends, _mm256_or_si256(_mm256_unpacklo_epi32(p, p), halves));
            ends1 = _mm256_permutevar8x32_epi32(all_ends, _mm256_or_si256(_mm256_unpackhi_epi32(p, p), halves));
        }
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out.data() + i),
                            _mm256_packus_epi16(interpolate(ends0, w0), interpolate(ends1, w1)));
    }
    return true;
}

} // namespace Wide
#pragma clang attribute pop
#endif

} // namespace FastLDR
#endif

// Void extent blocks hold one color. The reserved and HDR forms decode to zero, as in FillError.
static bool SolidBlock(std::span<const u8, 16> in, u32& color) {
    const u32 mode = in[0] | u32{in[1]} << 8;
    if ((mode & 0x1FF) != 0x1FC) {
        return false;
    }
    const bool ldr = (mode & 0xE00) == 0xC00;
    color = ldr ? in[9] | u32{in[11]} << 8 | u32{in[13]} << 16 | u32{in[15]} << 24 : 0;
    return true;
}

// The same bytes as DecompressBlock, for the direct BC path.
static void DecompressBlockFast(std::span<const u8, 16> in, u32 bw, u32 bh,
                                std::span<u32, 12 * 12> out) {
    if (u32 color; SolidBlock(in, color)) {
        std::fill_n(out.data(), size_t{bw} * bh, color);
        return;
    }
#if defined(ARCHITECTURE_x86_64)
#ifdef ASTC_V2_AVX2
    if (HasFastBits() ? FastLDR::Wide::Decode(in, bw, bh, out) : FastLDR::Decode(in, bw, bh, out)) {
#else
    if (FastLDR::Decode(in, bw, bh, out)) {
#endif
        return;
    }
#endif
    DecompressBlock(in, bw, bh, out);
}

} // Anonymous namespace

void DecompressV2(std::span<const u8> data, u32 width, u32 height, u32 depth, u32 block_width,
                  u32 block_height, std::span<u8> output) {
    const u32 rows = Common::DivideUp(height, block_height);
    const u32 cols = Common::DivideUp(width, block_width);

    Common::ThreadWorker& workers{GetThreadWorkers()};

    for (u32 z = 0; z < depth; ++z) {
        // Also when queueing a row throws: the rows already queued use the caller's buffers.
        SCOPE_EXIT {
            workers.WaitForRequests();
        };
        const u32 depth_offset = z * height * width * 4;
        for (u32 y_index = 0; y_index < rows; ++y_index) {
            auto decompress_stride = [data, width, height, block_width, block_height, output, rows,
                                      cols, z, depth_offset, y_index] {
                const u32 y = y_index * block_height;
                for (u32 x_index = 0; x_index < cols; ++x_index) {
                    const u32 block_index = (z * rows * cols) + (y_index * cols) + x_index;
                    const u32 x = x_index * block_width;

                    const std::span<const u8, 16> blockPtr{data.subspan(block_index * 16, 16)};

                    // Blocks can be at most 12x12
                    std::array<u32, 12 * 12> uncompData;
                    DecompressBlock(blockPtr, block_width, block_height, uncompData);

                    u32 decompWidth = (std::min)(block_width, width - x);
                    u32 decompHeight = (std::min)(block_height, height - y);

                    const std::span<u8> outRow = output.subspan(depth_offset + (y * width + x) * 4);
                    for (u32 h = 0; h < decompHeight; ++h) {
                        std::memcpy(outRow.data() + h * width * 4,
                                    uncompData.data() + h * block_width, decompWidth * 4);
                    }
                }
            };
            workers.QueueWork(std::move(decompress_stride));
        }
    }
}

namespace {
#if defined(ARCHITECTURE_x86_64)
// SSE4.1 form of stb_dxt v1.12 (fabian "ryg" giesen, MIT) at STB_DXT_NORMAL quality, for full
// blocks without BC1 transparency. The same integer and float steps in the same order, so it
// gives the same bytes as stb_compress_bc1_block and stb_compress_bc3_block.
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
        const __m128i axis = _mm_set1_epi64x(static_cast<s64>(
            u64{static_cast<u16>(x)} | (u64{static_cast<u16>(y)} << 16) | (u64{static_cast<u16>(z)} << 32)));
        for (u32 i = 0; i < 4; ++i) {
            out[i] = _mm_hadd_epi32(_mm_madd_epi16(wide[i * 2], axis),
                                    _mm_madd_epi16(wide[i * 2 + 1], axis));
        }
    }
};

// 16 palette indices as bytes. The endpoints must differ.
static __m128i Match(const Block& block, u32 max16, u32 min16) {
    s32 color[4][3];
    const auto expand = [](u32 v, s32 (&out)[3]) {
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
    return _mm_packus_epi16(_mm_packs_epi32(index[0], index[1]), _mm_packs_epi32(index[2], index[3]));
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
        return _mm_div_ps(_mm_cvtepi32_ps(_mm_hadd_epi32(_mm_hadd_epi32(a, b), _mm_hadd_epi32(c, c))),
                          scale);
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
        const __m128i a = _mm_packs_epi32(_mm_cmpeq_epi32(dots[0], value), _mm_cmpeq_epi32(dots[1], value));
        const __m128i b = _mm_packs_epi32(_mm_cmpeq_epi32(dots[2], value), _mm_cmpeq_epi32(dots[3], value));
        return static_cast<u32>(std::countr_zero(static_cast<u32>(_mm_movemask_epi8(_mm_packs_epi16(a, b)))));
    };
    const s32 smallest = HorizontalMin(
        _mm_min_epi32(_mm_min_epi32(dots[0], dots[1]), _mm_min_epi32(dots[2], dots[3])));
    const __m128i top = _mm_max_epi32(_mm_max_epi32(dots[0], dots[1]), _mm_max_epi32(dots[2], dots[3]));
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
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(index, _mm_shuffle_epi8(index, _mm_setzero_si128()))) == 0xFFFF) {
        u32 mean[3];
        for (u32 c = 0; c < 3; ++c) {
            mean[c] = static_cast<u32>(block.sums[c] + 8) >> 4;
        }
        max16 = Solid(mean[0], mean[1], mean[2], 0);
        min16 = Solid(mean[0], mean[1], mean[2], 1);
    } else {
        const __m128i ones = _mm_set1_epi16(1);
        // Thirds of the first colour: 3, 0, 2, 1
        const __m128i weight = _mm_shuffle_epi8(_mm_setr_epi8(3, 0, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0), index);
        const auto weighted = [&](__m128i v) { return _mm_madd_epi16(_mm_maddubs_epi16(v, weight), ones); };
        alignas(16) s32 sums[4];
        _mm_store_si128(reinterpret_cast<__m128i*>(sums),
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
        const __m128i negative = _mm_add_epi16(_mm_add_epi16(_mm_and_si128(t4, set(-4)), _mm_and_si128(t2, set(-2))), t1);
        const __m128i index = _mm_and_si128(negative, set(7));
        return _mm_xor_si128(index, _mm_srli_epi16(_mm_cmplt_epi16(index, set(2)), 15));
    };
    __m128i packed = _mm_packus_epi16(indices(lo), indices(hi));
    packed = _mm_maddubs_epi16(packed, _mm_set1_epi16(0x0801));     // 6 bits per pair
    packed = _mm_madd_epi16(packed, _mm_set1_epi32(0x00400001));    // 12 bits per row
    alignas(16) u32 row[4];
    _mm_store_si128(reinterpret_cast<__m128i*>(row), packed);
    const u64 bits = u64{largest} | (u64{smallest} << 8) | (u64{row[0]} << 16) | (u64{row[1]} << 28) |
                     (u64{row[2]} << 40) | (u64{row[3]} << 52);
    std::memcpy(dest, &bits, sizeof(bits));
}

// Returns false for a BC1 block with transparent pixels.
template <bool Bc1>
static bool Compress(u8* dest, const u32* src, size_t pitch) {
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

#ifdef ASTC_V2_AVX2
#pragma clang attribute push(__attribute__((target("avx2"))), apply_to = function)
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

static void Endpoints(const Block& block, __m256i low, __m256i high, u32 (&max16)[2],
                      u32 (&min16)[2]) {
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
    alignas(32) float v[8];
    _mm256_store_ps(v, axis);
    u64 axes[2];
    for (u32 n = 0; n < 2; ++n) {
        const float* const a = v + n * 4;
        double magnitude = std::fabs(a[0]);
        magnitude = (std::max)(magnitude, static_cast<double>(std::fabs(a[1])));
        magnitude = (std::max)(magnitude, static_cast<double>(std::fabs(a[2])));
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

static void CompressColor(u8* dest, size_t stride, const __m256i (&rows)[4], __m256i low, __m256i high) {
    Block block;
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
    u32 max16[2];
    u32 min16[2];
    Endpoints(block, low, high, max16, min16);
    __m256i index = Match(block, max16, min16);
    // A block whose colours did not change gets the same indices again.
    if (Refine(block, index, max16, min16)) {
        index = Match(block, max16, min16);
    }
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

// Two blocks side by side in src, written one after the other. Returns false, with nothing
// written, when either needs a path of its own: one flat colour, or BC1 with transparent pixels.
template <bool Bc1>
static bool Compress(u8* dest, const u32* src, size_t pitch) {
    __m256i rows[4];
    for (size_t i = 0; i < 4; ++i) {
        rows[i] = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i * pitch));
    }
    __m256i low = _mm256_min_epu8(_mm256_min_epu8(rows[0], rows[1]), _mm256_min_epu8(rows[2], rows[3]));
    __m256i high = _mm256_max_epu8(_mm256_max_epu8(rows[0], rows[1]), _mm256_max_epu8(rows[2], rows[3]));
    low = _mm256_min_epu8(low, _mm256_shuffle_epi32(low, _MM_SHUFFLE(1, 0, 3, 2)));
    low = _mm256_min_epu8(low, _mm256_shuffle_epi32(low, _MM_SHUFFLE(2, 3, 0, 1)));
    high = _mm256_max_epu8(high, _mm256_shuffle_epi32(high, _MM_SHUFFLE(1, 0, 3, 2)));
    high = _mm256_max_epu8(high, _mm256_shuffle_epi32(high, _MM_SHUFFLE(2, 3, 0, 1)));
    const u32 equal = static_cast<u32>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(low, high)));
    if ((equal & 7) == 7 || ((equal >> 16) & 7) == 7) {
        return false;
    }
    const auto alphas = [](__m256i v, u32 (&out)[2]) {
        out[0] = static_cast<u32>(_mm256_cvtsi256_si32(v)) >> 24;
        out[1] = static_cast<u32>(_mm_cvtsi128_si32(_mm256_extracti128_si256(v, 1))) >> 24;
    };
    u32 smallest[2];
    alphas(low, smallest);
    if constexpr (Bc1) {
        if (smallest[0] < 128 || smallest[1] < 128) {
            return false;
        }
        CompressColor(dest, 8, rows, low, high);
    } else {
        u32 largest[2];
        alphas(high, largest);
        CompressAlpha(dest, rows, smallest, largest);
        CompressColor(dest + 8, 16, rows, low, high);
    }
    return true;
}

} // namespace Pair
#pragma clang attribute pop
#endif

} // namespace FastBC
#endif

template <bool Bc1>
static void CompressFullBlock(u8* dest, const u32* src, size_t pitch) {
#if defined(ARCHITECTURE_x86_64)
    if (FastBC::Compress<Bc1>(dest, src, pitch)) {
        return;
    }
#endif
    if constexpr (!Bc1) {
        if (pitch == 4) {
            stb_compress_bc3_block(dest, reinterpret_cast<const u8*>(src), STB_DXT_NORMAL);
            return;
        }
    }
    alignas(16) u8 pixels[64];
    for (size_t j = 0; j < 4; ++j) {
        std::memcpy(pixels + j * 16, src + j * pitch, 16);
    }
    if constexpr (Bc1) {
        bool alpha = false;
        for (size_t i = 0; i < 64; i += 4) {
            if (pixels[i + 3] < 128) {
                std::memset(pixels + i, 0, 4);
                alpha = true;
            } else {
                pixels[i + 3] = 255;
            }
        }
        stb_compress_bc1_block(dest, pixels, alpha, STB_DXT_NORMAL);
    } else {
        stb_compress_bc3_block(dest, pixels, STB_DXT_NORMAL);
    }
}

// Each task owns whole ASTC and BC blocks. A 120-pixel strip spans an integer
// number of every supported ASTC block width and of four-pixel BC blocks.
static size_t StripCount(u32 width, u32 height, u32 depth, u32 bh) {
    return Common::DivideUp(size_t{width}, size_t{120}) *
           Common::DivideUp(size_t{height}, std::lcm(size_t{4}, size_t{bh})) * depth;
}

template <bool Bc1>
static size_t TranscodeStrips(std::span<const u8> input, u32 width, u32 height, u32 depth,
                            u32 bw, u32 bh, std::span<u8> output,
                              std::atomic_size_t* shared, size_t budget) {
    constexpr size_t StripWidth = 120;
    constexpr size_t MaxRows = 20; // max lcm(4, h) over 4, 5, 6, 8, 10 and 12
    constexpr size_t Bytes = Bc1 ? 8 : 16;
    const size_t rows = std::lcm(size_t{4}, size_t{bh});
    assert(rows <= MaxRows && StripWidth % bw == 0);
    const size_t src_pitch = Common::DivideUp(size_t{width}, size_t{bw});
    const size_t src_rows = Common::DivideUp(size_t{height}, size_t{bh});
    const size_t dst_pitch = Common::DivideUp(size_t{width}, size_t{4});
    const size_t dst_rows = Common::DivideUp(size_t{height}, size_t{4});
    const size_t nx = Common::DivideUp(size_t{width}, StripWidth);
    const size_t ny = Common::DivideUp(size_t{height}, rows);
    const size_t total = StripCount(width, height, depth, bh);
    std::atomic_size_t local{};
    auto& next = shared ? *shared : local;
    const auto drain = [&]() -> size_t {
        size_t processed = 0;
        alignas(32) std::array<u32, StripWidth * MaxRows> rgba;
#ifdef ASTC_V2_AVX2
        const bool avx2 = HasAvx2();
#endif
        alignas(16) std::array<u32, 12 * 12> block;
        for (;;) {
            if (processed == budget) {
                return processed;
            }
            const size_t index = next.fetch_add(1, std::memory_order_relaxed);
            if (index >= total) {
                return processed;
            }
            ++processed;
            const size_t x0 = index % nx * StripWidth;
            const size_t y0 = index / nx % ny * rows;
            const size_t z = index / nx / ny;
            const size_t w = (std::min)(StripWidth, width - x0);
            const size_t h = (std::min)(rows, height - y0);
            // Full 4x4, 8x8 and 12x12 ASTC blocks contain whole BC blocks.
            // Compress directly from the decoder's stack when no edges are cropped.
            if (bw == bh && bw % 4 == 0 && h == bh && w % bw == 0) {
                size_t src = ((z * src_rows + y0 / bh) * src_pitch + x0 / bw) * 16;
                for (size_t x = 0; x < w; x += bw, src += 16) {
                    const auto in = input.subspan(src).first<16>();
                    std::array<u8, Bytes> solid_bc;
                    u32 color;
                    const bool solid = SolidBlock(in, color);
                    if (solid) {
                        // Every BC block is the same, so compress one and copy it.
                        std::fill_n(block.data(), 16, color);
                        CompressFullBlock<Bc1>(solid_bc.data(), block.data(), 4);
                    } else {
                        DecompressBlockFast(in, bw, bh, block);
                    }
                    for (size_t j = 0; j < bh; j += 4) {
                        const size_t row = z * dst_rows + (y0 + j) / 4;
                        for (size_t k = 0; k < bw; k += 4) {
                            const size_t offset = (row * dst_pitch + (x0 + x + k) / 4) * Bytes;
                            if (solid) {
                                std::memcpy(output.data() + offset, solid_bc.data(), Bytes);
                            } else {
                                CompressFullBlock<Bc1>(output.data() + offset, &block[j * bw + k], bw);
                            }
                        }
                    }
                }
                continue;
            }
            for (size_t y = 0; y < h; y += bh) {
                size_t src = ((z * src_rows + (y0 + y) / bh) * src_pitch + x0 / bw) * 16;
                for (size_t x = 0; x < w; x += bw, src += 16) {
                    DecompressBlockFast(input.subspan(src).first<16>(), bw, bh, block);
                    const size_t n = (std::min)(size_t{bw}, w - x);
                    if (bw <= 8 && x + 8 <= w && y + bh <= h) {
                        // Eight texels cost less than bw. The next block overwrites the rest.
                        for (size_t j = 0; j < bh; ++j) {
                            std::memcpy(&rgba[(y + j) * StripWidth + x], &block[j * bw], 32);
                        }
                        continue;
                    }
                    for (size_t j = 0; j < bh && y + j < h; ++j) {
                        std::memcpy(&rgba[(y + j) * StripWidth + x], &block[j * bw], n * 4);
                    }
                }
            }
            for (size_t y = 0; y < h; y += 4) {
                size_t dest = ((z * dst_rows + (y0 + y) / 4) * dst_pitch + x0 / 4) * Bytes;
                for (size_t x = 0; x < w; x += 4, dest += Bytes) {
#ifdef ASTC_V2_AVX2
                    if (avx2 && x + 8 <= w && y + 4 <= h &&
                        FastBC::Pair::Compress<Bc1>(output.data() + dest, &rgba[y * StripWidth + x], StripWidth)) {
                        x += 4;
                        dest += Bytes;
                        continue;
                    }
#endif
                    if (x + 4 <= w && y + 4 <= h) {
                        CompressFullBlock<Bc1>(output.data() + dest, &rgba[y * StripWidth + x], StripWidth);
                        continue;
                    }
                    // As in CompressBCN, pad edges with zero but only count valid
                    // pixels when choosing BC1's one-bit transparency mode.
                    alignas(16) u8 pixels[64]{};
                    bool alpha = false;
                    const size_t n = (std::min)(size_t{4}, w - x);
                    for (size_t j = 0; j < 4 && y + j < h; ++j) {
                        std::memcpy(pixels + j * 16, &rgba[(y + j) * StripWidth + x], n * 4);
                        if constexpr (Bc1) {
                            for (size_t i = 0; i < n; ++i) {
                                u8* p = pixels + j * 16 + i * 4;
                                if (p[3] < 128) {
                                    std::memset(p, 0, 4);
                                    alpha = true;
                                } else {
                                    p[3] = 255;
                                }
                            }
                        }
                    }
                    if constexpr (Bc1) {
                        stb_compress_bc1_block(output.data() + dest, pixels, alpha, STB_DXT_NORMAL);
                    } else {
                        stb_compress_bc3_block(output.data() + dest, pixels, STB_DXT_NORMAL);
                    }
                }
            }
        }
    };
    if (shared) {
        return drain();
    }
    // Small mip tails cost less locally than waking a worker for each pass.
    if (total < 2 || size_t{width} * height * depth < 1024) {
        return drain();
    }
    constexpr size_t MaxHelpers = 8;
    std::latch done{MaxHelpers};
    size_t queued = 0;
    try {
        auto& pool = GetThreadWorkers();
        while (queued < MaxHelpers && queued + 1 < total && pool.TryQueueWork([&] {
                   drain();
                   done.count_down();
               })) {
            ++queued;
        }
    } catch (const std::bad_alloc&) {
        // Already submitted helpers still use this stack. Complete the rest here.
    } catch (const std::system_error&) {
        // Running on the caller also handles worker startup failure.
    }
    done.count_down(static_cast<std::ptrdiff_t>(MaxHelpers - queued));
    drain();
    done.wait();
    return total;
}

} // Anonymous namespace

void TranscodeBC(std::span<const u8> input, u32 width, u32 height, u32 depth,
                 u32 block_width, u32 block_height, bool bc1, std::span<u8> output) {
    const auto transcode = bc1 ? TranscodeStrips<true> : TranscodeStrips<false>;
    transcode(input, width, height, depth, block_width, block_height, output, nullptr, ~size_t{0});
}

} // namespace Tegra::Texture::ASTC

namespace Tegra::Texture::ASTC {

BCUpload::BCUpload(std::vector<u8> data, size_t bytes, std::vector<Mip> levels,
                   u32 block_width, u32 block_height, bool opaque_or_bc1)
    : input{std::move(data)}, output(bytes), mips{std::move(levels)},
      bw{block_width}, bh{block_height}, bc1{opaque_or_bc1},
      cursors{std::make_unique<std::atomic_size_t[]>(mips.size())} {
    // Reject impossible spans before publishing any task. Use the existing
    // recoverable staging failure path if an upload cannot be represented.
    const auto valid = [](u32 v) { return v == 4 || v == 5 || v == 6 || v == 8 || v == 10 || v == 12; };
    if (!valid(bw) || !valid(bh) || mips.empty()) {
        throw std::bad_alloc{};
    }
    size_t total = 0;
    size_t dst = 0;
    for (const auto& m : mips) {
        if (!m.width || !m.height || !m.layers || m.src > input.size() ||
            m.dst != dst || m.bytes > bytes - dst) {
            throw std::bad_alloc{};
        }
        const size_t src_blocks = Common::DivideUp(size_t{m.width}, size_t{bw}) *
                                  Common::DivideUp(size_t{m.height}, size_t{bh});
        const size_t dst_blocks = Common::DivideUp(size_t{m.width}, size_t{4}) *
                                  Common::DivideUp(size_t{m.height}, size_t{4});
        const size_t block_bytes = bc1 ? 8 : 16;
        if (src_blocks > (input.size() - m.src) / 16 / m.layers ||
            dst_blocks > m.bytes / block_bytes / m.layers ||
            dst_blocks * block_bytes * m.layers != m.bytes) {
            throw std::bad_alloc{};
        }
        dst += m.bytes;
        total += StripCount(m.width, m.height, m.layers, bh);
    }
    remaining.store(total, std::memory_order_relaxed);
}

namespace {
// Tasks share ownership, so one that is still queued at exit has a list to look at.
struct Backlog {
    explicit Backlog(size_t spare_threads) : spare{spare_threads} {}
    BCBacklog list;
    BCBacklog::Lane shared{8};
    BCBacklog::Lane spare;
};

// Summon idle threads of the shared pool first. The spare threads take the rest.
void SummonWorkers(const BCUpload& job, const std::shared_ptr<BCUpload>* push) {
    // A third of the hardware threads. In a replay of a logged burst on 32 threads, half of them
    // on top of the shared pool left the Vulkan command waiting for workers without a core.
    struct Pools {
        size_t count = (std::max)(Common::LowEndSim::LogicalProcessors() / 3, 1U);
        std::shared_ptr<Backlog> backlog = std::make_shared<Backlog>(count);
        Common::ThreadWorker spare{count, "TextureBurst"};
    };
    try {
        static Pools pools;
        auto& backlog = pools.backlog;
        if (push) {
            backlog->list.Push(*push);
        }
        const size_t wanted = Common::DivideUp(job.Pending(), BCBacklog::Batch);
        const size_t added = backlog->list.Summon(backlog->shared, wanted, [&]() noexcept {
            try {
                return GetThreadWorkers().TryQueueWork(
                    [backlog] { backlog->list.Work(backlog->shared); });
            } catch (const std::bad_alloc&) {
                return false;
            } catch (const std::system_error&) {
                return false;
            }
        });
        backlog->list.Summon(backlog->spare, wanted - added, [&]() noexcept {
            try {
                pools.spare.QueueWork([backlog] { backlog->list.Work(backlog->spare); });
                return true;
            } catch (const std::bad_alloc&) {
                return false;
            }
        });
    } catch (const std::bad_alloc&) {
        // The Vulkan command converts whatever no worker took.
    } catch (const std::system_error&) {
        // Likewise when the threads cannot start.
    }
}
} // Anonymous namespace

void BCUpload::Offer(const std::shared_ptr<BCUpload>& job) {
    SummonWorkers(*job, &job);
}

size_t BCUpload::Drain(const std::shared_ptr<BCUpload>& job) {
    // The pool may have been busy when this image was offered.
    SummonWorkers(*job, nullptr);
    return job->Help();
}

size_t BCUpload::Help(size_t budget) {
    const auto transcode = bc1 ? TranscodeStrips<true> : TranscodeStrips<false>;
    size_t processed = 0;
    for (size_t i = 0; i < mips.size() && processed < budget; ++i) {
        const auto& m = mips[i];
        const size_t n = transcode(std::span{input}.subspan(m.src), m.width, m.height,
                                   m.layers, bw, bh, std::span{output}.subspan(m.dst, m.bytes),
                                   &cursors[i], budget - processed);
        if (n) {
            processed += n;
            // Each decrement publishes disjoint writes through the RMW chain.
            // Queued helpers that never claimed work cannot hold up the copy.
            if (remaining.fetch_sub(n, std::memory_order_acq_rel) == n) {
                remaining.notify_all();
                break;
            }
        }
    }
    return processed;
}

void BCUpload::Wait() const {
    for (size_t n = Pending(); n; n = Pending()) {
        remaining.wait(n, std::memory_order_acquire);
    }
}

} // namespace Tegra::Texture::ASTC
