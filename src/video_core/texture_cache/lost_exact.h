// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <vector>

#include "common/cityhash.h"
#include "common/common_types.h"
#include "common/div_ceil.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/util.h"

/// HEADCHI_LOST_EXACT (boot, default 0 = off): FRITCHII_LOST_KEEP learns every range the card
/// sampled after its contents were dropped, and from then on writes back any large old picture
/// that touches it. The game's targets move through memory, so a large range soon catches pictures
/// that have nothing to do with the one that was lost there. With this switch a large old picture
/// is not written back when every range it touches was learned from a reader that has nothing to do
/// with it. In any doubt it is written back as without the switch; Decide has the rule.
/// 1 = on. 2 = check: everything as without the switch, but the write-backs 1 would leave out are
/// followed: did they change memory, and did the card sample those bytes afterwards.
namespace VideoCommon::LostExact {

/// Smaller readers always count: exposure and screen mask buffers, which flashed black.
inline constexpr u64 AlwaysLearned = 1024 * 1024;
inline constexpr u64 PageBytes = 4096;

/// How a picture lies in memory, as far as two of them can be compared.
struct Layout {
    bool plain{};    ///< One level, one layer, one sample, blocks of the usual kind
    u64 pitch{};     ///< Bytes of one line over the whole width, in whole blocks of 64 bytes
    u64 block_row{}; ///< Bytes of a whole row of blocks

    [[nodiscard]] static constexpr Layout Plain(u64 pitch, u32 block_height) noexcept {
        return Layout{true, pitch, (pitch * 8) << block_height};
    }
};

/// From the texture cache's own line and block sizes. It reads a picture with the header's extra
/// width alignment (unless the picture is small) and writes one back without it: where the two
/// give different lines, the layout is not compared, as for all that is not plain.
[[nodiscard]] inline Layout LayoutOf(const ImageInfo& info) noexcept {
    if (info.type != ImageType::e2D || info.resources.levels != 1 || info.resources.layers != 1 ||
        info.num_samples != 1 || info.size.depth != 1 || info.block.width != 0 ||
        info.block.depth != 0) {
        return {};
    }
    const auto line = [&info](u64 blocks) {
        return Common::DivCeil(blocks * VideoCore::Surface::BytesPerBlock(info.format), u64{64}) *
               64;
    };
    const u64 blocks =
        Common::DivCeil(info.size.width, VideoCore::Surface::DefaultBlockWidth(info.format));
    const u64 aligned = u64{1} << CalculateLevelStrideAlignment(info, 0);
    const u64 read = line(Common::DivCeil(blocks, aligned) * aligned);
    if (read != line(blocks)) {
        return {};
    }
    return Layout::Plain(read, MipBlockSize(info, 0).height);
}

struct Picture {
    u64 addr{};
    u64 size{};
    Layout layout{};
};

[[nodiscard]] constexpr bool Overlaps(u64 a, u64 a_size, u64 b, u64 b_size) noexcept {
    return a < b + b_size && b < a + a_size;
}

/// Whether one of the two could show (part of) the other: they start at the same place, whatever
/// their size and format; one starts at a row of blocks of the other and both have the same rows;
/// or one has levels, layers or another layout that is not compared here.
[[nodiscard]] constexpr bool Related(const Picture& a, const Picture& b) noexcept {
    if (a.addr == b.addr || !a.layout.plain || !b.layout.plain) {
        return true;
    }
    if (a.layout.pitch != b.layout.pitch) {
        return false;
    }
    const u64 row = (std::min)(a.layout.block_row, b.layout.block_row);
    const u64 apart = a.addr > b.addr ? a.addr - b.addr : b.addr - a.addr;
    return row == 0 || apart % row == 0;
}

/// A picture that was sampled after its contents were lost.
struct Reader {
    Picture picture{};
    bool match{}; ///< Any large old picture over it is written back
};

/// Whether a loss says that this very memory is read again. `drops` (cpu_addr, size) are the old
/// pictures that went without a write-back, as far back as they are remembered.
template <typename Drops>
[[nodiscard]] constexpr bool Matches(const Drops& drops, u64 addr, u64 size) noexcept {
    if (size <= AlwaysLearned) {
        return true;
    }
    bool any = false;
    for (const auto& drop : drops) {
        if (drop.cpu_addr == addr && drop.size == size) {
            return true;
        }
        any = any || Overlaps(drop.cpu_addr, drop.size, addr, size);
    }
    return !any; // the lost one is not remembered: anything may be read here
}

/// One of FRITCHII_LOST_KEEP's ranges with the readers it was learned from: the one that made it,
/// and those inside it, which that switch does not remember as they add nothing to it.
class Range {
public:
    static constexpr size_t Kept = 16;

