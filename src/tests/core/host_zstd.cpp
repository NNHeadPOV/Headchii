// SPDX-FileCopyrightText: Copyright 2026 Fritchii
// SPDX-License-Identifier: GPL-3.0-or-later

// Host zstd (FRITCHII_HOST_ZSTD): the host's decisions against a model of the game's code.
//
// Each case runs the same guest memory twice. "Guest only" runs the model of the game's code
// (zstd decoding in place in guest memory, the stream function's loop as host_routines.cpp
// reads it from the game). "Host" runs what the JIT does with the hook on: the host's
// decision first, and the same model of the game's code whenever the host declines. The
// results (x0 / w0) and every byte of guest memory must then be the same.
//
// The model is not the game's own zstd 1.4 decoder: it proves the host's control flow
// (answer only when exact, decline with nothing changed, dictionary reuse, failed writes,
// verify at the return), not that zstd 1.4 and the host's libzstd agree on a valid frame.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <immintrin.h>

#include <catch2/catch_test_macros.hpp>

#define ZSTD_STATIC_LINKING_ONLY
#include <zdict.h>
#include <zstd.h>
#include <zstd_errors.h>

#include "core/arm/dynarmic/host_zstd_core.h"
#include "core/commit_piece.h"

namespace {

using namespace Core::HostRoutines::Zstd;

constexpr u64 PageSize = 0x1000;
constexpr u64 Base = 0x10000000;
constexpr u64 ArenaBytes = 16ULL << 20;

// Where things are in the test's guest memory.
constexpr u64 CtxAddr = Base + 0x000000;    // the game's context (DctxBytes)
constexpr u64 DictObj = Base + 0x080000;    // a game DDict object
constexpr u64 DictData = Base + 0x090000;   // its content
constexpr u64 SrcAddr = Base + 0x200000;    // input
constexpr u64 DstAddr = Base + 0x600000;    // output
constexpr u64 StreamObj = Base + 0x0F0000;  // a stream object
constexpr u64 StageAddr = Base + 0x100000;  // its staging buffer (the model's)
constexpr u64 StageCap = 0x40000;

/// Guest memory: pages that are mapped or not, with Memory::ReadBlock/WriteBlock's results.
class FakeMemory final : public GuestMemory {
public:
    FakeMemory()
        : bytes(ArenaBytes + PageSize, 0xCD), mapped(ArenaBytes / PageSize, true),
          backing(ArenaBytes / PageSize) {
        for (u32 i = 0; i < backing.size(); ++i) {
            backing[i] = i;
        }
        gpu_cached.assign(mapped.size(), false);
        gpu_stale.assign(mapped.size(), false);
    }

    bool IsMapped(u64 addr, u64 size) override {
        if (size == 0) {
            return true;
        }
        if (addr + size < addr || addr < Base || addr + size > Base + ArenaBytes) {
            return false;
        }
        for (u64 page = (addr - Base) / PageSize; page <= (addr + size - 1 - Base) / PageSize;
             ++page) {
            if (!mapped[page]) {
                return false;
            }
        }
        return true;
    }
    bool Read(u64 addr, void* out, std::size_t size) override {
        bool ok = true;
        for (std::size_t i = 0; i < size; ++i) {
            const u64 a = addr + i;
            if (!InArena(a) || !mapped[(a - Base) / PageSize]) {
                static_cast<u8*>(out)[i] = 0;
                ok = false;
            } else {
                static_cast<u8*>(out)[i] = bytes[a - Base];
            }
        }
        return ok;
    }
    u64 Load64(u64 addr, bool aborts, bool* halted) override {
        if (!IsMapped(addr, sizeof(u64))) {
            if (aborts && halted != nullptr) {
                *halted = true;
            }
            return 0;
        }
        return Get<u64>(addr);
    }
    bool Commit(const Store* stores, std::size_t nstores, const Protect* protect,
                std::size_t nprotect) override {
        if (unmap_on_commit != 0) {
            mapped[(unmap_on_commit - Base) / PageSize] = false;
            unmap_on_commit = 0;
        }
        // One stored page, as Memory::CommitWrites samples it. `cached` is the GPU type at
        // the probe. The copy below is CommitPieceWrite, the same order as that function.
        struct Dest {
            u8* ptr;
            const u8* src;
            std::size_t n;
            u64 vaddr;
            bool cached;
        };
        auto append_store = [&](const Store& store, std::vector<Dest>& out) -> bool {
            if (store.size == 0) {
                return true;
            }
            if (store.data == nullptr || !IsMapped(store.addr, store.size)) {
                return false;
            }
            const auto* src = static_cast<const u8*>(store.data);
            std::size_t done = 0;
            while (done < store.size) {
                const u64 a = store.addr + done;
                const std::size_t page_off = static_cast<std::size_t>((a - Base) % PageSize);
                const std::size_t n =
                    (std::min)(store.size - done, static_cast<std::size_t>(PageSize) - page_off);
                const u64 page = (a - Base) / PageSize;
                out.push_back(Dest{HostPtr(a), src + done, n, a,
                                   static_cast<bool>(gpu_cached[page])});
                done += n;
            }
            return true;
        };
        auto probe = [&](std::vector<Dest>& out_dest,
                         std::vector<std::tuple<u8*, std::size_t, u64, u64>>& out_keep) {
            out_dest.clear();
            out_keep.clear();
            for (std::size_t i = 0; i < nstores; ++i) {
                if (!append_store(stores[i], out_dest)) {
                    return false;
                }
            }
            for (std::size_t i = 0; i < nprotect; ++i) {
                if (protect[i].size == 0) {
                    continue;
                }
                std::vector<std::pair<u8*, std::size_t>> parts;
                if (!Append(protect[i].addr, protect[i].size, parts)) {
                    return false;
                }
                for (const auto& part : parts) {
                    out_keep.emplace_back(part.first, part.second, protect[i].addr, protect[i].size);
                }
            }
            return true;
        };
        std::vector<Dest> first;
        std::vector<Dest> second;
        std::vector<std::tuple<u8*, std::size_t, u64, u64>> keep;
        std::vector<std::tuple<u8*, std::size_t, u64, u64>> keep2;
        if (!probe(first, keep)) {
            return false;
        }
        if (remap_after_probe != 0) {
            const u64 page = (remap_after_probe - Base) / PageSize;
            backing[page] = static_cast<u32>(backing.size()); // the spare page
            remap_after_probe = 0;
        }
        if (!probe(second, keep2)) {
            return false;
        }
        if (first.size() != second.size()) {
            return false;
        }
        for (std::size_t i = 0; i < first.size(); ++i) {
            if (first[i].ptr != second[i].ptr || first[i].n != second[i].n ||
                first[i].vaddr != second[i].vaddr || first[i].cached != second[i].cached ||
                first[i].src != second[i].src) {
                return false;
            }
        }
        for (std::size_t s = 0; s < nstores; ++s) {
            for (std::size_t k = 0; k < nprotect; ++k) {
                if (protect[k].size == 0 ||
                    VirtOverlap(stores[s].addr, stores[s].size, protect[k].addr, protect[k].size)) {
                    continue;
                }
                if (HostOverlap(stores[s].addr, stores[s].size, protect[k].addr, protect[k].size)) {
                    return false;
                }
            }
        }
        auto snapshot = [&](u64 page) {
            const u8* p = HostPtr(Base + page * PageSize);
            gpu_image[page].assign(p, p + PageSize);
        };
        const auto in_arena = [](u64 addr) { return addr >= Base && addr < Base + ArenaBytes; };
        if (in_arena(cache_before_copy)) {
            const u64 page = (cache_before_copy - Base) / PageSize;
            if (!gpu_cached[page]) {
                snapshot(page);
                gpu_cached[page] = true;
                gpu_stale[page] = true;
            }
            cache_before_copy = 0;
        }
        raced_old.clear();
        for (const Dest& piece : first) {
            const u64 page = (piece.vaddr - Base) / PageSize;
            bool copied = false;
            Core::CommitPieceWrite(
                piece.cached, [&] { return static_cast<bool>(gpu_cached[page]); },
                [&] {
                    marks.push_back(RasterMark{piece.vaddr, piece.n, copied, piece.ptr[0]});
                },
                [&] {
                    if (in_arena(cache_during_copy) &&
                        (cache_during_copy - Base) / PageSize == page && !gpu_cached[page]) {
                        const u8* oldp = HostPtr(Base + page * PageSize);
                        raced_old.assign(oldp, oldp + PageSize);
                        snapshot(page);
                        gpu_cached[page] = true;
                        gpu_stale[page] = true;
                        cache_during_copy = 0;
                    }
                    std::memcpy(piece.ptr, piece.src, piece.n);
                    copied = true;
                },
                [&] {
                    if (gpu_cached[page]) {
                        snapshot(page);
                        gpu_stale[page] = false;
                    }
                });
        }
        if (!first.empty()) {
            ++writes;
        }
        return true;
    }

