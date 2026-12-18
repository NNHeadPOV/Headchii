// SPDX-FileCopyrightText: Copyright 2026 Headchii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>

#include "common/common_types.h"

namespace Dynarmic::Backend::X64 {

/// Hot guest SDK library functions recognized automatically by complete-code FNV-1a hash
/// (never by fixed address) and accelerated with inline x86-64/AVX2 fast paths.
enum class SdkNativeKind : u8 {
    None = 0,
    IcsEnter,
    IcsLeave,
    IcsIsLocked,
    LockMutex,
    UnlockMutex,
    GetSystemTick,
    GetTlsValue,
    Memcpy,
    Memmove,
    Memset,
    Memcmp,
    Strcmp,
    Strlen,
    Count,
};

/// Boot-time switch HEADCHI_JIT_SDK_NATIVE:
///   0 (default) = off (exact original code)
///   1           = native inline fast paths + 10 s stats log
///   2           = check mode (inline fast path + reference comparison, diffs must be 0)
int SdkNativeMode();

/// Human-readable short name for logging.
const char* SdkNativeName(SdkNativeKind kind);

/// Exact guest byte length (num_words * 4) covered by a matched SDK signature,
/// used to register the full function range in block_ranges for SMC invalidation.
u32 SdkNativeCoveredBytes(SdkNativeKind kind);

/// Recognize a hot SDK function entry at `pc` using an O(1) first-word filter followed by
/// complete-code 64-bit FNV-1a hashing. Returns SdkNativeKind::None on mismatch.
SdkNativeKind MatchSdkNative(u64 pc, const std::function<std::optional<u32>(u64)>& get_code);

/// Periodic 10-second summary log (calls/s, MB/s, fallbacks, and diffs in mode 2).
/// Safe to call from any JIT thread; internally throttled via atomic timestamp.
void MaybeLogSdkNativeStats();

/// Snapshot of aggregate counters (for tests / diagnostics).
struct SdkNativeTotals {
    u64 calls = 0;
    u64 bytes = 0;
    u64 fallbacks = 0;
    u64 checked = 0;
    u64 diffs = 0;
};
SdkNativeTotals GetSdkNativeTotals(SdkNativeKind kind);
u64 GetSdkNativeTotalChecked();
u64 GetSdkNativeTotalDiffs();
void ResetSdkNativeStats();

}  // namespace Dynarmic::Backend::X64
