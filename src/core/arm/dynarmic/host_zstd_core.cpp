// SPDX-FileCopyrightText: Copyright 2026 Fritchii
// SPDX-License-Identifier: GPL-3.0-or-later

// Host zstd (FRITCHII_HOST_ZSTD). See host_zstd_core.h.
//
// Why a decline is always exact: the game's code has not run past the hooked word, and the
// host has not stored a guest byte. The output and the stream object's fields are one commit.
// That commit probes every page twice and copies through those host pointers, or it copies
// nothing. A hole, a remap, or a backing alias with the input, the context or the dictionary
// declines before the first store.

#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#include <algorithm>
#include <cstring>
#include <new>

#include "core/arm/dynarmic/host_zstd_core.h"

namespace Core::HostRoutines::Zstd {
namespace {

/// a + b, false when it wraps.
bool AddTo(u64 a, u64 b, u64& out) {
    out = a + b;
    return out >= a;
}

/// [a, a + a_size) and [b, b + b_size) share a byte. A range that wraps reaches the top.
bool Overlaps(u64 a, u64 a_size, u64 b, u64 b_size) {
    if (a_size == 0 || b_size == 0) {
        return false;
    }
    const u64 a_last = a + a_size - 1 < a ? ~u64{0} : a + a_size - 1;
    const u64 b_last = b + b_size - 1 < b ? ~u64{0} : b + b_size - 1;
    return a <= b_last && b <= a_last;
}

template <typename T>
T Load(const u8* bytes, u64 offset) {
    T value;
    std::memcpy(&value, bytes + offset, sizeof(T));
    return value;
}

/// A per-thread buffer that grows without zero filling; given back when it got very large.
struct Scratch {
    std::unique_ptr<u8[]> data;
    std::size_t capacity = 0;

