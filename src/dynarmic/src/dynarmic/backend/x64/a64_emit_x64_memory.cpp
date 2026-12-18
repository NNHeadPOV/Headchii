// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <array>
#include <atomic>
#include <initializer_list>
#include <optional>
#include <tuple>
#include <utility>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include "dynarmic/mcl/integer_of_size.hpp"
#include "dynarmic/backend/x64/xbyak.h"

#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64_memory.h"
#include "dynarmic/backend/x64/shared_code.h"
#include "common/nx2_hitch.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/common/spin_lock_x64.h"
#include "dynarmic/interface/exclusive_monitor.h"

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

void A64EmitX64::GenMemory128Accessors() {
    code.align();
    memory_read_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    Devirtualize<&A64::UserCallbacks::MemoryRead128>(conf.callbacks).EmitCallWithReturnPointer(code, [&](Xbyak::Reg64 return_value_ptr, [[maybe_unused]] RegList args) {
        code.mov(code.ABI_PARAM3, code.ABI_PARAM2);
        code.lea(rsp, ptr[rsp - (8 + 16 + ABI_SHADOW_SPACE)]);
        code.lea(return_value_ptr, ptr[rsp + ABI_SHADOW_SPACE]);
    });
    code.movups(xmm1, xword[code.ABI_RETURN]);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    Devirtualize<&A64::UserCallbacks::MemoryRead128>(conf.callbacks).EmitCall(code);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(xmm1, code.ABI_RETURN);
        code.pinsrq(xmm1, code.ABI_RETURN2, 1);
    } else {
        code.movq(xmm1, code.ABI_RETURN);
        code.movq(xmm2, code.ABI_RETURN2);
        code.punpcklqdq(xmm1, xmm2);
    }
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_read_128, code.getCurr(), "a64_memory_read_128");

    code.align();
    memory_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.lea(rsp, ptr[rsp - (8 + 16 + ABI_SHADOW_SPACE)]);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    Devirtualize<&A64::UserCallbacks::MemoryWrite128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8 + 16 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
    }
    Devirtualize<&A64::UserCallbacks::MemoryWrite128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_write_128, code.getCurr(), "a64_memory_write_128");

    code.align();
    memory_exclusive_write_128 = code.getCurr<void (*)()>();
#ifdef _WIN32
    code.lea(rsp, ptr[rsp - (8 + 32 + ABI_SHADOW_SPACE)]);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
    code.lea(code.ABI_PARAM4, ptr[rsp + ABI_SHADOW_SPACE + 16]);
    code.movaps(xword[code.ABI_PARAM3], xmm1);
    code.movaps(xword[code.ABI_PARAM4], xmm2);
    Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8 + 32 + ABI_SHADOW_SPACE);
#else
    code.lea(rsp, ptr[rsp - 8]);
    if (code.HasHostFeature(HostFeature::SSE41)) {
        code.movq(code.ABI_PARAM3, xmm1);
        code.pextrq(code.ABI_PARAM4, xmm1, 1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.pextrq(code.ABI_PARAM6, xmm2, 1);
    } else {
        code.movq(code.ABI_PARAM3, xmm1);
        code.punpckhqdq(xmm1, xmm1);
        code.movq(code.ABI_PARAM4, xmm1);
        code.movq(code.ABI_PARAM5, xmm2);
        code.punpckhqdq(xmm2, xmm2);
        code.movq(code.ABI_PARAM6, xmm2);
    }
    Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive128>(conf.callbacks).EmitCall(code);
    code.add(rsp, 8);
#endif
    code.ret();
    PerfMapRegister(memory_exclusive_write_128, code.getCurr(), "a64_memory_exclusive_write_128");
}