    static bool InArena(u64 a) {
        return a >= Base && a < Base + ArenaBytes;
    }
    u8* HostPtr(u64 addr) {
        const u64 page = (addr - Base) / PageSize;
        const u64 off = (addr - Base) % PageSize;
        return bytes.data() + static_cast<std::size_t>(backing[page]) * static_cast<std::size_t>(PageSize) +
               off;
    }
    bool Append(u64 addr, std::size_t size, std::vector<std::pair<u8*, std::size_t>>& out) {
        if (size == 0) {
            return true;
        }
        if (!IsMapped(addr, size)) {
            return false;
        }
        std::size_t done = 0;
        while (done < size) {
            const u64 a = addr + done;
            const std::size_t page_off = static_cast<std::size_t>((a - Base) % PageSize);
            const std::size_t n = (std::min)(size - done, static_cast<std::size_t>(PageSize) - page_off);
            out.emplace_back(HostPtr(a), n);
            done += n;
        }
        return true;
    }
    static bool VirtOverlap(u64 a, u64 a_size, u64 b, u64 b_size) {
        if (a_size == 0 || b_size == 0) {
            return false;
        }
        const u64 a_last = a + a_size - 1 < a ? ~u64{0} : a + a_size - 1;
        const u64 b_last = b + b_size - 1 < b ? ~u64{0} : b + b_size - 1;
        return a <= b_last && b <= a_last;
    }
    bool HostOverlap(u64 a, u64 a_size, u64 b, u64 b_size) const {
        if (a_size == 0 || b_size == 0) {
            return false;
        }
        for (u64 ao = 0; ao < a_size;) {
            const u64 aa = a + ao;
            const u64 a_off = (aa - Base) % PageSize;
            const u64 a_n = (std::min)(a_size - ao, PageSize - a_off);
            const u32 a_slot = backing[(aa - Base) / PageSize];
            for (u64 bo = 0; bo < b_size;) {
                const u64 bb = b + bo;
                const u64 b_off = (bb - Base) % PageSize;
                const u64 b_n = (std::min)(b_size - bo, PageSize - b_off);
                const u32 b_slot = backing[(bb - Base) / PageSize];
                if (a_slot == b_slot && a_off < b_off + b_n && b_off < a_off + a_n) {
                    return true;
                }
                bo += b_n;
            }
            ao += a_n;
        }
        return false;
    }
    u8* Ptr(u64 addr) {
        return bytes.data() + (addr - Base);
    }
    template <typename T>
    T Get(u64 addr) {
        T value;
        std::memcpy(&value, Ptr(addr), sizeof(T));
        return value;
    }
    template <typename T>
    void Put(u64 addr, T value) {
        std::memcpy(Ptr(addr), &value, sizeof(T));
    }
    void PutBytes(u64 addr, const std::vector<u8>& data) {
        std::memcpy(Ptr(addr), data.data(), data.size());
    }

    /// A GPU mark recorded for one stored piece. `after_copy` is set when the page was not
    /// cached until the copy itself (the mark runs after the bytes). `byte_at_mark` is the
    /// first stored byte at the moment the mark begins.
    struct RasterMark {
        u64 vaddr;
        std::size_t n;
        bool after_copy;
        u8 byte_at_mark;
    };

    void HoldGpuCache(u64 addr) {
        const u64 page = (addr - Base) / PageSize;
        const u8* p = HostPtr(Base + page * PageSize);
        gpu_image[page].assign(p, p + PageSize);
        gpu_cached[page] = true;
        gpu_stale[page] = true;
    }
    bool GpuCached(u64 addr) const {
        return gpu_cached[(addr - Base) / PageSize];
    }
    bool GpuStale(u64 addr) const {
        return gpu_stale[(addr - Base) / PageSize];
    }
    std::vector<u8> GpuImage(u64 addr) const {
        const auto found = gpu_image.find((addr - Base) / PageSize);
        return found == gpu_image.end() ? std::vector<u8>{} : found->second;
    }

    std::vector<u8> bytes;
    std::vector<bool> mapped;
    std::vector<u32> backing;
    std::vector<bool> gpu_cached;
    std::vector<bool> gpu_stale;
    std::map<u64, std::vector<u8>> gpu_image;
    std::vector<RasterMark> marks;
    std::vector<u8> raced_old;
    u64 unmap_on_commit = 0;
    u64 remap_after_probe = 0;
    /// After both probes agree, the GPU caches this page (old bytes) before the copy.
    u64 cache_before_copy = 0;
    /// During the copy of this page, before its bytes move, the GPU caches the old bytes.
    u64 cache_during_copy = 0;
    int writes = 0;
};

/// The emulator drops a guest store to an unmapped page: the model writes straight into the
/// arena, so unmapped pages are put back afterwards.
struct DropUnmappedStores {
    FakeMemory& memory;
    std::vector<std::pair<u64, std::vector<u8>>> saved;
    explicit DropUnmappedStores(FakeMemory& m) : memory{m} {
        for (u64 page = 0; page < memory.mapped.size(); ++page) {
            if (!memory.mapped[page]) {
                const u8* p = memory.bytes.data() + page * PageSize;
                saved.emplace_back(page, std::vector<u8>(p, p + PageSize));
            }
        }
    }
    ~DropUnmappedStores() {
        for (auto& [page, data] : saved) {
            std::memcpy(memory.bytes.data() + page * PageSize, data.data(), PageSize);
        }
    }
};

// ------------------------------------------------------------------ test data

std::vector<u8> Data(std::size_t size, u32 seed) {
    static const char* words[] = {"link ", "zelda ", "ocarina ", "time ", "deku ", "tree ",
                                  "kokiri ", "forest ", "temple ", "water ", "fire ", "shadow "};
    std::vector<u8> out;
    out.reserve(size);
    u32 x = seed * 2654435761U + 1;
    while (out.size() < size) {
        x = x * 1664525U + 1013904223U;
        if ((x >> 28) == 0) {
            out.push_back(static_cast<u8>(x >> 8)); // some noise
            continue;
        }
        const char* w = words[(x >> 16) % 12];
        for (; *w != 0 && out.size() < size; ++w) {
            out.push_back(static_cast<u8>(*w));
        }
    }
    return out;
}

std::vector<u8> Compress(const std::vector<u8>& data, const std::vector<u8>& dict = {},
                         bool checksum = true, bool content_size = true) {
    ZSTD_CCtx* c = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, 6);
    ZSTD_CCtx_setParameter(c, ZSTD_c_checksumFlag, checksum ? 1 : 0);
    ZSTD_CCtx_setParameter(c, ZSTD_c_contentSizeFlag, content_size ? 1 : 0);
    if (!dict.empty()) {
        ZSTD_CCtx_loadDictionary(c, dict.data(), dict.size());
    }
    std::vector<u8> out(ZSTD_compressBound(data.size()));
    std::size_t size = 0;
    if (content_size) {
        size = ZSTD_compress2(c, out.data(), out.size(), data.data(), data.size());
    } else {
        // A streamed frame: no content size in its header.
        ZSTD_inBuffer in{data.data(), data.size(), 0};
        ZSTD_outBuffer o{out.data(), out.size(), 0};
        while (ZSTD_compressStream2(c, &o, &in, ZSTD_e_end) != 0) {
        }
        size = o.pos;
    }
    ZSTD_freeCCtx(c);
    REQUIRE(!ZSTD_isError(size));
    out.resize(size);
    return out;
}

std::vector<u8> Skippable(std::size_t payload) {
    std::vector<u8> out(8 + payload, 0x5A);
    const u32 magic = ZSTD_MAGIC_SKIPPABLE_START;
    const u32 size = static_cast<u32>(payload);
    std::memcpy(out.data(), &magic, 4);
    std::memcpy(out.data() + 4, &size, 4);
    return out;
}

