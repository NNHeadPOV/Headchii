// SPDX-FileCopyrightText: Copyright 2026 Headchii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "dynarmic/backend/x64/a64_sdk_native.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "common/logging.h"
#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/host_feature.h"
#include "dynarmic/backend/x64/stack_layout.h"

#ifdef _WIN32
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h>
#    ifdef near
#        undef near
#    endif
#    ifdef far
#        undef far
#    endif
#endif

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

namespace {

constexpr u64 FNV_OFFSET = 0xCBF29CE484222325ULL;
constexpr u64 FNV_PRIME = 0x100000001B3ULL;

// Inline size caps: keep worst-case latency bounded for halt responsiveness and L1/L2 locality.
constexpr u64 SDK_MEM_MAX_LEN = 262144ULL;     // 256 KiB for memcpy/memmove/memset/memcmp
constexpr u64 SDK_STR_MAX_LEN = 4096ULL;       // 4 KiB inline scan cap for strlen/strcmp
constexpr size_t SDK_CHECK_SNAP_MAX = 65536;   // 64 KiB snapshot cap in mode 2 check

constexpr size_t SDK_STAT_STRIPES = 8;
constexpr size_t SDK_KIND_COUNT = static_cast<size_t>(SdkNativeKind::Count);

// Cache-line-striped atomic counters indexed by ((uintptr_t)jit_state >> 12) & 7 to avoid
// cross-core RFO cache-line bouncing while keeping zero per-core immediates
// (FRITCHII_JIT_STATE_REFS=2 safe). JIT updates via `lock inc`/`lock add`; C++ accesses via
// relaxed `std::atomic_ref<u64>`.
struct alignas(64) SdkStatStripe {
    u64 calls = 0;
    u64 bytes = 0;
    u64 fallbacks = 0;
    u64 pad[5]{};
};
static_assert(sizeof(SdkStatStripe) == 64);
static_assert(alignof(SdkStatStripe) >= std::atomic_ref<u64>::required_alignment);
static_assert(std::atomic_ref<u64>::is_always_lock_free);

alignas(64) SdkStatStripe g_sdk_stripes[SDK_KIND_COUNT][SDK_STAT_STRIPES]{};
std::atomic<u64> g_sdk_checked[SDK_KIND_COUNT]{};
std::atomic<u64> g_sdk_diffs[SDK_KIND_COUNT]{};
std::atomic<u64> g_sdk_diff_logs{0};
std::atomic<s64> g_sdk_log_ns{0};

struct SdkPrevLog {
    u64 calls[SDK_KIND_COUNT]{};
    u64 bytes[SDK_KIND_COUNT]{};
    u64 fallbacks[SDK_KIND_COUNT]{};
};
SdkPrevLog g_sdk_prev{};

s64 SteadyNsNow() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

enum class WordMask : u8 {
    Exact = 0,
    Skip,  // Unreachable post-ret padding or runtime-fallback unseen path (Memmove w14..w26)
};

struct SdkSignature {
    SdkNativeKind kind;
    u32 first_word;
    u16 num_words;
    u64 expected_hash;
    // Small fixed list of non-Exact word ranges [start, end] inclusive (at most 4 per signature)
    u8 special_count;
    struct Special {
        u16 start;
        u16 end;
        WordMask mask;
    } specials[4];
};

// Complete-code FNV-1a 64-bit signatures covering 100% of known words in every target function,
// with EXACT intra-NSO B/BL imm26 matching (100% ASLR-invariant within the sdk NSO module,
// rejecting any hooked/redirected branch target). Verified with 0 false positives across all
// 34,689,024 words (138 MiB) of main_code.bin (only byte-identical static rtld copies of
// memset and strcmp also match).
// Skip slots are strictly either mathematically unreachable padding (Memcpy w19/35/47/63,
// Memcmp w13/26..31, Strlen w40..44) or Memmove w14..w26, which EmitSdkMemcpyOrMove ALWAYS
// falls back to ARM64 on (`dst < src && overlap && len >= 32 && (src & 7) != 0`).
constexpr SdkSignature kSdkSignatures[] = {
    {SdkNativeKind::IcsEnter,      0xd53bd068u,   7, 0xa719cab8d9229a25ULL, 0, {}},
    {SdkNativeKind::IcsLeave,      0xd53bd068u,   8, 0xad983d0d52900f45ULL, 0, {}},
    {SdkNativeKind::IcsIsLocked,   0xd53bd068u,   7, 0x6b9e860f79cf46e7ULL, 0, {}},
    {SdkNativeKind::GetTlsValue,   0xd53bd068u,   5, 0x47fed4f3f13de4b3ULL, 0, {}},
    {SdkNativeKind::LockMutex,     0xd503237fu,  19, 0xdb9760b82c517a43ULL, 0, {}},
    {SdkNativeKind::UnlockMutex,   0xb9400808u,   7, 0xea5d8f154f048399ULL, 0, {}},
    {SdkNativeKind::GetSystemTick, 0xd53be020u,   2, 0xc1c47da287d59c95ULL, 0, {}},
    {SdkNativeKind::Memcpy,        0x8b020024u, 103, 0xb76900e8eecf49b2ULL, 4,
     {{19, 19, WordMask::Skip}, {35, 35, WordMask::Skip}, {47, 47, WordMask::Skip}, {63, 63, WordMask::Skip}}},
    {SdkNativeKind::Memset,        0xb40006c2u,  55, 0x3fc793fe2042cb2aULL, 0, {}},
    {SdkNativeKind::Memmove,       0xeb01001fu,  95, 0xe358f351cb842821ULL, 1,
     {{14, 26, WordMask::Skip}}},
    {SdkNativeKind::Memcmp,        0xb4000162u,  59, 0xeae114bde9427f67ULL, 2,
     {{13, 13, WordMask::Skip}, {26, 31, WordMask::Skip}}},
    {SdkNativeKind::Strcmp,        0x4a000028u,  51, 0x727f26f2e9cbcf2dULL, 0, {}},
    {SdkNativeKind::Strlen,        0xaa0003e8u,  65, 0x0a427daf5cad9953ULL, 1, {{40, 44, WordMask::Skip}}},
};

u64 Fnv1aMixWord(u64 h, u32 w) {
    for (int shift = 0; shift < 32; shift += 8) {
        h ^= (w >> shift) & 0xFFu;
        h *= FNV_PRIME;
    }
    return h;
}

WordMask MaskForIndex(const SdkSignature& sig, u16 idx) {
    for (u8 i = 0; i < sig.special_count; ++i) {
        if (idx >= sig.specials[i].start && idx <= sig.specials[i].end) {
            return sig.specials[i].mask;
        }
    }
    return WordMask::Exact;
}

// ============================================================================
// Mode 2 (HEADCHI_JIT_SDK_NATIVE=2) check-mode C++ verification helpers
// ============================================================================

#ifdef _WIN32
// Kernel-mode safe guest RAM read for Mode 2 verification: immune to /EHsc /O2 SEH stripping
// and never unwinds across JIT frames when probing PAGE_NOACCESS / unmapped guest pages.
bool SafeReadBytes(void* dst, const void* src, size_t n) noexcept {
    if (n == 0) {
        return true;
    }
    SIZE_T nread = 0;
    return ReadProcessMemory(GetCurrentProcess(), src, dst, static_cast<SIZE_T>(n), &nread) != 0 &&
           nread == static_cast<SIZE_T>(n);
}
#else
bool SafeReadBytes(void* dst, const void* src, size_t n) noexcept {
    if (n == 0) {
        return true;
    }
    std::memcpy(dst, src, n);
    return true;
}
#endif
bool SafeReadU32(u32* out, const void* src) noexcept {
    u32 probe = 0;
    if (!SafeReadBytes(&probe, src, sizeof(u32))) {
        return false;
    }
    if ((reinterpret_cast<uintptr_t>(src) & (alignof(u32) - 1)) == 0) {
        // After ReadProcessMemory confirms readability, re-read aligned 32-bit words with a
        // single atomic load so concurrent guest CAS updates cannot byte-tear inside kernel copy.
        *out = std::atomic_ref<u32>(*const_cast<u32*>(reinterpret_cast<const u32*>(src)))
                   .load(std::memory_order_relaxed);
    } else {
        *out = probe;
    }
    return true;
}
bool SafeReadU64(u64* out, const void* src) noexcept {
    u64 probe = 0;
    if (!SafeReadBytes(&probe, src, sizeof(u64))) {
        return false;
    }
    if ((reinterpret_cast<uintptr_t>(src) & (alignof(u64) - 1)) == 0) {
        *out = std::atomic_ref<u64>(*const_cast<u64*>(reinterpret_cast<const u64*>(src)))
                   .load(std::memory_order_relaxed);
    } else {
        *out = probe;
    }
    return true;
}
[[maybe_unused]] bool SafeReadU8(u8* out, const void* src) noexcept {
    return SafeReadBytes(out, src, sizeof(u8));
}

void RecordSdkDiff(SdkNativeKind kind, const char* detail) {
    const size_t idx = static_cast<size_t>(kind);
    g_sdk_diffs[idx].fetch_add(1, std::memory_order_relaxed);
    if (g_sdk_diff_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_WARNING(Core_ARM, "HEADCHI_JIT_SDK_NATIVE=2 DIFF in {}: {}", SdkNativeName(kind), detail);
    }
}

struct ThreadMemSnap {
    bool active = false;
    SdkNativeKind kind = SdkNativeKind::None;
    u64 dst_vaddr = 0;
    u64 src_or_val = 0;
    u64 len = 0;
    std::array<u64, 31> regs{};
    u64 sp = 0;
    u32 nzcv = 0;
    std::vector<u8> src_copy;
    std::vector<u8> dst_expected;
};

thread_local ThreadMemSnap t_mem_snap;

void SdkNativeCheckMemPre(A64JitState* state, u64 fastmem_base, u64 kind_u64) {
    t_mem_snap.active = false;
    const auto kind = static_cast<SdkNativeKind>(kind_u64);
    const u64 dst = state->reg[0];
    const u64 arg1 = state->reg[1];
    const u64 len = state->reg[2];
    if (len == 0 || len > SDK_CHECK_SNAP_MAX) {
        return;
    }
    t_mem_snap.kind = kind;
    t_mem_snap.dst_vaddr = dst;
    t_mem_snap.src_or_val = arg1;
    t_mem_snap.len = len;
    t_mem_snap.regs = state->reg;
    t_mem_snap.sp = state->sp;
    t_mem_snap.nzcv = state->cpsr_nzcv;
    t_mem_snap.dst_expected.resize(static_cast<size_t>(len));
    if (kind == SdkNativeKind::Memcpy || kind == SdkNativeKind::Memmove) {
        t_mem_snap.src_copy.resize(static_cast<size_t>(len));
        if (!SafeReadBytes(t_mem_snap.src_copy.data(),
                           reinterpret_cast<const void*>(fastmem_base + arg1),
                           static_cast<size_t>(len))) {
            return;
        }
        std::memcpy(t_mem_snap.dst_expected.data(), t_mem_snap.src_copy.data(), static_cast<size_t>(len));
    } else if (kind == SdkNativeKind::Memset) {
        std::memset(t_mem_snap.dst_expected.data(), static_cast<int>(arg1 & 0xFFu), static_cast<size_t>(len));
    } else {
        return;
    }
    t_mem_snap.active = true;
}

void SdkNativeCheckMemPost(A64JitState* state, u64 fastmem_base, u64 kind_u64) {
    const auto kind = static_cast<SdkNativeKind>(kind_u64);
    if (!t_mem_snap.active || t_mem_snap.kind != kind) {
        return;
    }
    t_mem_snap.active = false;
    g_sdk_checked[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
    if (state->reg != t_mem_snap.regs || state->sp != t_mem_snap.sp || state->cpsr_nzcv != t_mem_snap.nzcv) {
        RecordSdkDiff(kind, "register/sp/nzcv modified");
        return;
    }
    const size_t n = static_cast<size_t>(t_mem_snap.len);
    std::vector<u8> actual(n);
    if (!SafeReadBytes(actual.data(),
                       reinterpret_cast<const void*>(fastmem_base + t_mem_snap.dst_vaddr), n)) {
        RecordSdkDiff(kind, "post-read fault on dst");
        return;
    }
    if (std::memcmp(actual.data(), t_mem_snap.dst_expected.data(), n) != 0) {
        RecordSdkDiff(kind, "destination memory mismatch");
    }
}

void SdkNativeCheckReadOnly(A64JitState* state, u64 fastmem_base, u64 orig_x0, u64 kind_u64) {
    const auto kind = static_cast<SdkNativeKind>(kind_u64);
    const u64 got = state->reg[0];
    switch (kind) {
    case SdkNativeKind::Memcmp: {
        const u64 a = orig_x0;
        const u64 b = state->reg[1];
        const u64 len = state->reg[2];
        if (len > SDK_CHECK_SNAP_MAX) {
            return;
        }
        u64 expected = 0;
        constexpr u64 kChunk = 512;
        u8 buf_a[kChunk];
        u8 buf_b[kChunk];
        u64 i = 0;
        while (i < len) {
            const uintptr_t addr_a = static_cast<uintptr_t>(fastmem_base + a + i);
            const uintptr_t addr_b = static_cast<uintptr_t>(fastmem_base + b + i);
            const u64 rem = len - i;
            const u64 page_a = 4096ULL - (addr_a & 0xFFFULL);
            const u64 page_b = 4096ULL - (addr_b & 0xFFFULL);
            const size_t chunk = static_cast<size_t>(std::min({rem, page_a, page_b, kChunk}));
            if (!SafeReadBytes(buf_a, reinterpret_cast<const void*>(addr_a), chunk) ||
                !SafeReadBytes(buf_b, reinterpret_cast<const void*>(addr_b), chunk)) {
                return;
            }
            bool diff = false;
            for (size_t k = 0; k < chunk; ++k) {
                if (buf_a[k] != buf_b[k]) {
                    expected = static_cast<u64>(static_cast<u32>(static_cast<s32>(buf_a[k]) - static_cast<s32>(buf_b[k])));
                    diff = true;
                    break;
                }
            }
            if (diff) {
                break;
            }
            i += chunk;
        }
        g_sdk_checked[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
        if (got != expected) {
            RecordSdkDiff(kind, "memcmp result mismatch");
        }
        return;
    }
    case SdkNativeKind::Strcmp: {
        const u64 a = orig_x0;
        const u64 b = state->reg[1];
        u64 expected = 0;
        bool found = false;
        constexpr u64 kChunk = 512;
        u8 buf_a[kChunk];
        u8 buf_b[kChunk];
        u64 i = 0;
        while (i < SDK_STR_MAX_LEN) {
            const uintptr_t addr_a = static_cast<uintptr_t>(fastmem_base + a + i);
            const uintptr_t addr_b = static_cast<uintptr_t>(fastmem_base + b + i);
            const u64 rem = SDK_STR_MAX_LEN - i;
            const u64 page_a = 4096ULL - (addr_a & 0xFFFULL);
            const u64 page_b = 4096ULL - (addr_b & 0xFFFULL);
            const size_t chunk = static_cast<size_t>(std::min({rem, page_a, page_b, kChunk}));
            if (!SafeReadBytes(buf_a, reinterpret_cast<const void*>(addr_a), chunk) ||
                !SafeReadBytes(buf_b, reinterpret_cast<const void*>(addr_b), chunk)) {
                return;
            }
            for (size_t k = 0; k < chunk; ++k) {
                if (buf_a[k] != buf_b[k] || buf_a[k] == 0) {
                    expected = static_cast<u64>(static_cast<u32>(static_cast<s32>(buf_a[k]) - static_cast<s32>(buf_b[k])));
                    found = true;
                    break;
                }
            }
            if (found) {
                break;
            }
            i += chunk;
        }
        g_sdk_checked[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
        if (!found || got != expected) {
            RecordSdkDiff(kind, "strcmp result mismatch");
        }
        return;
    }
    case SdkNativeKind::Strlen: {
        const u64 s = orig_x0;
        u64 expected = 0;
        bool found = false;
        constexpr u64 kChunk = 512;
        u8 buf[kChunk];
        u64 i = 0;
        while (i < SDK_STR_MAX_LEN) {
            const uintptr_t addr_s = static_cast<uintptr_t>(fastmem_base + s + i);
            const u64 rem = SDK_STR_MAX_LEN - i;
            const u64 page_s = 4096ULL - (addr_s & 0xFFFULL);
            const size_t chunk = static_cast<size_t>(std::min({rem, page_s, kChunk}));
            if (!SafeReadBytes(buf, reinterpret_cast<const void*>(addr_s), chunk)) {
                return;
            }
            for (size_t k = 0; k < chunk; ++k) {
                if (buf[k] == 0) {
                    expected = i + k;
                    found = true;
                    break;
                }
            }
            if (found) {
                break;
            }
            i += chunk;
        }
        g_sdk_checked[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
        if (!found || got != expected) {
            RecordSdkDiff(kind, "strlen result mismatch");
        }
        return;
    }
    default:
        return;
    }
}

void SdkNativeCheckTls(A64JitState* state, u64 fastmem_base, u64 orig_x0, u64 tpidrro_val) {
    u64 thread_ptr = 0;
    if (!SafeReadU64(&thread_ptr, reinterpret_cast<const void*>(fastmem_base + tpidrro_val + 0x1f8))) {
        return;
    }
    const u64 slot = static_cast<u32>(orig_x0);
    u64 expected = 0;
    if (!SafeReadU64(&expected, reinterpret_cast<const void*>(fastmem_base + thread_ptr + 0x80 + slot * 8))) {
        return;
    }
    g_sdk_checked[static_cast<size_t>(SdkNativeKind::GetTlsValue)].fetch_add(1, std::memory_order_relaxed);
    if (state->reg[0] != expected) {
        RecordSdkDiff(SdkNativeKind::GetTlsValue, "GetTlsValue mismatch");
    }
}

void SdkNativeCheckIsLocked(A64JitState* state, u64 fastmem_base, u64 orig_x0, u64 tpidrro_val) {
    u32 handle = 0, lock_word = 0;
    if (!SafeReadU32(&handle, reinterpret_cast<const void*>(fastmem_base + tpidrro_val + 272)) ||
        !SafeReadU32(&lock_word, reinterpret_cast<const void*>(fastmem_base + orig_x0))) {
        return;
    }
    const u64 expected = ((lock_word & 0xBFFFFFFFu) == handle) ? 1ULL : 0ULL;
    g_sdk_checked[static_cast<size_t>(SdkNativeKind::IcsIsLocked)].fetch_add(1, std::memory_order_relaxed);
    if (state->reg[0] != expected) {
        RecordSdkDiff(SdkNativeKind::IcsIsLocked, "IsLockedByCurrentThread mismatch");
    }
}

void SdkNativeCheckLock(A64JitState* state, u64 fastmem_base, u64 tpidrro_val, u64 kind_flags) {
    const auto kind = static_cast<SdkNativeKind>(kind_flags & 0xFFu);
    const bool still_held = (kind_flags & 0x100u) != 0;
    u32 handle = 0;
    if (!SafeReadU32(&handle, reinterpret_cast<const void*>(fastmem_base + tpidrro_val + 272))) {
        return;
    }
    const u64 obj = state->reg[0];
    if (kind == SdkNativeKind::IcsEnter) {
        u32 lock_word = 0;
        if (SafeReadU32(&lock_word, reinterpret_cast<const void*>(fastmem_base + obj))) {
            g_sdk_checked[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
            if ((lock_word & 0xBFFFFFFFu) != handle || state->exclusive_state != 0) {
                RecordSdkDiff(kind, "ICS::Enter postcondition failed after fast acquire");
            }
        }
    } else if (kind == SdkNativeKind::LockMutex) {
        u32 lock_word = 0, nest = 0;
        if (SafeReadU32(&lock_word, reinterpret_cast<const void*>(fastmem_base + obj + 24)) &&
            SafeReadU32(&nest, reinterpret_cast<const void*>(fastmem_base + obj + 8))) {
            g_sdk_checked[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
            if ((lock_word & 0xBFFFFFFFu) != handle || nest == 0) {
                RecordSdkDiff(kind, "LockMutex postcondition failed");
            }
        }
    } else if (kind == SdkNativeKind::IcsLeave) {
        u32 lock_word = 0;
        if (SafeReadU32(&lock_word, reinterpret_cast<const void*>(fastmem_base + obj))) {
            g_sdk_checked[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
            // When handle == 0, released lock_word == 0 legitimately equals handle.
            if ((handle != 0 && (lock_word & 0xBFFFFFFFu) == handle) || state->exclusive_state != 0) {
                RecordSdkDiff(kind, "ICS::Leave postcondition failed after fast release");
            }
        }
    } else if (kind == SdkNativeKind::UnlockMutex) {
        u32 lock_word = 0, nest = 0;
        if (SafeReadU32(&lock_word, reinterpret_cast<const void*>(fastmem_base + obj + 24)) &&
            SafeReadU32(&nest, reinterpret_cast<const void*>(fastmem_base + obj + 8))) {
            g_sdk_checked[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
            if (still_held) {
                // ARM64 UnlockMutex does NOT check ownership when --nest != 0 (including
                // unowned nest=0->0xFFFFFFFF and wrong-owner nest>=2); only nest != 0 holds.
                if (nest == 0) {
                    RecordSdkDiff(kind, "UnlockMutex still-nested postcondition failed (nest == 0)");
                }
            } else {
                // When handle == 0, released lock_word == 0 legitimately equals handle.
                if ((handle != 0 && (lock_word & 0xBFFFFFFFu) == handle) || state->exclusive_state != 0) {
                    RecordSdkDiff(kind, "UnlockMutex final-release postcondition failed");
                }
            }
        }
    }
}

void SdkNativeCheckTick(A64::UserCallbacks* cb, u64 got_tick) {
    if (cb == nullptr) {
        return;
    }
    const u64 ref = cb->GetCNTPCT();
    g_sdk_checked[static_cast<size_t>(SdkNativeKind::GetSystemTick)].fetch_add(1, std::memory_order_relaxed);
    // ref was read slightly after got_tick; allow tiny clock skew or up to 1 second forward.
    if (got_tick > ref + 1024 || (ref > got_tick && (ref - got_tick) > 31'250'000ULL)) {
        RecordSdkDiff(SdkNativeKind::GetSystemTick, "GetSystemTick diverged from GetCNTPCT");
    }
}

}  // namespace

int SdkNativeMode() {
    static const int mode = [] {
        const char* text = std::getenv("HEADCHI_JIT_SDK_NATIVE");
        const int value = text != nullptr ? std::atoi(text) : 0;
        if (value < 0 || value > 2) {
            LOG_WARNING(Core_ARM, "HEADCHI_JIT_SDK_NATIVE={} is outside 0..2, using 0", value);
            return 0;
        }
        if (value != 0) {
            LOG_INFO(Core_ARM, "HEADCHI_JIT_SDK_NATIVE={}: native x86-64/AVX2 fast paths for hot SDK functions{}",
                     value, value == 2 ? " (check mode: diffs must be 0)" : "");
        }
        return value;
    }();
    return mode;
}

const char* SdkNativeName(SdkNativeKind kind) {
    switch (kind) {
    case SdkNativeKind::None: return "none";
    case SdkNativeKind::IcsEnter: return "ICS::Enter";
    case SdkNativeKind::IcsLeave: return "ICS::Leave";
    case SdkNativeKind::IcsIsLocked: return "ICS::IsLocked";
    case SdkNativeKind::LockMutex: return "LockMutex";
    case SdkNativeKind::UnlockMutex: return "UnlockMutex";
    case SdkNativeKind::GetSystemTick: return "GetSystemTick";
    case SdkNativeKind::GetTlsValue: return "GetTlsValue";
    case SdkNativeKind::Memcpy: return "memcpy";
    case SdkNativeKind::Memmove: return "memmove";
    case SdkNativeKind::Memset: return "memset";
    case SdkNativeKind::Memcmp: return "memcmp";
    case SdkNativeKind::Strcmp: return "strcmp";
    case SdkNativeKind::Strlen: return "strlen";
    default: return "?";
    }
}

u32 SdkNativeCoveredBytes(SdkNativeKind kind) {
    for (const SdkSignature& sig : kSdkSignatures) {
        if (sig.kind == kind) {
            return u32(sig.num_words) * 4u;
        }
    }
    return 0u;
}

SdkNativeKind MatchSdkNative(u64 pc, const std::function<std::optional<u32>(u64)>& get_code) {
    if (SdkNativeMode() == 0) {
        return SdkNativeKind::None;
    }
    const auto w0_opt = get_code(pc);
    if (!w0_opt) {
        return SdkNativeKind::None;
    }
    const u32 w0 = *w0_opt;
    // O(1) first-word filter rejects >99.8% of blocks in one read.
    switch (w0) {
    case 0xd53bd068u:
    case 0xd503237fu:
    case 0xb9400808u:
    case 0xd53be020u:
    case 0x8b020024u:
    case 0xb40006c2u:
    case 0xeb01001fu:
    case 0xb4000162u:
    case 0x4a000028u:
    case 0xaa0003e8u:
        break;
    default:
        return SdkNativeKind::None;
    }

    for (const SdkSignature& sig : kSdkSignatures) {
        if (sig.first_word != w0) {
            continue;
        }
        u64 h = FNV_OFFSET;
        bool ok = true;
        for (u16 i = 0; i < sig.num_words; ++i) {
            const WordMask m = MaskForIndex(sig, i);
            u32 w = 0;
            if (m != WordMask::Skip) {
                if (i == 0) {
                    w = w0;
                } else {
                    const auto wi = get_code(pc + u64(i) * 4);
                    if (!wi) {
                        ok = false;
                        break;
                    }
                    w = *wi;
                }
            }
            h = Fnv1aMixWord(h, w);
        }
        if (ok && h == sig.expected_hash) {
            return sig.kind;
        }
    }
    return SdkNativeKind::None;
}

SdkNativeTotals GetSdkNativeTotals(SdkNativeKind kind) {
    const size_t idx = static_cast<size_t>(kind);
    SdkNativeTotals t{};
    if (idx >= SDK_KIND_COUNT) {
        return t;
    }
    for (size_t s = 0; s < SDK_STAT_STRIPES; ++s) {
        t.calls += std::atomic_ref<u64>(g_sdk_stripes[idx][s].calls).load(std::memory_order_relaxed);
        t.bytes += std::atomic_ref<u64>(g_sdk_stripes[idx][s].bytes).load(std::memory_order_relaxed);
        t.fallbacks += std::atomic_ref<u64>(g_sdk_stripes[idx][s].fallbacks).load(std::memory_order_relaxed);
    }
    t.checked = g_sdk_checked[idx].load(std::memory_order_relaxed);
    t.diffs = g_sdk_diffs[idx].load(std::memory_order_relaxed);
    return t;
}

u64 GetSdkNativeTotalChecked() {
    u64 total = 0;
    for (size_t i = 1; i < SDK_KIND_COUNT; ++i) {
        total += g_sdk_checked[i].load(std::memory_order_relaxed);
    }
    return total;
}

u64 GetSdkNativeTotalDiffs() {
    u64 total = 0;
    for (size_t i = 1; i < SDK_KIND_COUNT; ++i) {
        total += g_sdk_diffs[i].load(std::memory_order_relaxed);
    }
    return total;
}

void ResetSdkNativeStats() {
    std::memset(&g_sdk_prev, 0, sizeof(g_sdk_prev));
    for (size_t i = 0; i < SDK_KIND_COUNT; ++i) {
        for (size_t s = 0; s < SDK_STAT_STRIPES; ++s) {
            std::atomic_ref<u64>(g_sdk_stripes[i][s].calls).store(0, std::memory_order_relaxed);
            std::atomic_ref<u64>(g_sdk_stripes[i][s].bytes).store(0, std::memory_order_relaxed);
            std::atomic_ref<u64>(g_sdk_stripes[i][s].fallbacks).store(0, std::memory_order_relaxed);
        }
        g_sdk_checked[i].store(0, std::memory_order_relaxed);
        g_sdk_diffs[i].store(0, std::memory_order_relaxed);
    }
    g_sdk_diff_logs.store(0, std::memory_order_relaxed);
    g_sdk_log_ns.store(0, std::memory_order_relaxed);
}

void MaybeLogSdkNativeStats() {
    const int mode = SdkNativeMode();
    if (mode == 0) {
        return;
    }
    const s64 now = SteadyNsNow();
    s64 prev = g_sdk_log_ns.load(std::memory_order_relaxed);
    if (prev == 0) {
        g_sdk_log_ns.compare_exchange_strong(prev, now, std::memory_order_relaxed);
        return;
    }
    if (now - prev < 10'000'000'000LL) {
        return;
    }
    if (!g_sdk_log_ns.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
        return;
    }
    const double secs = double(now - prev) / 1e9;
    if (secs <= 0.0) {
        return;
    }
    std::string line;
    u64 total_calls_delta = 0;
    for (size_t i = 1; i < SDK_KIND_COUNT; ++i) {
        const auto kind = static_cast<SdkNativeKind>(i);
        const SdkNativeTotals cur = GetSdkNativeTotals(kind);
        const u64 dc = cur.calls - g_sdk_prev.calls[i];
        const u64 db = cur.bytes - g_sdk_prev.bytes[i];
        const u64 df = cur.fallbacks - g_sdk_prev.fallbacks[i];
        g_sdk_prev.calls[i] = cur.calls;
        g_sdk_prev.bytes[i] = cur.bytes;
        g_sdk_prev.fallbacks[i] = cur.fallbacks;
        if (dc == 0 && df == 0) {
            continue;
        }
        total_calls_delta += dc;
        if (!line.empty()) {
            line += ", ";
        }
        const double cps = double(dc) / secs;
        if (db != 0) {
            const double mbs = double(db) / (1024.0 * 1024.0 * secs);
            line += fmt::format("{}={:.0f}/s ({:.1f} MB/s, fb={})", SdkNativeName(kind), cps, mbs, df);
        } else {
            line += fmt::format("{}={:.0f}/s (fb={})", SdkNativeName(kind), cps, df);
        }
    }
    if (total_calls_delta == 0 && line.empty()) {
        return;
    }
    if (mode == 2) {
        LOG_INFO(Core_ARM, "HEADCHI_JIT_SDK_NATIVE=2 ({:.1f}s): {} | checked={} diffs={} (must be 0)",
                 secs, line, GetSdkNativeTotalChecked(), GetSdkNativeTotalDiffs());
    } else {
        LOG_INFO(Core_ARM, "HEADCHI_JIT_SDK_NATIVE=1 ({:.1f}s): {}", secs, line);
    }
}

// ============================================================================
// A64EmitX64 Native SDK Fast-Path Emitter
// ============================================================================

namespace {

// Pin-aware guest GPR load/store helpers (preserve FRITCHII_JIT_PIN and FRITCHII_JIT_VERIFY=1/2).
void EmitSdkLoadGpr(A64EmitX64& e, Xbyak::Reg64 dst, size_t guest_idx) {
    if (const auto pinned = e.PinnedHost(guest_idx)) {
        e.code.mov(dst, *pinned);
    } else {
        e.code.mov(dst, e.code.qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * guest_idx]);
    }
}

void EmitSdkStoreGpr(A64EmitX64& e, size_t guest_idx, Xbyak::Reg64 src) {
    const auto own_slot = e.code.qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, reg) + sizeof(u64) * guest_idx];
    if (const auto pinned = e.PinnedHost(guest_idx)) {
        e.code.mov(*pinned, src);
        if (e.pin_verify) {
            e.code.mov(e.PinnedCopy(guest_idx, own_slot), src);
        }
    } else {
        e.code.mov(own_slot, src);
    }
}

// Clear local exclusive monitor (matching ARM64 CASA/CASL semantics on this core).
void EmitSdkClearExclusive(A64EmitX64& e) {
    e.code.mov(e.code.byte[e.code.ABI_JIT_PTR + offsetof(A64JitState, exclusive_state)], u8(0));
}

// Atomic striped counter update: r10 = stripe offset; clobbers r10, r11 (never pinned).
void EmitSdkBumpCall(A64EmitX64& e, SdkNativeKind kind, bool add_bytes, Xbyak::Reg64 bytes_reg = rax) {
    const u64 base = reinterpret_cast<u64>(&g_sdk_stripes[static_cast<size_t>(kind)][0]);
    e.code.mov(r10, e.code.ABI_JIT_PTR);
    e.code.shr(r10, 12);
    e.code.and_(r10d, u32(SDK_STAT_STRIPES - 1));
    e.code.shl(r10, 6);
    e.code.mov(r11, base);
    e.code.lock();
    e.code.inc(e.code.qword[r11 + r10 + offsetof(SdkStatStripe, calls)]);
    if (add_bytes) {
        e.code.lock();
        e.code.add(e.code.qword[r11 + r10 + offsetof(SdkStatStripe, bytes)], bytes_reg);
    }
}

void EmitSdkBumpFallback(A64EmitX64& e, SdkNativeKind kind) {
    const u64 base = reinterpret_cast<u64>(&g_sdk_stripes[static_cast<size_t>(kind)][0]);
    e.code.mov(r10, e.code.ABI_JIT_PTR);
    e.code.shr(r10, 12);
    e.code.and_(r10d, u32(SDK_STAT_STRIPES - 1));
    e.code.shl(r10, 6);
    e.code.mov(r11, base);
    e.code.lock();
    e.code.inc(e.code.qword[r11 + r10 + offsetof(SdkStatStripe, fallbacks)]);
}

// Fast return to x30 via PopRSBHint. Assumes vzeroupper already ran if YMM was used.
void EmitSdkFastReturn(A64EmitX64& e, A64EmitContext& ctx) {
    EmitSdkLoadGpr(e, rax, 30);
    e.code.mov(e.code.qword[e.code.ABI_JIT_PTR + offsetof(A64JitState, pc)], rax);
    if (!e.omit_frame_pointer) {
        e.code.mov(rbp, e.code.qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, abi_base_pointer)]);
    }
    e.EmitTerminal(IR::Term::PopRSBHint{}, ctx.Location().SetSingleStepping(false), false);
}

// Verify [vaddr, vaddr + size_minus_1] does not wrap and (when page_table is present)
// every touched 4 KiB page has (entry & 0b111) == 0b010 (unmarked PageType::Memory).
// Clobbers s1, s2, s3.
void EmitSdkCheckSingleAddr(A64EmitX64& e, Xbyak::Reg64 vaddr, u32 size_minus_1,
                            Xbyak::Reg64 s1, Xbyak::Reg64 s2, Xbyak::Reg64 s3,
                            Xbyak::Label& fallback) {
    if (size_minus_1 != 0) {
        e.code.lea(s1, e.code.ptr[vaddr + size_minus_1]);
        e.code.cmp(s1, vaddr);
        e.code.jb(fallback, e.code.T_NEAR);
    } else {
        e.code.mov(s1, vaddr);
    }
    if (e.conf.page_table != nullptr) {
        if (e.conf.page_table_address_space_bits < 64) {
            e.code.mov(s2, s1);
            e.code.shr(s2, u8(e.conf.page_table_address_space_bits));
            e.code.test(s2, s2);
            e.code.jnz(fallback, e.code.T_NEAR);
        }
        e.code.mov(s2, vaddr);
        e.code.shr(s2, 12);
        e.code.movzx(s3.cvt32(), e.code.byte[r14 + s2 * 8]);
        e.code.and_(s3.cvt32(), 7);
        e.code.cmp(s3.cvt32(), 2);
        e.code.jne(fallback, e.code.T_NEAR);
        if (size_minus_1 != 0) {
            e.code.shr(s1, 12);
            e.code.cmp(s1, s2);
            Xbyak::Label same_page;
            e.code.je(same_page, e.code.T_NEAR);
            e.code.movzx(s3.cvt32(), e.code.byte[r14 + s1 * 8]);
            e.code.and_(s3.cvt32(), 7);
            e.code.cmp(s3.cvt32(), 2);
            e.code.jne(fallback, e.code.T_NEAR);
            e.code.L(same_page);
        }
    } else if (e.conf.fastmem_address_space_bits < 64) {
        e.code.mov(s2, s1);
        e.code.shr(s2, u8(e.conf.fastmem_address_space_bits));
        e.code.test(s2, s2);
        e.code.jnz(fallback, e.code.T_NEAR);
    }
}

// Verify [base, base + len) (for len > 0) does not wrap and every touched 4 KiB page
// is unmarked PageType::Memory in r14 (when conf.page_table != nullptr).
// Preserves base, len. Clobbers s1, s2, s3.
void EmitSdkCheckRangePages(A64EmitX64& e, Xbyak::Reg64 base, Xbyak::Reg64 len,
                            Xbyak::Reg64 s1, Xbyak::Reg64 s2, Xbyak::Reg64 s3,
                            Xbyak::Label& fallback) {
    e.code.lea(s1, e.code.ptr[base + len - 1]);
    e.code.cmp(s1, base);
    e.code.jb(fallback, e.code.T_NEAR);
    if (e.conf.page_table != nullptr) {
        if (e.conf.page_table_address_space_bits < 64) {
            e.code.mov(s2, s1);
            e.code.shr(s2, u8(e.conf.page_table_address_space_bits));
            e.code.test(s2, s2);
            e.code.jnz(fallback, e.code.T_NEAR);
        }
        e.code.mov(s2, base);
        e.code.shr(s2, 12);
        e.code.shr(s1, 12);
        Xbyak::Label page_loop, page_done;
        e.code.L(page_loop);
        e.code.movzx(s3.cvt32(), e.code.byte[r14 + s2 * 8]);
        e.code.and_(s3.cvt32(), 7);
        e.code.cmp(s3.cvt32(), 2);
        e.code.jne(fallback, e.code.T_NEAR);
        e.code.cmp(s2, s1);
        e.code.jae(page_done, e.code.T_NEAR);
        e.code.inc(s2);
        e.code.jmp(page_loop, e.code.T_NEAR);
        e.code.L(page_done);
    } else if (e.conf.fastmem_address_space_bits < 64) {
        e.code.mov(s2, s1);
        e.code.shr(s2, u8(e.conf.fastmem_address_space_bits));
        e.code.test(s2, s2);
        e.code.jnz(fallback, e.code.T_NEAR);
    }
}

// Pre-probe cross-page host permissions BEFORE any store occurs so a multi-page copy/fill
// cannot corrupt RW Page 0 before hitting a PAGE_READONLY or PAGE_NOACCESS Page 1..N (even
// when page_table marks Page 1..N as PTE_MEMORY or in pure-SEH mode).
// - Single-page ops skip the loop completely (0 extra memory ops).
// - Multi-page reads (`is_write == false`): `test byte [r13 + page_base], 0` (pure read).
// - Multi-page writes (`is_write == true`): `lock or byte [r13 + page_base], 0` (hardware-atomic
//   zero-mutation RMW write-permission check on offset 0 of pages 1..N, strictly inside
//   [base, base + len); faults on RO/NOACCESS with 0 bits changed and cannot lose concurrent
//   stores on shared RW pages).
// Page 0 is always accessed first by the copy/fill itself, faulting with 0 bytes modified if
// Page 0 is RO/NOACCESS. Preserves base, len. Clobbers s1, s2.
void EmitSdkProbeCrossPages(A64EmitX64& e, Xbyak::Reg64 base, Xbyak::Reg64 len, bool is_write,
                            Xbyak::Reg64 s1, Xbyak::Reg64 s2, std::vector<CodePtr>& fault_sites) {
    e.code.lea(s1, e.code.ptr[base + len - 1]);
    e.code.mov(s2, base);
    e.code.shr(s1, 12);
    e.code.shr(s2, 12);
    e.code.cmp(s2, s1);
    Xbyak::Label done, loop;
    e.code.je(done, e.code.T_NEAR);
    e.code.shl(s1, 12);
    e.code.shl(s2, 12);
    e.code.L(loop);
    e.code.add(s2, 4096);
    fault_sites.push_back(e.code.getCurr());
    if (is_write) {
        e.code.lock();
        e.code.or_(e.code.byte[r13 + s2], u8(0));
    } else {
        e.code.test(e.code.byte[r13 + s2], u8(0));
    }
    e.code.cmp(s2, s1);
    e.code.jb(loop, e.code.T_NEAR);
    e.code.L(done);
}

void EmitSdkMemcpyOrMove(A64EmitX64& e, A64EmitContext& ctx, SdkNativeKind kind, int mode,
                         std::vector<CodePtr>& fault_sites, Xbyak::Label& fallback) {
    auto rec = [&] { fault_sites.push_back(e.code.getCurr()); };
    const bool has_avx2 = e.code.HasHostFeature(HostFeature::AVX2);

    Xbyak::Label ret_zero, check_overlap, do_copy;
    Xbyak::Label tier_le3, tier_4_7, tier_8_15, tier_16_31, tier_32_64, tier_gt64;
    Xbyak::Label copy_done;

    EmitSdkLoadGpr(e, rdi, 0);  // dst
    EmitSdkLoadGpr(e, rcx, 1);  // src
    EmitSdkLoadGpr(e, rdx, 2);  // len

    e.code.test(rdx, rdx);
    e.code.jz(ret_zero, e.code.T_NEAR);
    e.code.cmp(rdx, u32(SDK_MEM_MAX_LEN));
    e.code.ja(fallback, e.code.T_NEAR);

    EmitSdkCheckRangePages(e, rdi, rdx, r8, r9, rax, fallback);
    EmitSdkCheckRangePages(e, rcx, rdx, r8, r9, rax, fallback);

    // Overlap detection: |dst - src| < len
    e.code.mov(rax, rdi);
    e.code.sub(rax, rcx);
    e.code.cmp(rax, rdx);
    e.code.jb(check_overlap, e.code.T_NEAR);
    e.code.mov(rax, rcx);
    e.code.sub(rax, rdi);
    e.code.cmp(rax, rdx);
    e.code.jae(do_copy, e.code.T_NEAR);

    // Overlapping: safe inline only when len <= 64 AND dst lies within a single 4 KiB page
    // (all source bytes are loaded into registers before any store, so overlap & faults are exact).
    e.code.L(check_overlap);
    if (kind == SdkNativeKind::Memmove) {
        // Memmove words [14..26] (sdk+0x78f078..a8) are unseen in main_code.bin and reachable
        // iff dst < src && dst + len > src && len >= 32 && (src & 7) != 0. Always fall back to
        // ARM64 on that exact path so unverified/mutated code at w14..w26 is NEVER bypassed.
        Xbyak::Label not_w14_path;
        e.code.cmp(rdi, rcx);
        e.code.jae(not_w14_path, e.code.T_NEAR);
        e.code.cmp(rdx, 32);
        e.code.jb(not_w14_path, e.code.T_NEAR);
        e.code.test(ecx, 7);
        e.code.jnz(fallback, e.code.T_NEAR);
        e.code.L(not_w14_path);
    }
    e.code.cmp(rdx, 64);
    e.code.ja(fallback, e.code.T_NEAR);
    e.code.lea(rax, e.code.ptr[rdi + rdx - 1]);
    e.code.xor_(rax, rdi);
    e.code.shr(rax, 12);
    e.code.jnz(fallback, e.code.T_NEAR);

    e.code.L(do_copy);
    // Probe any secondary src/dst pages before writing a single byte (0 ops on single-page).
    EmitSdkProbeCrossPages(e, rcx, rdx, false, r8, r9, fault_sites);
    EmitSdkProbeCrossPages(e, rdi, rdx, true, r8, r9, fault_sites);

    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, u64(kind));
        e.code.CallFunction(SdkNativeCheckMemPre);
        EmitSdkLoadGpr(e, rdi, 0);
        EmitSdkLoadGpr(e, rcx, 1);
        EmitSdkLoadGpr(e, rdx, 2);
    }

    e.code.lea(r8, e.code.ptr[rdi + rdx]);  // dst_end
    e.code.lea(r9, e.code.ptr[rcx + rdx]);  // src_end

    e.code.cmp(rdx, 64);
    e.code.ja(tier_gt64, e.code.T_NEAR);
    e.code.cmp(rdx, 32);
    e.code.jae(tier_32_64, e.code.T_NEAR);
    e.code.cmp(rdx, 16);
    e.code.jae(tier_16_31, e.code.T_NEAR);
    e.code.cmp(rdx, 8);
    e.code.jae(tier_8_15, e.code.T_NEAR);
    e.code.cmp(rdx, 4);
    e.code.jae(tier_4_7, e.code.T_NEAR);

    // 1..3 bytes: load all 3 before storing any (overlap-safe)
    e.code.L(tier_le3);
    e.code.mov(r10, rdx);
    e.code.shr(r10, 1);
    e.code.lea(r11, e.code.ptr[rcx + r10]);
    rec(); e.code.movzx(eax, e.code.byte[r13 + rcx]);
    rec(); e.code.movzx(ebx, e.code.byte[r13 + r11]);
    rec(); e.code.movzx(r11d, e.code.byte[r13 + r9 - 1]);
    e.code.lea(r10, e.code.ptr[rdi + r10]);
    rec(); e.code.mov(e.code.byte[r13 + rdi], al);
    rec(); e.code.mov(e.code.byte[r13 + r10], bl);
    rec(); e.code.mov(e.code.byte[r13 + r8 - 1], r11b);
    e.code.jmp(copy_done, e.code.T_NEAR);

    // 4..7 bytes
    e.code.L(tier_4_7);
    rec(); e.code.mov(eax, e.code.dword[r13 + rcx]);
    rec(); e.code.mov(ebx, e.code.dword[r13 + r9 - 4]);
    rec(); e.code.mov(e.code.dword[r13 + rdi], eax);
    rec(); e.code.mov(e.code.dword[r13 + r8 - 4], ebx);
    e.code.jmp(copy_done, e.code.T_NEAR);

    // 8..15 bytes
    e.code.L(tier_8_15);
    rec(); e.code.mov(rax, e.code.qword[r13 + rcx]);
    rec(); e.code.mov(rbx, e.code.qword[r13 + r9 - 8]);
    rec(); e.code.mov(e.code.qword[r13 + rdi], rax);
    rec(); e.code.mov(e.code.qword[r13 + r8 - 8], rbx);
    e.code.jmp(copy_done, e.code.T_NEAR);

    // 16..31 bytes
    e.code.L(tier_16_31);
    rec(); e.code.movdqu(xmm0, e.code.xword[r13 + rcx]);
    rec(); e.code.movdqu(xmm1, e.code.xword[r13 + r9 - 16]);
    rec(); e.code.movdqu(e.code.xword[r13 + rdi], xmm0);
    rec(); e.code.movdqu(e.code.xword[r13 + r8 - 16], xmm1);
    e.code.jmp(copy_done, e.code.T_NEAR);

    // 32..64 bytes
    e.code.L(tier_32_64);
    if (has_avx2) {
        rec(); e.code.vmovdqu(ymm0, e.code.yword[r13 + rcx]);
        rec(); e.code.vmovdqu(ymm1, e.code.yword[r13 + r9 - 32]);
        rec(); e.code.vmovdqu(e.code.yword[r13 + rdi], ymm0);
        rec(); e.code.vmovdqu(e.code.yword[r13 + r8 - 32], ymm1);
        e.code.vzeroupper();
    } else {
        rec(); e.code.movdqu(xmm0, e.code.xword[r13 + rcx]);
        rec(); e.code.movdqu(xmm1, e.code.xword[r13 + rcx + 16]);
        rec(); e.code.movdqu(xmm2, e.code.xword[r13 + r9 - 32]);
        rec(); e.code.movdqu(xmm3, e.code.xword[r13 + r9 - 16]);
        rec(); e.code.movdqu(e.code.xword[r13 + rdi], xmm0);
        rec(); e.code.movdqu(e.code.xword[r13 + rdi + 16], xmm1);
        rec(); e.code.movdqu(e.code.xword[r13 + r8 - 32], xmm2);
        rec(); e.code.movdqu(e.code.xword[r13 + r8 - 16], xmm3);
    }
    e.code.jmp(copy_done, e.code.T_NEAR);

    // 65..262144 bytes (guaranteed non-overlapping)
    e.code.L(tier_gt64);
    if (has_avx2) {
        Xbyak::Label loop64;
        e.code.L(loop64);
        rec(); e.code.vmovdqu(ymm0, e.code.yword[r13 + rcx]);
        rec(); e.code.vmovdqu(ymm1, e.code.yword[r13 + rcx + 32]);
        rec(); e.code.vmovdqu(e.code.yword[r13 + rdi], ymm0);
        rec(); e.code.vmovdqu(e.code.yword[r13 + rdi + 32], ymm1);
        e.code.add(rcx, 64);
        e.code.add(rdi, 64);
        e.code.sub(rdx, 64);
        e.code.cmp(rdx, 64);
        e.code.ja(loop64, e.code.T_NEAR);
        rec(); e.code.vmovdqu(ymm0, e.code.yword[r13 + r9 - 64]);
        rec(); e.code.vmovdqu(ymm1, e.code.yword[r13 + r9 - 32]);
        rec(); e.code.vmovdqu(e.code.yword[r13 + r8 - 64], ymm0);
        rec(); e.code.vmovdqu(e.code.yword[r13 + r8 - 32], ymm1);
        e.code.vzeroupper();
    } else {
        Xbyak::Label loop32;
        e.code.L(loop32);
        rec(); e.code.movdqu(xmm0, e.code.xword[r13 + rcx]);
        rec(); e.code.movdqu(xmm1, e.code.xword[r13 + rcx + 16]);
        rec(); e.code.movdqu(e.code.xword[r13 + rdi], xmm0);
        rec(); e.code.movdqu(e.code.xword[r13 + rdi + 16], xmm1);
        e.code.add(rcx, 32);
        e.code.add(rdi, 32);
        e.code.sub(rdx, 32);
        e.code.cmp(rdx, 32);
        e.code.ja(loop32, e.code.T_NEAR);
        rec(); e.code.movdqu(xmm0, e.code.xword[r13 + r9 - 32]);
        rec(); e.code.movdqu(xmm1, e.code.xword[r13 + r9 - 16]);
        rec(); e.code.movdqu(e.code.xword[r13 + r8 - 32], xmm0);
        rec(); e.code.movdqu(e.code.xword[r13 + r8 - 16], xmm1);
    }

    e.code.L(copy_done);
    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, u64(kind));
        e.code.CallFunction(SdkNativeCheckMemPost);
    }
    EmitSdkLoadGpr(e, rdx, 2);
    EmitSdkBumpCall(e, kind, true, rdx);
    EmitSdkFastReturn(e, ctx);

