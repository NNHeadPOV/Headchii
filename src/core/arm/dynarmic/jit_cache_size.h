// SPDX-License-Identifier: GPL-3.0-or-later

// The size of the 64-bit CPU recompiler's code cache: the built-in one, FRITCHII_JIT_CACHE_MIB, and
// the small one of a process without a page table.

#pragma once

#include <cstdlib>
#include <optional>

#include "common/common_types.h"

namespace Core {

/// The built-in size in MiB.
#if defined(ARCHITECTURE_arm64) || defined(__sun__) || defined(__NetBSD__) || defined(__DragonFly__) || defined(__OpenBSD__)
inline constexpr u32 JitCacheStandardMiB = 128;
#elif defined(_WIN32)
/// Windows, where the code cache is only an address range until code is written into it (memory is
/// committed 4 MiB at a time, BlockOfCode::EnsureMemoryCommitted). The block list's warm-up
/// (FRITCHII_JIT_BLOCK_LIST) stops while half of the smaller region is still free. 512 MiB has
/// 128 MiB of near code, so it stopped at 62 MiB, and Ocarina of Time's list of 693,598 blocks
/// takes about 78 (and about 300 of far code). 1024 MiB has 256 and 768, and warms up to about 126.
inline constexpr u32 JitCacheStandardMiB = 1024;
#else
/// Other hosts, where the larger cache is not measured.
inline constexpr u32 JitCacheStandardMiB = 512;
#endif
/// Without a page table (null JIT): not worth more memory.
inline constexpr u32 JitCacheNullMiB = 8;

/// What FRITCHII_JIT_CACHE_MIB takes. With far code a link is kept as a 30-bit offset and sits in
/// the near region (at most 960 MiB of 1536), and jumps reach 2 GiB. A cache of 1024 MiB or less
/// is in reach of both whatever the layout.
inline constexpr u32 JitCacheLeastMiB = 512;
inline constexpr u32 JitCacheMostMiB = 1536;

/// FRITCHII_JIT_CACHE_MIB's text (null when unset) as MiB; nothing when it is unset, 0 or outside
/// the range, and the built-in size stays.
inline std::optional<u32> JitCacheSetting(const char* text) {
    const unsigned long mib = text != nullptr ? std::strtoul(text, nullptr, 10) : 0;
    if (mib < JitCacheLeastMiB || mib > JitCacheMostMiB) {
        return std::nullopt;
    }
    return static_cast<u32>(mib);
}

/// The size in bytes ArmDynarmic64::MakeJit gives the recompiler. `setting` is
/// FRITCHII_JIT_CACHE_MIB's text (null when unset).
inline u32 JitCacheBytes(const char* setting, bool has_page_table) {
    if (!has_page_table) {
        return JitCacheNullMiB << 20;
    }
    return JitCacheSetting(setting).value_or(JitCacheStandardMiB) << 20;
}

} // namespace Core
