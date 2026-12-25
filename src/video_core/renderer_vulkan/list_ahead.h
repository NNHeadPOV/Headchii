// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>
#include <source_location>
#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

/// HEADCHI_LIST_AHEAD: a list draw's two words (count, first) are copied into its indirect
/// arguments outside the render pass, so every list draw ends the pass. When nothing recorded in
/// this submission before the draw can have written the two words, they already hold their value
/// when the submission starts: the copy can go into the submission's upload command buffer, which
/// runs before the main one, and the pass stays open.
///
/// This class decides that, per submission (tick). Writes with a known target are kept as byte
/// ranges, or as whole buffers where only the buffer is certain. Any other write (a dispatch, a
/// draw whose stores are not known, a copy whose target is not given) makes every later answer in
/// the same submission "no". Recording thread only.
class ListAhead {
public:
    enum class Verdict : u32 {
        Ahead,        ///< the words hold their value since the submission began
        UnknownWrite, ///< something in this submission may have written them
        Overlap,      ///< a copy in this submission wrote them
        SlotInUse,    ///< the argument or keep slot's last use has not finished on the card
        FirstFill,    ///< FRITCHII_LIST_ARGS_LOCAL's fill of the fixed words goes first
        Count,
    };

    /// What a copy in the upload command buffer has to wait for.
    enum class Before : u32 {
        Nothing,       ///< an earlier copy's barrier covers it
        Uploads,       ///< other upload commands of this submission
        Work,          ///< the submission's first: compute and copies of the earlier submissions
        WorkAndDraws,  ///< as Work, and a draw stored memory since the last such barrier
    };

    /// More ranges than this in one submission count as an unknown write.
    static constexpr size_t MaxRanges = 1024;

    void WroteUnknown(u64 tick) {
        Enter(tick);
        unknown = true;
    }

    /// A draw that stores memory: later copies' barriers wait for the graphics stages too.
    void WroteByDraw(u64 tick) {
        WroteUnknown(tick);
        draws_wrote = true;
    }

    /// The same, for a draw whose stores are told (Stored, StoredBuffer) or then counted as an
    /// unknown write by the caller.
    void DrawStores(u64 tick) {
        Enter(tick);
        draws_wrote = true;
    }

    /// A draw may store anywhere in `buffer`. Without robustBufferAccess2 that is all a storage
    /// binding proves: a store past the binding's range may land in the rest of its buffer.
    void StoredBuffer(u64 tick, VkBuffer buffer) {
        Enter(tick);
        if (unknown || std::ranges::find(whole, buffer) != whole.end()) {
            return;
        }
        if (whole.size() == MaxRanges) {
            unknown = true;
            return;
        }
        whole.push_back(buffer);
    }

    /// A draw stored inside its binding (only counted, see ListAheadRecorder::Rule::StoredBytes).
    void Stored(u64 tick, VkBuffer buffer, u64 offset, u64 size) {
        Enter(tick);
        const u64 end = size > ~u64{0} - offset ? ~u64{0} : offset + size;
        // The same binding draw after draw is one range.
        const size_t looked = (std::min)(ranges.size(), size_t{8});
        for (size_t i = ranges.size() - looked; i < ranges.size(); ++i) {
            if (ranges[i].buffer == buffer && ranges[i].begin <= offset && end <= ranges[i].end) {
                return;
            }
        }
        Wrote(tick, buffer, offset, size);
    }

    void Wrote(u64 tick, VkBuffer buffer, u64 offset, u64 size) {
        Enter(tick);
        if (unknown || size == 0) {
            return;
        }
        // VK_WHOLE_SIZE, or an end past 64 bits: to the end of the buffer.
        const u64 end = size > ~u64{0} - offset ? ~u64{0} : offset + size;
        if (!ranges.empty() && ranges.back().buffer == buffer && ranges.back().end == offset) {
            ranges.back().end = end;
            return;
        }
        if (ranges.size() == MaxRanges) {
            unknown = true;
            return;
        }
        ranges.push_back({buffer, offset, end});
    }