std::vector<u8> Cat(std::vector<u8> a, const std::vector<u8>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

/// A zstd dictionary with entropy tables (its own magic and ID).
const std::vector<u8>& FullDict() {
    static const std::vector<u8> dict = [] {
        std::vector<u8> samples;
        std::vector<std::size_t> sizes;
        for (u32 i = 0; i < 400; ++i) {
            const auto s = Data(600 + (i % 7) * 50, 100 + i % 13);
            samples.insert(samples.end(), s.begin(), s.end());
            sizes.push_back(s.size());
        }
        std::vector<u8> out(16 * 1024);
        const std::size_t size = ZDICT_trainFromBuffer(out.data(), out.size(), samples.data(),
                                                       sizes.data(), static_cast<unsigned>(sizes.size()));
        REQUIRE(!ZDICT_isError(size));
        out.resize(size);
        return out;
    }();
    return dict;
}

/// A game DDict object at DictObj over `content` at DictData. `tables` stands for the game's
/// own tables (any bytes: the host only compares them).
void PutGameDict(FakeMemory& m, const std::vector<u8>& content, bool entropy, u8 tables) {
    std::memset(m.Ptr(DictObj), 0, DictObjectBytes);
    m.Put<u64>(DictObj + DictContent, DictData);
    m.Put<u64>(DictObj + DictSize, content.size());
    std::memset(m.Ptr(DictObj + DictTables), tables, DictTablesEnd - DictTables);
    const u32 id = entropy ? ZDICT_getDictID(content.data(), content.size()) : 0;
    m.Put<u32>(DictObj + DictId, id);
    m.Put<u32>(DictObj + DictEntropy, entropy ? 1 : 0);
    m.PutBytes(DictData, content);
}

/// The game's own DDict (read from guest memory as its decoder would use it).
ZSTD_DDict* GameDDict(FakeMemory& m, u64 ddict) {
    if (ddict == 0) {
        return nullptr;
    }
    const u64 content = m.Get<u64>(ddict + DictContent);
    const u64 size = m.Get<u64>(ddict + DictSize);
    const bool entropy = m.Get<u32>(ddict + DictEntropy) != 0;
    return ZSTD_createDDict_advanced(m.Ptr(content), size, ZSTD_dlm_byRef,
                                     entropy ? ZSTD_dct_fullDict : ZSTD_dct_rawContent,
                                     ZSTD_defaultCMem);
}

// ------------------------------------------------------------------ whole-buffer model

/// main+0xEB380 as the game's code runs it: decompressMultiFrame in place.
u64 GuestFrames(FakeMemory& m, const FramesCall& call) {
    DropUnmappedStores drop{m};
    ZSTD_DCtx* z = ZSTD_createDCtx();
    ZSTD_DDict* dd = GameDDict(m, call.ddict);
    const std::size_t result =
        dd != nullptr
            ? ZSTD_decompress_usingDDict(z, m.Ptr(call.dst), call.room, m.Ptr(call.src), call.size, dd)
            : ZSTD_decompress_usingDict(z, m.Ptr(call.dst), call.room, m.Ptr(call.src), call.size,
                                        nullptr, 0);
    ZSTD_freeDDict(dd);
    ZSTD_freeDCtx(z);
    return result;
}

struct FramesRun {
    u64 x0 = 0;
    bool answered = false;
    Decision decision;
    FakeMemory memory;
};

FramesCall Call(const std::vector<u8>& frames, u64 room, u64 ddict = 0) {
    FramesCall call;
    call.dctx = CtxAddr;
    call.dst = DstAddr;
    call.room = room;
    call.src = SrcAddr;
    call.size = frames.size();
    call.ddict = ddict;
    return call;
}

/// Runs `call` guest only and with the host, from the same memory, and checks they agree.
FramesRun CheckFrames(const FakeMemory& start, const FramesCall& call, DictCache& cache) {
    FakeMemory guest = start;
    if (guest.unmap_on_commit != 0) {
        // The page goes away before the game's own decoder would write it too.
        guest.mapped[(guest.unmap_on_commit - Base) / PageSize] = false;
        guest.unmap_on_commit = 0;
        guest.remap_after_probe = 0;
    }
    const u64 guest_x0 = GuestFrames(guest, call);

    FramesRun run;
    run.memory = start;
    run.decision = DecodeFrames(run.memory, call, cache);
    if (run.decision.answered) {
        run.answered = true;
        run.x0 = run.decision.x0;
    } else {
        // Immediately, before the game's decoder runs: no byte of guest memory changed.
        CHECK(run.memory.bytes == start.bytes);
        run.x0 = GuestFrames(run.memory, call);
    }
    CHECK(run.x0 == guest_x0);
    CHECK(run.memory.bytes == guest.bytes);
    CHECK(run.memory.mapped == guest.mapped);
    return run;
}

FakeMemory FramesMemory(const std::vector<u8>& frames) {
    FakeMemory m;
    std::memset(m.Ptr(CtxAddr), 0, DctxBytes);
    m.Put<u32>(CtxAddr + DctxFormat, 0);
    m.PutBytes(SrcAddr, frames);
    return m;
}

// ------------------------------------------------------------------ stream model

/// The game's stream function as host_routines.cpp reads it: the set-up of a new frame, then
/// the loop over one chunk. The game's context is a libzstd one held per object.
struct GuestStream {
    std::map<u64, ZSTD_DCtx*> contexts;
    std::map<u64, ZSTD_DDict*> dictionaries;
    ~GuestStream() {
        for (auto& [_, z] : contexts) {
            ZSTD_freeDCtx(z);
        }
        for (auto& [_, d] : dictionaries) {
            ZSTD_freeDDict(d);
        }
    }
    ZSTD_DCtx* Context(u64 object) {
        auto& z = contexts[object];
        if (z == nullptr) {
            z = ZSTD_createDCtx();
        }
        return z;
    }

    /// The frame set-up (state 1): the header read, the context begun with the DDict.
    /// False: the call ends here with w0.
    bool SetUp(FakeMemory& m, u64 object, u64 src, s32 n, u64 ddict, s32& w0) {
        ZSTD_DCtx* z = Context(object);
        // libzstd keeps pointers into the DDict, so it stays until this model is destroyed.
        ZSTD_DDict*& held = dictionaries[ddict];
        if (held != nullptr) {
            ZSTD_freeDDict(held);
            held = nullptr;
        }
        held = GameDDict(m, ddict);
        const std::size_t begun = ZSTD_decompressBegin_usingDDict(z, held);
        ZSTD_frameHeader header{};
        if (ZSTD_isError(begun) || n < 1 ||
            ZSTD_getFrameHeader(&header, m.Ptr(src), static_cast<std::size_t>(n)) != 0) {
            m.Put<u8>(object + StState, 3);
            w0 = -1;
            return false;
        }
        m.Put<u32>(object + StLeft, static_cast<u32>(header.frameContentSize));
        m.Put<s32>(object + StStaged, 0);
        m.Put<u8>(object + StState, 2);
        return true;
    }

    /// The loop over one chunk (main+0xF5CD0 to the epilogue).
    s32 Loop(FakeMemory& m, u64 object, u64 src, s32 n) {
        DropUnmappedStores drop{m};
        ZSTD_DCtx* z = Context(object);
        const auto fail = [&](std::size_t result) -> s32 {
            m.Put<u8>(object + StState, 3);
            return ZSTD_getErrorCode(result) == ZSTD_error_dstSize_tooSmall ? -2 : -1;
        };
        const auto piece = [&](const u8* from, std::size_t want) -> std::size_t {
            const u64 dst = m.Get<u64>(object + StDst);
            const u32 room = m.Get<u32>(object + StRoom);
            const std::size_t capacity =
                static_cast<std::size_t>(static_cast<s64>(static_cast<s32>(room)));
            const std::size_t result = ZSTD_decompressContinue(z, m.Ptr(dst), capacity, from, want);
            if (!ZSTD_isError(result)) {
                m.Put<u64>(object + StDst, dst + static_cast<u64>(static_cast<s64>(static_cast<s32>(result))));
                m.Put<u32>(object + StRoom, room - static_cast<u32>(result));
                m.Put<u32>(object + StLeft, m.Get<u32>(object + StLeft) - static_cast<u32>(result));
            }
            return result;
        };
        while (n >= 1) {
            const std::size_t want = ZSTD_nextSrcSizeToDecompress(z);
            if (want == 0) {
                m.Put<u8>(object + StState, 3);
                return -3;
            }
            const s32 w = static_cast<s32>(want);
            const s32 staged = m.Get<s32>(object + StStaged);
            if (staged > 0) {
                const s32 take = (std::min)(w - staged, n);
                std::memcpy(m.Ptr(StageAddr + staged), m.Ptr(src), static_cast<std::size_t>(take));
                m.Put<s32>(object + StStaged, staged + take);
                src += static_cast<u64>(take);
                n -= take;
                if (staged + take < w) {
                    continue;
                }
                const std::size_t result = piece(m.Ptr(StageAddr), want);
                if (ZSTD_isError(result)) {
                    return fail(result);
                }
                m.Put<s32>(object + StStaged, 0);
                continue;
            }
            if (n < w) {
                if (m.Get<s32>(object + StStageCap) < w) {
                    m.Put<u8>(object + StState, 3);
                    return -1;
                }
                std::memcpy(m.Ptr(StageAddr), m.Ptr(src), static_cast<std::size_t>(n));
                m.Put<s32>(object + StStaged, n);
                break;
            }
            const std::size_t result = piece(m.Ptr(src), want);
            if (ZSTD_isError(result)) {
                return fail(result);
            }
            src += want;
            n -= w;
        }
        if (ZSTD_nextSrcSizeToDecompress(z) == 0) {
            m.Put<u8>(object + StState, 4);
        }
        return static_cast<s32>(m.Get<u32>(object + StLeft));
    }
};

/// One call of the stream function. `host`: the JIT's sites are on (the entry notes a new
/// frame, the loop site asks the host first). `shadow`: verify mode.
s32 RunStreamCall(FakeMemory& m, GuestStream& game, u64 src, s32 n, u64 ddict, bool host,
               DictCache* cache, Decision* decision_out = nullptr, bool* answered = nullptr) {
    if (answered != nullptr) {
        *answered = false;
    }
    const u8 state = m.Get<u8>(StreamObj + StState);
    if (state != 1 && state != 2) {
        return -1;
    }
    const bool new_frame = state == 1;
    if (new_frame) {
        s32 w0 = 0;
        if (!game.SetUp(m, StreamObj, src, n, ddict, w0)) {
            return w0;
        }
    }
    if (host && new_frame) {
        Core::HostRoutines::Zstd::StreamCall call;
        call.object = StreamObj;
        call.src = src;
        call.size = n;
        call.context = CtxAddr;
        call.ddict = ddict;
        const FakeMemory before = m;
        const Decision decision = DecodeStreamFrame(m, call, *cache, nullptr);
        if (decision_out != nullptr) {
            *decision_out = decision;
        }
        if (decision.answered) {
            if (answered != nullptr) {
                *answered = true;
            }
            return static_cast<s32>(static_cast<u32>(decision.x0));
        }
        CHECK(m.bytes == before.bytes);
    }
    return game.Loop(m, StreamObj, src, n);
}

FakeMemory StreamMemory(s32 room) {
    FakeMemory m;
    std::memset(m.Ptr(CtxAddr), 0, DctxBytes);
    std::memset(m.Ptr(StreamObj), 0, StObjectBytes);
    m.Put<u64>(StreamObj + StContext, CtxAddr);
    m.Put<s32>(StreamObj + StStageCap, static_cast<s32>(StageCap));
    m.Put<u64>(StreamObj + StDst, DstAddr);
    m.Put<s32>(StreamObj + StRoom, room);
    return m;
}

/// The game starts a new frame on the object.
void NewFrame(FakeMemory& m) {
    m.Put<u8>(StreamObj + StState, 1);
}

/// Feeds `stream` in chunks of `chunk` bytes to the guest only and to the host; every w0 and
/// all of memory must agree. Returns how many calls the host answered.
int CheckStream(const FakeMemory& start, const std::vector<u8>& stream, std::size_t chunk,
                u64 ddict, DictCache& cache, std::vector<s32>* results = nullptr) {
    FakeMemory guest = start;
    FakeMemory host = start;
    guest.PutBytes(SrcAddr, stream);
    host.PutBytes(SrcAddr, stream);
    GuestStream guest_game;
    GuestStream host_game;
    NewFrame(guest);
    NewFrame(host);
    int answered_calls = 0;
    for (std::size_t at = 0; at < stream.size(); at += chunk) {
        const s32 n = static_cast<s32>((std::min)(chunk, stream.size() - at));
        const s32 g = RunStreamCall(guest, guest_game, SrcAddr + at, n, ddict, false, nullptr);
        bool answered = false;
        const s32 h = RunStreamCall(host, host_game, SrcAddr + at, n, ddict, true, &cache, nullptr,
                                 &answered);
        answered_calls += answered ? 1 : 0;
        CHECK(h == g);
        if (results != nullptr) {
            results->push_back(g);
        }
        CHECK(host.bytes == guest.bytes);
        const u8 state = guest.Get<u8>(StreamObj + StState);
        if (state == 3) {
            break;
        }
        if (state == 4 && at + chunk < stream.size()) {
            // The next frame of the stream, on the same object.
            NewFrame(guest);
            NewFrame(host);
        }
    }
    return answered_calls;
}

} // Anonymous namespace