void A64EmitX64::GenFastmemFallbacks() {
    const std::initializer_list<int> idxes{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const std::array<std::pair<size_t, ArgCallback>, 4> read_callbacks{{
        {8, Devirtualize<&A64::UserCallbacks::MemoryRead>(conf.callbacks)},
        {16, Devirtualize<&A64::UserCallbacks::MemoryRead>(conf.callbacks)},
        {32, Devirtualize<&A64::UserCallbacks::MemoryRead>(conf.callbacks)},
        {64, Devirtualize<&A64::UserCallbacks::MemoryRead>(conf.callbacks)},
    }};
    const std::array<std::pair<size_t, ArgCallback>, 4> write_callbacks{{
        {8, Devirtualize<&A64::UserCallbacks::MemoryWrite>(conf.callbacks)},
        {16, Devirtualize<&A64::UserCallbacks::MemoryWrite>(conf.callbacks)},
        {32, Devirtualize<&A64::UserCallbacks::MemoryWrite>(conf.callbacks)},
        {64, Devirtualize<&A64::UserCallbacks::MemoryWrite>(conf.callbacks)},
    }};
    const std::array<std::pair<size_t, ArgCallback>, 4> exclusive_write_callbacks{{
        {8, Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive8>(conf.callbacks)},
        {16, Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive16>(conf.callbacks)},
        {32, Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive32>(conf.callbacks)},
        {64, Devirtualize<&A64::UserCallbacks::MemoryWriteExclusive64>(conf.callbacks)},
    }};

    for (auto const ordered : {false, true}) {
        for (auto const vaddr_idx : idxes) {
            if (vaddr_idx == 4 || vaddr_idx == 15) {
                continue;
            }

            for (int value_idx : idxes) {
                code.align();
                read_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                if (flags_opt && !ordered) {
                    code.pushfq();
                    code.sub(rsp, 8);
                }
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                if (ordered) {
                    code.mfence();
                }
                code.call(memory_read_128);
                if (value_idx != 1) {
                    code.movaps(Xbyak::Xmm{value_idx}, xmm1);
                }
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                if (flags_opt && !ordered) {
                    code.add(rsp, 8);
                    code.popfq();
                }
                code.ret();
                PerfMapRegister(read_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_read_fallback_128");

                code.align();
                write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                if (flags_opt && !ordered) {
                    code.pushfq();
                    code.sub(rsp, 8);
                }
                ABI_PushCallerSaveRegistersAndAdjustStack(code);
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                if (value_idx != 1) {
                    code.movaps(xmm1, Xbyak::Xmm{value_idx});
                }
                code.call(memory_write_128);
                if (ordered) {
                    code.mfence();
                }
                ABI_PopCallerSaveRegistersAndAdjustStack(code);
                if (flags_opt && !ordered) {
                    code.add(rsp, 8);
                    code.popfq();
                }
                code.ret();
                PerfMapRegister(write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_write_fallback_128");

                code.align();
                exclusive_write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                if (value_idx != 1) {
                    code.movaps(xmm1, Xbyak::Xmm{value_idx});
                }
                if (code.HasHostFeature(HostFeature::SSE41)) {
                    code.movq(xmm2, rax);
                    code.pinsrq(xmm2, rdx, 1);
                } else {
                    code.movq(xmm2, rax);
                    code.movq(xmm0, rdx);
                    code.punpcklqdq(xmm2, xmm0);
                }
                if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                    code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                }
                code.call(memory_exclusive_write_128);
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                code.ret();
                PerfMapRegister(exclusive_write_fallbacks[std::make_tuple(ordered, 128, vaddr_idx, value_idx)], code.getCurr(), "a64_exclusive_write_fallback_128");

                if (value_idx == 4 || value_idx == 15) {
                    continue;
                }

                for (const auto& [bitsize, callback] : read_callbacks) {
                    code.align();
                    read_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    if (flags_opt && !ordered) {
                        code.pushfq();
                        code.sub(rsp, 8);
                    }
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                    // params = { this, vaddr, size }
                    if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                    }
                    code.mov(code.ABI_PARAM3, bitsize / CHAR_BIT);
                    if (ordered) code.mfence();
                    callback.EmitCall(code);
                    if (value_idx != code.ABI_RETURN.getIdx()) {
                        code.mov(Xbyak::Reg64{value_idx}, code.ABI_RETURN);
                    }
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                    code.ZeroExtendFrom(bitsize, Xbyak::Reg64{value_idx});
                    if (flags_opt && !ordered) {
                        code.add(rsp, 8);
                        code.popfq();
                    }
                    code.ret();
                    PerfMapRegister(read_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_read_fallback_{}", bitsize));
                }

                for (const auto& [bitsize, callback] : write_callbacks) {
                    code.align();
                    write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    if (flags_opt && !ordered) {
                        code.pushfq();
                        code.sub(rsp, 8);
                    }
                    ABI_PushCallerSaveRegistersAndAdjustStack(code);
                    // params = { this, vaddr, value, size }
                    if (vaddr_idx == code.ABI_PARAM3.getIdx() && value_idx == code.ABI_PARAM2.getIdx()) {
                        code.xchg(code.ABI_PARAM2, code.ABI_PARAM3);
                    } else if (vaddr_idx == code.ABI_PARAM3.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                    } else {
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                        if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                            code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        }
                    }
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
                    code.mov(code.ABI_PARAM4, bitsize / CHAR_BIT);
                    callback.EmitCall(code);
                    if (ordered) code.mfence();
                    ABI_PopCallerSaveRegistersAndAdjustStack(code);
                    if (flags_opt && !ordered) {
                        code.add(rsp, 8);
                        code.popfq();
                    }
                    code.ret();
                    PerfMapRegister(write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_write_fallback_{}", bitsize));
                }

                for (const auto& [bitsize, callback] : exclusive_write_callbacks) {
                    code.align();
                    exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)] = code.getCurr<void (*)()>();
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                    if (vaddr_idx == code.ABI_PARAM3.getIdx() && value_idx == code.ABI_PARAM2.getIdx()) {
                        code.xchg(code.ABI_PARAM2, code.ABI_PARAM3);
                    } else if (vaddr_idx == code.ABI_PARAM3.getIdx()) {
                        code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                    } else {
                        if (value_idx != code.ABI_PARAM3.getIdx()) {
                            code.mov(code.ABI_PARAM3, Xbyak::Reg64{value_idx});
                        }
                        if (vaddr_idx != code.ABI_PARAM2.getIdx()) {
                            code.mov(code.ABI_PARAM2, Xbyak::Reg64{vaddr_idx});
                        }
                    }
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
                    code.mov(code.ABI_PARAM4, rax);
                    code.ZeroExtendFrom(bitsize, code.ABI_PARAM4);
                    callback.EmitCall(code);
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
                    code.ret();
                    PerfMapRegister(exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr_idx, value_idx)], code.getCurr(), fmt::format("a64_exclusive_write_fallback_{}", bitsize));
                }
            }
        }
    }
}

#define Axx A64
#include "dynarmic/backend/x64/emit_x64_memory.cpp.inc"
#undef Axx