    e.code.L(ret_zero);
    EmitSdkBumpCall(e, kind, false);
    EmitSdkFastReturn(e, ctx);
}

void EmitSdkMemset(A64EmitX64& e, A64EmitContext& ctx, int mode,
                   std::vector<CodePtr>& fault_sites, Xbyak::Label& fallback) {
    auto rec = [&] { fault_sites.push_back(e.code.getCurr()); };
    const bool has_avx2 = e.code.HasHostFeature(HostFeature::AVX2);

    Xbyak::Label ret_zero, tier_le3, tier_4_7, tier_8_15, tier_16_31, tier_32_64, tier_gt64, done;

    EmitSdkLoadGpr(e, rdi, 0);  // dst
    EmitSdkLoadGpr(e, rcx, 1);  // val
    EmitSdkLoadGpr(e, rdx, 2);  // len

    e.code.test(rdx, rdx);
    e.code.jz(ret_zero, e.code.T_NEAR);
    e.code.cmp(rdx, u32(SDK_MEM_MAX_LEN));
    e.code.ja(fallback, e.code.T_NEAR);

    EmitSdkCheckRangePages(e, rdi, rdx, r8, r9, rax, fallback);
    // Probe any secondary dst pages before writing a single byte (0 ops on single-page).
    EmitSdkProbeCrossPages(e, rdi, rdx, true, r8, r9, fault_sites);

    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, u64(SdkNativeKind::Memset));
        e.code.CallFunction(SdkNativeCheckMemPre);
        EmitSdkLoadGpr(e, rdi, 0);
        EmitSdkLoadGpr(e, rcx, 1);
        EmitSdkLoadGpr(e, rdx, 2);
    }

    // Replicate low byte of rcx across all 8 bytes of rax.
    e.code.movzx(eax, cl);
    e.code.mov(r9, 0x0101010101010101ULL);
    e.code.imul(rax, r9);
    e.code.lea(r8, e.code.ptr[rdi + rdx]);  // dst_end

    e.code.cmp(rdx, 64);
    e.code.ja(tier_gt64, e.code.T_NEAR);
    e.code.cmp(rdx, 32);
    e.code.jae(tier_32_64, e.code.T_NEAR);
    e.code.cmp(rdx, 16);
    e.code.jae(tier_16_31, e.code.T_NEAR);
    e.code.cmp(rdx, 8);
    e.code.jae(tier_8_15, e.code.T_NEAR);
    e.code.cmp(rdx, 4);
    e.code.jae(tier_4_7, e.code.T_NEAR);

    e.code.L(tier_le3);
    e.code.mov(r10, rdx);
    e.code.shr(r10, 1);
    e.code.lea(r10, e.code.ptr[rdi + r10]);
    rec(); e.code.mov(e.code.byte[r13 + rdi], al);
    rec(); e.code.mov(e.code.byte[r13 + r10], al);
    rec(); e.code.mov(e.code.byte[r13 + r8 - 1], al);
    e.code.jmp(done, e.code.T_NEAR);

    e.code.L(tier_4_7);
    rec(); e.code.mov(e.code.dword[r13 + rdi], eax);
    rec(); e.code.mov(e.code.dword[r13 + r8 - 4], eax);
    e.code.jmp(done, e.code.T_NEAR);

    e.code.L(tier_8_15);
    rec(); e.code.mov(e.code.qword[r13 + rdi], rax);
    rec(); e.code.mov(e.code.qword[r13 + r8 - 8], rax);
    e.code.jmp(done, e.code.T_NEAR);

    e.code.L(tier_16_31);
    e.code.movq(xmm0, rax);
    e.code.punpcklqdq(xmm0, xmm0);
    rec(); e.code.movdqu(e.code.xword[r13 + rdi], xmm0);
    rec(); e.code.movdqu(e.code.xword[r13 + r8 - 16], xmm0);
    e.code.jmp(done, e.code.T_NEAR);

    e.code.L(tier_32_64);
    if (has_avx2) {
        e.code.vmovq(xmm0, rax);
        e.code.vpbroadcastq(ymm0, xmm0);
        rec(); e.code.vmovdqu(e.code.yword[r13 + rdi], ymm0);
        rec(); e.code.vmovdqu(e.code.yword[r13 + r8 - 32], ymm0);
        e.code.vzeroupper();
    } else {
        e.code.movq(xmm0, rax);
        e.code.punpcklqdq(xmm0, xmm0);
        rec(); e.code.movdqu(e.code.xword[r13 + rdi], xmm0);
        rec(); e.code.movdqu(e.code.xword[r13 + rdi + 16], xmm0);
        rec(); e.code.movdqu(e.code.xword[r13 + r8 - 32], xmm0);
        rec(); e.code.movdqu(e.code.xword[r13 + r8 - 16], xmm0);
    }
    e.code.jmp(done, e.code.T_NEAR);

    e.code.L(tier_gt64);
    if (has_avx2) {
        e.code.vmovq(xmm0, rax);
        e.code.vpbroadcastq(ymm0, xmm0);
        Xbyak::Label loop64;
        e.code.L(loop64);
        rec(); e.code.vmovdqu(e.code.yword[r13 + rdi], ymm0);
        rec(); e.code.vmovdqu(e.code.yword[r13 + rdi + 32], ymm0);
        e.code.add(rdi, 64);
        e.code.sub(rdx, 64);
        e.code.cmp(rdx, 64);
        e.code.ja(loop64, e.code.T_NEAR);
        rec(); e.code.vmovdqu(e.code.yword[r13 + r8 - 64], ymm0);
        rec(); e.code.vmovdqu(e.code.yword[r13 + r8 - 32], ymm0);
        e.code.vzeroupper();
    } else {
        e.code.movq(xmm0, rax);
        e.code.punpcklqdq(xmm0, xmm0);
        Xbyak::Label loop32;
        e.code.L(loop32);
        rec(); e.code.movdqu(e.code.xword[r13 + rdi], xmm0);
        rec(); e.code.movdqu(e.code.xword[r13 + rdi + 16], xmm0);
        e.code.add(rdi, 32);
        e.code.sub(rdx, 32);
        e.code.cmp(rdx, 32);
        e.code.ja(loop32, e.code.T_NEAR);
        rec(); e.code.movdqu(e.code.xword[r13 + r8 - 32], xmm0);
        rec(); e.code.movdqu(e.code.xword[r13 + r8 - 16], xmm0);
    }

    e.code.L(done);
    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, u64(SdkNativeKind::Memset));
        e.code.CallFunction(SdkNativeCheckMemPost);
    }
    EmitSdkLoadGpr(e, rdx, 2);
    EmitSdkBumpCall(e, SdkNativeKind::Memset, true, rdx);
    EmitSdkFastReturn(e, ctx);

    e.code.L(ret_zero);
    EmitSdkBumpCall(e, SdkNativeKind::Memset, false);
    EmitSdkFastReturn(e, ctx);
}