// ================================================================== whole-buffer

TEST_CASE("HostZstd: whole-buffer frames are answered byte for byte", "[host_zstd]") {
    DictCache cache;
    const auto data = Data(300 * 1024, 1); // three blocks
    const auto frame = Compress(data);
    SECTION("room exact") {
        auto run = CheckFrames(FramesMemory(frame), Call(frame, data.size()), cache);
        CHECK(run.answered);
        CHECK(run.x0 == data.size());
    }
    SECTION("room larger") {
        auto run = CheckFrames(FramesMemory(frame), Call(frame, data.size() + 100000), cache);
        CHECK(run.answered);
    }
    SECTION("frames, a skippable frame, a frame without its content size") {
        const auto a = Compress(Data(5000, 2));
        const auto b = Compress(Data(70000, 3), {}, false, false);
        const auto frames = Cat(Cat(a, Skippable(33)), b);
        auto run = CheckFrames(FramesMemory(frames), Call(frames, 80000), cache);
        CHECK(run.answered);
        CHECK(run.x0 == 75000);
    }
    SECTION("no input") {
        const std::vector<u8> none;
        auto run = CheckFrames(FramesMemory(none), Call(none, 100), cache);
        CHECK(run.answered);
        CHECK(run.x0 == 0);
    }
}

TEST_CASE("HostZstd: whole-buffer damage goes to the game's decoder", "[host_zstd]") {
    DictCache cache;
    const auto data = Data(200 * 1024, 4);
    const auto frame = Compress(data);
    SECTION("truncated") {
        const std::vector<u8> cut(frame.begin(), frame.end() - 7);
        auto run = CheckFrames(FramesMemory(cut), Call(cut, data.size()), cache);
        CHECK_FALSE(run.answered);
        CHECK(ZSTD_isError(run.x0));
    }
    SECTION("a flipped byte in a block") {
        auto bad = frame;
        bad[bad.size() / 2] ^= 0x40;
        auto run = CheckFrames(FramesMemory(bad), Call(bad, data.size()), cache);
        CHECK_FALSE(run.answered);
    }
    SECTION("a good frame, then a truncated one (the game leaves the first output)") {
        const auto second = Compress(Data(9000, 5));
        const auto frames = Cat(frame, std::vector<u8>(second.begin(), second.end() - 3));
        auto run = CheckFrames(FramesMemory(frames), Call(frames, data.size() + 9000), cache);
        CHECK_FALSE(run.answered);
        CHECK(ZSTD_isError(run.x0));
        // The game's decoder left the first frame's output; the host wrote nothing itself.
        CHECK(std::memcmp(run.memory.Ptr(DstAddr), data.data(), data.size()) == 0);
    }
    SECTION("room too small") {
        auto run = CheckFrames(FramesMemory(frame), Call(frame, data.size() - 1), cache);
        CHECK_FALSE(run.answered);
        CHECK(ZSTD_getErrorCode(run.x0) == ZSTD_error_dstSize_tooSmall);
    }
    SECTION("trailing bytes") {
        const auto frames = Cat(frame, std::vector<u8>{1, 2, 3});
        auto run = CheckFrames(FramesMemory(frames), Call(frames, data.size()), cache);
        CHECK_FALSE(run.answered);
    }
}

TEST_CASE("HostZstd: whole-buffer buffers the host cannot use exactly", "[host_zstd]") {
    DictCache cache;
    const auto data = Data(150 * 1024, 6);
    const auto frame = Compress(data);
    SECTION("a page of the output unmapped while the host writes") {
        auto m = FramesMemory(frame);
        m.unmap_on_commit = DstAddr + 0x8000;
        auto run = CheckFrames(m, Call(frame, data.size()), cache);
        CHECK_FALSE(run.answered);
        CHECK(run.decision.write_failed);
    }
    SECTION("the output unmapped from the start") {
        auto m = FramesMemory(frame);
        m.mapped[(DstAddr + 0x4000 - Base) / PageSize] = false;
        auto run = CheckFrames(m, Call(frame, data.size()), cache);
        CHECK_FALSE(run.answered);
        CHECK(run.memory.writes == 0);
    }
    SECTION("the output over the input (in place)") {
        auto m = FramesMemory(frame);
        auto call = Call(frame, data.size());
        call.dst = SrcAddr - 0x1000;
        auto run = CheckFrames(m, call, cache);
        CHECK_FALSE(run.answered);
    }
    SECTION("the output over the game's context") {
        auto m = FramesMemory(frame);
        auto call = Call(frame, data.size());
        call.dctx = DstAddr + 0x10000;
        std::memset(m.Ptr(call.dctx + DctxFormat), 0, 4);
        auto run = CheckFrames(m, call, cache);
        CHECK_FALSE(run.answered);
    }
    SECTION("a magicless context") {
        auto m = FramesMemory(frame);
        m.Put<u32>(CtxAddr + DctxFormat, 1);
        auto run = CheckFrames(m, Call(frame, data.size()), cache);
        CHECK_FALSE(run.answered);
    }
    SECTION("unreadable input") {
        auto m = FramesMemory(frame);
        m.mapped[(SrcAddr + 0x1000 - Base) / PageSize] = false;
        auto run = CheckFrames(m, Call(frame, data.size()), cache);
        CHECK_FALSE(run.answered);
    }
}