void A64EmitX64::EmitA64ReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<8, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<16, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<32, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<64, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryRead<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<8, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<16, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<32, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<64, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWrite<128, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64ClearExclusive(A64EmitContext&, IR::Inst*) {
    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExclusiveReadMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<8, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<8, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<16, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<16, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<32, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<32, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<64, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<64, &A64::UserCallbacks::MemoryRead>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveReadMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveReadMemoryInline<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    } else {
        EmitExclusiveReadMemory<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory8(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory16(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory32(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory64(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
    }
}

void A64EmitX64::EmitA64ExclusiveWriteMemory128(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.fastmem_exclusive_access) {
        EmitExclusiveWriteMemoryInline<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    } else {
        EmitExclusiveWriteMemory<128, &A64::UserCallbacks::MemoryWriteExclusive128>(ctx, inst);
    }
}

namespace {

// Ported from Lichii PR #3191 (c0152980c9): returns false when the atomic must not retire
// (MemoryAbort pending after read, or exclusive store failed while any halt is pending).
// Run then exits at the atomic's PC with no guest register changed so it retries on re-entry.
// On success *value receives the old memory value.
template<std::size_t bitsize, auto write_cb, bool use_global_monitor, typename NewValue>
bool AtomicFallback(const A64::UserConfig* conf, u64 vaddr, u64* value, const u32* halt_reason, NewValue new_value) {
    using T = mcl::unsigned_integer_of_size<bitsize>;
    const bool use_monitor = use_global_monitor &&
                             conf->global_monitor != nullptr &&
                             !conf->HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor);
    const auto pending = [halt_reason](u32 mask) {
        return (std::atomic_ref<const u32>{*halt_reason}.load(std::memory_order_relaxed) & mask) != 0;
    };
    for (;;) {
        T old_val;
        if (use_monitor) {
            old_val = conf->global_monitor->ReadAndMark<T>(conf->processor_id, vaddr, [&]() -> T {
                return static_cast<T>(conf->callbacks->MemoryRead(vaddr, bitsize / CHAR_BIT));
            });
        } else {
            old_val = static_cast<T>(conf->callbacks->MemoryRead(vaddr, bitsize / CHAR_BIT));
        }
        if (pending(static_cast<u32>(HaltReason::MemoryAbort))) {
            return false;
        }
        const T new_val = new_value(old_val);
        bool ok;
        if (use_monitor) {
            ok = conf->global_monitor->DoExclusiveOperation<T>(conf->processor_id, vaddr, [&](T expected) -> bool {
                return (conf->callbacks->*write_cb)(vaddr, new_val, expected);
            });
        } else {
            ok = (conf->callbacks->*write_cb)(vaddr, new_val, old_val);
        }
        if (ok) {
            *value = static_cast<u64>(old_val);
            return true;
        }
        if (pending(~u32{0})) {
            return false;
        }
    }
}

// pair: expected in pair[0], desired in pair[1]; old memory value out in pair[0].
template<std::size_t bitsize, auto write_cb, bool use_global_monitor>
bool AtomicCasFallback(const A64::UserConfig* conf, u64 vaddr, u64* pair, const u32* halt_reason) {
    using T = mcl::unsigned_integer_of_size<bitsize>;
    const T expected = static_cast<T>(pair[0]);
    const T desired = static_cast<T>(pair[1]);
    return AtomicFallback<bitsize, write_cb, use_global_monitor>(conf, vaddr, pair, halt_reason, [expected, desired](T old_val) -> T {
        return old_val == expected ? desired : old_val;
    });
}

// value: addend in, old memory value out.
template<std::size_t bitsize, auto write_cb, bool use_global_monitor>
bool AtomicAddFallback(const A64::UserConfig* conf, u64 vaddr, u64* value, const u32* halt_reason) {
    using T = mcl::unsigned_integer_of_size<bitsize>;
    const T addend = static_cast<T>(*value);
    return AtomicFallback<bitsize, write_cb, use_global_monitor>(conf, vaddr, value, halt_reason, [addend](T old_val) -> T {
        return static_cast<T>(old_val + addend);
    });
}

// value: swap operand in, old memory value out.
template<std::size_t bitsize, auto write_cb, bool use_global_monitor>
bool AtomicSwapFallback(const A64::UserConfig* conf, u64 vaddr, u64* value, const u32* halt_reason) {
    using T = mcl::unsigned_integer_of_size<bitsize>;
    const T operand = static_cast<T>(*value);
    return AtomicFallback<bitsize, write_cb, use_global_monitor>(conf, vaddr, value, halt_reason, [operand](T) -> T {
        return operand;
    });
}

// values: operand in values[0], op_kind (1=CLR, 2=EOR, 3=SET) in values[1]; old memory value out in values[0].
template<std::size_t bitsize, auto write_cb, bool use_global_monitor>
bool AtomicBitOpFallback(const A64::UserConfig* conf, u64 vaddr, u64* values, const u32* halt_reason) {
    using T = mcl::unsigned_integer_of_size<bitsize>;
    const T operand = static_cast<T>(values[0]);
    const u8 op_kind = static_cast<u8>(values[1]);
    return AtomicFallback<bitsize, write_cb, use_global_monitor>(conf, vaddr, values, halt_reason, [operand, op_kind](T old_val) -> T {
        if (op_kind == 1) {
            return static_cast<T>(old_val & ~operand);
        }
        if (op_kind == 2) {
            return static_cast<T>(old_val ^ operand);
        }
        return static_cast<T>(old_val | operand);
    });
}

}  // namespace

// Ported from Lichii PR #3191 (c0152980c9): leave the block at the atomic's PC without retiring it.
void A64EmitX64::EmitAtomicNotRetired(IR::Inst* inst) {
    const A64::LocationDescriptor current_location{IR::LocationDescriptor{inst->GetArg(0).GetU64()}};
    code.mov(rax, current_location.PC());
    code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
    code.ForceReturnFromRunCode();
}

void A64EmitX64::EmitAtomicStubCall(IR::Inst* inst, std::size_t bitsize, std::optional<Xbyak::Reg64> result,
                                    bool use_monitor, AtomicFallbackFn fallback) {
    code.lea(code.ABI_PARAM3, code.ptr[rsp + ABI_SHADOW_SPACE]);
    code.lea(code.ABI_PARAM4, code.ptr[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)]);
    code.CallFunction(fallback);
    Xbyak::Label not_retired;
    code.test(al, al);
    if (result) {
        code.mov(*result, qword[rsp + ABI_SHADOW_SPACE]);
    }
    code.lea(rsp, ptr[rsp + 16 + ABI_SHADOW_SPACE]);
    code.jz(not_retired, code.T_NEAR);
    if (result) {
        ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(result->getIdx()));
        code.ZeroExtendFrom(bitsize, *result);
    } else {
        ABI_PopCallerSaveRegistersAndAdjustStack(code);
    }
    code.ret();
    code.L(not_retired);
    if (result) {
        ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(result->getIdx()));
    } else {
        ABI_PopCallerSaveRegistersAndAdjustStack(code);
    }
    code.add(rsp, 8);
    if (use_monitor) {
        EmitExclusiveUnlock(code, conf, rax, ecx);
    }
    EmitAtomicNotRetired(inst);
}

void A64EmitX64::EmitAtomicHostCall(A64EmitContext& ctx, IR::Inst* inst, std::size_t bitsize, AtomicFallbackFn fallback) {
    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
    code.MovCoreRef(code.ABI_PARAM1, CoreRef::Conf, u64(&conf));
    code.lea(code.ABI_PARAM3, code.ptr[rsp + ABI_SHADOW_SPACE]);
    code.lea(code.ABI_PARAM4, code.ptr[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)]);
    code.CallFunction(fallback);
    code.movzx(code.ABI_PARAM1.cvt32(), al);
    code.mov(rax, qword[rsp + ABI_SHADOW_SPACE]);
    code.ZeroExtendFrom(bitsize, rax);
    ctx.reg_alloc.ReleaseStackSpace(code, 16 + ABI_SHADOW_SPACE);
    Xbyak::Label retired;
    code.test(code.ABI_PARAM1.cvt32(), code.ABI_PARAM1.cvt32());
    code.jnz(retired);
    EmitAtomicNotRetired(inst);
    code.L(retired);
}