    [[nodiscard]] bool Unknown(u64 tick) const noexcept {
        return tick == current && unknown;
    }

    [[nodiscard]] Verdict Judge(u64 tick, VkBuffer buffer, u64 offset, u64 size) {
        Enter(tick);
        if (unknown) {
            return Verdict::UnknownWrite;
        }
        if (!whole.empty() && std::ranges::find(whole, buffer) != whole.end()) {
            return Verdict::Overlap;
        }
        const bool overlap = std::ranges::any_of(ranges, [&](const Range& range) {
            return range.buffer == buffer && offset < range.end && range.begin < offset + size;
        });
        return overlap ? Verdict::Overlap : Verdict::Ahead;
    }

    /// The barrier for a copy recorded now into the upload command buffer. `uploads`: how many
    /// commands were recorded into upload command buffers before it (it is the next one).
    [[nodiscard]] Before Place(u64 tick, u64 uploads) {
        Enter(tick);
        Before before = Before::Nothing;
        if (placed_tick != tick) {
            before = drew_before ? Before::WorkAndDraws : Before::Work;
            drew_before = false;
        } else if (placed_uploads != uploads) {
            before = Before::Uploads;
        }
        placed_tick = tick;
        placed_uploads = uploads + 1;
        return before;
    }

    /// The submission was cut here (mode 1 only counts what a cut would give).
    void PretendCut(u64 tick) {
        Enter(tick);
        unknown = false;
        ranges.clear();
        whole.clear();
    }

private:
    struct Range {
        VkBuffer buffer;
        u64 begin;
        u64 end;
    };

    void Enter(u64 tick) {
        if (tick != current) {
            current = tick;
            unknown = false;
            ranges.clear();
            whole.clear();
            // This submission's own draws run after its upload commands: only the earlier ones'
            // stores are for a copy ahead to wait for.
            drew_before |= draws_wrote;
            draws_wrote = false;
        }
    }

    std::vector<Range> ranges;
    std::vector<VkBuffer> whole; ///< buffers draws stored in, anywhere
    u64 current{~u64{0}};
    u64 placed_tick{~u64{0}};
    u64 placed_uploads{};
    bool unknown{};
    bool draws_wrote{};     ///< a draw of this submission stored memory
    bool drew_before{true}; ///< one of an earlier submission did, and no barrier waited for it
                            ///< yet; the first barrier of a session is the wide one
};

/// The sparse buffers of written multi-range storage bindings: their memory is also bound to the
/// buffer cache's own buffers, so a store through one is a write to buffers its handle does not
/// name. Added on whichever thread binds one, asked on the recording thread for a draw whose
/// descriptors came from there after it. A handle stays for the session (a destroyed one that
/// comes back only makes an answer more careful), and more than fit means every buffer.
class SharedMemoryBuffers {
public:
    static constexpr size_t Most = 64;

    void Add(VkBuffer buffer) noexcept {
        if (buffer == VK_NULL_HANDLE) {
            return;
        }
        for (std::atomic<VkBuffer>& slot : slots) {
            VkBuffer held = slot.load(std::memory_order_acquire);
            if (held == VK_NULL_HANDLE &&
                slot.compare_exchange_strong(held, buffer, std::memory_order_acq_rel)) {
                return;
            }
            if (held == buffer) {
                return;
            }
        }
        full.store(true, std::memory_order_release);
    }
    [[nodiscard]] bool Has(VkBuffer buffer) const noexcept {
        if (full.load(std::memory_order_acquire)) {
            return true;
        }
        for (const std::atomic<VkBuffer>& slot : slots) {
            const VkBuffer held = slot.load(std::memory_order_acquire);
            if (held == VK_NULL_HANDLE) {
                return false;
            }
            if (held == buffer) {
                return true;
            }
        }
        return false;
    }

private:
    std::array<std::atomic<VkBuffer>, Most> slots{};
    std::atomic<bool> full{};
};

