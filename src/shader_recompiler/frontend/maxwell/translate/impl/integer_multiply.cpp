// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
// Adapted from ScarletNX src/nx/gpu/shader/sail/sm53_int.sail at e1ceb819bd2b48d11322bafc7852584c6c0a5c84
// Adapted from ScarletNX src/nx/gpu/shader/emit_int.c at e1ceb819bd2b48d11322bafc7852584c6c0a5c84
// Adapted from Eglantine integer_multiply.cpp at 053efc791931d998cf6d475755a2bdf4e8f8145f

#include "common/bit_field.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
namespace {

IR::U32 Multiply(IR::IREmitter& ir, const IR::U32& a, const IR::U32& b, bool high,
                 bool signed_a, bool signed_b) {
    if (!high) {
        return ir.IMul(a, b);
    }
    const auto mask = ir.Imm32(0xffffU);
    const auto shift = ir.Imm32(16U);
    const auto a_lo = ir.BitwiseAnd(a, mask);
    const auto b_lo = ir.BitwiseAnd(b, mask);
    const auto a_hi = ir.ShiftRightLogical(a, shift);
    const auto b_hi = ir.ShiftRightLogical(b, shift);
    const auto low = ir.IMul(a_lo, b_lo);
    const auto middle_a = ir.IAdd(ir.IMul(a_hi, b_lo), ir.ShiftRightLogical(low, shift));
    const auto middle_b = ir.IAdd(ir.IMul(a_lo, b_hi), ir.BitwiseAnd(middle_a, mask));
    IR::U32 upper = ir.IAdd(ir.IMul(a_hi, b_hi), ir.ShiftRightLogical(middle_a, shift));
    upper = ir.IAdd(upper, ir.ShiftRightLogical(middle_b, shift));
    if (signed_a) {
        upper = ir.ISub(upper, ir.BitwiseAnd(b, ir.ShiftRightArithmetic(a, ir.Imm32(31U))));
    }
    if (signed_b) {
        upper = ir.ISub(upper, ir.BitwiseAnd(a, ir.ShiftRightArithmetic(b, ir.Imm32(31U))));
    }
    return upper;
}

void IMUL(TranslatorVisitor& v, u64 insn, const IR::U32& b) {
    union {
        u64 raw;
        BitField<0, 8, IR::Reg> dest;
        BitField<39, 1, u64> high;
        BitField<40, 1, u64> signed_a;
        BitField<41, 1, u64> signed_b;
        BitField<47, 1, u64> cc;
    } const op{insn};
    if (op.cc != 0) {
        throw NotImplementedException("IMUL CC");
    }
    v.X(op.dest, Multiply(v.ir, v.GetReg8(insn), b, op.high != 0, op.signed_a != 0,
                          op.signed_b != 0));
}

void IMAD(TranslatorVisitor& v, u64 insn, IR::U32 b, IR::U32 c) {
    union {
        u64 raw;
        BitField<0, 8, IR::Reg> dest;
        BitField<47, 1, u64> cc;
        BitField<48, 1, u64> signed_a;
        BitField<49, 1, u64> extended;
        BitField<50, 1, u64> sat;
        BitField<51, 2, u64> mode;
        BitField<53, 1, u64> signed_b;
        BitField<54, 1, u64> high;
    } const op{insn};
    if (op.cc != 0 || op.sat != 0) {
        throw NotImplementedException("IMAD CC or SAT");
    }
    auto& ir = v.ir;
    if (op.mode == 1) {
        c = ir.INeg(c);
    } else if (op.mode == 2) {
        b = ir.INeg(b);
    } else if (op.mode == 3) {
        c = ir.IAdd(c, ir.Imm32(1U));
    }
    if (op.extended != 0) {
        const IR::U32 carry{ir.Select(ir.GetCFlag(), ir.Imm32(1U), ir.Imm32(0U))};
        c = ir.IAdd(c, carry);
    }
    const IR::U32 product = Multiply(ir, v.GetReg8(insn), b, op.high != 0, op.signed_a != 0,
                                     op.signed_b != 0);
    v.X(op.dest, ir.IAdd(product, c));
}

} // Anonymous namespace

void TranslatorVisitor::IMUL_reg(u64 insn) {
    IMUL(*this, insn, GetReg20(insn));
}

void TranslatorVisitor::IMUL_cbuf(u64 insn) {
    IMUL(*this, insn, GetCbuf(insn));
}

void TranslatorVisitor::IMUL_imm(u64 insn) {
    IMUL(*this, insn, GetImm20(insn));
}

void TranslatorVisitor::IMUL32I(u64 insn) {
    union {
        u64 raw;
        BitField<0, 8, IR::Reg> dest;
        BitField<52, 1, u64> cc;
        BitField<53, 1, u64> high;
        BitField<54, 1, u64> signed_a;
        BitField<55, 1, u64> signed_b;
    } const op{insn};
    if (op.cc != 0) {
        throw NotImplementedException("IMUL32I CC");
    }
    X(op.dest, Multiply(ir, GetReg8(insn), GetImm32(insn), op.high != 0, op.signed_a != 0,
                        op.signed_b != 0));
}

void TranslatorVisitor::IMAD_reg(u64 insn) {
    IMAD(*this, insn, GetReg20(insn), GetReg39(insn));
}

void TranslatorVisitor::IMAD_rc(u64 insn) {
    IMAD(*this, insn, GetReg39(insn), GetCbuf(insn));
}

void TranslatorVisitor::IMAD_cr(u64 insn) {
    IMAD(*this, insn, GetCbuf(insn), GetReg39(insn));
}

void TranslatorVisitor::IMAD_imm(u64 insn) {
    IMAD(*this, insn, GetImm20(insn), GetReg39(insn));
}

} // namespace Shader::Maxwell