template<std::size_t bitsize, auto write_cb>
void A64EmitX64::EmitAtomicCAS(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto fastmem_marker = conf.fastmem_exclusive_access ? ShouldFastmem(ctx, inst) : std::nullopt;

    if (!fastmem_marker) {
        ctx.reg_alloc.HostCall(code, inst->HasUses() ? inst : nullptr, {}, args[1], args[2], args[3]);
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], code.ABI_PARAM3);
        code.mov(qword[rsp + ABI_SHADOW_SPACE + 8], code.ABI_PARAM4);
        EmitAtomicHostCall(ctx, inst, bitsize, &AtomicCasFallback<bitsize, write_cb, true>);
        return;
    }

    ctx.reg_alloc.UseScratch(code, args[2], HostLoc::RAX);
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const Xbyak::Reg64 desired = ctx.reg_alloc.UseGpr(code, args[3]);
    const bool use_monitor = !conf.HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor) && conf.global_monitor != nullptr;
    const Xbyak::Reg64 mon_tmp = use_monitor ? ctx.reg_alloc.ScratchGpr(code) : Xbyak::Reg64{-1};
    const Xbyak::Reg64 mon_tmp2 = use_monitor ? ctx.reg_alloc.ScratchGpr(code) : Xbyak::Reg64{-1};
    const std::optional<Xbyak::Reg64> fastmem_tmp =
        use_monitor ? std::optional<Xbyak::Reg64>{mon_tmp}
                    : (conf.fastmem_address_space_bits < 64 ? std::optional<Xbyak::Reg64>{ctx.reg_alloc.ScratchGpr(code)}
                                                            : std::nullopt);

    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
    if (use_monitor) {
        EmitExclusiveLock(code, conf, mon_tmp, mon_tmp2.cvt32());
        EmitExclusiveTestAndClear(code, conf, vaddr, mon_tmp, mon_tmp2);
    }

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
    bool require_abort_handling = false;
    const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling, fastmem_tmp);

    const auto location = code.getCurr();
    code.lock();
    switch (bitsize) {
    case 8:
        code.cmpxchg(code.byte[dest_ptr], desired.cvt8());
        break;
    case 16:
        code.cmpxchg(word[dest_ptr], desired.cvt16());
        break;
    case 32:
        code.cmpxchg(dword[dest_ptr], desired.cvt32());
        break;
    case 64:
        code.cmpxchg(qword[dest_ptr], desired);
        break;
    default:
        UNREACHABLE();
    }
    if constexpr (bitsize < 32) {
        code.ZeroExtendFrom(bitsize, rax);
    }

    ctx.deferred_emits.emplace_back([=, this] {
        const auto fallback_stub = code.getCurr<void (*)()>();
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
        code.sub(rsp, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], rax);
        code.mov(qword[rsp + ABI_SHADOW_SPACE + 8], desired);
        if (vaddr.getIdx() != code.ABI_PARAM2.getIdx()) {
            code.mov(code.ABI_PARAM2, vaddr);
        }
        code.MovCoreRef(code.ABI_PARAM1, CoreRef::Conf, u64(&conf));
        EmitAtomicStubCall(inst, bitsize, rax, use_monitor, &AtomicCasFallback<bitsize, write_cb, false>);

        code.L(*abort);
        code.call(fallback_stub);
        AddFastmemPatch(location, code.getCurr(), fallback_stub, *fastmem_marker, conf.recompile_on_exclusive_fastmem_failure);
        code.jmp(*end, code.T_NEAR);
    });

    code.L(*end);
    if (use_monitor) {
        EmitExclusiveUnlock(code, conf, mon_tmp, mon_tmp2.cvt32());
    }
    if (inst->HasUses()) {
        ctx.reg_alloc.DefineValue(code, inst, rax);
    }
}

template<std::size_t bitsize, auto write_cb>
void A64EmitX64::EmitAtomicAdd(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto fastmem_marker = conf.fastmem_exclusive_access ? ShouldFastmem(ctx, inst) : std::nullopt;

    if (!fastmem_marker) {
        ctx.reg_alloc.HostCall(code, inst->HasUses() ? inst : nullptr, {}, args[1], args[2]);
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], code.ABI_PARAM3);
        EmitAtomicHostCall(ctx, inst, bitsize, &AtomicAddFallback<bitsize, write_cb, true>);
        return;
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const Xbyak::Reg64 val = ctx.reg_alloc.UseScratchGpr(code, args[2]);
    const bool use_monitor = !conf.HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor) && conf.global_monitor != nullptr;
    const Xbyak::Reg64 mon_tmp = use_monitor ? ctx.reg_alloc.ScratchGpr(code) : Xbyak::Reg64{-1};
    const Xbyak::Reg64 mon_tmp2 = use_monitor ? ctx.reg_alloc.ScratchGpr(code) : Xbyak::Reg64{-1};
    const std::optional<Xbyak::Reg64> fastmem_tmp =
        use_monitor ? std::optional<Xbyak::Reg64>{mon_tmp}
                    : (conf.fastmem_address_space_bits < 64 ? std::optional<Xbyak::Reg64>{ctx.reg_alloc.ScratchGpr(code)}
                                                            : std::nullopt);

    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
    if (use_monitor) {
        EmitExclusiveLock(code, conf, mon_tmp, mon_tmp2.cvt32());
        EmitExclusiveTestAndClear(code, conf, vaddr, mon_tmp, mon_tmp2);
    }

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
    bool require_abort_handling = false;
    const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling, fastmem_tmp);

    const auto location = code.getCurr();
    code.lock();
    switch (bitsize) {
    case 8:
        code.xadd(code.byte[dest_ptr], val.cvt8());
        break;
    case 16:
        code.xadd(word[dest_ptr], val.cvt16());
        break;
    case 32:
        code.xadd(dword[dest_ptr], val.cvt32());
        break;
    case 64:
        code.xadd(qword[dest_ptr], val);
        break;
    default:
        UNREACHABLE();
    }
    if constexpr (bitsize < 32) {
        code.ZeroExtendFrom(bitsize, val);
    }

    ctx.deferred_emits.emplace_back([=, this] {
        const auto fallback_stub = code.getCurr<void (*)()>();
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(val.getIdx()));
        code.sub(rsp, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], val);
        if (vaddr.getIdx() != code.ABI_PARAM2.getIdx()) {
            code.mov(code.ABI_PARAM2, vaddr);
        }
        code.MovCoreRef(code.ABI_PARAM1, CoreRef::Conf, u64(&conf));
        EmitAtomicStubCall(inst, bitsize, val, use_monitor, &AtomicAddFallback<bitsize, write_cb, false>);

        code.L(*abort);
        code.call(fallback_stub);
        AddFastmemPatch(location, code.getCurr(), fallback_stub, *fastmem_marker, conf.recompile_on_exclusive_fastmem_failure);
        code.jmp(*end, code.T_NEAR);
    });

    code.L(*end);
    if (use_monitor) {
        EmitExclusiveUnlock(code, conf, mon_tmp, mon_tmp2.cvt32());
    }
    if (inst->HasUses()) {
        ctx.reg_alloc.DefineValue(code, inst, val);
    }
}