void EmitSdkMemcmp(A64EmitX64& e, A64EmitContext& ctx, int mode,
                   std::vector<CodePtr>& fault_sites, Xbyak::Label& fallback) {
    auto rec = [&] { fault_sites.push_back(e.code.getCurr()); };
    const bool has_avx2 = e.code.HasHostFeature(HostFeature::AVX2);

    Xbyak::Label ret_eq, ret_res, tail_check, byte_loop, vec_diff;

    EmitSdkLoadGpr(e, rdi, 0);  // a
    EmitSdkLoadGpr(e, rcx, 1);  // b
    EmitSdkLoadGpr(e, rdx, 2);  // len
    if (mode == 2) {
        e.code.mov(r12, rdi);
    }

    e.code.test(rdx, rdx);
    e.code.jz(ret_eq, e.code.T_NEAR);
    e.code.cmp(rdx, u32(SDK_MEM_MAX_LEN));
    e.code.ja(fallback, e.code.T_NEAR);

    EmitSdkCheckRangePages(e, rdi, rdx, r8, r9, rax, fallback);
    EmitSdkCheckRangePages(e, rcx, rdx, r8, r9, rax, fallback);

    if (has_avx2) {
        e.code.cmp(rdx, 32);
        e.code.jb(tail_check, e.code.T_NEAR);
        Xbyak::Label vec_loop;
        e.code.L(vec_loop);
        rec(); e.code.vmovdqu(ymm0, e.code.yword[r13 + rdi]);
        rec(); e.code.vpcmpeqb(ymm0, ymm0, e.code.yword[r13 + rcx]);
        e.code.vpmovmskb(eax, ymm0);
        e.code.not_(eax);
        e.code.test(eax, eax);
        e.code.jnz(vec_diff, e.code.T_NEAR);
        e.code.add(rdi, 32);
        e.code.add(rcx, 32);
        e.code.sub(rdx, 32);
        e.code.cmp(rdx, 32);
        e.code.jae(vec_loop, e.code.T_NEAR);
        e.code.vzeroupper();
    }

    e.code.L(tail_check);
    e.code.test(rdx, rdx);
    e.code.jz(ret_eq, e.code.T_NEAR);
    e.code.L(byte_loop);
    rec(); e.code.movzx(eax, e.code.byte[r13 + rdi]);
    rec(); e.code.movzx(r8d, e.code.byte[r13 + rcx]);
    e.code.sub(eax, r8d);  // 32-bit sub zero-extends to 64-bit rax, matching A64 `sub w0, w8, w9`
    e.code.jnz(ret_res, e.code.T_NEAR);
    e.code.inc(rdi);
    e.code.inc(rcx);
    e.code.dec(rdx);
    e.code.jnz(byte_loop, e.code.T_NEAR);

    e.code.L(ret_eq);
    e.code.xor_(eax, eax);
    e.code.jmp(ret_res, e.code.T_NEAR);

    if (has_avx2) {
        e.code.L(vec_diff);
        e.code.vzeroupper();
        e.code.bsf(eax, eax);
        e.code.add(rdi, rax);
        e.code.add(rcx, rax);
        rec(); e.code.movzx(eax, e.code.byte[r13 + rdi]);
        rec(); e.code.movzx(r8d, e.code.byte[r13 + rcx]);
        e.code.sub(eax, r8d);
    }

    e.code.L(ret_res);
    EmitSdkStoreGpr(e, 0, rax);
    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, r12);
        e.code.mov(e.code.ABI_PARAM4, u64(SdkNativeKind::Memcmp));
        e.code.CallFunction(SdkNativeCheckReadOnly);
    }
    EmitSdkLoadGpr(e, rdx, 2);
    EmitSdkBumpCall(e, SdkNativeKind::Memcmp, true, rdx);
    EmitSdkFastReturn(e, ctx);
}

