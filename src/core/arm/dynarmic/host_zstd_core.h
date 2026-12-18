// SPDX-FileCopyrightText: Copyright 2026 Fritchii
// SPDX-License-Identifier: GPL-3.0-or-later

// Host zstd (FRITCHII_HOST_ZSTD).
//
// The decisions that read and write guest memory, kept apart from the JIT
// so a unit test can feed them the same frames as a model of the game's code
// (src/tests/core/host_zstd.cpp). host_routines.cpp puts them behind the BRK sites.
//
// The rule every function here keeps: the host answers a call only when everything the game's
// code would leave (the output bytes, the result, the stream object's fields) is already known,
// and one commit has stored all of it. Otherwise it declines with no guest byte and no register
// changed, and the game's own decoder runs the call from its start.

#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

#include "common/common_types.h"

struct ZSTD_DDict_s;

namespace Core::HostRoutines::Zstd {

/// Guest memory as Core::Memory::Memory gives it.
class GuestMemory {
public:
    struct Store {
        u64 addr;
        const void* data;
        std::size_t size;
    };
    /// A range whose host bytes must not be the backing of a store, unless that store's own
    /// virtual range already covers it (the stream object's field update).
    struct Protect {
        u64 addr;
        u64 size;
    };

    /// Every page of [addr, addr + size) is mapped. A range that wraps is not. Size 0 is.
    virtual bool IsMapped(u64 addr, u64 size) = 0;
    /// ReadBlock: false when any page was unmapped (those bytes read as 0).
    virtual bool Read(u64 addr, void* out, std::size_t size) = 0;
    /// One 8-byte load as the JIT's memory callback. An unmapped address reads as 0. When
    /// `aborts` is set, an unmapped address also sets *halted (CheckMemoryAccess's PrefetchAbort).
    /// The load still returns: that halt is not Dynarmic's MemoryAbort bit, so the instruction
    /// is not cut short.
    virtual u64 Load64(u64 addr, bool aborts, bool* halted) = 0;
    /// Stores every range, or nothing. False: no guest byte was written. Pages are probed twice
    /// and the copies go through the host pointers from that probe, so a remap cannot redirect
    /// a store, and a hole cannot leave the mapped pages written.
    virtual bool Commit(const Store* stores, std::size_t nstores, const Protect* protect,
                        std::size_t nprotect) = 0;

protected:
    ~GuestMemory() = default;
};

/// Bit 0 of FRITCHII_HOST_ZSTD would answer whole-buffer decodes. Nothing compares those results
/// at the guest's return, so the bit is ignored: 1, 3, 5 and 7 do not write whole buffers.
constexpr u32 EffectiveHostZstdMode(u32 raw) {
    return raw & ~u32{1};
}

// The game's zstd 1.4 DDict: +0 its own buffer, +8 the content, +16 the size, +0x18..+0x6840
// the entropy tables it built, +0x6840 the dictID, +0x6844 whether the tables are present.
inline constexpr u64 DictContent = 0x8;
inline constexpr u64 DictSize = 0x10;
inline constexpr u64 DictTables = 0x18;
inline constexpr u64 DictTablesEnd = 0x6840;
inline constexpr u64 DictId = 0x6840;
inline constexpr u64 DictEntropy = 0x6844;
inline constexpr u64 DictObjectBytes = 0x6848;
inline constexpr u64 MaxDictBytes = 64ULL << 20;

// The game's ZSTD_DCtx: the frame format (0 zstd1, 1 magicless).
inline constexpr u64 DctxFormat = 0x7110;
/// More than the game's ZSTD_DCtx takes (zstd 1.4: the tables, then a 128 KiB literal
/// buffer). Output that might land in it is refused: a decline must find it as it was.
inline constexpr u64 DctxBytes = 0x40000;

// The game's stream object, as its code reads and writes it.
inline constexpr u64 StState = 0;     // u8: 1 start, 2 decoding, 3 failed, 4 done
inline constexpr u64 StDst = 8;       // u64: where the next output goes
inline constexpr u64 StRoom = 16;     // s32: output room left
inline constexpr u64 StLeft = 20;     // u32: content still to come (the result)
inline constexpr u64 StStageCap = 40; // s32: the staging buffer's size
inline constexpr u64 StStaged = 44;   // s32: bytes in the staging buffer
inline constexpr u64 StContext = 48;  // u64: the game's ZSTD_DCtx
inline constexpr u64 StObjectBytes = 56;

inline constexpr u64 MaxFrameInput = 256ULL << 20;
inline constexpr u64 MaxFrameOutput = 512ULL << 20;
inline constexpr u64 MaxStreamInput = 64ULL << 20;
inline constexpr u64 MaxStreamOutput = 512ULL << 20;

/// A game DDict as a libzstd one. Its content and tables are the bytes it was made from.
struct HostDict {
    u64 guest = 0;
    u64 content = 0;
    u64 size = 0;
    u32 id = 0;
    u32 entropy = 0;
    std::vector<u8> tables;
    std::vector<u8> bytes; ///< the content; `dd` refers to it (ZSTD_dlm_byRef)
    ZSTD_DDict_s* dd = nullptr;