template<std::size_t bitsize, auto write_cb>
void A64EmitX64::EmitAtomicSwap(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto fastmem_marker = conf.fastmem_exclusive_access ? ShouldFastmem(ctx, inst) : std::nullopt;

    if (!fastmem_marker) {
        ctx.reg_alloc.HostCall(code, inst->HasUses() ? inst : nullptr, {}, args[1], args[2]);
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], code.ABI_PARAM3);
        EmitAtomicHostCall(ctx, inst, bitsize, &AtomicSwapFallback<bitsize, write_cb, true>);
        return;
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const Xbyak::Reg64 val = ctx.reg_alloc.UseScratchGpr(code, args[2]);
    const bool use_monitor = !conf.HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor) && conf.global_monitor != nullptr;
    const Xbyak::Reg64 mon_tmp = use_monitor ? ctx.reg_alloc.ScratchGpr(code) : Xbyak::Reg64{-1};
    const Xbyak::Reg64 mon_tmp2 = use_monitor ? ctx.reg_alloc.ScratchGpr(code) : Xbyak::Reg64{-1};
    const std::optional<Xbyak::Reg64> fastmem_tmp =
        use_monitor ? std::optional<Xbyak::Reg64>{mon_tmp}
                    : (conf.fastmem_address_space_bits < 64 ? std::optional<Xbyak::Reg64>{ctx.reg_alloc.ScratchGpr(code)}
                                                            : std::nullopt);

    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
    if (use_monitor) {
        EmitExclusiveLock(code, conf, mon_tmp, mon_tmp2.cvt32());
        EmitExclusiveTestAndClear(code, conf, vaddr, mon_tmp, mon_tmp2);
    }

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
    bool require_abort_handling = false;
    const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling, fastmem_tmp);

    const auto location = code.getCurr();
    switch (bitsize) {
    case 8:
        code.xchg(code.byte[dest_ptr], val.cvt8());
        break;
    case 16:
        code.xchg(word[dest_ptr], val.cvt16());
        break;
    case 32:
        code.xchg(dword[dest_ptr], val.cvt32());
        break;
    case 64:
        code.xchg(qword[dest_ptr], val);
        break;
    default:
        UNREACHABLE();
    }
    if constexpr (bitsize < 32) {
        code.ZeroExtendFrom(bitsize, val);
    }

    ctx.deferred_emits.emplace_back([=, this] {
        const auto fallback_stub = code.getCurr<void (*)()>();
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(val.getIdx()));
        code.sub(rsp, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], val);
        if (vaddr.getIdx() != code.ABI_PARAM2.getIdx()) {
            code.mov(code.ABI_PARAM2, vaddr);
        }
        code.MovCoreRef(code.ABI_PARAM1, CoreRef::Conf, u64(&conf));
        EmitAtomicStubCall(inst, bitsize, val, use_monitor, &AtomicSwapFallback<bitsize, write_cb, false>);

        code.L(*abort);
        code.call(fallback_stub);
        AddFastmemPatch(location, code.getCurr(), fallback_stub, *fastmem_marker, conf.recompile_on_exclusive_fastmem_failure);
        code.jmp(*end, code.T_NEAR);
    });

    code.L(*end);
    if (use_monitor) {
        EmitExclusiveUnlock(code, conf, mon_tmp, mon_tmp2.cvt32());
    }
    if (inst->HasUses()) {
        ctx.reg_alloc.DefineValue(code, inst, val);
    }
}