/// HEADCHI_LIST_AHEAD_CUT: ending the submission before a list draw lets it and the ones after it
/// go ahead, in place of one pass end. A cut has to earn itself: it costs two, every list draw that
/// went ahead gives one back, and every 64 list draws give one cut's worth whatever happened, so
/// a scene that stops paying cannot switch it off for good.
class CutBudget {
public:
    static constexpr u32 Cost = 2;
    static constexpr u32 Most = 8;
    static constexpr u32 RefillEvery = 64;

    [[nodiscard]] bool Take() noexcept {
        if (left < Cost) {
            return false;
        }
        left -= Cost;
        return true;
    }
    void Drawn(bool ahead) noexcept {
        if (ahead) {
            left = (std::min)(Most, left + 1);
        }
        if (++draws == RefillEvery) {
            draws = 0;
            left = (std::min)(Most, left + Cost);
        }
    }

private:
    u32 left{Most};
    u32 draws{};
};

/// The buffers a draw can store in, from its programs (Shader::Info by stage) and the descriptors
/// it was configured with, in DescriptorLayoutBuilder's order: per stage the constant, storage,
/// texel and image buffers, the textures, the images. Calls sink(buffer, offset, range) for each
/// written storage buffer. False when a program can store anywhere else in buffer memory or the
/// descriptors are not the ones these programs need. (A storage image is never buffer memory.)
template <typename Stages, typename Entries, typename Sink>
[[nodiscard]] bool ForEachStoredBuffer(const Stages& stages, const Entries& entries, Sink&& sink) {
    const auto skip = [](const auto& descriptors) {
        size_t num = 0;
        for (const auto& desc : descriptors) {
            num += desc.count;
        }
        return num;
    };
    size_t at = 0;
    for (const auto& info : stages) {
        if (info.stores_global_memory ||
            std::ranges::any_of(info.image_buffer_descriptors,
                                [](const auto& desc) { return desc.is_written; })) {
            return false;
        }
        at += skip(info.constant_buffer_descriptors);
        for (const auto& desc : info.storage_buffers_descriptors) {
            for (size_t i = 0; i < desc.count; ++i, ++at) {
                if (at >= entries.size()) {
                    return false;
                }
                if (desc.is_written) {
                    const auto& bound = entries[at].buffer;
                    sink(bound.buffer, bound.offset, bound.range);
                }
            }
        }
        at += skip(info.texture_buffer_descriptors) + skip(info.image_buffer_descriptors) +
              skip(info.texture_descriptors) + skip(info.image_descriptors);
    }
    return at == entries.size();
}

/// The scheduler's side of it: switches, slots, counts, and mode 1's compare. Recording thread.
class ListAheadRecorder {
public:
    static constexpr u32 ArgsSlots = 1024;
    static constexpr u32 CheckSlots = 4096;
    static constexpr u32 CheckBytes = 16; ///< the words ahead (8), the words in place (8)

    /// HEADCHI_LIST_AHEAD (boot, default 0): 0 as before; 1 check: recorded as before, and each
    /// copy that would go ahead is also made ahead into a buffer of its own, where the two words
    /// are compared with the ones copied in place ("differ" must be 0); 2 on; 3 on and checked: the
    /// picture is made as with 2, and at the end of the render pass each moved draw's arguments and
    /// kept words are compared with the source as it is then (Moved). That checks the copies, not
    /// what the draw consumed. Read once.
    [[nodiscard]] static int Mode();
    /// HEADCHI_LIST_AHEAD_CUT (boot, default 0): see CutBudget. Mode 1 with it makes the cuts mode 2
    /// would, so that the copies they let go ahead are compared too; without it, it only counts
    /// what they would give.
    [[nodiscard]] static bool CutsOn();

    /// Which writes are known. Each rule has the ones before it.
    enum class Rule : u32 {
        Copies,        ///< buffer copies, fills and uploads
        QueryResults,  ///< and what the query cache writes (results, semaphore values)
        StoredBuffers, ///< and the buffers a draw can store in, each one whole
        StoredBytes,   ///< and there only the bytes its bindings cover. Not proven without
                       ///< robustBufferAccess2 (StoredBuffer): mode 1 counts it, mode 2 has no such
        None,          ///< known_from of a write no rule knows
    };
    static constexpr size_t Rules = static_cast<size_t>(Rule::None);

