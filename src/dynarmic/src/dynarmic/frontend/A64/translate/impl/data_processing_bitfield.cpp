/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <cstdlib>

#include "common/logging.h"
#include "dynarmic/frontend/A64/translate/impl/impl.h"

namespace Dynarmic::A64 {

namespace {
// Headchii (HEADCHI_JIT_ZEXT, boot, default 0): emit direct shift/mask/extend IR for common
// UBFM and SBFM aliases (LSL, LSR, ASR, UXTB/H, SXTB/H/W, UBFX, UBFIZ, SBFX) instead of the
// generic ROR + ReplicateBit + double-mask sequence.
bool ZExtBitfieldEnabled() {
    static const bool enabled = [] {
        const char* text = std::getenv("HEADCHI_JIT_ZEXT");
        return text != nullptr && std::atoi(text) != 0;
    }();
    return enabled;
}
}  // namespace

bool TranslatorVisitor::SBFM(bool sf, bool N, Imm<6> immr, Imm<6> imms, Reg Rn, Reg Rd) {
    if (sf && !N) {
        return ReservedValue();
    }

    if (!sf && (N || immr.Bit<5>() || imms.Bit<5>())) {
        return ReservedValue();
    }

    const u8 R = immr.ZeroExtend<u8>();
    const u8 S = imms.ZeroExtend<u8>();
    const auto masks = DecodeBitMasks(N, imms, immr, false);
    if (!masks) {
        return ReservedValue();
    }

    const size_t datasize = sf ? 64 : 32;
    const auto src = X(datasize, Rn);

    if (ZExtBitfieldEnabled()) {
        if (S == datasize - 1) {
            if (R == 0) {
                X(datasize, Rd, src);
            } else {
                X(datasize, Rd, ir.ArithmeticShiftRight(src, ir.Imm8(R)));
            }
            return true;
        }
        if (R == 0) {
            if (!sf && S == 7) {
                X(32, Rd, ir.SignExtendByteToWord(ir.LeastSignificantByte(src)));
                return true;
            }
            if (!sf && S == 15) {
                X(32, Rd, ir.SignExtendHalfToWord(ir.LeastSignificantHalf(src)));
                return true;
            }
            if (sf && S == 31) {
                X(64, Rd, ir.SignExtendWordToLong(ir.LeastSignificantWord(IR::U64{src})));
                return true;
            }
        }
        if (S >= R) {
            const u8 lsh = static_cast<u8>(datasize - 1 - S);
            const u8 rsh = static_cast<u8>(datasize - 1 - S + R);
            X(datasize, Rd, ir.ArithmeticShiftRight(ir.LogicalShiftLeft(src, ir.Imm8(lsh)), ir.Imm8(rsh)));
            return true;
        }
    }

    auto bot = ir.And(ir.RotateRight(src, ir.Imm8(R)), I(datasize, masks->wmask));
    auto top = ir.ReplicateBit(src, S);

    top = ir.And(top, I(datasize, ~masks->tmask));
    bot = ir.And(bot, I(datasize, masks->tmask));

    X(datasize, Rd, ir.Or(top, bot));
    return true;
}

bool TranslatorVisitor::BFM(bool sf, bool N, Imm<6> immr, Imm<6> imms, Reg Rn, Reg Rd) {
    if (sf && !N) {
        return ReservedValue();
    }

    if (!sf && (N || immr.Bit<5>() || imms.Bit<5>())) {
        return ReservedValue();
    }

    const u8 R = immr.ZeroExtend<u8>();
    const auto masks = DecodeBitMasks(N, imms, immr, false);
    if (!masks) {
        return ReservedValue();
    }

    const size_t datasize = sf ? 64 : 32;
    const auto dst = X(datasize, Rd);
    const auto src = X(datasize, Rn);

    const auto bot = ir.Or(ir.And(dst, I(datasize, ~masks->wmask)), ir.And(ir.RotateRight(src, ir.Imm8(R)), I(datasize, masks->wmask)));

    X(datasize, Rd, ir.Or(ir.And(dst, I(datasize, ~masks->tmask)), ir.And(bot, I(datasize, masks->tmask))));
    return true;
}

bool TranslatorVisitor::UBFM(bool sf, bool N, Imm<6> immr, Imm<6> imms, Reg Rn, Reg Rd) {
    if (sf && !N) {
        return ReservedValue();
    }

    if (!sf && (N || immr.Bit<5>() || imms.Bit<5>())) {
        return ReservedValue();
    }

    const u8 R = immr.ZeroExtend<u8>();
    const u8 S = imms.ZeroExtend<u8>();
    const auto masks = DecodeBitMasks(N, imms, immr, false);
    if (!masks) {
        return ReservedValue();
    }

    const size_t datasize = sf ? 64 : 32;
    const auto src = X(datasize, Rn);

    if (ZExtBitfieldEnabled()) {
        if (R == 0) {
            if (S == datasize - 1) {
                X(datasize, Rd, src);
                return true;
            }
            if (!sf && S == 7) {
                X(32, Rd, ir.ZeroExtendByteToWord(ir.LeastSignificantByte(src)));
                return true;
            }
            if (!sf && S == 15) {
                X(32, Rd, ir.ZeroExtendHalfToWord(ir.LeastSignificantHalf(src)));
                return true;
            }
            X(datasize, Rd, ir.And(src, I(datasize, masks->wmask & masks->tmask)));
            return true;
        }
        if (S == datasize - 1) {
            X(datasize, Rd, ir.LogicalShiftRight(src, ir.Imm8(R)));
            return true;
        }
        if (S + 1 == R) {
            X(datasize, Rd, ir.LogicalShiftLeft(src, ir.Imm8(static_cast<u8>(datasize - R))));
            return true;
        }
        if (S >= R) {
            X(datasize, Rd, ir.And(ir.LogicalShiftRight(src, ir.Imm8(R)), I(datasize, masks->wmask & masks->tmask)));
            return true;
        }
        const u64 pre_mask = (u64{1} << (S + 1)) - 1;
        X(datasize, Rd, ir.LogicalShiftLeft(ir.And(src, I(datasize, pre_mask)), ir.Imm8(static_cast<u8>(datasize - R))));
        return true;
    }

    const auto bot = ir.And(ir.RotateRight(src, ir.Imm8(R)), I(datasize, masks->wmask));

    X(datasize, Rd, ir.And(bot, I(datasize, masks->tmask)));
    return true;
}

bool TranslatorVisitor::ASR_1(Imm<5> immr, Reg Rn, Reg Rd) {
    const auto src = X(32, Rn);
    const auto result = ir.ArithmeticShiftRightMasked(src, ir.Imm32(immr.ZeroExtend<u32>()));
    X(32, Rd, result);
    return true;
}

bool TranslatorVisitor::ASR_2(Imm<6> immr, Reg Rn, Reg Rd) {
    const auto src = X(64, Rn);
    const auto result = ir.ArithmeticShiftRightMasked(src, ir.Imm64(immr.ZeroExtend<u64>()));
    X(64, Rd, result);
    return true;
}

bool TranslatorVisitor::SXTB_1(Reg Rn, Reg Rd) {
    const auto src = X(32, Rn);
    const auto result = ir.SignExtendToWord(ir.LeastSignificantByte(src));
    X(32, Rd, result);
    return true;
}

bool TranslatorVisitor::SXTB_2(Reg Rn, Reg Rd) {
    const auto src = X(64, Rn);
    const auto result = ir.SignExtendToLong(ir.LeastSignificantByte(src));
    X(64, Rd, result);
    return true;
}

bool TranslatorVisitor::SXTH_1(Reg Rn, Reg Rd) {
    const auto src = X(32, Rn);
    const auto result = ir.SignExtendToWord(ir.LeastSignificantHalf(src));
    X(32, Rd, result);
    return true;
}

bool TranslatorVisitor::SXTH_2(Reg Rn, Reg Rd) {
    const auto src = X(64, Rn);
    const auto result = ir.SignExtendToLong(ir.LeastSignificantHalf(src));
    X(64, Rd, result);
    return true;
}

bool TranslatorVisitor::SXTW(Reg Rn, Reg Rd) {
    const auto src = X(64, Rn);
    const auto result = ir.SignExtendToLong(ir.LeastSignificantWord(src));
    X(64, Rd, result);
    return true;
}

bool TranslatorVisitor::EXTR(bool sf, bool N, Reg Rm, Imm<6> imms, Reg Rn, Reg Rd) {
    if (N != sf) {
        return UnallocatedEncoding();
    }

    if (!sf && imms.Bit<5>()) {
        return ReservedValue();
    }

    const size_t datasize = sf ? 64 : 32;

    const IR::U32U64 m = X(datasize, Rm);
    const IR::U32U64 n = X(datasize, Rn);
    const IR::U32U64 result = ir.ExtractRegister(m, n, ir.Imm8(imms.ZeroExtend<u8>()));

    X(datasize, Rd, result);
    return true;
}

}  // namespace Dynarmic::A64