    HostDict() = default;
    HostDict(const HostDict&) = delete;
    HostDict& operator=(const HostDict&) = delete;
    ~HostDict();
};

/// The game's DDicts seen so far. A hit needs every byte the game's decoder would use to be
/// the same as when the entry was made: the object's fields, its tables and its content.
class DictCache {
public:
    static constexpr std::size_t MaxEntries = 32;
    static constexpr std::size_t MaxBytes = 256ULL << 20;

    /// The DDict at `guest`, or null (the reason in *why): the caller declines.
    std::shared_ptr<const HostDict> Get(GuestMemory& memory, u64 guest, const char** why);
    void Clear();
    std::size_t Entries();
    u64 Builds() const {
        return m_builds;
    }

private:
    std::mutex m_mutex;
    std::vector<std::shared_ptr<const HostDict>> m_dicts; ///< newest last
    std::size_t m_bytes = 0;
    u64 m_builds = 0;
};

/// What the host did with a call.
struct Decision {
    bool answered = false;
    u64 x0 = 0;               ///< the result (answered)
    const char* why = "";     ///< the reason (declined)
    bool host_error = false;  ///< declined because the host's decoder failed (damaged input)
    bool write_failed = false; ///< declined: the commit could not store every byte, so it stored none
    u64 out_bytes = 0;
};

/// main+0xEB380's arguments: x0 the context, x1/x2 the output and its room, x3/x4 the input,
/// x5/x6 a raw dictionary, x7 the game's DDict or 0.
struct FramesCall {
    u64 dctx = 0;
    u64 dst = 0;
    u64 room = 0;
    u64 src = 0;
    u64 size = 0;
    u64 raw_dict = 0;
    u64 raw_dict_size = 0;
    u64 ddict = 0;
};

/// The whole-buffer decode. Answered: the output is written and x0 is the content size.
/// Declined: guest memory is as it was.
Decision DecodeFrames(GuestMemory& memory, const FramesCall& call, DictCache& dicts);

/// The stream loop right after the game's frame set-up: x19 the object, x20/w23 the chunk,
/// x21 the game's context, x22 its DDict or 0.
struct StreamCall {
    u64 object = 0;
    u64 src = 0;
    s32 size = 0;
    u64 context = 0;
    u64 ddict = 0;
};

/// What the game's code must leave after a stream call the host would answer.
struct StreamExpect {
    u64 object = 0;
    u32 w0 = 0;
    u8 state = 0;
    u64 dst = 0;
    u32 room = 0;
    u32 left = 0;
    u64 out_dst = 0;
    std::vector<u8> out;
};

/// One stream call. The host answers only a frame that this chunk holds whole (it ends at the
/// chunk's last byte) and that decodes without an error; any other call is declined with
/// nothing written. With `shadow`, nothing is ever written: when the host would answer,
/// *shadow is filled and the call is still declined (verify mode).
Decision DecodeStreamFrame(GuestMemory& memory, const StreamCall& call, DictCache& dicts,
                           StreamExpect* shadow);

struct Mismatch {
    const char* what;
    u64 game;
    u64 host;
};

/// Verify mode, at the stream function's return: what the game's code left (w0, the object's
/// fields, the output bytes) against the shadow. Empty when they are the same.
std::vector<Mismatch> CompareStream(GuestMemory& memory, u32 w0, const StreamExpect& expect);

/// PrefetchAbort (Dynarmic UserDefined6). CheckMemoryAccess requests this, not MemoryAbort, so
/// a translated LDP still finishes and the run loop stops afterwards.
inline constexpr u32 EpiloguePrefetchAbort = 0x20000000;

/// Registers the stream epilogue can see. The load overwrites x20 and x19.
struct EpilogueRegs {
    u64 x0 = 0;
    u64 x19 = 0;
    u64 x20 = 0;
    u64 sp = 0;
    u64 pc = 0;
    u32 pstate = 0;
    u32 halt = 0;
};

struct EpilogueResult {
    bool compared = false;
    bool skipped = false; ///< a shadow was not compared (wrong stack, or the compare threw)
    std::vector<Mismatch> mismatches;
};

/// The stream function's epilogue. `hooks` false is the original `ldp x20, x19, [sp, #0x80]`.
/// `hooks` true compares `shadow` when `shadow_sp` is this call's stack, then does that same
/// load. Registers, pc, flags and halt match the hooks-off load. Comparison never requests a halt.
/// `throw_on_compare` stands in for the compare allocating and failing: counted skipped, then the
/// load still runs.
EpilogueResult RunStreamEpilogue(GuestMemory& memory, EpilogueRegs& regs, bool aborts, bool hooks,
                                 const StreamExpect* shadow, u64 shadow_sp, bool throw_on_compare);

} // namespace Core::HostRoutines::Zstd