    /// HEADCHI_LIST_AHEAD_KNOWN (boot, default 0), with mode 2: the rule in use, 0 Copies,
    /// 1 QueryResults, 2 StoredBuffers. Mode 1 runs all four next to each other: its counts are
    /// Copies' as before, and a line of its own has what each other rule would add. With
    /// HEADCHI_LIST_AHEAD_CUT=1 it also says whose cuts mode 1 makes.
    [[nodiscard]] static Rule Known();

    ListAheadRecorder() : ListAheadRecorder(Mode(), Known(), CutsOn()) {}
    /// Tests: switches of their own.
    explicit ListAheadRecorder(int mode_, Rule known, bool cuts_ = false);

    /// Something that may write any buffer. From rule `known_from` on its caller tells what it
    /// writes (Wrote).
    void WroteUnknown(u64 tick, const std::source_location& where, Rule known_from = Rule::None);
    /// A draw that stores memory. `told`: only storage buffers and images, so that DrawStored can
    /// follow. A list draw or another draw before it does not wait for it: then it is unknown.
    void WroteByDraw(u64 tick, bool told);
    /// Before a draw is configured: stores nobody told by now are unknown writes.
    void BeginDraw(u64 tick);
    /// The draw configured since BeginDraw stores memory and wants DrawStored.
    [[nodiscard]] bool WantsStores() const noexcept {
        return stores_pending;
    }
    /// Calls `each_stored(sink)`, which calls sink(buffer, offset, size) for every buffer the
    /// draw can store in and returns whether that was all of them.
    template <typename Func>
    void DrawStored(u64 tick, const SharedMemoryBuffers& shared, Func&& each_stored) {
        bool aliased = false;
        const bool all = stores_tick == tick &&
                         each_stored([&](VkBuffer buffer, u64 offset, u64 size) {
                             // A null descriptor: stores to it are dropped.
                             if (buffer == VK_NULL_HANDLE) {
                                 return;
                             }
                             aliased = aliased || shared.Has(buffer);
                             state(Rule::StoredBuffers).StoredBuffer(tick, buffer);
                             if (mode == 1) {
                                 state(Rule::StoredBytes).Stored(tick, buffer, offset, size);
                             }
                         });
        StoresTold(tick, all && !aliased);
    }
    void Wrote(u64 tick, VkBuffer buffer, std::span<const VkBufferCopy> copies);
    void Wrote(u64 tick, VkBuffer buffer, u64 offset, u64 size);

    /// Before a list draw takes anything: whether to end the submission here.
    [[nodiscard]] bool WantsCut(u64 tick, bool in_pass);

    struct ListDraw {
        VkBuffer source;
        u64 offset;
        u64 size;
        u64 tick;
        bool in_pass;
        bool slots_free;
        bool first_fill;
        /// The source is one of MultiRangeBuffers: its memory also has other names, and a write
        /// through one of those would not be found. Counted as an unknown write.
        bool shared_source{};
    };
    [[nodiscard]] ListAhead::Verdict Judge(const ListDraw& draw);
    [[nodiscard]] ListAhead::Before Place(u64 tick, u64 uploads);

    /// Records the barrier Place asked for. Worker.
    static void RecordBarrier(vk::CommandBuffer cmdbuf, ListAhead::Before before);

    /// Mode 3: arguments that were copied ahead for a draw, and what they are checked against.
    struct Moved {
        VkBuffer args;
        u64 args_offset;
        VkBuffer source;
        u64 source_offset;
        VkBuffer kept; ///< or null
        u64 kept_offset;
        bool mesh;
        // NoteMoved's and TakeMoved's
        u64 tick{};
        u32 slot{};
        bool by_cut{};      ///< went ahead only because of a cut
        bool with_source{}; ///< nothing known wrote the source since: it still has the words
    };
    /// Of the moved buffer: the arguments (16), the source's words (8), the kept words (8).
    static constexpr u32 MovedBytes = 32;
    using MovedWords = std::array<u32, MovedBytes / sizeof(u32)>;