    constexpr void Reset() noexcept {
        count = 0;
        all = false;
    }

    /// Returns whether the reader counts for any picture from now on.
    constexpr bool Learn(const Reader& reader) noexcept {
        for (Reader& known : std::span{readers}.first(count)) {
            if (known.picture.addr == reader.picture.addr) {
                // Lost here before, and the rule did not prevent it: no exceptions here any more.
                known.match = true;
                known.picture.size = (std::max)(known.picture.size, reader.picture.size);
                return true;
            }
        }
        if (count == Kept) {
            all = true;
            return true;
        }
        readers[count++] = reader;
        return reader.match;
    }

    [[nodiscard]] constexpr std::span<const Reader> Readers() const noexcept {
        return std::span{readers}.first(count);
    }
    [[nodiscard]] constexpr bool All() const noexcept {
        return all || count == 0;
    }

private:
    std::array<Reader, Kept> readers{};
    size_t count{};
    bool all{}; ///< More readers than are kept
};

/// Whether a picture that starts here was lost before, whatever its size.
[[nodiscard]] constexpr bool LostBefore(std::span<const Range> known, u64 addr) noexcept {
    return std::ranges::any_of(known, [addr](const Range& range) {
        return std::ranges::any_of(range.Readers(), [addr](const Reader& reader) {
            return reader.picture.addr == addr;
        });
    });
}

/// Why a large old picture over a learned range is written back, the strongest reason last.
enum class Why : u8 {
    None,   ///< Over no range
    Out,    ///< Not written back: no reader has to do with it
    Small,  ///< Over a small reader
    Layout, ///< It could be (part of) what a reader showed, or the other way round
    Match,  ///< Over a reader that lost a picture of its own address and size, or lost it twice
    // Set by the caller, for a picture that would be Out:
    Cpu,    ///< The game's processor reads such pictures
    Edge,   ///< Not whole pages, or stale pages are not marked: old bytes could show
    Queue,  ///< Another write-back over it is on its way: the order would change
    Count,
};

/// `ranges`: begin and end of what FRITCHII_LOST_KEEP learned; `known`: their readers.
template <typename Ranges>
[[nodiscard]] constexpr Why Decide(const Ranges& ranges, std::span<const Range> known,
                         const Picture& picture) noexcept {
    Why why = Why::None;
    size_t index = 0;
    for (const auto& range : ranges) {
        const size_t i = index++;
        if (range.begin >= picture.addr + picture.size || picture.addr >= range.end) {
            continue;
        }
        if (i >= known.size() || known[i].All()) {
            return Why::Match;
        }
        why = (std::max)(why, Why::Out);
        for (const Reader& reader : known[i].Readers()) {
            if (!Overlaps(reader.picture.addr, reader.picture.size, picture.addr, picture.size)) {
                continue;
            }
            why = (std::max)(why, reader.picture.size <= AlwaysLearned ? Why::Small
                                  : reader.match                       ? Why::Match
                                  : Related(picture, reader.picture)   ? Why::Layout
                                                                       : Why::Out);
        }
    }
    return why;
}

/// Check mode: the bytes of write-backs that mode 1 would leave out, as one number per page.
class Saved {
public:
    static constexpr size_t Kept = 256;

    struct Found {
        u64 pages{}; ///< Pages that still hold such bytes
        bool fits{}; ///< Of a picture the new one could show (Related)
    };

    /// 0 for a page of zeros: without the write-back the next picture there starts with zeros.
    [[nodiscard]] static u64 Number(std::span<const u8> page) {
        if (std::ranges::all_of(page, [](u8 byte) { return byte == 0; })) {
            return 0;
        }
        return (std::max<u64>)(
            Common::CityHash64(reinterpret_cast<const char*>(page.data()), page.size()), 1);
    }

    /// `bytes` were written to [picture.addr, + bytes.size()). Whole pages only, also those that
    /// held the same bytes before: without the write-back they are marked stale too, and a picture
    /// made from stale pages alone starts with zeros and not with what memory holds.
    void Keep(const Picture& picture, std::span<const u8> bytes) {
        const u64 begin = (picture.addr + PageBytes - 1) / PageBytes;
        const u64 end = (picture.addr + bytes.size()) / PageBytes;
        Entry& entry = entries[next];
        next = (next + 1) % Kept;
        entry.picture = picture;
        entry.first = begin;
        entry.pages.clear();
        for (u64 page = begin; page < end; ++page) {
            entry.pages.push_back(
                Number(bytes.subspan(page * PageBytes - picture.addr, PageBytes)));
        }
    }