TEST_CASE("HostZstd: dictionaries", "[host_zstd]") {
    DictCache cache;
    SECTION("raw content") {
        const auto dict = Data(8000, 7);
        const auto data = Data(40000, 8);
        const auto frame = Compress(data, dict);
        auto m = FramesMemory(frame);
        PutGameDict(m, dict, false, 0x11);
        auto run = CheckFrames(m, Call(frame, data.size(), DictObj), cache);
        CHECK(run.answered);
    }
    SECTION("with entropy tables") {
        const auto& dict = FullDict();
        const auto data = Data(30000, 9);
        const auto frame = Compress(data, dict);
        auto m = FramesMemory(frame);
        PutGameDict(m, dict, true, 0x22);
        auto run = CheckFrames(m, Call(frame, data.size(), DictObj), cache);
        CHECK(run.answered);
    }
    SECTION("the review's case: the same DDict address, pointer, size, ID 0, tables, new bytes") {
        const auto dict_a = Data(8000, 10);
        auto dict_b = dict_a;
        for (std::size_t i = 0; i < dict_b.size(); i += 3) {
            dict_b[i] ^= 0x5C; // other history
        }
        const auto data = Cat(std::vector<u8>(dict_b.begin() + 1000, dict_b.begin() + 7000),
                              Data(20000, 11));
        const auto frame_a = Compress(data, dict_a, false); // no checksum to catch it
        const auto frame_b = Compress(data, dict_b, false);

        auto m = FramesMemory(frame_a);
        PutGameDict(m, dict_a, false, 0x33);
        auto first = CheckFrames(m, Call(frame_a, data.size(), DictObj), cache);
        REQUIRE(first.answered);
        REQUIRE(cache.Entries() == 1);

        // The game rebuilds a content-only DDict in place over new history bytes.
        auto m2 = FramesMemory(frame_b);
        PutGameDict(m2, dict_b, false, 0x33);
        // The old dictionary would decode frame_b without an error, to other bytes.
        {
            std::vector<u8> wrong(data.size());
            const std::size_t r = ZSTD_decompress_usingDict(ZSTD_createDCtx(), wrong.data(),
                                                            wrong.size(), frame_b.data(),
                                                            frame_b.size(), dict_a.data(),
                                                            dict_a.size());
            REQUIRE(!ZSTD_isError(r));
            REQUIRE(wrong != data);
        }
        const u64 builds = cache.Builds();
        auto second = CheckFrames(m2, Call(frame_b, data.size(), DictObj), cache);
        CHECK(second.answered);
        CHECK(cache.Builds() == builds + 1);
        CHECK(std::memcmp(second.memory.Ptr(DstAddr), data.data(), data.size()) == 0);

        // The same bytes again: the cached one is reused.
        auto third = CheckFrames(m2, Call(frame_b, data.size(), DictObj), cache);
        CHECK(third.answered);
        CHECK(cache.Builds() == builds + 1);
    }
    SECTION("the game's tables changed, same content") {
        const auto dict = Data(8000, 12);
        const auto data = Data(10000, 13);
        const auto frame = Compress(data, dict);
        auto m = FramesMemory(frame);
        PutGameDict(m, dict, false, 0x44);
        CheckFrames(m, Call(frame, data.size(), DictObj), cache);
        const u64 builds = cache.Builds();
        PutGameDict(m, dict, false, 0x45);
        CheckFrames(m, Call(frame, data.size(), DictObj), cache);
        CHECK(cache.Builds() == builds + 1);
    }
    SECTION("the wrong dictionary for the frame") {
        const auto& dict = FullDict();
        const auto data = Data(30000, 14);
        auto other = dict;
        const u32 id = ZDICT_getDictID(dict.data(), dict.size()) + 1;
        std::memcpy(other.data() + 4, &id, 4);
        const auto frame = Compress(data, dict);
        auto m = FramesMemory(frame);
        PutGameDict(m, other, true, 0x55);
        auto run = CheckFrames(m, Call(frame, data.size(), DictObj), cache);
        CHECK_FALSE(run.answered);
        CHECK(ZSTD_isError(run.x0));
    }
    SECTION("the output over the dictionary's content") {
        const auto dict = Data(8000, 15);
        const auto data = Data(10000, 16);
        const auto frame = Compress(data, dict);
        auto m = FramesMemory(frame);
        PutGameDict(m, dict, false, 0x66);
        auto call = Call(frame, data.size(), DictObj);
        call.dst = DictData + 100;
        auto run = CheckFrames(m, call, cache);
        CHECK_FALSE(run.answered);
    }
}

// ================================================================== stream

TEST_CASE("HostZstd: stream frames", "[host_zstd]") {
    DictCache cache;
    const auto data = Data(300 * 1024, 20);
    const auto frame = Compress(data);
    const auto start = StreamMemory(static_cast<s32>(data.size()));
    SECTION("whole in one chunk: answered") {
        std::vector<s32> results;
        CHECK(CheckStream(start, frame, frame.size(), 0, cache, &results) == 1);
        CHECK(results == std::vector<s32>{0});
    }
    SECTION("in many chunks: the game's code from the first byte") {
        CHECK(CheckStream(start, frame, 1000, 0, cache) == 0);
        REQUIRE(frame.size() > 2000);
        CHECK(CheckStream(start, frame, frame.size() / 2 + 1, 0, cache) == 0);
        CHECK(CheckStream(start, frame, frame.size() - 1, 0, cache) == 0);
    }
    SECTION("frames one after another on one object") {
        const auto a = Compress(Data(20000, 21));
        const auto b = Compress(Data(50000, 22));
        const auto c = Compress(Data(3000, 23), {}, true, false);
        // a and c whole in a chunk each, b in pieces.
        FakeMemory guest = StreamMemory(1 << 20);
        FakeMemory host = guest;
        GuestStream gg;
        GuestStream hg;
        const auto all = Cat(Cat(a, b), c);
        guest.PutBytes(SrcAddr, all);
        host.PutBytes(SrcAddr, all);
        struct Piece {
            std::size_t at, size;
            bool new_frame;
        };
        std::vector<Piece> pieces{{0, a.size(), true}};
        for (std::size_t at = 0; at < b.size(); at += 4096) {
            pieces.push_back({a.size() + at, (std::min<std::size_t>)(4096, b.size() - at), at == 0});
        }
        pieces.push_back({a.size() + b.size(), c.size(), true});
        int answered_calls = 0;
        for (const Piece& p : pieces) {
            if (p.new_frame) {
                NewFrame(guest);
                NewFrame(host);
            }
            const s32 g = RunStreamCall(guest, gg, SrcAddr + p.at, static_cast<s32>(p.size), 0, false, nullptr);
            bool answered = false;
            const s32 h = RunStreamCall(host, hg, SrcAddr + p.at, static_cast<s32>(p.size), 0, true,
                                     &cache, nullptr, &answered);
            answered_calls += answered ? 1 : 0;
            CHECK(g == h);
            CHECK(guest.bytes == host.bytes);
        }
        CHECK(answered_calls == 2);
        CHECK(std::memcmp(host.Ptr(DstAddr), Cat(Cat(Data(20000, 21), Data(50000, 22)), Data(3000, 23)).data(), 73000) == 0);
    }
    SECTION("a dictionary, then the review's stale case") {
        const auto dict_a = Data(8000, 24);
        auto dict_b = dict_a;
        for (std::size_t i = 0; i < dict_b.size(); i += 5) {
            dict_b[i] ^= 0x3A;
        }
        const auto plain = Cat(std::vector<u8>(dict_b.begin(), dict_b.begin() + 6000), Data(9000, 25));
        const auto frame_a = Compress(plain, dict_a, false);
        const auto frame_b = Compress(plain, dict_b, false);
        auto m = StreamMemory(static_cast<s32>(plain.size()));
        PutGameDict(m, dict_a, false, 0x77);
        CHECK(CheckStream(m, frame_a, frame_a.size(), DictObj, cache) == 1);
        PutGameDict(m, dict_b, false, 0x77);
        CHECK(CheckStream(m, frame_b, frame_b.size(), DictObj, cache) == 1);
    }
}