template<std::size_t bitsize, auto write_cb>
void A64EmitX64::EmitAtomicBitOp(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u8 op_kind = args[3].GetImmediateU8();  // 1 = CLR, 2 = EOR, 3 = SET
    const auto fastmem_marker = conf.fastmem_exclusive_access ? ShouldFastmem(ctx, inst) : std::nullopt;

    if (!fastmem_marker) {
        ctx.reg_alloc.HostCall(code, inst->HasUses() ? inst : nullptr, {}, args[1], args[2]);
        ctx.reg_alloc.AllocStackSpace(code, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], code.ABI_PARAM3);
        code.mov(qword[rsp + ABI_SHADOW_SPACE + 8], u32(op_kind));
        EmitAtomicHostCall(ctx, inst, bitsize, &AtomicBitOpFallback<bitsize, write_cb, true>);
        return;
    }

    const bool need_old = inst->HasUses();
    if (need_old) {
        // Reserve RAX before allocating vaddr/operand/scratches so none can lock RAX first.
        ctx.reg_alloc.ScratchGpr(code, HostLoc::RAX);
    }
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(code, args[1]);
    const Xbyak::Reg64 operand = ctx.reg_alloc.UseGpr(code, args[2]);
    const Xbyak::Reg64 tmp = (need_old || op_kind == 1) ? ctx.reg_alloc.ScratchGpr(code) : Xbyak::Reg64{-1};
    const bool use_monitor = !conf.HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor) && conf.global_monitor != nullptr;
    const Xbyak::Reg64 mon_tmp = use_monitor ? ctx.reg_alloc.ScratchGpr(code) : Xbyak::Reg64{-1};
    const Xbyak::Reg64 mon_tmp2 = use_monitor ? ctx.reg_alloc.ScratchGpr(code) : Xbyak::Reg64{-1};
    const std::optional<Xbyak::Reg64> fastmem_tmp =
        use_monitor ? std::optional<Xbyak::Reg64>{mon_tmp}
                    : (conf.fastmem_address_space_bits < 64 ? std::optional<Xbyak::Reg64>{ctx.reg_alloc.ScratchGpr(code)}
                                                            : std::nullopt);

    code.mov(code.byte[code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
    if (use_monitor) {
        EmitExclusiveLock(code, conf, mon_tmp, mon_tmp2.cvt32());
        EmitExclusiveTestAndClear(code, conf, vaddr, mon_tmp, mon_tmp2);
    }

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();
    bool require_abort_handling = false;
    const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling, fastmem_tmp);

    if (!need_old) {
        if (op_kind == 1) {
            if constexpr (bitsize == 64) {
                code.mov(tmp, operand);
                code.not_(tmp);
            } else {
                code.mov(tmp.cvt32(), operand.cvt32());
                code.not_(tmp.cvt32());
            }
        }
        const Xbyak::Reg64 src = op_kind == 1 ? tmp : operand;
        const auto location = code.getCurr();
        code.lock();
        if (op_kind == 1) {
            switch (bitsize) {
            case 8: code.and_(code.byte[dest_ptr], src.cvt8()); break;
            case 16: code.and_(word[dest_ptr], src.cvt16()); break;
            case 32: code.and_(dword[dest_ptr], src.cvt32()); break;
            case 64: code.and_(qword[dest_ptr], src); break;
            default: UNREACHABLE();
            }
        } else if (op_kind == 2) {
            switch (bitsize) {
            case 8: code.xor_(code.byte[dest_ptr], src.cvt8()); break;
            case 16: code.xor_(word[dest_ptr], src.cvt16()); break;
            case 32: code.xor_(dword[dest_ptr], src.cvt32()); break;
            case 64: code.xor_(qword[dest_ptr], src); break;
            default: UNREACHABLE();
            }
        } else {
            switch (bitsize) {
            case 8: code.or_(code.byte[dest_ptr], src.cvt8()); break;
            case 16: code.or_(word[dest_ptr], src.cvt16()); break;
            case 32: code.or_(dword[dest_ptr], src.cvt32()); break;
            case 64: code.or_(qword[dest_ptr], src); break;
            default: UNREACHABLE();
            }
        }

        ctx.deferred_emits.emplace_back([=, this] {
            const auto fallback_stub = code.getCurr<void (*)()>();
            ABI_PushCallerSaveRegistersAndAdjustStack(code);
            code.sub(rsp, 16 + ABI_SHADOW_SPACE);
            code.mov(qword[rsp + ABI_SHADOW_SPACE], operand);
            code.mov(qword[rsp + ABI_SHADOW_SPACE + 8], u32(op_kind));
            if (vaddr.getIdx() != code.ABI_PARAM2.getIdx()) {
                code.mov(code.ABI_PARAM2, vaddr);
            }
            code.MovCoreRef(code.ABI_PARAM1, CoreRef::Conf, u64(&conf));
            EmitAtomicStubCall(inst, bitsize, std::nullopt, use_monitor, &AtomicBitOpFallback<bitsize, write_cb, false>);

            code.L(*abort);
            code.call(fallback_stub);
            AddFastmemPatch(location, code.getCurr(), fallback_stub, *fastmem_marker, conf.recompile_on_exclusive_fastmem_failure);
            code.jmp(*end, code.T_NEAR);
        });

        code.L(*end);
        if (use_monitor) {
            EmitExclusiveUnlock(code, conf, mon_tmp, mon_tmp2.cvt32());
        }
        return;
    }

    const auto loc_read = code.getCurr();
    switch (bitsize) {
    case 8: code.movzx(eax, code.byte[dest_ptr]); break;
    case 16: code.movzx(eax, word[dest_ptr]); break;
    case 32: code.mov(eax, dword[dest_ptr]); break;
    case 64: code.mov(rax, qword[dest_ptr]); break;
    default: UNREACHABLE();
    }

    SharedLabel retry = ctx.GenSharedLabel(), retry_check = ctx.GenSharedLabel();
    code.L(*retry);
    if (op_kind == 1) {
        if (code.HasHostFeature(HostFeature::BMI1)) {
            if constexpr (bitsize == 64) {
                code.andn(tmp, operand, rax);
            } else {
                code.andn(tmp.cvt32(), operand.cvt32(), eax);
            }
        } else {
            if constexpr (bitsize == 64) {
                code.mov(tmp, operand);
                code.not_(tmp);
                code.and_(tmp, rax);
            } else {
                code.mov(tmp.cvt32(), operand.cvt32());
                code.not_(tmp.cvt32());
                code.and_(tmp.cvt32(), eax);
            }
        }
    } else if (op_kind == 2) {
        if constexpr (bitsize == 64) {
            code.mov(tmp, rax);
            code.xor_(tmp, operand);
        } else {
            code.mov(tmp.cvt32(), eax);
            code.xor_(tmp.cvt32(), operand.cvt32());
        }
    } else {
        if constexpr (bitsize == 64) {
            code.mov(tmp, rax);
            code.or_(tmp, operand);
        } else {
            code.mov(tmp.cvt32(), eax);
            code.or_(tmp.cvt32(), operand.cvt32());
        }
    }

    const auto loc_cas = code.getCurr();
    code.lock();
    switch (bitsize) {
    case 8: code.cmpxchg(code.byte[dest_ptr], tmp.cvt8()); break;
    case 16: code.cmpxchg(word[dest_ptr], tmp.cvt16()); break;
    case 32: code.cmpxchg(dword[dest_ptr], tmp.cvt32()); break;
    case 64: code.cmpxchg(qword[dest_ptr], tmp); break;
    default: UNREACHABLE();
    }
    code.jnz(*retry_check, code.T_NEAR);
    if constexpr (bitsize < 32) {
        code.ZeroExtendFrom(bitsize, rax);
    }

    ctx.deferred_emits.emplace_back([=, this] {
        code.L(*retry_check);
        code.cmp(dword[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], u32(0));
        code.je(*retry, code.T_NEAR);
        if (use_monitor) {
            EmitExclusiveUnlock(code, conf, rax, ecx);
        }
        EmitAtomicNotRetired(inst);

        const auto fallback_stub = code.getCurr<void (*)()>();
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
        code.sub(rsp, 16 + ABI_SHADOW_SPACE);
        code.mov(qword[rsp + ABI_SHADOW_SPACE], operand);
        code.mov(qword[rsp + ABI_SHADOW_SPACE + 8], u32(op_kind));
        if (vaddr.getIdx() != code.ABI_PARAM2.getIdx()) {
            code.mov(code.ABI_PARAM2, vaddr);
        }
        code.MovCoreRef(code.ABI_PARAM1, CoreRef::Conf, u64(&conf));
        EmitAtomicStubCall(inst, bitsize, rax, use_monitor, &AtomicBitOpFallback<bitsize, write_cb, false>);

        code.L(*abort);
        code.call(fallback_stub);
        const auto resume = code.getCurr();
        AddFastmemPatch(loc_read, resume, fallback_stub, *fastmem_marker, conf.recompile_on_exclusive_fastmem_failure);
        AddFastmemPatch(loc_cas, resume, fallback_stub, *fastmem_marker, conf.recompile_on_exclusive_fastmem_failure);
        code.jmp(*end, code.T_NEAR);
    });

    code.L(*end);
    if (use_monitor) {
        EmitExclusiveUnlock(code, conf, mon_tmp, mon_tmp2.cvt32());
    }
    ctx.reg_alloc.DefineValue(code, inst, rax);
}

