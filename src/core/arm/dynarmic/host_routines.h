// SPDX-FileCopyrightText: Copyright 2026 Fritchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

namespace Core {
class System;
namespace Memory {
class Memory;
}
} // namespace Core

namespace Kernel {
class KProcess;
}

// Fritchii host routines: a few of the game's own functions answered by native code instead of
// their translated guest code. The JIT compiles a BRK in place of one word (MemoryReadCode,
// guest memory unchanged); the breakpoint calls OnBreakpoint inside the block (no exit from the
// run loop), which either answers the call (x0 the result, PC the return address or the
// function's own epilogue) or declines it (the replaced instruction's effect, if any, then the
// next instruction).
//
// Today: OoT's two zstd decodes (FRITCHII_HOST_ZSTD), on the host's libzstd. The built-in value
// is 0. The low 3 bits, after bit 0 is ignored:
//   0  off. The game's own decoder. Also 1: bit 0 does not answer whole buffers.
//   2  bit 1, stream decode on the host (main+0xF5C80 notes the frame, main+0xF5CD0 takes it):
//      a frame that its first chunk holds whole. A frame that goes on in a later chunk stays
//      on the game's code from its first byte. 3 is the same: bit 0 is ignored.
//   4  bit 2, stream verify: the host decodes a shadow of each frame it would answer, the
//      game's code does the call and writes, and the function's epilogue (main+0xF6084)
//      compares w0, the object's fields and every output byte, then the original ldp runs.
//      Mismatches must be 0. 5 is the same: bit 0 is ignored.
//   6  bits 1 and 2, stream verify (bit 2 does not answer the call). 7 is the same.
// Whole-buffer host writes stay off until a comparison at the guest's return exists. The host
// answers a stream call only when its whole result (output bytes, w0, the stream object's
// fields) is stored by one commit. Anything else is declined with no guest byte written, and
// the game's own decoder runs the call.
namespace Core::HostRoutines {

/// The registers of the core that reached a routine's entry (the JIT's state while the
/// breakpoint's callback runs).
class Registers {
public:
    virtual u64 Get(int index) const = 0;
    virtual void Set(int index, u64 value) = 0;
    virtual void SetPC(u64 pc) = 0;
    virtual u64 GetSP() const = 0;
    /// PSTATE as the JIT keeps it (NZCV in bits 31..28).
    virtual u32 GetPstate() const = 0;
    virtual void SetPstate(u32 value) = 0;

protected:
    ~Registers() = default;
};

/// Entries a process may have hooked, as an inclusive address range for the JIT's quick check
/// (first = last = 0: none; every routine is off, another game, or the debugger is on).
struct Sites {
    u64 first = 0;
    u64 last = 0;
};

/// Computed once per JIT callbacks object, once the process can be identified. False only while
/// the title is OoT and the main build id is not recorded yet: the JIT asks again later.
bool DecisionReady(Core::System& system, const Kernel::KProcess& process);

/// The hooked range for this process, or an empty range (every routine off, another game, or
/// the debugger is on).
Sites SitesFor(Core::System& system, const Kernel::KProcess& process);

/// The word the JIT compiles at `vaddr` (inside SitesFor's range): a BRK when `vaddr` is a
/// routine's entry whose code matches (checked once per process), else `instruction`.
u32 InstructionFor(Core::System& system, Kernel::KProcess& process, Core::Memory::Memory& memory,
                   u64 vaddr, u32 instruction);

/// What a breakpoint at one of our sites did.
enum class BreakResult {
    NotMine,      ///< not a host-routine BRK
    Done,         ///< answered or declined; PC is already the next instruction
    EpilogueLoad, ///< shadow compared (or skipped); run the original ldp x20, x19, [sp, #0x80]
};

/// A breakpoint at `pc`. NotMine leaves it to the caller's own breakpoint handling.
BreakResult OnBreakpoint(Core::System& system, Kernel::KProcess& process, Core::Memory::Memory& memory,
                         Registers& regs, u64 pc);

/// Verify mode (FRITCHII_HOST_ZSTD bit 2): differences between a shadow decode and what the
/// game's code did, since boot (must be 0; also in the log line).
u64 StreamVerifyMismatches();

} // namespace Core::HostRoutines