TEST_CASE("HostZstd: stream damage and buffers go to the game's code", "[host_zstd]") {
    DictCache cache;
    const auto data = Data(200 * 1024, 30);
    const auto frame = Compress(data);
    SECTION("a flipped byte") {
        auto bad = frame;
        bad[bad.size() / 3] ^= 0x10;
        std::vector<s32> results;
        CHECK(CheckStream(StreamMemory(static_cast<s32>(data.size())), bad, bad.size(), 0, cache,
                          &results) == 0);
        CHECK(results.back() < 0);
    }
    SECTION("input after the frame's end in the chunk (the game's -3)") {
        const auto more = Cat(frame, std::vector<u8>{0x28, 0xB5, 0x2F});
        std::vector<s32> results;
        CHECK(CheckStream(StreamMemory(static_cast<s32>(data.size())), more, more.size(), 0, cache,
                          &results) == 0);
        CHECK(results.back() == -3);
    }
    SECTION("room too small (the game's -2)") {
        std::vector<s32> results;
        CHECK(CheckStream(StreamMemory(static_cast<s32>(data.size() - 10)), frame, frame.size(), 0,
                          cache, &results) == 0);
        CHECK(results.back() == -2);
    }
    SECTION("a page of the output unmapped while the host writes") {
        auto m = StreamMemory(static_cast<s32>(data.size()));
        FakeMemory guest = m;
        guest.mapped[(DstAddr + 0x3000 - Base) / PageSize] = false;
        FakeMemory host = m;
        host.unmap_on_commit = DstAddr + 0x3000;
        guest.PutBytes(SrcAddr, frame);
        host.PutBytes(SrcAddr, frame);
        NewFrame(guest);
        NewFrame(host);
        GuestStream gg;
        GuestStream hg;
        const s32 g = RunStreamCall(guest, gg, SrcAddr, static_cast<s32>(frame.size()), 0, false, nullptr);
        Decision decision;
        bool answered = true;
        const s32 h = RunStreamCall(host, hg, SrcAddr, static_cast<s32>(frame.size()), 0, true, &cache,
                                 &decision, &answered);
        CHECK_FALSE(answered);
        CHECK(decision.write_failed);
        CHECK(g == h);
        CHECK(guest.bytes == host.bytes);
    }
    SECTION("the output over the chunk") {
        auto m = StreamMemory(static_cast<s32>(data.size()));
        m.Put<u64>(StreamObj + StDst, SrcAddr + 0x100);
        // (the model writes over its own input here; both runs do the same)
        CHECK(CheckStream(m, frame, frame.size(), 0, cache) == 0);
    }
    SECTION("a negative room") {
        auto m = StreamMemory(-1);
        Core::HostRoutines::Zstd::StreamCall call{StreamObj, SrcAddr, static_cast<s32>(frame.size()),
                                                   CtxAddr, 0};
        m.PutBytes(SrcAddr, frame);
        m.Put<u8>(StreamObj + StState, 2);
        const auto before = m.bytes;
        CHECK_FALSE(DecodeStreamFrame(m, call, cache, nullptr).answered);
        CHECK(m.bytes == before);
    }
}

// ================================================================== verify mode

TEST_CASE("HostZstd: verify compares at the return and never changes the call", "[host_zstd]") {
    DictCache cache;
    const auto data = Data(180 * 1024, 40);
    const auto frame = Compress(data);
    auto m = StreamMemory(static_cast<s32>(data.size()));
    m.PutBytes(SrcAddr, frame);
    NewFrame(m);
    GuestStream game;
    s32 w0 = 0;
    REQUIRE(game.SetUp(m, StreamObj, SrcAddr, static_cast<s32>(frame.size()), 0, w0));

    Core::HostRoutines::Zstd::StreamCall call{StreamObj, SrcAddr, static_cast<s32>(frame.size()),
                                               CtxAddr, 0};
    StreamExpect expect;
    const auto before = m.bytes;
    const Decision decision = DecodeStreamFrame(m, call, cache, &expect);
    CHECK_FALSE(decision.answered);
    CHECK(m.bytes == before); // the shadow writes nothing
    REQUIRE(expect.object == StreamObj);
    REQUIRE(expect.out.size() == data.size());

    // The game's code does the call.
    w0 = game.Loop(m, StreamObj, SrcAddr, static_cast<s32>(frame.size()));
    CHECK(CompareStream(m, static_cast<u32>(w0), expect).empty());

    SECTION("the last byte of the final chunk differs") {
        m.Ptr(DstAddr)[data.size() - 1] ^= 1;
        const auto mismatches = CompareStream(m, static_cast<u32>(w0), expect);
        REQUIRE(mismatches.size() == 1);
        CHECK(std::string{mismatches[0].what} == "output byte");
        CHECK(mismatches[0].game == DstAddr + data.size() - 1);
    }
    SECTION("the result differs, the fields the same") {
        const auto mismatches = CompareStream(m, static_cast<u32>(w0) ^ 0x80000000U, expect);
        REQUIRE(mismatches.size() == 1);
        CHECK(std::string{mismatches[0].what} == "result (w0)");
    }
    SECTION("a field differs") {
        m.Put<u32>(StreamObj + StLeft, 5);
        CHECK(CompareStream(m, static_cast<u32>(w0), expect).size() == 1);
    }
    SECTION("damaged input: no shadow, nothing written") {
        auto bad = frame;
        bad[bad.size() / 2] ^= 0x20;
        auto m2 = StreamMemory(static_cast<s32>(data.size()));
        m2.PutBytes(SrcAddr, bad);
        m2.Put<u8>(StreamObj + StState, 2);
        m2.Put<u32>(StreamObj + StLeft, static_cast<u32>(data.size()));
        StreamExpect none;
        const auto before2 = m2.bytes;
        Core::HostRoutines::Zstd::StreamCall call2{StreamObj, SrcAddr, static_cast<s32>(bad.size()),
                                                    CtxAddr, 0};
        CHECK_FALSE(DecodeStreamFrame(m2, call2, cache, &none).answered);
        CHECK(none.object == 0);
        CHECK(m2.bytes == before2);
    }
}

TEST_CASE("HostZstd: a declined commit stores nothing", "[host_zstd]") {
    DictCache cache;
    const auto data = Data(80 * 1024, 50);
    const auto frame = Compress(data);

    SECTION("a remap between the two probes leaves the old bytes") {
        auto m = FramesMemory(frame);
        const auto before = m.bytes;
        m.remap_after_probe = DstAddr + 0x1000;
        const Decision decision = DecodeFrames(m, Call(frame, data.size()), cache);
        CHECK_FALSE(decision.answered);
        CHECK(decision.write_failed);
        CHECK(decision.x0 == 0);
        CHECK(m.bytes == before);
    }
    SECTION("output backing that aliases the input is refused") {
        auto m = FramesMemory(frame);
        const auto before = m.bytes;
        const u64 out_page = (DstAddr - Base) / PageSize;
        const u64 in_page = (SrcAddr - Base) / PageSize;
        m.backing[out_page] = m.backing[in_page];
        const Decision decision = DecodeFrames(m, Call(frame, data.size()), cache);
        CHECK_FALSE(decision.answered);
        CHECK(decision.write_failed);
        CHECK(m.bytes == before);
    }
    SECTION("stream fields across a page boundary, each page refused in turn") {
        constexpr u64 Edge = Base + 0x0E1000 - 8;
        auto prepare = [&](FakeMemory& m) {
            std::memset(m.Ptr(CtxAddr), 0, DctxBytes);
            std::memset(m.Ptr(Edge), 0, StObjectBytes);
            m.Put<u32>(CtxAddr + DctxFormat, 0);
            m.Put<u64>(Edge + StContext, CtxAddr);
            m.Put<s32>(Edge + StStageCap, static_cast<s32>(StageCap));
            m.Put<u64>(Edge + StDst, DstAddr);
            m.Put<s32>(Edge + StRoom, static_cast<s32>(data.size()));
            m.Put<u32>(Edge + StLeft, static_cast<u32>(data.size()));
            m.Put<u8>(Edge + StState, 2);
            m.PutBytes(SrcAddr, frame);
        };
        StreamCall call{Edge, SrcAddr, static_cast<s32>(frame.size()), CtxAddr, 0};
        SECTION("the field page") {
            FakeMemory m;
            prepare(m);
            const auto before = m.bytes;
            m.unmap_on_commit = Base + 0x0E1000;
            const Decision decision = DecodeStreamFrame(m, call, cache, nullptr);
            CHECK_FALSE(decision.answered);
            CHECK(decision.x0 == 0);
            CHECK(m.bytes == before);
            CHECK(m.Get<u8>(Edge + StState) == 2);
        }
        SECTION("the state page") {
            FakeMemory m;
            prepare(m);
            const auto before = m.bytes;
            m.unmap_on_commit = Edge;
            const Decision decision = DecodeStreamFrame(m, call, cache, nullptr);
            CHECK_FALSE(decision.answered);
            CHECK(m.bytes == before);
        }
        SECTION("an output page") {
            FakeMemory m;
            prepare(m);
            const auto before = m.bytes;
            m.unmap_on_commit = DstAddr + PageSize;
            const Decision decision = DecodeStreamFrame(m, call, cache, nullptr);
            CHECK_FALSE(decision.answered);
            CHECK(m.bytes == before);
            CHECK(m.Get<u8>(Edge + StState) == 2);
        }
        SECTION("both pages mapped: output and fields land together") {
            FakeMemory m;
            prepare(m);
            const Decision decision = DecodeStreamFrame(m, call, cache, nullptr);
            CHECK(decision.answered);
            CHECK(decision.x0 == 0);
            CHECK(m.Get<u8>(Edge + StState) == 4);
            CHECK(std::memcmp(m.Ptr(DstAddr), data.data(), data.size()) == 0);
        }
    }
}

