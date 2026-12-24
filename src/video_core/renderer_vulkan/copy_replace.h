// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <span>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/upload_batch.h"

/// HEADCHI_COPY_REPLACE: a copy whose bytes a later copy of the same open UploadBatch writes again
/// is taken out of the batch, instead of ending the batch (two barriers) to keep the two in order.
///
/// Nothing can see the copy that is taken out. It was never recorded: an open batch is a list on
/// the recording thread, and Scheduler records it before any other command (RecordCommand, upload
/// buffer work included), before the worker gets a chunk (DispatchWork) and before the submission
/// takes its tick (SubmitExecution). So between the two calls there are only copies of this batch,
/// and none of them reads a buffer the batch writes (UploadBatch::CanAdd, whole buffers).
namespace Vulkan::CopyReplace {

/// 0 off, 1 count only: record as today and simulate the replacing, 2 on (default), 3 on, and
/// compare every batch with the copies it was made of. Read once.
[[nodiscard]] int Mode();

enum class Outcome : u8 {
    Exact,    ///< took the place of one copy of the same bytes
    Covered,  ///< took the place of copies whose bytes it all writes, and more
    Partial,  ///< it leaves some bytes of a copy in the batch
    Conflict, ///< it reads a buffer the batch writes, or writes one the batch reads
    Full,     ///< no copy in the batch writes its bytes: the batch is only full
    Several,  ///< one of several regions of one call: ends the batch as today
    Count,
};

/// Bytes and copies taken out of batches.
struct Dropped {
    u64 copies{};
    u64 bytes{};
};

/// For a copy CanAdd refused: takes the copies whose bytes it writes again out of the batch and
/// adds it at the end (Exact, Covered). Otherwise the batch is unchanged and must be recorded
/// first. `copy` may not be one of the batch's own.
inline Outcome Replace(UploadBatch& batch, VkBuffer src, VkBuffer dst, const VkBufferCopy& copy,
                       Dropped& dropped) {
    const VkDeviceSize begin = copy.dstOffset;
    const VkDeviceSize end = copy.dstOffset + copy.size;
    const auto overlaps = [&](const VkBufferCopy& pending) {
        return begin < pending.dstOffset + pending.size && pending.dstOffset < end;
    };
    for (const UploadBatch::Group& group : batch.groups) {
        if (src == group.dst || dst == group.src) {
            return Outcome::Conflict;
        }
    }
    u32 found = 0;
    bool exact = false;
    for (const UploadBatch::Group& group : batch.groups) {
        if (group.dst != dst) {
            continue;
        }
        for (u32 index = group.first; index < group.first + group.count; ++index) {
            const VkBufferCopy& pending = batch.copies[index];
            if (!overlaps(pending)) {
                continue;
            }
            if (pending.dstOffset < begin || pending.dstOffset + pending.size > end) {
                return Outcome::Partial;
            }
            ++found;
            exact = pending.dstOffset == begin && pending.size == copy.size;
        }
    }
    if (found == 0) {
        return Outcome::Full;
    }
    // Close the gaps: every other copy stays, in its order and with its group's buffers.
    u32 kept = 0;
    size_t kept_groups = 0;
    for (size_t g = 0; g < batch.groups.size(); ++g) {
        const UploadBatch::Group group = batch.groups[g];
        const u32 first = kept;
        for (u32 index = group.first; index < group.first + group.count; ++index) {
            const VkBufferCopy pending = batch.copies[index];
            if (group.dst == dst && overlaps(pending)) {
                ++dropped.copies;
                dropped.bytes += pending.size;
                continue;
            }
            batch.copies[kept++] = pending;
        }
        if (kept != first) {
            batch.groups[kept_groups++] = {group.src, group.dst, first, kept - first};
        }
    }
    batch.copies.resize(kept);
    batch.groups.resize(kept_groups);
    // The rest of CanAdd now holds: no copy left writes its bytes, and there is room for it.
    batch.Add(src, dst, std::span<const VkBufferCopy>{&copy, 1});
    return exact ? Outcome::Exact : Outcome::Covered;
}

/// Where bytes come from: every byte some copies wrote, as a byte of some buffer at the start (the
/// moment the batch was opened). Bytes no piece names are still their own.
class Contents {
public:
    struct Piece {
        u64 buffer;
        VkDeviceSize begin;
        VkDeviceSize end;
        u64 from;        ///< the buffer
        VkDeviceSize at; ///< and the offset `begin` comes from
    };

