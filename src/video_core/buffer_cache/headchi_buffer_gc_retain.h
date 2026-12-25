// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <vector>

/// HEADCHI_BUFFER_GC_RETAIN (boot, MiB, default 0 = off; 1 = 1536; 512 to 4096): how large the
/// buffers may grow together before the collector deletes those unused for 120 frames (off: 512
/// MiB, and after 60 frames from 1 GiB on). A view the player turns away from for two seconds
/// loses its buffers at 512 MiB, and the turn back makes, joins and uploads them again. Only
/// while HasRoom, by the card's budget of that frame: without room what was kept goes, before any
/// texture does (Keeper), and the old limits hold again.
namespace VideoCommon::HeadchiBufferGcRetain {

constexpr std::uint64_t MiB = 1024 * 1024;
constexpr std::uint64_t UsualLimit = 512 * MiB;

[[nodiscard]] inline std::uint64_t Parse(const char* value) noexcept {
    const long mib = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    if (mib <= 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(mib == 1 ? 1536L : std::clamp(mib, 512L, 4096L)) * MiB;
}

[[nodiscard]] inline std::uint64_t Bytes() noexcept {
    static const std::uint64_t bytes = Parse(std::getenv("HEADCHI_BUFFER_GC_RETAIN"));
    return bytes;
}

/// The driver's usage and budget are read again after this many frames, and in every frame while
/// buffers are kept: the budget shrinks when other programs take memory. One reading is some 6 us.
constexpr std::uint32_t BudgetFrames = 30;

/// Up to how much memory in use buffers are kept, by the driver's budget for the card. The buffer
/// cache's own critical_memory follows the "VRAM usage" setting: at its default that is about 6.2
/// GiB on every large card, less than Ocarina of Time uses, and nothing would be kept. The reserve
/// is a quarter of the budget, at most 2 GiB: more than the 1 GiB the switch at 1536 can add.
[[nodiscard]] constexpr std::uint64_t RoomMark(std::uint64_t budget) noexcept {
    return budget - 2 * (std::min)(budget / 8, std::uint64_t{1024} * MiB);
}

/// Fritchii's built-in EDEN_NX2_TC_CEILING_MIB.
constexpr std::uint64_t UsualCeiling = 7680 * MiB;

/// EDEN_NX2_TC_CEILING_MIB in bytes: the most memory in use before the texture cache deletes
/// textures in use; 0 = no ceiling. "auto" goes with textures made ahead (HEADCHI_TEXTURE_AHEAD, the
/// row in the graphics settings), which would be deleted again soon after their first use at the
/// usual one: all of the driver's budget but the reserve above, never less than the usual one. A card
/// with a smaller budget keeps its own lower limits: a ceiling only ever lowers those.
[[nodiscard]] inline std::uint64_t TextureCeiling(const char* value, bool made_ahead,
                                                  std::uint64_t budget) noexcept {
    if (std::string_view{value} == "auto") {
        return made_ahead ? (std::max)(UsualCeiling, RoomMark(budget)) : UsualCeiling;
    }
    const std::uint64_t ceiling = std::strtoull(value, nullptr, 10) << 20;
    return ceiling >= 2048 * MiB ? ceiling : 0;
}

/// Textures come first. The memory in use the texture cache compares with its critical_memory (at
/// most 7680 MiB unless EDEN_NX2_TC_CEILING_MIB says otherwise) has the buffers in it, so kept ones
/// would make it delete textures in use sooner. They stop this far below it.
constexpr std::uint64_t TextureMargin = 256 * MiB;

/// How far the texture cache is below its critical_memory. Written every frame, just before the
/// buffer cache's turn.
inline std::atomic<std::uint64_t> g_texture_room{~std::uint64_t{0}};

struct Memory {
    bool usage_known{};
    std::uint64_t used{};     ///< by the driver's count for this process
    std::uint64_t mark{};     ///< RoomMark, or 0 (never room) where the driver tells no budget
    std::uint64_t textures{}; ///< g_texture_room
};

[[nodiscard]] constexpr bool HasRoom(const Memory& memory) noexcept {
    return memory.usage_known && memory.used < memory.mark && memory.textures > TextureMargin;
}

struct Limits {
    std::uint64_t collect_from{};    ///< all buffers together: delete those unused for 120 frames
    std::uint64_t aggressive_from{}; ///< and from here on those unused for 60
    bool no_room{};                  ///< the switch is on, the device's memory is too full for it
};

[[nodiscard]] constexpr Limits LimitsFor(std::uint64_t retain, const Memory& memory) noexcept {
    const bool room = retain != 0 && HasRoom(memory);
    const std::uint64_t from = room ? retain : UsualLimit;
    return {.collect_from = from,
            .aggressive_from = from + UsualLimit,
            .no_room = retain != 0 && !room};
}

/// Kept buffers go before any texture does. The two caches run on one thread a frame, but an
/// allocation can fail on another one, so these are atomic. Reset for every new buffer cache.
///
/// Memory in use only because buffers are kept: what they hold above UsualLimit while keeping or
/// while dropping still finds some, and what was dropped and is not freed yet. The texture cache's
/// collector leaves it out of its usage.
inline std::atomic<std::uint64_t> g_kept_bytes{};
/// There are kept buffers, or dropped ones whose memory is on its way.
inline std::atomic<bool> g_can_give{};
inline std::atomic<bool> g_drop_asked{};
/// Of the dropped buffers: really destroyed, the card done with them. Only ever grows.
inline std::atomic<std::uint64_t> g_freed_bytes{};

/// The card is out of memory. True: the kept buffers go first (from the buffer cache's next turn
/// on), leave the textures alone for now. False: nothing is kept, or dropping found nothing to
/// delete, or nothing was freed for Keeper::StallFrames: do as without the switch.
inline bool BuffersFirst() noexcept {
    if (!g_can_give.load(std::memory_order_relaxed)) {
        return false;
    }
    g_drop_asked.store(true, std::memory_order_relaxed);
    return true;
}

inline void Reset() noexcept {
    g_kept_bytes.store(0, std::memory_order_relaxed);
    g_can_give.store(false, std::memory_order_relaxed);
    g_drop_asked.store(false, std::memory_order_relaxed);
    g_texture_room.store(~std::uint64_t{0}, std::memory_order_relaxed);
}

/// The texture cache's answer to a failed allocation, put off while the kept buffers make room. It
/// is never lost: it comes when the buffers have no more to give, unless they gave as much as the
/// answer would (512 MiB) after the last failure. With nothing kept it comes at once, as before.
class Answer {
public:
    static constexpr std::uint64_t Enough = 512 * MiB;

    /// Once a frame. `failed`: since the last frame. True: answer now.
    [[nodiscard]] bool Due(bool failed) noexcept {
        const std::uint64_t freed = g_freed_bytes.load(std::memory_order_relaxed);
        if (failed) {
            waiting = true;
            freed_then = freed;
        } else if (waiting && freed - freed_then >= Enough) {
            waiting = false;
        }
        if (!waiting || BuffersFirst()) {
            return false;
        }
        waiting = false;
        return true;
    }
    [[nodiscard]] bool Waiting() const noexcept {
        return waiting;
    }

private:
    bool waiting{};
    std::uint64_t freed_then{};
};

/// Decides every frame whether buffers are kept. One for each buffer cache.
class Keeper {
public:
    /// Without room nothing is kept for this long: no keeping and dropping in turns at the limit.
    static constexpr std::uint32_t PauseFrames = 600;
    /// The kept buffers go within this many frames, DropBuffers a frame, or until a turn finds none
    /// that is old enough. Then the old rules again.
    static constexpr std::uint32_t DropFrames = 16;
    static constexpr int DropBuffers = 256;
    /// Buffers looked at in a turn, the ones the GPU wrote (they stay) with them.
    static constexpr int DropLooks = 4096;
    /// The delayed_destruction_ring destroys a buffer after this many frames, if the card is done
    /// with the submission it was deleted in (DeletedBufferFree).
    static constexpr std::uint32_t RingFrames = 8;
    /// Nobody waits any more once nothing was dropped or freed for this long, or this long after the
    /// drop began.
    static constexpr std::uint32_t StallFrames = RingFrames + 4;
    static constexpr std::uint32_t MostFrames = 40;

    struct Turn {
        Limits limits;
        bool drop{};       ///< delete unused buffers down to UsualLimit now, none the GPU wrote
        bool drop_began{}; ///< in this frame
    };
    /// From the frame the kept buffers began to go until nothing is waited for.
    struct Drop {
        std::uint64_t dropped{};
        std::uint64_t freed{};
        std::uint32_t frames{};
        bool gave_up{}; ///< the rest was not freed in time
    };

    /// `asked`: BuffersFirst was called since the last frame.
    [[nodiscard]] Turn Next(std::uint64_t retain, const Memory& memory,
                            std::uint64_t buffer_bytes, bool asked) noexcept {
        if (retain == 0) {
            return {.limits = LimitsFor(0, memory)};
        }
        pause -= pause != 0 ? 1 : 0;
        const bool room = pause == 0 && !asked && HasRoom(memory);
        const bool ended = keeping && !room;
        keeping = room;
        if (ended) {
            pause = PauseFrames;
            drop = DropFrames;
            current = {};
            stalled = 0;
            ++number; // what an earlier drop still waits for is not this one's
            waiting_bytes = 0;
        }
        if (room || buffer_bytes <= UsualLimit) {
            drop = 0;
        }
        const bool drops = drop != 0;
        active = active || (ended && drops);
        drop -= drops ? 1 : 0;
        return {.limits = LimitsFor(retain, room ? memory : Memory{}),
                .drop = drops,
                .drop_began = drops && ended};
    }

    /// After the collector's turn: the buffers' bytes before and after it, and the submission that
    /// was being recorded (their stamp in the ring).
    void Done(const Turn& turn, std::uint64_t before, std::uint64_t after, std::uint64_t stamp) {
        const std::uint64_t gone = turn.drop ? before - (std::min)(before, after) : 0;
        if (gone != 0) {
            waiting.push_back({.bytes = gone, .stamp = stamp, .drop = number});
            waiting_bytes += gone;
            current.dropped += gone;
            stalled = 0;
        } else if (turn.drop) {
            drop = 0; // what is left is in use or the GPU's: as without the switch
        }
        above = keeping || drop != 0 ? after - (std::min)(after, UsualLimit) : 0;
        Tell();
    }

    /// Every frame, just before the ring's turn. `is_free(stamp)`: what the ring asks. The finished
    /// drop, once.
    template <typename IsFree>
    std::optional<Drop> Freed(IsFree&& is_free) {
        if (!active && waiting.empty()) {
            return std::nullopt;
        }
        std::uint64_t freed = 0;     // by all drops
        std::uint64_t freed_now = 0; // by the current one
        size_t left = 0;
        for (Batch batch : waiting) {
            if (++batch.frames >= RingFrames && is_free(batch.stamp)) {
                freed += batch.bytes;
                freed_now += batch.drop == number ? batch.bytes : 0;
            } else {
                waiting[left++] = batch;
            }
        }
        waiting.resize(left);
        waiting_bytes -= freed_now;
        g_freed_bytes.fetch_add(freed, std::memory_order_relaxed);
        std::optional<Drop> finished;
        if (active) {
            current.freed += freed_now;
            ++current.frames;
            stalled = freed_now != 0 ? 0 : stalled + 1;
            current.gave_up = waiting_bytes != 0 &&
                              (stalled >= StallFrames || current.frames >= MostFrames);
            if (current.gave_up || (drop == 0 && waiting_bytes == 0)) {
                active = false;
                drop = 0;
                above = keeping ? above : 0;
                finished = current;
            }
        }
        Tell();
        return finished;
    }

private:
    /// What one turn dropped, as the ring has it.
    struct Batch {
        std::uint64_t bytes{};
        std::uint64_t stamp{};
        std::uint32_t drop{}; ///< the number of the drop it belongs to
        std::uint32_t frames{};
    };

    void Tell() const noexcept {
        const std::uint64_t kept = above + (active ? waiting_bytes : 0);
        g_kept_bytes.store(kept, std::memory_order_relaxed);
        g_can_give.store(kept != 0, std::memory_order_relaxed);
    }

    bool keeping{};
    bool active{}; ///< a drop began and is not finished
    std::uint32_t pause{};
    std::uint32_t drop{};
    std::uint32_t stalled{};
    std::uint64_t above{};
    std::uint32_t number{};        ///< of the current drop, or the last one
    std::uint64_t waiting_bytes{}; ///< of that drop alone
    std::vector<Batch> waiting;    ///< of all drops
    Drop current;
};

/// The buffers made and deleted, for a line every 10 s with the switch off as well. Written and
/// read under the buffer cache's mutex.
struct Counts {
    std::uint64_t made{};
    std::uint64_t made_bytes{};
    std::uint64_t collected{}; ///< deleted by the collector (the rest went into a joined buffer)
    std::uint64_t collected_bytes{};
    std::uint64_t most_bytes{}; ///< the most the buffers held together
    std::uint64_t no_room_frames{};
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
};
inline Counts g_counts;

} // namespace VideoCommon::HeadchiBufferGcRetain
