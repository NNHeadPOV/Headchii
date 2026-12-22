// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace Vulkan {
// One owner, one generation of a kept index. Callers serialize access under kept_mutex.
// The hash only selects candidates. A draw still needs a full key and the exact record
// selected by the live shader environment (including the storage pointer answers).
template <class Key, class Pipeline>
struct PrimeSlot {
    Key key{};
    const void* record{};
    std::unique_ptr<Pipeline> ready;

    std::unique_ptr<Pipeline> Take(const Key& live, const void* match) {
        if (!ready || !match || record != match || !(key == live)) {
            return {};
        }
        return std::move(ready);
    }
};

// Full compute key hashes observed in slow dispatches for PrimeTitle.
// A single key may have several different prepared storage pointer environments.
inline constexpr std::array<std::uint64_t, 3> PrimeCompute{
    0xd59697e735c273bcULL, 0x419818f934d40436ULL, 0x7af471bf42a83d5cULL};

template <class Key, class Pipeline>
struct PrimeVariants {
    static constexpr std::size_t Capacity = 3;
    std::array<PrimeSlot<Key, Pipeline>, Capacity> slots{};

    // A disk hit by key alone cannot tell which of several records is ready.
    static constexpr bool Eligible(std::size_t count, bool disk_hit) {
        return count > 0 && count <= Capacity && !(disk_hit && count == 1);
    }

    std::unique_ptr<Pipeline> Take(const Key& live, const void* matched) {
        for (auto& slot : slots) {
            if (auto pipeline = slot.Take(live, matched)) {
                return pipeline;
            }
        }
        return {};
    }
};
} // namespace Vulkan