void EmitSdkStrlen(A64EmitX64& e, A64EmitContext& ctx, int mode,
                   std::vector<CodePtr>& fault_sites, Xbyak::Label& fallback) {
    auto rec = [&] { fault_sites.push_back(e.code.getCurr()); };
    const bool has_avx2 = e.code.HasHostFeature(HostFeature::AVX2);

    Xbyak::Label page_enter, byte_tail, byte_loop, chunk_done, found_zero, found_vec_zero;

    EmitSdkLoadGpr(e, rdi, 0);
    e.code.mov(r12, rdi);                   // original start pointer (callee-saved, survives mode 2 call)
    e.code.mov(rbx, u32(SDK_STR_MAX_LEN));  // exact inline scan budget: indices [0 .. SDK_STR_MAX_LEN - 1]

    e.code.L(page_enter);
    EmitSdkCheckSingleAddr(e, rdi, 0, r8, r9, rax, fallback);
    // Clamp chunk to min(bytes left in current 4 KiB page, remaining inline budget rbx) so
    // neither AVX2 nor byte_loop can ever scan past index SDK_STR_MAX_LEN - 1 (exact match to Mode 2).
    e.code.mov(eax, edi);
    e.code.and_(eax, 0xFFFu);
    e.code.mov(edx, 4096);
    e.code.sub(edx, eax);
    e.code.cmp(edx, ebx);
    e.code.cmova(edx, ebx);

    if (has_avx2) {
        e.code.cmp(edx, 32);
        e.code.jb(byte_tail, e.code.T_NEAR);
        e.code.vpxor(ymm0, ymm0, ymm0);
        Xbyak::Label vec_loop;
        e.code.L(vec_loop);
        rec(); e.code.vpcmpeqb(ymm1, ymm0, e.code.yword[r13 + rdi]);
        e.code.vpmovmskb(eax, ymm1);
        e.code.test(eax, eax);
        e.code.jnz(found_vec_zero, e.code.T_NEAR);
        e.code.add(rdi, 32);
        e.code.sub(edx, 32);
        e.code.sub(rbx, 32);
        e.code.cmp(edx, 32);
        e.code.jae(vec_loop, e.code.T_NEAR);
        e.code.vzeroupper();
    }

    e.code.L(byte_tail);
    e.code.test(edx, edx);
    e.code.jz(chunk_done, e.code.T_NEAR);
    e.code.L(byte_loop);
    rec(); e.code.cmp(e.code.byte[r13 + rdi], 0);
    e.code.je(found_zero, e.code.T_NEAR);
    e.code.inc(rdi);
    e.code.dec(rbx);
    e.code.dec(edx);
    e.code.jnz(byte_loop, e.code.T_NEAR);

    e.code.L(chunk_done);
    e.code.test(rbx, rbx);
    e.code.jz(fallback, e.code.T_NEAR);
    e.code.jmp(page_enter, e.code.T_NEAR);

    if (has_avx2) {
        e.code.L(found_vec_zero);
        e.code.vzeroupper();
        e.code.bsf(eax, eax);
        e.code.add(rdi, rax);
    }

    e.code.L(found_zero);
    e.code.mov(rax, rdi);
    e.code.sub(rax, r12);
    e.code.mov(rbx, rax);  // keep byte count across mode 2 call
    EmitSdkStoreGpr(e, 0, rax);
    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, r12);
        e.code.mov(e.code.ABI_PARAM4, u64(SdkNativeKind::Strlen));
        e.code.CallFunction(SdkNativeCheckReadOnly);
    }
    EmitSdkBumpCall(e, SdkNativeKind::Strlen, true, rbx);
    EmitSdkFastReturn(e, ctx);
}

