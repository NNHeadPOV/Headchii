// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <charconv>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "common/common_types.h"

namespace Vulkan::SubmissionPolicy {

// Neither allocation may consume the recording or publish its tick. Finalize only
// after the queue owns the chunk, while the worker is still excluded.
template <typename Chunk, typename Queue, typename Acquire, typename Finalize>
bool HandOff(std::unique_ptr<Chunk>& recording, Queue& queue, std::mutex& mutex,
             const bool& worker_waiting, Acquire acquire, Finalize finalize) {
    static_assert(std::is_nothrow_invocable_v<Finalize&, Chunk&>);
    auto next = acquire();
    std::scoped_lock lock{mutex};
    auto& queued = queue.emplace();
    queued = std::exchange(recording, std::move(next));
    finalize(*queued);
    return worker_waiting;
}

inline constexpr u32 DefaultNativeBudget = 128;

enum class Action {
    None,
    Dispatch,
    Flush,
};

inline std::optional<u32> ParseBudget(std::string_view value) {
    if (value.empty()) {
        return std::nullopt;
    }
    u32 budget{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), budget);
    if (error != std::errc{} || end != value.data() + value.size() || budget == 0) {
        return std::nullopt;
    }
    return budget;
}

constexpr Action Advance(u32& counter, bool native, bool android,
                         u32 native_budget = DefaultNativeBudget, u32 legacy_budget = 4096,
                         bool pass_boundary = false) {
    ++counter;
    if (native && !android) {
        if (counter >= native_budget || (pass_boundary && counter >= native_budget / 2)) {
            counter = 0;
            return Action::Flush;
        }
        return counter % 32 == 0 ? Action::Dispatch : Action::None;
    }
    const u32 check_mask = android ? 3 : 31;
    if ((counter & check_mask) != check_mask) {
        return Action::None;
    }
    if (counter < (android ? 512U : legacy_budget)) {
        return Action::Dispatch;
    }
    counter = 0;
    return Action::Flush;
}

} // namespace Vulkan::SubmissionPolicy
