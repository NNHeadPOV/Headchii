// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

#include "common/common_types.h"

namespace VideoCommon {

/// From how many bytes in buffers on the collector deletes those unused for two seconds, and from
/// where on those unused for one.
struct BufferLimits {
    u64 collect_from{};
    u64 aggressive_from{};

    bool operator==(const BufferLimits&) const = default;
};

/// What BufferKeep decides by, read again every full tick.
struct BufferMemory {
    u64 used{};    ///< Device memory in use, the buffers included
    u64 budget{};  ///< What the driver allows now; other programs shrink it
    u64 hint{};    ///< BufferKeep::PackHint, from the texture cache
    u64 buffers{}; ///< Bytes in buffers
};

/// Raises the buffer collector's limits for Switch 2 titles while the device has room. At 512 MiB
/// Ocarina of Time lost the geometry of what the player had just turned away from, and made and
/// uploaded it again on the turn back.
class BufferKeep {
public:
    static constexpr u64 UsualLimit = u64{512} << 20;
    static constexpr u64 RaisedLimit = u64{1536} << 20;
    /// What the raised limit can add to the memory in use.
    static constexpr u64 Extra = RaisedLimit - UsualLimit;
    /// How far below the texture collector's expected threshold kept buffers must stay: ordinary
    /// texture collection starts 1 GiB below expected_memory, and textures come first.
    static constexpr u64 TextureGap = u64{1} << 30;
    /// The texture cache follows no budget up to this one, and there is no room in it.
    static constexpr u64 SmallBudget = u64{2} << 30;
    /// Packed hint resolution (4 KiB units; 32 bits per field cover up to 16 TiB).
    static constexpr u32 HintShift = 12;
    static constexpr u64 HintUnit = u64{1} << HintShift;
    /// A hint that leaves no room: unknown, or a small budget.
    static constexpr u64 NoRoom = 0;
    /// Frames without raised limits once there was no room: no growing and collecting in turns.
    static constexpr u64 PauseFrames = 600;
    /// Frames after losing room or a new shortage in which kept buffers are shed faster.
    static constexpr u64 ReleaseFrames = 180;

    /// Packs the texture cache's budget and expected threshold into one lock-free u64. Rounds the
    /// budget up and the threshold down to 4 KiB so the inferred threshold is never overstated.
    [[nodiscard]] static constexpr u64 PackHint(u64 budget, u64 textures_from) noexcept {
        if (budget <= SmallBudget || textures_from == 0 || textures_from > budget ||
            budget > (u64{0xffffffffULL} << HintShift)) {
            return NoRoom;
        }
        const u64 b_units = (budget + HintUnit - 1) >> HintShift;
        const u64 e_units = textures_from >> HintShift;
        if (e_units == 0 || e_units > b_units) {
            return NoRoom;
        }
        return (b_units << 32) | e_units;
    }

    [[nodiscard]] static constexpr u64 PublishedBudget(u64 hint) noexcept {
        return (hint >> 32) << HintShift;
    }

    [[nodiscard]] static constexpr u64 PublishedExpected(u64 hint) noexcept {
        return (hint & 0xffffffffULL) << HintShift;
    }

    /// The use from which on the texture cache runs high-priority collection, 0 when there is no
    /// room. Drops immediately when the live budget falls below the published budget, and caps at
    /// the published threshold when the budget rebounds before the texture cache refreshes.
    [[nodiscard]] static constexpr u64 TexturesFrom(const BufferMemory& memory) noexcept {
        if (memory.budget <= SmallBudget || memory.hint == NoRoom) {
            return 0;
        }
        const u64 pub_budget = PublishedBudget(memory.hint);
        const u64 pub_expected = PublishedExpected(memory.hint);
        if (pub_budget <= SmallBudget || pub_expected == 0 || pub_expected > pub_budget) {
            return 0;
        }
        if (memory.budget >= pub_budget) {
            return pub_expected;
        }
        const u64 drop = pub_budget - memory.budget;
        return pub_expected > drop ? pub_expected - drop : 0;
    }

    /// Whether everything the raised limit can add fits, not only what is kept so far: buffers
    /// that grow into the room do not end it.
    [[nodiscard]] static constexpr bool HasRoom(const BufferMemory& memory) noexcept {
        const u64 kept = std::clamp(memory.buffers, UsualLimit, RaisedLimit) - UsualLimit;
        const u64 reserve = TextureGap + (Extra - kept);
        const u64 from = TexturesFrom(memory);
        return from > reserve && memory.used < from - reserve;
    }

    /// `count` grows each time device memory ran short. That ends the room whatever the memory in
    /// use, and no raised limits follow until none ran short for PauseFrames.
    /// Returns whether the limits changed.
    bool NoteShortages(u64 frame, u64 count) noexcept {
        if (count == seen_shortages) {
            return false;
        }
        seen_shortages = count;
        paused_until = frame + PauseFrames;
        release_until = frame + ReleaseFrames;
        return End(frame);
    }

    /// Below the usual limit nothing is kept longer, and nothing needs to be known.
    void Rest() noexcept {
        room = false;
    }

    /// Returns whether the limits changed.
    bool Update(u64 frame, const BufferMemory& memory) noexcept {
        seen_hint = memory.hint;
        seen_budget_bytes = memory.budget;
        if (!HasRoom(memory)) {
            return End(frame);
        }
        if (room || frame < paused_until) {
            return false;
        }
        room = true;
        return true;
    }

    /// Whether raised limits need a new look before the next periodic full tick.
    [[nodiscard]] bool NeedsUpdate(u64 shortages, u64 hint) const noexcept {
        if (shortages != seen_shortages) {
            return true;
        }
        if (!room || hint == seen_hint) {
            return false;
        }
        const u64 pub_budget = PublishedBudget(hint);
        const u64 pub_expected = PublishedExpected(hint);
        const u64 seen_budget = PublishedBudget(seen_hint);
        const u64 seen_expected = PublishedExpected(seen_hint);
        if (pub_expected < seen_expected || pub_expected > pub_budget) {
            return true;
        }
        return pub_budget - pub_expected > seen_budget - seen_expected;
    }

    [[nodiscard]] bool Raised() const noexcept {
        return room;
    }

    [[nodiscard]] bool BudgetFell(u64 budget) const noexcept {
        return budget < seen_budget_bytes;
    }

    [[nodiscard]] bool Releases(u64 frame) const noexcept {
        return frame < release_until;
    }

    [[nodiscard]] BufferLimits Limits() const noexcept {
        const u64 from = room ? RaisedLimit : UsualLimit;
        return {.collect_from = from, .aggressive_from = from + UsualLimit};
    }

private:
    bool End(u64 frame) noexcept {
        if (!room) {
            return false;
        }
        room = false;
        paused_until = frame + PauseFrames;
        release_until = frame + ReleaseFrames;
        return true;
    }

    u64 paused_until{};
    u64 release_until{};
    u64 seen_shortages{};
    u64 seen_hint{NoRoom};
    u64 seen_budget_bytes{};
    bool room{};
};

} // namespace VideoCommon