void EmitSdkStrcmp(A64EmitX64& e, A64EmitContext& ctx, int mode,
                   std::vector<CodePtr>& fault_sites, Xbyak::Label& fallback) {
    auto rec = [&] { fault_sites.push_back(e.code.getCurr()); };
    const bool has_avx2 = e.code.HasHostFeature(HostFeature::AVX2);

    Xbyak::Label page_enter, byte_tail, byte_loop, chunk_done, found_diff, found_vec_stop;

    EmitSdkLoadGpr(e, rdi, 0);  // a
    EmitSdkLoadGpr(e, rcx, 1);  // b
    e.code.mov(r12, rdi);       // original a (callee-saved)
    e.code.mov(rbx, u32(SDK_STR_MAX_LEN));

    e.code.L(page_enter);
    EmitSdkCheckSingleAddr(e, rdi, 0, r8, r9, rax, fallback);
    EmitSdkCheckSingleAddr(e, rcx, 0, r8, r9, rax, fallback);
    // Safe bytes before EITHER pointer crosses its 4 KiB page OR exhausts inline budget rbx:
    // edx = min(4096 - (rdi & 0xFFF), 4096 - (rcx & 0xFFF), rbx)
    e.code.mov(eax, edi);
    e.code.and_(eax, 0xFFFu);
    e.code.mov(r8d, ecx);
    e.code.and_(r8d, 0xFFFu);
    e.code.cmp(eax, r8d);
    e.code.cmovb(eax, r8d);  // max(off_a, off_b)
    e.code.mov(edx, 4096);
    e.code.sub(edx, eax);
    e.code.cmp(edx, ebx);
    e.code.cmova(edx, ebx);

    if (has_avx2) {
        e.code.cmp(edx, 32);
        e.code.jb(byte_tail, e.code.T_NEAR);
        e.code.vpxor(ymm2, ymm2, ymm2);
        Xbyak::Label vec_loop;
        e.code.L(vec_loop);
        rec(); e.code.vmovdqu(ymm0, e.code.yword[r13 + rdi]);
        rec(); e.code.vpcmpeqb(ymm1, ymm0, e.code.yword[r13 + rcx]);  // 0xFF where a==b
        e.code.vpcmpeqb(ymm3, ymm0, ymm2);                             // 0xFF where a==0
        e.code.vpandn(ymm1, ymm3, ymm1);                               // 0xFF where a!=0 && a==b
        e.code.vpmovmskb(eax, ymm1);
        e.code.not_(eax);
        e.code.test(eax, eax);
        e.code.jnz(found_vec_stop, e.code.T_NEAR);
        e.code.add(rdi, 32);
        e.code.add(rcx, 32);
        e.code.sub(edx, 32);
        e.code.sub(rbx, 32);
        e.code.cmp(edx, 32);
        e.code.jae(vec_loop, e.code.T_NEAR);
        e.code.vzeroupper();
    }

    e.code.L(byte_tail);
    e.code.test(edx, edx);
    e.code.jz(chunk_done, e.code.T_NEAR);
    e.code.L(byte_loop);
    rec(); e.code.movzx(eax, e.code.byte[r13 + rdi]);
    rec(); e.code.movzx(r8d, e.code.byte[r13 + rcx]);
    e.code.cmp(eax, r8d);
    e.code.jne(found_diff, e.code.T_NEAR);
    e.code.test(eax, eax);
    e.code.jz(found_diff, e.code.T_NEAR);
    e.code.inc(rdi);
    e.code.inc(rcx);
    e.code.dec(rbx);
    e.code.dec(edx);
    e.code.jnz(byte_loop, e.code.T_NEAR);

    e.code.L(chunk_done);
    e.code.test(rbx, rbx);
    e.code.jz(fallback, e.code.T_NEAR);
    e.code.jmp(page_enter, e.code.T_NEAR);

    if (has_avx2) {
        e.code.L(found_vec_stop);
        e.code.vzeroupper();
        e.code.bsf(eax, eax);
        e.code.add(rdi, rax);
        e.code.add(rcx, rax);
        rec(); e.code.movzx(eax, e.code.byte[r13 + rdi]);
        rec(); e.code.movzx(r8d, e.code.byte[r13 + rcx]);
    }

    e.code.L(found_diff);
    e.code.sub(eax, r8d);  // zero-extended 32-bit difference in rax
    e.code.mov(rbx, rdi);
    e.code.sub(rbx, r12);
    e.code.inc(rbx);  // bytes compared
    EmitSdkStoreGpr(e, 0, rax);
    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, r12);
        e.code.mov(e.code.ABI_PARAM4, u64(SdkNativeKind::Strcmp));
        e.code.CallFunction(SdkNativeCheckReadOnly);
    }
    EmitSdkBumpCall(e, SdkNativeKind::Strcmp, true, rbx);
    EmitSdkFastReturn(e, ctx);
}