void A64EmitX64::EmitA64AtomicCAS8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicCAS<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicCAS16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicCAS<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicCAS32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicCAS<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicCAS64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicCAS<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicAdd8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicAdd<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicAdd16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicAdd<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicAdd32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicAdd<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicAdd64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicAdd<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicSwap8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicSwap<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicSwap16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicSwap<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicSwap32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicSwap<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicSwap64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicSwap<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicBitOp8(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicBitOp<8, &A64::UserCallbacks::MemoryWriteExclusive8>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicBitOp16(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicBitOp<16, &A64::UserCallbacks::MemoryWriteExclusive16>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicBitOp32(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicBitOp<32, &A64::UserCallbacks::MemoryWriteExclusive32>(ctx, inst);
}

void A64EmitX64::EmitA64AtomicBitOp64(A64EmitContext& ctx, IR::Inst* inst) {
    EmitAtomicBitOp<64, &A64::UserCallbacks::MemoryWriteExclusive64>(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void A64EmitX64::EmitMemoryReadDisp(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const s32 disp = static_cast<s32>(args[2].GetImmediateU32());
    const auto fastmem_marker = conf.fastmem_address_space_bits == 64 ? ShouldFastmem(ctx, inst) : std::nullopt;

    if (!conf.page_table && !fastmem_marker) {
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.HostCall(code, nullptr, {}, args[1]);
            code.lea(code.ABI_PARAM2, ptr[code.ABI_PARAM2 + disp]);
            code.CallFunction(memory_read_128);
            ctx.reg_alloc.DefineValue(code, inst, xmm1);
        } else {
            ctx.reg_alloc.HostCall(code, inst, {}, args[1]);
            code.lea(code.ABI_PARAM2, ptr[code.ABI_PARAM2 + disp]);
            code.mov(code.ABI_PARAM3.cvt32(), bitsize / CHAR_BIT);
            Devirtualize<callback>(conf.callbacks).EmitCall(code);
            code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();

    if (fastmem_marker) {
        const Xbyak::Reg64 base = ctx.reg_alloc.UseGpr(code, args[1]);
        const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm(code).getIdx() : ctx.reg_alloc.ScratchGpr(code).getIdx();
        const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, r13 + base + disp, false);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            const auto fallback_stub = code.getCurr<void (*)()>();
            if (flags_opt) {
                code.pushfq();
                code.sub(rsp, 8);
            }
            if constexpr (bitsize == 128) {
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
                code.lea(code.ABI_PARAM2, ptr[base + disp]);
                code.call(memory_read_128);
                if (value_idx != 1) {
                    code.movaps(Xbyak::Xmm{value_idx}, xmm1);
                }
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(value_idx));
            } else {
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                code.lea(code.ABI_PARAM2, ptr[base + disp]);
                code.mov(code.ABI_PARAM3.cvt32(), bitsize / CHAR_BIT);
                Devirtualize<callback>(conf.callbacks).EmitCall(code);
                if (value_idx != code.ABI_RETURN.getIdx()) {
                    code.mov(Xbyak::Reg64{value_idx}, code.ABI_RETURN);
                }
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(value_idx));
                code.ZeroExtendFrom(bitsize, Xbyak::Reg64{value_idx});
            }
            if (flags_opt) {
                code.add(rsp, 8);
                code.popfq();
            }
            code.ret();

            code.L(*abort);
            code.call(fallback_stub);
            AddFastmemPatch(location, code.getCurr(), fallback_stub, *fastmem_marker, conf.recompile_on_fastmem_failure);
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });

        code.L(*end);
        if (ctx.flags_opt && !conf.check_halt_on_memory_access && !args[1].IsImmediate()) {
            ctx.host_flags_set_here = true;
        }
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.DefineValue(code, inst, Xbyak::Xmm{value_idx});
        } else {
            ctx.reg_alloc.DefineValue(code, inst, Xbyak::Reg64{value_idx});
        }
        return;
    }

    ASSERT(conf.page_table);
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseScratchGpr(code, args[1]);
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm(code).getIdx() : ctx.reg_alloc.ScratchGpr(code).getIdx();
    code.lea(vaddr, ptr[vaddr + disp]);
    const auto wrapped_fn = read_fallbacks[std::make_tuple(false, bitsize, vaddr.getIdx(), value_idx)];
    const auto src_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
    EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, false);

    ctx.deferred_emits.emplace_back([=, this, &ctx] {
        code.L(*abort);
        code.call(wrapped_fn);
        EmitCheckMemoryAbort(ctx, inst, end);
        code.jmp(*end, code.T_NEAR);
    });

    code.L(*end);
    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(code, inst, Xbyak::Reg64{value_idx});
    }
}

