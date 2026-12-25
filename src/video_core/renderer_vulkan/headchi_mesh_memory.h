// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

#include "common/common_types.h"

/// Emulated mesh draws on a small AMD card (small_amd_card.h) when no memory is left for the
/// buffers they write to. The draw takes an arena the GPU is done with first, or a smaller one, or
/// is left out; before, the driver's error ended the process. The idea is Lichii's (#3989 by
/// Zortos). HEADCHI_MESH_NO_MEMORY (boot): 1 or unset = on such a card, 0 = never, 2 = on any card.
/// HEADCHI_FAIL_MESH=<n> (boot, default 0 = never) refuses every n-th request, to run this on a PC
/// with enough memory.
namespace Vulkan::MeshMemory {

/// Frames until a refused arena is asked for again: each try frees the idle staging buffers.
inline constexpr u64 RetryFrames = 60;

/// The smallest arena worth a try: the draws that don't fit in it are cut off.
inline constexpr u64 MinArenaSize = u64{16} << 20;

/// After an arena of `wanted` bytes was refused: frees what can be freed and, when no earlier
/// submission has an arena either, makes the largest one there is memory for. Returns the arena to
/// take once the GPU is done with its `tick`, or the end when there is none.
/// `try_make(size)` adds an arena to `arenas`, or doesn't when it is refused.
template <typename Arenas, typename FreeIdle, typename TryMake>
[[nodiscard]] auto Recover(Arenas& arenas, u64 wanted, FreeIdle&& free_idle, TryMake&& try_make) {
    free_idle();
    for (u64 size = wanted; arenas.empty() && size >= MinArenaSize; size /= 2) {
        try_make(size);
    }
    return std::ranges::min_element(arenas, {}, &Arenas::value_type::tick);
}

} // namespace Vulkan::MeshMemory