void EmitSdkIcsEnter(A64EmitX64& e, A64EmitContext& ctx, int mode,
                     std::vector<CodePtr>& fault_sites, Xbyak::Label& fallback) {
    auto rec = [&] { fault_sites.push_back(e.code.getCurr()); };
    EmitSdkLoadGpr(e, rdi, 0);  // ICS*
    EmitSdkCheckSingleAddr(e, rdi, 3, r8, r9, rax, fallback);

    e.code.MovCoreRef(r8, CoreRef::Tpidrro, u64(e.conf.tpidrro_el0));
    e.code.mov(r8, e.code.qword[r8]);
    if (mode == 2) {
        e.code.mov(r12, r8);
    }
    e.code.add(r8, 272);
    e.code.jc(fallback, e.code.T_NEAR);
    EmitSdkCheckSingleAddr(e, r8, 3, r9, r10, rax, fallback);

    rec(); e.code.mov(ecx, e.code.dword[r13 + r8]);  // current thread handle
    e.code.xor_(eax, eax);                           // expected = 0
    rec(); e.code.lock(); e.code.cmpxchg(e.code.dword[r13 + rdi], ecx);
    e.code.jne(fallback, e.code.T_NEAR);
    EmitSdkClearExclusive(e);

    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, r12);
        e.code.mov(e.code.ABI_PARAM4, u64(SdkNativeKind::IcsEnter));
        e.code.CallFunction(SdkNativeCheckLock);
    }
    EmitSdkBumpCall(e, SdkNativeKind::IcsEnter, false);
    EmitSdkFastReturn(e, ctx);
}