TEST_CASE("HostZstd: the return load matches hooks off", "[host_zstd]") {
    constexpr u64 Stack = Base + 0xA00000;
    auto arm = [](FakeMemory& m, u64 x20, u64 x19) {
        m.Put<u64>(Stack + 0x80, x20);
        m.Put<u64>(Stack + 0x88, x19);
    };
    auto regs = [] {
        EpilogueRegs r;
        r.x0 = 7;
        r.x19 = StreamObj;
        r.x20 = 0x20;
        r.sp = Stack;
        r.pc = 0x80004000;
        r.pstate = 0x60000000;
        return r;
    };
    auto same = [](const EpilogueRegs& a, const EpilogueRegs& b) {
        CHECK(a.x0 == b.x0);
        CHECK(a.x19 == b.x19);
        CHECK(a.x20 == b.x20);
        CHECK(a.sp == b.sp);
        CHECK(a.pc == b.pc);
        CHECK(a.pstate == b.pstate);
        CHECK(a.halt == b.halt);
    };
    StreamExpect shadow;
    shadow.object = StreamObj;
    shadow.w0 = 7;
    shadow.state = 4;
    shadow.dst = DstAddr;
    shadow.room = 1;
    shadow.left = 7;

    auto prepare = [&](FakeMemory& m) {
        std::memset(m.Ptr(StreamObj), 0, StObjectBytes);
        m.Put<u8>(StreamObj + StState, 4);
        m.Put<u64>(StreamObj + StDst, DstAddr);
        m.Put<u32>(StreamObj + StRoom, 1);
        m.Put<u32>(StreamObj + StLeft, 7);
        arm(m, 0x1111, 0x2222);
    };

    SECTION("a valid return") {
        FakeMemory off_m;
        FakeMemory on_m;
        prepare(off_m);
        prepare(on_m);
        EpilogueRegs off = regs();
        EpilogueRegs on = regs();
        const EpilogueResult hooks_off =
            RunStreamEpilogue(off_m, off, true, false, &shadow, Stack, false);
        const EpilogueResult hooks_on =
            RunStreamEpilogue(on_m, on, true, true, &shadow, Stack, false);
        CHECK_FALSE(hooks_off.compared);
        CHECK(hooks_on.compared);
        CHECK(hooks_on.mismatches.empty());
        same(on, off);
        CHECK(on.x20 == 0x1111);
        CHECK(on.x19 == 0x2222);
        CHECK(on.pc == 0x80004004);
        CHECK(on.halt == 0);
        CHECK(on.pstate == 0x60000000);
    }
    SECTION("no shadow") {
        FakeMemory off_m;
        FakeMemory on_m;
        prepare(off_m);
        prepare(on_m);
        EpilogueRegs off = regs();
        EpilogueRegs on = regs();
        RunStreamEpilogue(off_m, off, true, false, nullptr, 0, false);
        const EpilogueResult hooks_on = RunStreamEpilogue(on_m, on, true, true, nullptr, 0, false);
        CHECK_FALSE(hooks_on.compared);
        CHECK_FALSE(hooks_on.skipped);
        same(on, off);
    }
    SECTION("the wrong stack pointer") {
        FakeMemory off_m;
        FakeMemory on_m;
        prepare(off_m);
        prepare(on_m);
        EpilogueRegs off = regs();
        EpilogueRegs on = regs();
        RunStreamEpilogue(off_m, off, true, false, &shadow, Stack, false);
        const EpilogueResult hooks_on =
            RunStreamEpilogue(on_m, on, true, true, &shadow, Stack + 0x100, false);
        CHECK(hooks_on.skipped);
        CHECK_FALSE(hooks_on.compared);
        same(on, off);
    }
    SECTION("a bypassed epilogue leaves registers where they were") {
        FakeMemory m;
        prepare(m);
        const EpilogueRegs stayed = regs();
        const EpilogueRegs hooks_off = stayed;
        CHECK(stayed.pc == hooks_off.pc);
        CHECK(stayed.x19 == hooks_off.x19);
        CHECK(stayed.halt == hooks_off.halt);
        CHECK(m.Get<u64>(Stack + 0x80) == 0x1111);
    }
    SECTION("comparison memory is unreadable and does not halt") {
        FakeMemory off_m;
        FakeMemory on_m;
        prepare(off_m);
        prepare(on_m);
        shadow.out = {1, 2, 3};
        shadow.out_dst = DstAddr;
        on_m.mapped[(DstAddr - Base) / PageSize] = false;
        EpilogueRegs off = regs();
        EpilogueRegs on = regs();
        RunStreamEpilogue(off_m, off, true, false, &shadow, Stack, false);
        const EpilogueResult hooks_on =
            RunStreamEpilogue(on_m, on, true, true, &shadow, Stack, false);
        CHECK(hooks_on.compared);
        CHECK_FALSE(hooks_on.mismatches.empty());
        same(on, off);
        CHECK(on.halt == 0);
    }
    SECTION("the compare cannot allocate") {
        FakeMemory off_m;
        FakeMemory on_m;
        prepare(off_m);
        prepare(on_m);
        EpilogueRegs off = regs();
        EpilogueRegs on = regs();
        RunStreamEpilogue(off_m, off, false, false, &shadow, Stack, false);
        const EpilogueResult hooks_on =
            RunStreamEpilogue(on_m, on, false, true, &shadow, Stack, true);
        CHECK(hooks_on.skipped);
        CHECK_FALSE(hooks_on.compared);
        same(on, off);
    }
    SECTION("the saved pair is unmapped") {
        for (const bool aborts : {false, true}) {
            FakeMemory off_m;
            FakeMemory on_m;
            prepare(off_m);
            prepare(on_m);
            off_m.mapped[(Stack - Base) / PageSize] = false;
            on_m.mapped[(Stack - Base) / PageSize] = false;
            EpilogueRegs off = regs();
            EpilogueRegs on = regs();
            RunStreamEpilogue(off_m, off, aborts, false, &shadow, Stack, false);
            RunStreamEpilogue(on_m, on, aborts, true, &shadow, Stack, false);
            same(on, off);
            CHECK(on.x20 == 0);
            CHECK(on.x19 == 0);
            CHECK(on.pc == 0x80004004);
            CHECK(on.pstate == 0x60000000);
            CHECK(on.halt == (aborts ? EpiloguePrefetchAbort : 0));
        }
    }
}

TEST_CASE("HostZstd: whole-buffer host writes stay off", "[host_zstd]") {
    CHECK(EffectiveHostZstdMode(0) == 0);
    CHECK(EffectiveHostZstdMode(1) == 0);
    CHECK(EffectiveHostZstdMode(2) == 2);
    CHECK(EffectiveHostZstdMode(3) == 2);
    CHECK(EffectiveHostZstdMode(4) == 4);
    CHECK(EffectiveHostZstdMode(5) == 4);
    CHECK(EffectiveHostZstdMode(6) == 6);
    CHECK(EffectiveHostZstdMode(7) == 6);
}