    /// The bytes now come from there, whatever was in them.
    void Put(const Piece& piece) {
        std::vector<Piece> kept;
        kept.reserve(pieces.size() + 2);
        for (const Piece& old : pieces) {
            if (old.buffer != piece.buffer || old.end <= piece.begin || piece.end <= old.begin) {
                kept.push_back(old);
                continue;
            }
            if (old.begin < piece.begin) {
                kept.push_back({old.buffer, old.begin, piece.begin, old.from, old.at});
            }
            if (piece.end < old.end) {
                kept.push_back({old.buffer, piece.end, old.end, old.from,
                                old.at + (piece.end - old.begin)});
            }
        }
        kept.push_back(piece);
        pieces = std::move(kept);
    }

    /// The copy after all copies so far: it reads what they left in its source.
    void Copy(VkBuffer src, VkBuffer dst, const VkBufferCopy& copy) {
        const u64 source = std::bit_cast<u64>(src);
        const VkDeviceSize source_end = copy.srcOffset + copy.size;
        Contents read;
        read.Put(FromStart(src, dst, copy));
        for (const Piece& known : pieces) {
            const VkDeviceSize begin = (std::max)(known.begin, copy.srcOffset);
            const VkDeviceSize end = (std::min)(known.end, source_end);
            if (known.buffer == source && begin < end) {
                read.Put({std::bit_cast<u64>(dst), copy.dstOffset + (begin - copy.srcOffset),
                          copy.dstOffset + (end - copy.srcOffset), known.from,
                          known.at + (begin - known.begin)});
            }
        }
        for (const Piece& piece : read.pieces) {
            Put(piece);
        }
    }

    /// The copy as a piece, if it reads what was in its source at the start.
    [[nodiscard]] static Piece FromStart(VkBuffer src, VkBuffer dst, const VkBufferCopy& copy) {
        return {std::bit_cast<u64>(dst), copy.dstOffset, copy.dstOffset + copy.size,
                std::bit_cast<u64>(src), copy.srcOffset};
    }

    using Byte = std::pair<u64, VkDeviceSize>;
    [[nodiscard]] Byte Origin(const Byte& byte) const {
        for (const Piece& piece : pieces) {
            if (piece.buffer == byte.first && piece.begin <= byte.second &&
                byte.second < piece.end) {
                return {piece.from, piece.at + (byte.second - piece.begin)};
            }
        }
        return byte;
    }

    std::vector<Piece> pieces;
};

/// HEADCHI_COPY_REPLACE=3: what the original copies leave, one after the other (`want`), against
/// what the batch leaves with its copies in any order and at once. Counts the pieces of the
/// destinations whose bytes come from elsewhere, and the pairs of the batch's copies whose order
/// would matter (UploadBatch::CountHazards). Must be 0. It knows nothing of how Replace decides.
/// An original that was taken out matters only by what it left: that it read bytes a later one
/// writes is no fault, because it runs no more.
[[nodiscard]] inline u32 CountWrong(const Contents& want,
                                    std::span<const VkBufferCopy> batch_copies,
                                    std::span<const UploadBatch::Group> batch_groups) {
    Contents have;
    for (const UploadBatch::Group& group : batch_groups) {
        for (const VkBufferCopy& copy : batch_copies.subspan(group.first, group.count)) {
            have.Put(Contents::FromStart(group.src, group.dst, copy));
        }
    }
    // Between two neighbouring cuts all bytes come from one place on either side.
    std::vector<Contents::Byte> cuts;
    const auto cut = [&cuts](const Contents& contents) {
        for (const Contents::Piece& piece : contents.pieces) {
            cuts.emplace_back(piece.buffer, piece.begin);
            cuts.emplace_back(piece.buffer, piece.end);
        }
    };
    cut(want);
    cut(have);
    std::ranges::sort(cuts);
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    u32 wrong = UploadBatch::CountHazards(batch_copies, batch_groups);
    for (const Contents::Byte& at : cuts) {
        wrong += want.Origin(at) == have.Origin(at) ? 0 : 1;
    }
    return wrong;
}

/// One region as RecordUpload got it.
struct Original {
    VkBuffer src;
    VkBuffer dst;
    VkBufferCopy copy;
};

/// The recording thread's part of the switch (Scheduler::RecordUpload and FlushUploads).
///
/// It counts in steps: a region (Take, the batch it ends, Join), or the end of a batch for another
/// reason. The time is read once, at the start of a step, and a 10 s line that is due is written
/// there, so all a step counts is in one second and in one line.
class Recorder {
public:
    using Time = std::chrono::steady_clock::time_point;

    /// What one rule makes of the copies.
    struct Made {
        u64 batches{};
        u64 pairs{}; ///< barrier pairs: one a batch, or one a copy where each keeps its own
    };
    /// One second of the log line's window.
    struct Second {
        Made recorded;
        Made other;     ///< the other rule's, from the same calls (modes 1 and 3)
        u64 replaced{}; ///< copies that took another's place (mode 1: would have)
    };
    static constexpr size_t Seconds = 10;