    [[nodiscard]] bool ChecksMoved() const noexcept {
        return mode == 3;
    }
    void NoteMoved(u64 tick, const Moved& draw);
    /// Whether draws wait for the end of their render pass to be checked.
    [[nodiscard]] bool HasMoved() const noexcept {
        return !moved.empty();
    }
    /// Those draws, each with a place in the moved buffer. The caller records RecordMoved now.
    [[nodiscard]] std::vector<Moved> TakeMoved(u64 tick);
    /// Copies what each draw read into the moved buffer. Worker, outside a render pass.
    static void RecordMoved(vk::CommandBuffer cmdbuf, VkBuffer to, std::span<const Moved> draws);
    /// Whether the arguments are not what the source and the kept words say, or not a whole command.
    [[nodiscard]] static bool Differs(const Moved& draw, const MovedWords& words) noexcept;

    struct MovedCounts {
        u64 moved{};       ///< argument copies that went ahead
        u64 cut{};         ///< of them, only because of a cut
        u64 compared{};
        u64 with_source{}; ///< of `compared`: with the source as it was after the draw
        u64 with_kept{};   ///< of `compared`: with the kept words
        u64 cut_source{};  ///< of `with_source`: went ahead only because of a cut
        u64 neither{};     ///< of `compared`: only that it is a whole command
        u64 differ{};      ///< must be 0
        u64 cut_differ{};  ///< of them, went ahead only because of a cut
        u64 skipped{};     ///< not compared: no place free, or no pass ended in their submission
    };
    [[nodiscard]] const MovedCounts& MovedTotals() const noexcept {
        return moved_counts;
    }
    /// Worker, where the draw of a moved copy is recorded: whether it was, or was left out because
    /// its pipeline is missing. A draw given up earlier is neither.
    void NoteMovedDraw(bool issued) noexcept {
        (issued ? moved_issued : moved_no_pipeline).fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] u64 MovedDraws(bool issued) const noexcept {
        return (issued ? moved_issued : moved_no_pipeline).load(std::memory_order_relaxed);
    }

    /// Mode 1: a pair of the check buffer, none while all are in flight.
    [[nodiscard]] std::optional<u32> TakeCheck(u64 tick);
    /// Mode 1: compares the pairs of submissions up to `finished`, the newest one the card is known
    /// to have finished, read once by the caller: a submission that finishes during this call may
    /// have written after the invalidate, and waits for the next call.
    void Compare(u64 finished);
    /// Once a frame, with or without list draws: compares what finished, then the 10 s lines.
    void TickFrame(u64 finished) {
        Compare(finished);
        Log();
    }
    /// The session ends: compares what finished and logs what the checks and cuts came to.
    void Finish(u64 finished);

    /// The copies `rule` is the first to let go ahead, since the start.
    struct Compared {
        u64 accepted{};  ///< recorded for a compare
        u64 compared{};  ///< of them; the others wait for the card (Waiting)
        u64 differ{};
        u64 unchecked{}; ///< not recorded: every pair of the check buffer was waiting
        [[nodiscard]] u64 Waiting() const noexcept {
            return accepted - compared;
        }
    };
    [[nodiscard]] const Compared& ComparedBy(Rule rule) const noexcept {
        return compares[static_cast<size_t>(rule)];
    }
    /// Copies `rule` lets go ahead only because a cut that was really made began their submission,
    /// since the start: at the cut the submission had an unknown write for this rule, so none of
    /// them could have gone ahead without it.
    struct CutCopies {
        u64 eligible{};
        u64 taken{};    ///< mode 2: went ahead
        u64 accepted{}; ///< mode 1: recorded for a compare
        u64 compared{}; ///< mode 1: of them
        u64 differ{};
    };
    [[nodiscard]] const CutCopies& AfterCuts(Rule rule) const noexcept {
        return cut_copies[static_cast<size_t>(rule)];
    }
    /// Since the last log line: list draws `rule` lets (mode 1: would let) go ahead.
    [[nodiscard]] u64 AheadBy(Rule rule) const noexcept {
        return counts.rules[static_cast<size_t>(rule)]
            .verdicts[static_cast<size_t>(ListAhead::Verdict::Ahead)];
    }