void EmitSdkIcsLeave(A64EmitX64& e, A64EmitContext& ctx, int mode,
                     std::vector<CodePtr>& fault_sites, Xbyak::Label& fallback) {
    auto rec = [&] { fault_sites.push_back(e.code.getCurr()); };
    EmitSdkLoadGpr(e, rdi, 0);  // ICS*
    EmitSdkCheckSingleAddr(e, rdi, 3, r8, r9, rax, fallback);

    e.code.MovCoreRef(r8, CoreRef::Tpidrro, u64(e.conf.tpidrro_el0));
    e.code.mov(r8, e.code.qword[r8]);
    if (mode == 2) {
        e.code.mov(r12, r8);
    }
    e.code.add(r8, 272);
    e.code.jc(fallback, e.code.T_NEAR);
    EmitSdkCheckSingleAddr(e, r8, 3, r9, r10, rax, fallback);

    rec(); e.code.mov(eax, e.code.dword[r13 + r8]);  // expected = handle
    e.code.xor_(ecx, ecx);                           // desired = 0
    rec(); e.code.lock(); e.code.cmpxchg(e.code.dword[r13 + rdi], ecx);
    e.code.jne(fallback, e.code.T_NEAR);
    EmitSdkClearExclusive(e);

    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, r12);
        e.code.mov(e.code.ABI_PARAM4, u64(SdkNativeKind::IcsLeave));
        e.code.CallFunction(SdkNativeCheckLock);
    }
    EmitSdkBumpCall(e, SdkNativeKind::IcsLeave, false);
    EmitSdkFastReturn(e, ctx);
}

void EmitSdkIcsIsLocked(A64EmitX64& e, A64EmitContext& ctx, int mode,
                        std::vector<CodePtr>& fault_sites, Xbyak::Label& fallback) {
    auto rec = [&] { fault_sites.push_back(e.code.getCurr()); };
    EmitSdkLoadGpr(e, rdi, 0);
    if (mode == 2) {
        e.code.mov(r12, rdi);
    }
    EmitSdkCheckSingleAddr(e, rdi, 3, r8, r9, rax, fallback);

    e.code.MovCoreRef(r8, CoreRef::Tpidrro, u64(e.conf.tpidrro_el0));
    e.code.mov(r8, e.code.qword[r8]);
    if (mode == 2) {
        e.code.mov(rbx, r8);
    }
    e.code.add(r8, 272);
    e.code.jc(fallback, e.code.T_NEAR);
    EmitSdkCheckSingleAddr(e, r8, 3, r9, r10, rax, fallback);

    rec(); e.code.mov(eax, e.code.dword[r13 + r8]);   // handle
    rec(); e.code.mov(ecx, e.code.dword[r13 + rdi]);  // lock word
    e.code.and_(ecx, 0xBFFFFFFFu);
    e.code.cmp(eax, ecx);
    e.code.sete(al);
    e.code.movzx(eax, al);

    EmitSdkStoreGpr(e, 0, rax);
    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, r12);
        e.code.mov(e.code.ABI_PARAM4, rbx);
        e.code.CallFunction(SdkNativeCheckIsLocked);
    }
    EmitSdkBumpCall(e, SdkNativeKind::IcsIsLocked, false);
    EmitSdkFastReturn(e, ctx);
}

void EmitSdkLockMutex(A64EmitX64& e, A64EmitContext& ctx, int mode,
                      std::vector<CodePtr>& fault_sites, Xbyak::Label& fallback) {
    auto rec = [&] { fault_sites.push_back(e.code.getCurr()); };
    EmitSdkLoadGpr(e, rdi, 0);  // MutexType*
    EmitSdkCheckSingleAddr(e, rdi, 27, r8, r9, rax, fallback);
    // Require [x0..x0+27] on one 4 KiB page so +8 store cannot fault after +24 CAS succeeds.
    e.code.lea(rax, e.code.ptr[rdi + 27]);
    e.code.xor_(rax, rdi);
    e.code.shr(rax, 12);
    e.code.jnz(fallback, e.code.T_NEAR);

    e.code.MovCoreRef(r8, CoreRef::Tpidrro, u64(e.conf.tpidrro_el0));
    e.code.mov(r8, e.code.qword[r8]);
    if (mode == 2) {
        e.code.mov(r12, r8);
    }
    e.code.add(r8, 272);
    e.code.jc(fallback, e.code.T_NEAR);
    EmitSdkCheckSingleAddr(e, r8, 3, r9, r10, rax, fallback);

    rec(); e.code.mov(ecx, e.code.dword[r13 + r8]);        // handle
    rec(); e.code.movzx(edx, e.code.byte[r13 + rdi + 1]);  // is_recursive

    Xbyak::Label try_acquire, inc_nest;
    e.code.cmp(edx, 1);
    e.code.jne(try_acquire, e.code.T_NEAR);
    rec(); e.code.mov(eax, e.code.dword[r13 + rdi + 24]);
    e.code.and_(eax, 0xBFFFFFFFu);
    e.code.cmp(eax, ecx);
    e.code.je(inc_nest, e.code.T_NEAR);  // Recursive re-lock skips ICS::Enter (no CASA -> do not clear exclusive_state)

    e.code.L(try_acquire);
    e.code.xor_(eax, eax);
    rec(); e.code.lock(); e.code.cmpxchg(e.code.dword[r13 + rdi + 24], ecx);
    e.code.jne(fallback, e.code.T_NEAR);
    EmitSdkClearExclusive(e);

    e.code.L(inc_nest);
    rec(); e.code.inc(e.code.dword[r13 + rdi + 8]);

    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, r12);
        e.code.mov(e.code.ABI_PARAM4, u64(SdkNativeKind::LockMutex));
        e.code.CallFunction(SdkNativeCheckLock);
    }
    EmitSdkBumpCall(e, SdkNativeKind::LockMutex, false);
    EmitSdkFastReturn(e, ctx);
}