namespace {

const FakeMemory::RasterMark* MarkFor(const FakeMemory& memory, u64 addr) {
    for (const auto& mark : memory.marks) {
        if (addr >= mark.vaddr && addr < mark.vaddr + mark.n) {
            return &mark;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("HostZstd: CommitPieceWrite marks a page the GPU caches during the copy", "[host_zstd]") {
    auto trace_of = [](bool sampled, bool cached_before, bool cache_in_copy) {
        bool cached = cached_before;
        std::string trace;
        Core::CommitPieceWrite(
            sampled, [&] { return cached; }, [&] { trace += "mark "; },
            [&] {
                trace += "copy ";
                if (cache_in_copy) {
                    cached = true;
                }
            },
            [&] { trace += "end "; });
        return trace;
    };
    // Already cached at the probe: mark, then store, then the after-store point.
    CHECK(trace_of(true, false, false) == "mark copy end ");
    // Cached after the probe and before this page's copy.
    CHECK(trace_of(false, true, false) == "mark copy end ");
    // Cached during the copy: the bytes land, then the same mark.
    CHECK(trace_of(false, false, true) == "copy mark end ");
    // Never cached: a plain store, no mark.
    CHECK(trace_of(false, false, false) == "copy ");
}

TEST_CASE("HostZstd: a commit marks GPU-cached pages the way a guest write does", "[host_zstd]") {
    constexpr u64 Pages = 4;
    const std::vector<u8> src(Pages * PageSize, 0xAB);
    const std::vector<u8> old_page(PageSize, 0xCD);
    const std::vector<u8> new_page(PageSize, 0xAB);
    auto store_at = [&](FakeMemory& memory) {
        GuestMemory::Store store{DstAddr, src.data(), src.size()};
        return memory.Commit(&store, 1, nullptr, 0);
    };

    SECTION("cached before the copy, during the copy, and not at all") {
        FakeMemory memory;
        memory.HoldGpuCache(DstAddr);
        memory.cache_before_copy = DstAddr + PageSize;
        memory.cache_during_copy = DstAddr + 2 * PageSize;
        REQUIRE(store_at(memory));
        CHECK(std::memcmp(memory.Ptr(DstAddr), src.data(), src.size()) == 0);

        const auto* sampled = MarkFor(memory, DstAddr);
        REQUIRE(sampled != nullptr);
        CHECK_FALSE(sampled->after_copy);
        CHECK(sampled->byte_at_mark == 0xCD);
        CHECK_FALSE(memory.GpuStale(DstAddr));
        CHECK(memory.GpuImage(DstAddr) == new_page);

        const auto* between = MarkFor(memory, DstAddr + PageSize);
        REQUIRE(between != nullptr);
        CHECK_FALSE(between->after_copy);
        CHECK(between->byte_at_mark == 0xCD);
        CHECK_FALSE(memory.GpuStale(DstAddr + PageSize));
        CHECK(memory.GpuImage(DstAddr + PageSize) == new_page);

        const auto* during = MarkFor(memory, DstAddr + 2 * PageSize);
        REQUIRE(during != nullptr);
        CHECK(during->after_copy);
        CHECK(during->byte_at_mark == 0xAB);
        CHECK(memory.raced_old == old_page);
        CHECK_FALSE(memory.GpuStale(DstAddr + 2 * PageSize));
        CHECK(memory.GpuImage(DstAddr + 2 * PageSize) == new_page);

        CHECK(MarkFor(memory, DstAddr + 3 * PageSize) == nullptr);
        CHECK_FALSE(memory.GpuCached(DstAddr + 3 * PageSize));
        CHECK(memory.marks.size() == 3);
    }
    SECTION("an unmap before the probes stores nothing and marks nothing") {
        FakeMemory memory;
        memory.HoldGpuCache(DstAddr);
        const auto image = memory.GpuImage(DstAddr);
        memory.unmap_on_commit = DstAddr;
        memory.cache_before_copy = DstAddr + PageSize;
        memory.cache_during_copy = DstAddr + PageSize;
        CHECK_FALSE(store_at(memory));
        CHECK(memory.marks.empty());
        CHECK(memory.GpuStale(DstAddr));
        CHECK(memory.GpuImage(DstAddr) == image);
        CHECK(memory.Ptr(DstAddr)[0] == 0xCD);
        CHECK_FALSE(memory.GpuCached(DstAddr + PageSize));
    }
    SECTION("a remap between the probes stores nothing and marks nothing") {
        FakeMemory memory;
        memory.remap_after_probe = DstAddr;
        memory.cache_before_copy = DstAddr;
        memory.cache_during_copy = DstAddr;
        CHECK_FALSE(store_at(memory));
        CHECK(memory.marks.empty());
        CHECK_FALSE(memory.GpuCached(DstAddr));
        CHECK(memory.Ptr(DstAddr)[0] == 0xCD);
    }
}

TEST_CASE("HostZstd: a stream answer marks a page the GPU caches during the write", "[host_zstd]") {
    DictCache cache;
    const auto data = Data(3 * PageSize, 9);
    const auto frame = Compress(data);
    FakeMemory memory = StreamMemory(static_cast<s32>(data.size()));
    memory.Put<u8>(StreamObj + StState, 2);
    memory.Put<u32>(StreamObj + StLeft, static_cast<u32>(data.size()));
    memory.PutBytes(SrcAddr, frame);
    memory.HoldGpuCache(DstAddr);
    memory.cache_during_copy = DstAddr + PageSize;
    StreamCall call{StreamObj, SrcAddr, static_cast<s32>(frame.size()), CtxAddr, 0};
    const Decision decision = DecodeStreamFrame(memory, call, cache, nullptr);
    INFO(decision.why);
    REQUIRE(decision.answered);
    CHECK(decision.x0 == 0);
    CHECK(memory.Get<u8>(StreamObj + StState) == 4);
    CHECK(std::memcmp(memory.Ptr(DstAddr), data.data(), data.size()) == 0);

    const auto* first = MarkFor(memory, DstAddr);
    REQUIRE(first != nullptr);
    CHECK_FALSE(first->after_copy);
    CHECK(first->byte_at_mark == 0xCD);
    CHECK_FALSE(memory.GpuStale(DstAddr));
    CHECK(memory.GpuImage(DstAddr) == std::vector<u8>(data.begin(), data.begin() + PageSize));

    const auto* during = MarkFor(memory, DstAddr + PageSize);
    REQUIRE(during != nullptr);
    CHECK(during->after_copy);
    CHECK(during->byte_at_mark == data[PageSize]);
    CHECK(memory.raced_old == std::vector<u8>(PageSize, 0xCD));
    CHECK_FALSE(memory.GpuStale(DstAddr + PageSize));
    CHECK(memory.GpuImage(DstAddr + PageSize) ==
          std::vector<u8>(data.begin() + PageSize, data.begin() + 2 * PageSize));

    CHECK(MarkFor(memory, DstAddr + 2 * PageSize) == nullptr);
    for (const auto& mark : memory.marks) {
        CHECK(mark.vaddr >= DstAddr);
        CHECK(mark.vaddr < DstAddr + data.size());
    }
}

/// The GPU side of the race: mark the page, a seq_cst bump, a fence, then read the bytes.
/// CommitPieceWrite is the writer. A miss is a round where the writer stored new bytes, made
/// no mark, and this thread read the old bytes.
long FenceRaceMisses(std::size_t n, int rounds) {
    alignas(4096) static unsigned char page[4096];
    alignas(64) static unsigned char src[4096];
    alignas(64) static std::atomic<std::uint64_t> type{0};
    alignas(64) static std::atomic<std::uint64_t> gen{0};
    alignas(64) static std::atomic<int> go_g{0};
    alignas(64) static std::atomic<int> done_g{0};
    static bool marked = false;
    static std::uint64_t seen = 0;
    go_g.store(0, std::memory_order_relaxed);
    done_g.store(0, std::memory_order_relaxed);
    long missed = 0;
    const std::size_t off = 4096 - n;
    std::thread gpu([&] {
        for (int r = 1; r <= rounds; ++r) {
            while (go_g.load(std::memory_order_acquire) != r) {
            }
            for (int i = 0; i < (r % 64); ++i) {
                _mm_pause();
            }
            type.fetch_or(7);
            gen.fetch_add(1, std::memory_order_seq_cst);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            std::uint64_t value = 0;
            std::memcpy(&value, page + 4088, sizeof(value));
            seen = value;
            done_g.store(r, std::memory_order_release);
        }
    });
    for (int r = 1; r <= rounds; ++r) {
        std::memset(page, 0, 4096);
        std::memset(src, 0xAB, 4096);
        type.store(0);
        marked = false;
        go_g.store(r, std::memory_order_release);
        for (int i = 0; i < ((r / 64) % 64); ++i) {
            _mm_pause();
        }
        Core::CommitPieceWrite(
            false,
            [&] {
                const auto first = type.load(std::memory_order_relaxed);
                const auto second = type.load(std::memory_order_relaxed);
                return first == 7 || second == 7;
            },
            [&] { marked = true; }, [&] { std::memcpy(page + off, src, n); }, [&] {});
        while (done_g.load(std::memory_order_acquire) != r) {
        }
        if (!marked && seen != 0xABABABABABABABABULL) {
            ++missed;
        }
    }
    gpu.join();
    return missed;
}

TEST_CASE("HostZstd: the copy is visible before the page type is read again", "[host_zstd]") {
    constexpr int rounds = 8000000;
    const long missed_16 = FenceRaceMisses(16, rounds);
    const long missed_4096 = FenceRaceMisses(4096, rounds);
    INFO("16-byte copies missed " << missed_16 << " of " << rounds);
    INFO("4096-byte copies missed " << missed_4096 << " of " << rounds);
    CHECK(missed_16 == 0);
    CHECK(missed_4096 == 0);
}