    std::array<u64, ArgsSlots> args_ticks{}; ///< the last submission that used each slot
    vk::Buffer check_buffer;                 ///< mode 1: CheckSlots pairs, host readable
    vk::Buffer moved_buffer;                 ///< mode 3: CheckSlots times MovedBytes, the same

private:
    struct Check {
        u64 tick;
        u32 slot;
        Rule rule;
        u32 cut_rules; ///< a bit for each rule that lets it go only because of a cut
    };
    struct Site {
        const char* file{};
        u32 line{};
        u64 count{};
    };
    struct RuleCounts {
        std::array<u64, static_cast<size_t>(ListAhead::Verdict::Count)> verdicts{};
        u64 ahead_in_pass{}; ///< list draws with a pass open that went (mode 1: would go) ahead
        std::array<Site, 24> sites{}; ///< the first unknown write before the ones that did not
    };
    struct Counts {
        std::array<RuleCounts, Rules> rules{};
        u64 in_pass{};     ///< list draws that found a pass open
        u64 submissions{}; ///< submissions with a copy ahead: one full barrier each
        u64 cuts{};
        u64 cut_ahead{};   ///< mode 1: would go ahead with the cuts counted in `cuts`
        u64 compared{};    ///< mode 1: pairs compared
        u64 storing{};     ///< draws that store memory, seen by a rule that wants their buffers
        u64 told{};        ///< of them, every buffer they can store in is known
    };
    /// The first unknown write of `tick`.
    struct Blocker {
        Site site{};
        u64 tick{~u64{0}};
    };

    [[nodiscard]] ListAhead& state(Rule rule) noexcept {
        return states[static_cast<size_t>(rule)];
    }
    void StoresTold(u64 tick, bool all);
    void CompareOne(const Check& check);
    void CompareMoved(u64 finished);
    void LogMoved(const char* when) const;
    void Log();
    void LogChecks(const char* when) const;
    void LogCuts(const char* when) const;
    static void CountSite(std::array<Site, 24>& sites, const Site& blocker);
    [[nodiscard]] static std::string SitesText(std::array<Site, 24>& sites);

    const int mode;
    /// The rules that run: all in mode 1, the one in use in mode 2. `first` is the one whose
    /// counts are in the line all modes log.
    const size_t first;
    const size_t last;
    const size_t used; ///< the rule cuts go by (mode 2: the only one)
    const bool cuts;
    std::array<ListAhead, Rules> states;
    std::array<Blocker, Rules> blockers;
    ListAhead pretend; ///< mode 1 without cuts: Rule::Copies as if they were made
    CutBudget budget;
    bool stores_pending{}; ///< a draw of `stores_tick` stores memory, its buffers not told yet
    u64 stores_tick{};
    std::deque<Check> checks;
    u32 check_cursor{};
    Rule check_rule{}; ///< the first rule that let the last judged list draw go ahead
    u32 judged_cut_rules{}; ///< Check::cut_rules of the last judged list draw
    u64 cut_tick{~u64{0}};  ///< the submission the last real cut began
    u32 cut_blocked{};      ///< a bit for each rule that had an unknown write before it
    u64 cuts_made{};        ///< since the start
    std::array<CutCopies, Rules> cut_copies{};
    std::array<Compared, Rules> compares{};
    std::vector<Moved> moved;       ///< mode 3: of the pass being recorded
    std::deque<Moved> moved_checks; ///< recorded, waiting for the card
    u32 moved_cursor{};
    MovedCounts moved_counts;
    std::atomic<u64> moved_issued{};
    std::atomic<u64> moved_no_pipeline{};
    u64 submission_tick{~u64{0}};
    Counts counts;
    std::chrono::steady_clock::time_point logged{};
};

/// The multi-range bindings' buffers (BufferCacheRuntime::BindMultiRangeStorageBuffer adds them
/// while HEADCHI_LIST_AHEAD is on).
[[nodiscard]] SharedMemoryBuffers& MultiRangeBuffers() noexcept;

} // namespace Vulkan