template<std::size_t bitsize, auto callback>
void A64EmitX64::EmitMemoryWriteDisp(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const s32 disp = static_cast<s32>(args[3].GetImmediateU32());
    const auto fastmem_marker = conf.fastmem_address_space_bits == 64 ? ShouldFastmem(ctx, inst) : std::nullopt;

    if (!conf.page_table && !fastmem_marker) {
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.Use(code, args[1], ABI_PARAM2);
            ctx.reg_alloc.Use(code, args[2], HostLoc::XMM1);
            ctx.reg_alloc.EndOfAllocScope();
            ctx.reg_alloc.HostCall(code, nullptr);
            code.lea(code.ABI_PARAM2, ptr[code.ABI_PARAM2 + disp]);
            code.CallFunction(memory_write_128);
        } else {
            ctx.reg_alloc.HostCall(code, nullptr, {}, args[1], args[2]);
            code.lea(code.ABI_PARAM2, ptr[code.ABI_PARAM2 + disp]);
            code.mov(code.ABI_PARAM4.cvt32(), bitsize / CHAR_BIT);
            Devirtualize<callback>(conf.callbacks).EmitCall(code);
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    SharedLabel abort = ctx.GenSharedLabel(), end = ctx.GenSharedLabel();

    if (fastmem_marker) {
        const Xbyak::Reg64 base = ctx.reg_alloc.UseGpr(code, args[1]);
        const int value_idx = bitsize == 128 ? ctx.reg_alloc.UseXmm(code, args[2]).getIdx() : ctx.reg_alloc.UseGpr(code, args[2]).getIdx();
        const auto location = EmitWriteMemoryMov<bitsize>(code, r13 + base + disp, value_idx, false);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            const auto fallback_stub = code.getCurr<void (*)()>();
            if (flags_opt) {
                code.pushfq();
                code.sub(rsp, 8);
            }
            ABI_PushCallerSaveRegistersAndAdjustStack(code);
            if constexpr (bitsize == 128) {
                code.lea(code.ABI_PARAM2, ptr[base + disp]);
                if (value_idx != 1) {
                    code.movaps(xmm1, Xbyak::Xmm{value_idx});
                }
                code.call(memory_write_128);
            } else {
                code.sub(rsp, 16);
                code.mov(qword[rsp + 0], base);
                code.mov(qword[rsp + 8], Xbyak::Reg64{value_idx});
                code.mov(code.ABI_PARAM2, qword[rsp + 0]);
                code.lea(code.ABI_PARAM2, ptr[code.ABI_PARAM2 + disp]);
                code.mov(code.ABI_PARAM3, qword[rsp + 8]);
                code.add(rsp, 16);
                code.ZeroExtendFrom(bitsize, code.ABI_PARAM3);
                code.mov(code.ABI_PARAM4.cvt32(), bitsize / CHAR_BIT);
                Devirtualize<callback>(conf.callbacks).EmitCall(code);
            }
            ABI_PopCallerSaveRegistersAndAdjustStack(code);
            if (flags_opt) {
                code.add(rsp, 8);
                code.popfq();
            }
            code.ret();

            code.L(*abort);
            code.call(fallback_stub);
            AddFastmemPatch(location, code.getCurr(), fallback_stub, *fastmem_marker, conf.recompile_on_fastmem_failure);
            EmitCheckMemoryAbort(ctx, inst, end);
            code.jmp(*end, code.T_NEAR);
        });

        code.L(*end);
        if (ctx.flags_opt && !conf.check_halt_on_memory_access && !args[1].IsImmediate() &&
            (!args[2].IsImmediate() || inst->GetArg(2).GetImmediateAsU64() != 0)) {
            ctx.host_flags_set_here = true;
        }
        return;
    }

    ASSERT(conf.page_table);
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseScratchGpr(code, args[1]);
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.UseXmm(code, args[2]).getIdx() : ctx.reg_alloc.UseGpr(code, args[2]).getIdx();
    code.lea(vaddr, ptr[vaddr + disp]);
    const auto wrapped_fn = write_fallbacks[std::make_tuple(false, bitsize, vaddr.getIdx(), value_idx)];
    const auto dest_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
    EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, false);

    ctx.deferred_emits.emplace_back([=, this, &ctx] {
        code.L(*abort);
        code.call(wrapped_fn);
        EmitCheckMemoryAbort(ctx, inst, end);
        code.jmp(*end, code.T_NEAR);
    });

    code.L(*end);
}

void A64EmitX64::EmitA64ReadMemory8Disp(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryReadDisp<8, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory16Disp(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryReadDisp<16, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory32Disp(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryReadDisp<32, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory64Disp(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryReadDisp<64, &A64::UserCallbacks::MemoryRead>(ctx, inst);
}

void A64EmitX64::EmitA64ReadMemory128Disp(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryReadDisp<128, &A64::UserCallbacks::MemoryRead128>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory8Disp(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWriteDisp<8, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory16Disp(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWriteDisp<16, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory32Disp(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWriteDisp<32, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory64Disp(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWriteDisp<64, &A64::UserCallbacks::MemoryWrite>(ctx, inst);
}

void A64EmitX64::EmitA64WriteMemory128Disp(A64EmitContext& ctx, IR::Inst* inst) {
    EmitMemoryWriteDisp<128, &A64::UserCallbacks::MemoryWrite128>(ctx, inst);
}

void A64EmitX64::EmitCheckMemoryAbort(A64EmitContext&, IR::Inst* inst, Xbyak::Label* end) {
    if (!conf.check_halt_on_memory_access) {
        return;
    }

    Xbyak::Label skip;

    const A64::LocationDescriptor current_location{IR::LocationDescriptor{inst->GetArg(0).GetU64()}};

    code.test(dword[code.ABI_JIT_PTR + offsetof(A64JitState, halt_reason)], static_cast<u32>(HaltReason::MemoryAbort));
    if (end) {
        code.jz(*end, code.T_NEAR);
    } else {
        code.jz(skip, code.T_NEAR);
    }
    code.mov(rax, current_location.PC());
    code.mov(qword[code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
    code.ForceReturnFromRunCode();
    code.L(skip);
}

}  // namespace Dynarmic::Backend::X64