    u8* Get(std::size_t size) {
        if (size > capacity || data == nullptr) {
            data.reset();
            capacity = 0;
            data = std::make_unique_for_overwrite<u8[]>((std::max)(size, std::size_t{1}));
            capacity = (std::max)(size, std::size_t{1});
        }
        return data.get();
    }
    void Trim() {
        if (capacity > (64ULL << 20)) {
            data.reset();
            capacity = 0;
        }
    }
};

/// Trims both buffers on every way out of a call.
struct TrimOnExit {
    Scratch& a;
    Scratch& b;
    ~TrimOnExit() {
        a.Trim();
        b.Trim();
    }
};

struct DctxHolder {
    ZSTD_DCtx* z = ZSTD_createDCtx();
    ~DctxHolder() {
        ZSTD_freeDCtx(z);
    }
};

ZSTD_DCtx* ThreadDctx() {
    thread_local DctxHolder holder;
    return holder.z;
}

Decision Decline(const char* why) {
    Decision decision;
    decision.why = why;
    return decision;
}

Decision HostError(const char* why) {
    Decision decision = Decline(why);
    decision.host_error = true;
    return decision;
}

/// The ranges the game's decoder reads besides its input: its DDict and that DDict's content.
bool TouchesDict(const HostDict* dict, u64 guest, u64 dst, u64 size) {
    return dict != nullptr && (Overlaps(dst, size, guest, DictObjectBytes) ||
                               Overlaps(dst, size, dict->content, dict->size));
}

Decision CommitFailed() {
    Decision decision = Decline("the output or the stream fields are not stably writable");
    decision.write_failed = true;
    return decision;
}

/// One commit of every store. `protect` is what a decline must still find unchanged, including
/// ranges the commit itself updates: a store may cover its own virtual range.
bool CommitAll(GuestMemory& memory, const GuestMemory::Store* stores, std::size_t nstores,
               const GuestMemory::Protect* protect, std::size_t nprotect) {
    return memory.Commit(stores, nstores, protect, nprotect);
}

} // Anonymous namespace

// ------------------------------------------------------------------ the game's DDicts

HostDict::~HostDict() {
    ZSTD_freeDDict(dd);
}

std::shared_ptr<const HostDict> DictCache::Get(GuestMemory& memory, u64 guest, const char** why) {
    u64 end = 0;
    if (!AddTo(guest, DictObjectBytes, end) || !memory.IsMapped(guest, DictObjectBytes)) {
        *why = "the game's DDict is not readable";
        return nullptr;
    }
    // The whole object at once: its fields and its tables, as the game's decoder reads them.
    thread_local std::vector<u8> object;
    object.resize(DictObjectBytes);
    if (!memory.Read(guest, object.data(), object.size())) {
        *why = "the game's DDict is not readable";
        return nullptr;
    }
    const u64 content = Load<u64>(object.data(), DictContent);
    const u64 size = Load<u64>(object.data(), DictSize);
    const u32 id = Load<u32>(object.data(), DictId);
    const u32 entropy = Load<u32>(object.data(), DictEntropy);
    if (size == 0 || size > MaxDictBytes) {
        *why = "a dictionary of 0 bytes or over 64 MiB";
        return nullptr;
    }
    if (!AddTo(content, size, end) || !memory.IsMapped(content, size)) {
        *why = "the dictionary's content is not readable";
        return nullptr;
    }
    thread_local std::vector<u8> bytes;
    bytes.resize(static_cast<std::size_t>(size));
    if (!memory.Read(content, bytes.data(), bytes.size())) {
        *why = "the dictionary's content is not readable";
        return nullptr;
    }
    const u8* const tables = object.data() + DictTables;
    const std::size_t tables_size = DictTablesEnd - DictTables;

    {
        std::scoped_lock lock{m_mutex};
        for (auto it = m_dicts.begin(); it != m_dicts.end(); ++it) {
            const HostDict& dict = **it;
            if (dict.guest != guest) {
                continue;
            }
            // Every byte, not the pointers: a DDict rebuilt in place over other content of
            // the same size and ID, or content changed under the same DDict, is another
            // dictionary.
            if (dict.content == content && dict.size == size && dict.id == id &&
                dict.entropy == entropy &&
                std::memcmp(dict.tables.data(), tables, tables_size) == 0 &&
                std::memcmp(dict.bytes.data(), bytes.data(), bytes.size()) == 0) {
                return *it;
            }
            // Calls still using the old one keep it (shared_ptr).
            m_bytes -= dict.bytes.size();
            m_dicts.erase(it);
            break;
        }
    }

    auto dict = std::make_shared<HostDict>();
    dict->guest = guest;
    dict->content = content;
    dict->size = size;
    dict->id = id;
    dict->entropy = entropy;
    dict->tables.assign(tables, tables + tables_size);
    dict->bytes = bytes;
    dict->dd = ZSTD_createDDict_advanced(dict->bytes.data(), dict->bytes.size(), ZSTD_dlm_byRef,
                                         entropy != 0 ? ZSTD_dct_fullDict : ZSTD_dct_rawContent,
                                         ZSTD_defaultCMem);
    if (dict->dd == nullptr || ZSTD_getDictID_fromDDict(dict->dd) != id) {
        *why = "a dictionary libzstd does not take as the game's";
        return nullptr;
    }

    std::scoped_lock lock{m_mutex};
    ++m_builds;
    // Another thread may have added the same address meanwhile: newest wins.
    for (auto it = m_dicts.begin(); it != m_dicts.end(); ++it) {
        if ((*it)->guest == guest) {
            m_bytes -= (*it)->bytes.size();
            m_dicts.erase(it);
            break;
        }
    }
    while (!m_dicts.empty() &&
           (m_dicts.size() >= MaxEntries || m_bytes + dict->bytes.size() > MaxBytes)) {
        m_bytes -= m_dicts.front()->bytes.size();
        m_dicts.erase(m_dicts.begin());
    }
    m_dicts.push_back(dict);
    m_bytes += dict->bytes.size();
    return dict;
}

void DictCache::Clear() {
    std::scoped_lock lock{m_mutex};
    m_dicts.clear();
    m_bytes = 0;
}

std::size_t DictCache::Entries() {
    std::scoped_lock lock{m_mutex};
    return m_dicts.size();
}

// ------------------------------------------------------------------ whole-buffer decode

Decision DecodeFrames(GuestMemory& memory, const FramesCall& call, DictCache& dicts) {
    if (call.raw_dict != 0 || call.raw_dict_size != 0) {
        return Decline("a raw dictionary");
    }
    u64 format_at = 0;
    u32 format = 0;
    if (!AddTo(call.dctx, DctxFormat, format_at) || !memory.IsMapped(format_at, sizeof(u32)) ||
        !memory.Read(format_at, &format, sizeof(format))) {
        return Decline("the context is not readable");
    }
    if (format != 0) {
        return Decline("the context asks for another frame format");
    }
    if (call.size > MaxFrameInput || call.room > MaxFrameOutput) {
        return Decline("over 256 MiB in or 512 MiB out");
    }
    u64 end = 0;
    if (!AddTo(call.src, call.size, end) || !memory.IsMapped(call.src, call.size)) {
        return Decline("the input is not readable");
    }
    std::shared_ptr<const HostDict> dict;
    if (call.ddict != 0) {
        const char* why = "";
        if ((dict = dicts.Get(memory, call.ddict, &why)) == nullptr) {
            return Decline(why);
        }
    }
    ZSTD_DCtx* const z = ThreadDctx();
    if (z == nullptr) {
        return Decline("no libzstd context");
    }
    thread_local Scratch in_buffer;
    thread_local Scratch out_buffer;
    TrimOnExit trim{in_buffer, out_buffer};
    const std::size_t size = static_cast<std::size_t>(call.size);
    u8* const in = in_buffer.Get(size);
    if (size != 0 && !memory.Read(call.src, in, size)) {
        return Decline("the input is not readable");
    }
    // The host's buffer only needs the frames' content, not all the room the caller gave.
    const unsigned long long bound = ZSTD_decompressBound(in, size);
    if (bound == ZSTD_CONTENTSIZE_ERROR) {
        return HostError("damaged or truncated frames (the game's decoder answers)");
    }
    const std::size_t capacity =
        static_cast<std::size_t>((std::min<u64>)(call.room, static_cast<u64>(bound)));
    u8* const out = out_buffer.Get(capacity);
    const std::size_t result =
        dict != nullptr ? ZSTD_decompress_usingDDict(z, out, capacity, in, size, dict->dd)
                        : ZSTD_decompress_usingDict(z, out, capacity, in, size, nullptr, 0);
    if (ZSTD_isError(result)) {
        // The game's decoder gives its own error code and leaves its own partial output.
        return HostError("the host's decoder failed (the game's decoder answers)");
    }
    if (result > capacity) {
        return HostError("the host's decoder overran (the game's decoder answers)");
    }
    if (result != 0) {
        if (Overlaps(call.dst, result, call.src, call.size) ||
            Overlaps(call.dst, result, call.dctx, DctxBytes) ||
            TouchesDict(dict.get(), call.ddict, call.dst, result)) {
            return Decline("the output overlaps the input, the context or the dictionary");
        }
        if (!AddTo(call.dst, result, end) || !memory.IsMapped(call.dst, result)) {
            return Decline("the output is not writable");
        }
        const GuestMemory::Store store{call.dst, out, result};
        GuestMemory::Protect protect[4]{{call.src, call.size}, {call.dctx, DctxBytes}};
        std::size_t nprotect = 2;
        if (dict != nullptr) {
            protect[nprotect++] = {call.ddict, DictObjectBytes};
            protect[nprotect++] = {dict->content, dict->size};
        }
        // Nothing after a successful commit may throw or turn the call into a decline.
        if (!CommitAll(memory, &store, 1, protect, nprotect)) {
            return CommitFailed();
        }
    }
    Decision decision;
    decision.answered = true;
    decision.x0 = result;
    decision.out_bytes = result;
    return decision;
}

// ------------------------------------------------------------------ stream decode

Decision DecodeStreamFrame(GuestMemory& memory, const StreamCall& call, DictCache& dicts,
                           StreamExpect* shadow) {
    u64 end = 0;
    u8 object[StObjectBytes];
    if (!AddTo(call.object, StObjectBytes, end) || !memory.IsMapped(call.object, StObjectBytes) ||
        !memory.Read(call.object, object, sizeof(object))) {
        return Decline("the stream object is not readable");
    }
    if (Load<u8>(object, StState) != 2) {
        return Decline("the frame set-up did not leave state 2");
    }
    if (Load<s32>(object, StStaged) != 0) {
        // The game would begin this frame with those bytes: only its code does that.
        return Decline("staged bytes left from an earlier frame");
    }
    if (call.size < 1) {
        return Decline("no input");
    }
    if (static_cast<u64>(call.size) > MaxStreamInput) {
        return Decline("a chunk over 64 MiB");
    }
    const u64 dst0 = Load<u64>(object, StDst);
    const u32 room0 = Load<u32>(object, StRoom);
    const u32 left0 = Load<u32>(object, StLeft);
    const u64 context = Load<u64>(object, StContext);
    if (static_cast<s32>(room0) < 0) {
        // The game's decoder would get a room sign-extended to 64 bits.
        return Decline("a negative output room");
    }
    const std::size_t n = static_cast<std::size_t>(call.size);
    if (!AddTo(call.src, n, end) || !memory.IsMapped(call.src, n)) {
        return Decline("the input is not readable");
    }
    thread_local Scratch in_buffer;
    thread_local Scratch out_buffer;
    TrimOnExit trim{in_buffer, out_buffer};
    u8* const in = in_buffer.Get(n);
    if (!memory.Read(call.src, in, n)) {
        return Decline("the input is not readable");
    }
    if (ZSTD_isSkippableFrame(in, n) != 0) {
        return Decline("a skippable frame");
    }
    // Only a frame this chunk holds whole, up to its last byte. A frame that goes on in a
    // later chunk could not be handed back to the game's code once its first chunk was
    // answered (the game's context never saw that chunk), and input after the frame's end
    // takes the game's own error path.
    const std::size_t frame = ZSTD_findFrameCompressedSize(in, n);
    if (ZSTD_isError(frame) || frame != n) {
        return Decline("the frame is not whole in this chunk (the game's decoder runs it)");
    }
    const unsigned long long bound = ZSTD_decompressBound(in, n);
    if (bound == ZSTD_CONTENTSIZE_ERROR) {
        return HostError("damaged frame (the game's decoder answers)");
    }
    std::shared_ptr<const HostDict> dict;
    if (call.ddict != 0) {
        const char* why = "";
        if ((dict = dicts.Get(memory, call.ddict, &why)) == nullptr) {
            return Decline(why);
        }
    }
    ZSTD_DCtx* const z = ThreadDctx();
    if (z == nullptr) {
        return Decline("no libzstd context");
    }
    if (ZSTD_isError(ZSTD_decompressBegin_usingDDict(z, dict != nullptr ? dict->dd : nullptr))) {
        return Decline("libzstd refused to begin");
    }
    const std::size_t capacity = static_cast<std::size_t>(
        (std::min<u64>)({u64{room0}, static_cast<u64>(bound), MaxStreamOutput}));
    u8* const out = out_buffer.Get(capacity);

    // The game's loop: each piece the size the context asks for, straight from the chunk,
    // into the room left; the object's fields move with each piece as its code moves them.
    const u8* piece = in;
    std::size_t rest = n;
    std::size_t produced = 0;
    u64 dst = dst0;
    u32 room = room0;
    u32 left = left0;
    while (rest >= 1) {
        const std::size_t want = ZSTD_nextSrcSizeToDecompress(z);
        if (want == 0 || want > rest) {
            return HostError("the frame does not end at the chunk's end (the game's decoder runs it)");
        }
        const std::size_t result =
            ZSTD_decompressContinue(z, out + produced, capacity - produced, piece, want);
        if (ZSTD_isError(result)) {
            return HostError("the host's decoder failed (the game's decoder answers)");
        }
        if (result > capacity - produced) {
            return HostError("the host's decoder overran (the game's decoder answers)");
        }
        produced += result;
        piece += want;
        rest -= want;
        dst += static_cast<u64>(static_cast<s64>(static_cast<s32>(result)));
        room -= static_cast<u32>(result);
        left -= static_cast<u32>(result);
    }
    if (ZSTD_nextSrcSizeToDecompress(z) != 0) {
        return HostError("the frame does not end at the chunk's end (the game's decoder runs it)");
    }
    const u8 state = 4;
    const u32 w0 = left; // the game's code returns the bytes still to come

    if (Overlaps(dst0, produced, call.src, n) ||
        Overlaps(dst0, produced, call.object, StObjectBytes) ||
        Overlaps(dst0, produced, context, DctxBytes) ||
        Overlaps(dst0, produced, call.context, DctxBytes) ||
        TouchesDict(dict.get(), call.ddict, dst0, produced)) {
        return Decline("the output overlaps the input, the stream object, the context or the "
                       "dictionary");
    }
    if (!AddTo(dst0, produced, end) || !memory.IsMapped(dst0, produced)) {
        return Decline("the output is not writable");
    }

    if (shadow != nullptr) {
        shadow->object = call.object;
        shadow->w0 = w0;
        shadow->state = state;
        shadow->dst = dst;
        shadow->room = room;
        shadow->left = left;
        shadow->out_dst = dst0;
        shadow->out.assign(out, out + produced);
        return Decline("verify mode (the game's code writes; the host compares at its return)");
    }

    u8 fields[16];
    std::memcpy(fields + 0, &dst, sizeof(dst));
    std::memcpy(fields + 8, &room, sizeof(room));
    std::memcpy(fields + 12, &left, sizeof(left));
    // The output and both field updates are one commit. A failure stores none of them.
    GuestMemory::Store stores[3];
    std::size_t nstores = 0;
    if (produced != 0) {
        stores[nstores++] = {dst0, out, produced};
    }
    stores[nstores++] = {call.object + StDst, fields, sizeof(fields)};
    stores[nstores++] = {call.object + StState, &state, sizeof(state)};
    GuestMemory::Protect protect[6]{
        {call.src, n},
        {context, DctxBytes},
        {call.context, DctxBytes},
        {call.object, StObjectBytes},
    };
    std::size_t nprotect = 4;
    if (dict != nullptr) {
        protect[nprotect++] = {call.ddict, DictObjectBytes};
        protect[nprotect++] = {dict->content, dict->size};
    }
    if (!CommitAll(memory, stores, nstores, protect, nprotect)) {
        return CommitFailed();
    }
    Decision decision;
    decision.answered = true;
    decision.x0 = w0;
    decision.out_bytes = produced;
    return decision;
}

std::vector<Mismatch> CompareStream(GuestMemory& memory, u32 w0, const StreamExpect& expect) {
    std::vector<Mismatch> mismatches;
    if (w0 != expect.w0) {
        mismatches.push_back({"result (w0)", w0, expect.w0});
    }
    u8 object[StObjectBytes];
    if (!memory.Read(expect.object, object, sizeof(object))) {
        mismatches.push_back({"stream object not readable", expect.object, 0});
        return mismatches;
    }
    const u8 state = Load<u8>(object, StState);
    const u64 dst = Load<u64>(object, StDst);
    const u32 room = Load<u32>(object, StRoom);
    const u32 left = Load<u32>(object, StLeft);
    if (state != expect.state) {
        mismatches.push_back({"state", state, expect.state});
    }
    if (dst != expect.dst) {
        mismatches.push_back({"output pointer", dst, expect.dst});
    }
    if (room != expect.room) {
        mismatches.push_back({"output room", room, expect.room});
    }
    if (left != expect.left) {
        mismatches.push_back({"bytes still to come", left, expect.left});
    }
    if (!expect.out.empty()) {
        thread_local std::vector<u8> game;
        game.resize(expect.out.size());
        if (!memory.Read(expect.out_dst, game.data(), game.size())) {
            mismatches.push_back({"output not readable", expect.out_dst, 0});
        } else if (std::memcmp(game.data(), expect.out.data(), game.size()) != 0) {
            std::size_t at = 0;
            while (game[at] == expect.out[at]) {
                ++at;
            }
            mismatches.push_back({"output byte", expect.out_dst + at, expect.out[at]});
        }
    }
    return mismatches;
}

EpilogueResult RunStreamEpilogue(GuestMemory& memory, EpilogueRegs& regs, bool aborts, bool hooks,
                                 const StreamExpect* shadow, u64 shadow_sp, bool throw_on_compare) {
    EpilogueResult result;
    if (hooks && shadow != nullptr) {
        if (shadow_sp != regs.sp) {
            // A different call's shadow. The load below still runs.
            result.skipped = true;
        } else {
            try {
                if (throw_on_compare) {
                    throw std::bad_alloc();
                }
                result.mismatches = CompareStream(memory, static_cast<u32>(regs.x0), *shadow);
                result.compared = true;
            } catch (...) {
                result.skipped = true;
            }
        }
    }
    bool halted = false;
    const u64 first = memory.Load64(regs.sp + 0x80, aborts, &halted);
    const u64 second = memory.Load64(regs.sp + 0x88, aborts, &halted);
    regs.x20 = first;
    regs.x19 = second;
    regs.pc += 4;
    if (halted) {
        regs.halt = EpiloguePrefetchAbort;
    }
    return result;
}

} // namespace Core::HostRoutines::Zstd