    /// What `picture`'s memory still holds of such bytes. `read(address, page)` fills a page with
    /// what is in memory now.
    template <typename Read>
    [[nodiscard]] Found StillThere(const Picture& picture, Read&& read) const {
        Found found;
        std::vector<const Entry*> over;
        for (const Entry& entry : entries) {
            if (!entry.pages.empty() && Overlaps(entry.first * PageBytes,
                                                 entry.pages.size() * PageBytes, picture.addr,
                                                 picture.size)) {
                over.push_back(&entry);
            }
        }
        if (over.empty()) {
            return found;
        }
        std::array<u8, PageBytes> bytes;
        for (u64 page = picture.addr / PageBytes; page * PageBytes < picture.addr + picture.size;
             ++page) {
            u64 now = 0;
            bool here = false;
            for (const Entry* const entry : over) {
                if (page < entry->first || page - entry->first >= entry->pages.size() ||
                    entry->pages[page - entry->first] == 0) {
                    continue;
                }
                if (now == 0) {
                    read(page * PageBytes, std::span<u8>{bytes});
                    now = Number(bytes);
                    if (now == 0) {
                        break;
                    }
                }
                if (entry->pages[page - entry->first] == now) {
                    here = true;
                    found.fits = found.fits || Related(entry->picture, picture);
                }
            }
            found.pages += here ? 1 : 0;
        }
        return found;
    }

private:
    struct Entry {
        Picture picture{};
        u64 first{};
        std::vector<u64> pages;
    };
    std::array<Entry, Kept> entries;
    size_t next{};
};

/// Of the last 10 s.
struct Counts {
    u64 lost_match{}; ///< Large pictures sampled after a loss: any picture there is written back
    u64 lost_other{}; ///< The others: only pictures that have to do with them
    u64 left_out{};   ///< Write-backs left out (2: to leave out, made all the same)
    u64 left_out_bytes{};
    std::array<u64, static_cast<size_t>(Why::Count)> kept{}; ///< As without the switch, by reason
    // 2 only:
    u64 not_today{};     ///< Of left_out: not landed without the switch either (over the budget,
                         ///< or newer bytes landed there): not followed
    u64 landed{};        ///< Of left_out: written to memory
    u64 changed{};       ///< Of landed: memory held other bytes before
    u64 changed_bytes{};
    u64 used_first{};    ///< Of left_out: used again before landing, so they stay: followed too
    u64 written_first{}; ///< Of left_out: newer bytes came before landing. They stay without the
                         ///< switch and are gone with 1: followed too
    u64 deleted_first{}; ///< Of left_out: deleted before landing: not followed
    u64 uploaded{};      ///< Pictures made from such bytes (not zeros) later
    u64 overwritten{};   ///< Of uploaded and used_first: cleared whole before any use
    u64 sampled{};       ///< Of them: sampled before anything drew into them
    u64 sampled_drawn{}; ///< Of them: sampled after draws that did not clear them whole
    u64 fits{};          ///< Of the sampled ones: could show the picture that was written back
};

struct LeftOut {
    u64 addr{};
    u64 size{};
    u64 modification{};
};

/// Made at the first use, so nothing of it exists without the switch.
struct State {
    static constexpr size_t LeftOutKept = 256;

    std::vector<Range> ranges;                   ///< One for each of FRITCHII_LOST_KEEP's
    std::array<LeftOut, LeftOutKept> left_out{}; ///< 1: the newest pictures not written back
    size_t left_out_next{};
    Saved saved;                                 ///< 2
    std::vector<u8> before;                      ///< 2
    std::vector<u8> after;                       ///< 2
    Counts counts{};

    constexpr void NoteLeftOut(const LeftOut& picture) noexcept {
        left_out[left_out_next] = picture;
        left_out_next = (left_out_next + 1) % LeftOutKept;
    }
    /// An older picture's write-back must not put its bytes where a newer one's would be.
    [[nodiscard]] constexpr bool NewerLeftOut(u64 addr, u64 size, u64 modification) const noexcept {
        return std::ranges::any_of(left_out, [&](const LeftOut& p) {
            return p.size != 0 && p.modification > modification &&
                   Overlaps(p.addr, p.size, addr, size);
        });
    }
};

} // namespace VideoCommon::LostExact