void EmitSdkUnlockMutex(A64EmitX64& e, A64EmitContext& ctx, int mode,
                        std::vector<CodePtr>& fault_sites, Xbyak::Label& fallback) {
    auto rec = [&] { fault_sites.push_back(e.code.getCurr()); };
    EmitSdkLoadGpr(e, rdi, 0);  // MutexType*
    EmitSdkCheckSingleAddr(e, rdi, 27, r8, r9, rax, fallback);
    // Require [x0+8..x0+27] on one 4 KiB page so +24 CAS cannot fault after +8 store succeeds.
    e.code.lea(r9, e.code.ptr[rdi + 8]);
    e.code.lea(rax, e.code.ptr[rdi + 27]);
    e.code.xor_(rax, r9);
    e.code.shr(rax, 12);
    e.code.jnz(fallback, e.code.T_NEAR);

    e.code.MovCoreRef(r8, CoreRef::Tpidrro, u64(e.conf.tpidrro_el0));
    e.code.mov(r8, e.code.qword[r8]);
    if (mode == 2) {
        e.code.mov(r12, r8);
    }
    e.code.add(r8, 272);
    e.code.jc(fallback, e.code.T_NEAR);
    EmitSdkCheckSingleAddr(e, r8, 3, r9, r10, rax, fallback);

    rec(); e.code.mov(ecx, e.code.dword[r13 + r8]);       // handle
    rec(); e.code.mov(edx, e.code.dword[r13 + rdi + 8]);  // nest_count
    e.code.sub(edx, 1);

    Xbyak::Label final_unlock, done_unlock;
    e.code.jz(final_unlock, e.code.T_NEAR);

    // Still nested > 0 (or wrapped): write decremented nest_count and return (no CASL -> keep exclusive_state).
    rec(); e.code.mov(e.code.dword[r13 + rdi + 8], edx);
    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, r12);
        e.code.mov(e.code.ABI_PARAM4, u64(SdkNativeKind::UnlockMutex) | 0x100ULL);
        e.code.CallFunction(SdkNativeCheckLock);
    }
    e.code.jmp(done_unlock, e.code.T_NEAR);

    e.code.L(final_unlock);
    // Pre-check uncontended ownership BEFORE clearing nest_count: if waiter bit is already set
    // or another thread owns [x0+24], fall back cleanly without ever mutating [x0+8].
    rec(); e.code.mov(eax, e.code.dword[r13 + rdi + 24]);
    e.code.cmp(eax, ecx);
    e.code.jne(fallback, e.code.T_NEAR);
    rec(); e.code.mov(e.code.dword[r13 + rdi + 8], u32(0));
    e.code.mov(eax, ecx);   // expected = handle
    e.code.xor_(edx, edx);  // desired = 0
    rec(); e.code.lock(); e.code.cmpxchg(e.code.dword[r13 + rdi + 24], edx);
    Xbyak::Label cas_ok;
    e.code.je(cas_ok, e.code.T_NEAR);
    // Waiter bit arrived between pre-check and CAS: this thread still exclusively owns the lock,
    // so restoring nest_count = 1 before falling through to untouched UnlockMutex+0x00 is race-free.
    rec(); e.code.mov(e.code.dword[r13 + rdi + 8], u32(1));
    e.code.jmp(fallback, e.code.T_NEAR);

    e.code.L(cas_ok);
    EmitSdkClearExclusive(e);
    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, r12);
        e.code.mov(e.code.ABI_PARAM4, u64(SdkNativeKind::UnlockMutex));
        e.code.CallFunction(SdkNativeCheckLock);
    }

    e.code.L(done_unlock);
    EmitSdkBumpCall(e, SdkNativeKind::UnlockMutex, false);
    EmitSdkFastReturn(e, ctx);
}

void EmitSdkGetSystemTick(A64EmitX64& e, A64EmitContext& ctx, int mode, Xbyak::Label& fallback) {
    // Matches EmitA64GetCNTPCT inline wall-clock calculation bit-for-bit.
    e.code.lfence();
    e.code.rdtsc();
    e.code.lfence();
    e.code.shl(rdx, 32);
    e.code.or_(rax, rdx);
    e.code.mov(rcx, reinterpret_cast<u64>(e.conf.inline_cntpct_factor));
    e.code.mov(rcx, e.code.qword[rcx]);
    e.code.test(rcx, rcx);
    e.code.jz(fallback, e.code.T_NEAR);
    e.code.mul(rcx);  // rdx:rax = tsc * factor; result in rdx

    if (e.conf.inline_cntpct_last != nullptr) {
        Xbyak::Label no_pause;
        e.code.MovCoreRef(rcx, CoreRef::CntpctLast, reinterpret_cast<u64>(e.conf.inline_cntpct_last));
        e.code.mov(rax, rdx);
        e.code.sub(rax, e.code.qword[rcx]);
        e.code.cmp(rax, u32(e.conf.inline_cntpct_spin_ticks & 0x7FFFFFFFu));
        e.code.jae(no_pause, e.code.T_NEAR);
        e.code.pause();
        e.code.pause();
        e.code.L(no_pause);
        e.code.mov(e.code.qword[rcx], rdx);
    }

    EmitSdkStoreGpr(e, 0, rdx);
    if (mode == 2) {
        e.code.MovCoreRef(e.code.ABI_PARAM1, CoreRef::Callbacks, u64(e.conf.callbacks));
        e.code.mov(e.code.ABI_PARAM2, rdx);
        e.code.CallFunction(SdkNativeCheckTick);
    }
    EmitSdkBumpCall(e, SdkNativeKind::GetSystemTick, false);
    EmitSdkFastReturn(e, ctx);
}

void EmitSdkGetTlsValue(A64EmitX64& e, A64EmitContext& ctx, int mode,
                        std::vector<CodePtr>& fault_sites, Xbyak::Label& fallback) {
    auto rec = [&] { fault_sites.push_back(e.code.getCurr()); };
    EmitSdkLoadGpr(e, rdi, 0);
    if (mode == 2) {
        e.code.mov(r12, rdi);
    }
    e.code.MovCoreRef(r8, CoreRef::Tpidrro, u64(e.conf.tpidrro_el0));
    e.code.mov(r8, e.code.qword[r8]);
    if (mode == 2) {
        e.code.mov(rbx, r8);
    }
    e.code.add(r8, 0x1f8);
    e.code.jc(fallback, e.code.T_NEAR);
    EmitSdkCheckSingleAddr(e, r8, 7, r9, r10, rax, fallback);
    rec(); e.code.mov(r8, e.code.qword[r13 + r8]);  // ThreadType*

    // Exact match to A64 `add x8, x8, w0, uxtw #3; ldr x0, [x8, #0x80]`
    e.code.mov(edi, edi);  // zero-extend 32-bit slot index
    e.code.shl(rdi, 3);
    e.code.add(rdi, 0x80);
    e.code.add(r8, rdi);
    e.code.jc(fallback, e.code.T_NEAR);
    EmitSdkCheckSingleAddr(e, r8, 7, r9, r10, rax, fallback);
    rec(); e.code.mov(rax, e.code.qword[r13 + r8]);

    EmitSdkStoreGpr(e, 0, rax);
    if (mode == 2) {
        e.code.mov(e.code.ABI_PARAM1, e.code.ABI_JIT_PTR);
        e.code.mov(e.code.ABI_PARAM2, r13);
        e.code.mov(e.code.ABI_PARAM3, r12);
        e.code.mov(e.code.ABI_PARAM4, rbx);
        e.code.CallFunction(SdkNativeCheckTls);
    }
    EmitSdkBumpCall(e, SdkNativeKind::GetTlsValue, false);
    EmitSdkFastReturn(e, ctx);
}

}  // namespace

void A64EmitX64::GenSdkFaultRetStub() {
    if (SdkNativeMode() == 0) {
        return;
    }
    code.align();
    sdk_fault_ret_stub = code.getCurr<void (*)()>();
    if (code.HasHostFeature(HostFeature::AVX)) {
        code.vzeroupper();
    }
    code.ret();
}

u32 A64EmitX64::EmitSdkNativeFastPath(A64EmitContext& ctx, SdkNativeKind kind) {
    const int mode = SdkNativeMode();
    if (mode == 0 || kind == SdkNativeKind::None || ctx.IsSingleStep() || conf.enable_cycle_counting) {
        return 0u;
    }
    if (kind == SdkNativeKind::GetSystemTick) {
        if (cntpct_fallback == nullptr || conf.inline_cntpct_factor == nullptr) {
            return 0u;
        }
        Xbyak::Label fallback;
        EmitSdkGetSystemTick(*this, ctx, mode, fallback);
        code.L(fallback);
        EmitSdkBumpFallback(*this, kind);
        return SdkNativeCoveredBytes(kind);
    }

    // Memory & lock fast paths require fastmem + SEH handler and standard 8-byte PageEntryData layout.
    if (!conf.fastmem_pointer || !exception_handler.SupportsFastmem() || sdk_fault_ret_stub == nullptr) {
        return 0u;
    }
    if (conf.page_table != nullptr && (conf.page_table_log2_stride != 3 || conf.page_table_marked_bit != 0)) {
        return 0u;
    }
    const bool is_atomic_lock = kind == SdkNativeKind::IcsEnter || kind == SdkNativeKind::IcsLeave ||
                                kind == SdkNativeKind::LockMutex || kind == SdkNativeKind::UnlockMutex;
    if (is_atomic_lock &&
        (!conf.fastmem_exclusive_access ||
         (conf.global_monitor != nullptr && !conf.HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor)))) {
        // When GlobalMonitor is active (Accurate/Paranoid/Debugging/Unsafe without
        // Unsafe_IgnoreGlobalMonitor) or exclusive fastmem is disabled, do NOT emit native
        // bare lock-cmpxchg fast paths; fall back to untouched ARM64 CASA/CASL so cross-core
        // GlobalMonitor reservations are tracked and cleared identically to =0.
        return 0u;
    }
    const bool needs_tpidrro = is_atomic_lock || kind == SdkNativeKind::IcsIsLocked ||
                               kind == SdkNativeKind::GetTlsValue;
    if (needs_tpidrro && conf.tpidrro_el0 == nullptr) {
        return 0u;
    }

    std::vector<CodePtr> fault_sites;
    fault_sites.reserve(32);
    Xbyak::Label fallback;

    switch (kind) {
    case SdkNativeKind::IcsEnter:
        EmitSdkIcsEnter(*this, ctx, mode, fault_sites, fallback);
        break;
    case SdkNativeKind::IcsLeave:
        EmitSdkIcsLeave(*this, ctx, mode, fault_sites, fallback);
        break;
    case SdkNativeKind::IcsIsLocked:
        EmitSdkIcsIsLocked(*this, ctx, mode, fault_sites, fallback);
        break;
    case SdkNativeKind::LockMutex:
        EmitSdkLockMutex(*this, ctx, mode, fault_sites, fallback);
        break;
    case SdkNativeKind::UnlockMutex:
        EmitSdkUnlockMutex(*this, ctx, mode, fault_sites, fallback);
        break;
    case SdkNativeKind::GetTlsValue:
        EmitSdkGetTlsValue(*this, ctx, mode, fault_sites, fallback);
        break;
    case SdkNativeKind::Memcpy:
    case SdkNativeKind::Memmove:
        EmitSdkMemcpyOrMove(*this, ctx, kind, mode, fault_sites, fallback);
        break;
    case SdkNativeKind::Memset:
        EmitSdkMemset(*this, ctx, mode, fault_sites, fallback);
        break;
    case SdkNativeKind::Memcmp:
        EmitSdkMemcmp(*this, ctx, mode, fault_sites, fallback);
        break;
    case SdkNativeKind::Strcmp:
        EmitSdkStrcmp(*this, ctx, mode, fault_sites, fallback);
        break;
    case SdkNativeKind::Strlen:
        EmitSdkStrlen(*this, ctx, mode, fault_sites, fallback);
        break;
    default:
        return 0u;
    }

    code.L(fallback);
    const CodePtr fb_ptr = code.getCurr();
    EmitSdkBumpFallback(*this, kind);

    // Register every fastmem instruction in the fast path so any hardware fault redirects
    // cleanly via sdk_fault_ret_stub to fb_ptr (untouched original ARM64 block).
    const DoNotFastmemMarker marker{ctx.Location(), 0u};
    for (CodePtr site : fault_sites) {
        AddFastmemPatch(site, fb_ptr, sdk_fault_ret_stub, marker, false);
    }
    return SdkNativeCoveredBytes(kind);
}

}  // namespace Dynarmic::Backend::X64