    struct Counts {
        u64 regions{}; ///< of the recorded batches
        std::array<u64, static_cast<size_t>(Outcome::Count)> outcomes{};
        Dropped dropped;
        std::array<Second, Seconds> seconds{};
    };

    /// `each`: HEADCHI_CARD_COPIES=3, every copy of a batch has its own barriers. `clock`: a
    /// test's, null for the real one.
    Recorder(int mode_, bool each_, Time (*clock_)() = nullptr)
        : mode{mode_}, each{each_}, clock{clock_} {}

    /// A region, before anything is done with it. `refused`: the open batch cannot take it
    /// (CanAdd). `regions`: how many its call has. True: it took another's place in the batch
    /// (modes 2 and 3). Otherwise a refused one ends the batch and starts the next, as today.
    [[nodiscard]] bool Take(UploadBatch& batch, VkBuffer src, VkBuffer dst,
                            const VkBufferCopy& copy, size_t regions, bool refused) {
        if (mode == 2 && !refused) {
            return false;
        }
        StartStep();
        const bool replaced = mode >= 2 && refused && Note(batch, src, dst, copy, regions);
        if (mode != 2) {
            TakeOther(src, dst, copy, regions);
        }
        return replaced;
    }

    /// The region is in the open batch now, whichever way.
    void Join(VkBuffer src, VkBuffer dst, const VkBufferCopy& copy) {
        ++joined;
        if (mode == 3) {
            originals.push_back({src, dst, copy});
            want.Copy(src, dst, copy);
        }
    }

    /// The batch is about to be recorded. `refused`: because of the region just taken, and not
    /// because of another command, the worker or the submission, which end the other rule's batch
    /// too. `each_now`: with its copies' own barriers. Mode 3: how much of it is wrong. If any,
    /// the caller records Restore's copies instead, each with its own barriers.
    [[nodiscard]] u32 Recorded(const UploadBatch& batch, bool refused, bool each_now) {
        if (!refused) {
            StartStep();
            if (!other.Empty()) {
                EndOther();
            }
        }
        const u32 found = mode == 3 ? CountWrong(want, batch.copies, batch.groups) : 0;
        wrong += found;
        Made& recorded = counts.seconds[second].recorded;
        ++recorded.batches;
        if (found != 0) {
            recorded.pairs += originals.size();
        } else {
            recorded.pairs += each_now ? batch.copies.size() : 1;
        }
        counts.regions += std::exchange(joined, 0);
        return found;
    }

    /// Mode 3, a wrong batch: the originals as they came, for UploadBatch::RecordEach, which
    /// records them one by one with their own barriers.
    void Restore(UploadBatch& batch) const {
        batch.copies.clear();
        batch.groups.clear();
        for (const Original& it : originals) {
            batch.Add(it.src, it.dst, std::span<const VkBufferCopy>{&it.copy, 1});
        }
    }

    /// After Recorded (and Restore): the next batch starts empty.
    void Clear() {
        originals.clear();
        want.pieces.clear();
    }

    [[nodiscard]] const Counts& Now() const noexcept {
        return counts;
    }
    [[nodiscard]] u64 Wrong() const noexcept {
        return wrong;
    }

private:
    /// Moves to the second it is. After 10 s it writes the line and starts a new window.
    void StartStep();
    void Log(double began) const;

    bool Note(UploadBatch& batch, VkBuffer src, VkBuffer dst, const VkBufferCopy& copy,
              size_t regions) {
        const Outcome outcome =
            regions != 1 ? Outcome::Several : Replace(batch, src, dst, copy, counts.dropped);
        ++counts.outcomes[static_cast<size_t>(outcome)];
        const bool replaced = outcome == Outcome::Exact || outcome == Outcome::Covered;
        counts.seconds[second].replaced += replaced ? 1 : 0;
        return replaced;
    }

    /// The same calls under the other rule: replacing while recording as today (1), today's while
    /// replacing (3).
    void TakeOther(VkBuffer src, VkBuffer dst, const VkBufferCopy& copy, size_t regions) {
        const std::span<const VkBufferCopy> region{&copy, 1};
        if (!other.Empty() && !other.CanAdd(src, dst, region)) {
            if (mode == 1 && Note(other, src, dst, copy, regions)) {
                return;
            }
            EndOther();
        }
        other.Add(src, dst, region);
    }

    void EndOther() {
        Made& made = counts.seconds[second].other;
        ++made.batches;
        made.pairs += each ? other.copies.size() : 1;
        other.copies.clear();
        other.groups.clear();
    }

    int mode;
    bool each;
    Time (*clock)();
    UploadBatch other;
    std::vector<Original> originals; ///< of the open batch, for Restore
    Contents want;                   ///< what they leave
    Counts counts;
    u64 joined{}; ///< regions of the open batch
    size_t second{};
    u64 wrong{}; ///< this session's
    Time since{};
};

} // namespace Vulkan::CopyReplace
