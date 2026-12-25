// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "common/alignment.h"
#include "common/cityhash.h"
#include "common/common_types.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/types.h"
#include "video_core/texture_cache/util.h"
#include "video_core/textures/texture.h"

/// HEADCHI_TEXTURE_AHEAD=<microseconds a frame> (boot, default 0 = off, at most 8000): textures the
/// game has put in its texture table but not drawn with yet are made and uploaded a few at a time,
/// so a turn towards them does not make a hundred in one frame. A negative value prepares nothing
/// and only counts what the draws make.
///
/// All of it runs where a draw would make the texture: on the thread, under the lock and at the
/// place in the command stream of the frame's first texture lookup. The image is made by the code
/// a draw uses, and is watched for writes from then on, so a write after it uploads it again before
/// its first use, as for a texture an earlier draw used.
///
/// HEADCHI_TEXTURE_AHEAD_NEAR=<MiB> (boot, default 0 = off: the table's textures one after another,
/// as they stand in it, up to HeldLimit; at most 8192, 2560 is suggested): the most that may be
/// held, and another choice. Only textures that stand near one drawn lately in the table and have
/// the size of one drawn lately are made, the closest first and the ones that take much memory
/// last; NearLimit leaves other uses their memory; and they are let go again when nothing near
/// them is drawn any more. One let go for another reason may come back after a pause
/// (Slots::Rests). Plain 2D arrays are made too, whatever their size: each is nearly the only one
/// of its size. Does nothing unless HEADCHI_TEXTURE_AHEAD is set; with -1 there it only counts what
/// it would choose.
///
/// HEADCHI_TEXTURE_AHEAD_KEEP=<pictures> (boot, default 0 = off, 512 is suggested; only with
/// HEADCHI_TEXTURE_AHEAD_NEAR): once the turns after a place appeared have used what they use, only
/// this many unused prepared images stay, the best ones, and none that was let go is prepared
/// again, until the next place appears or draws want many of those let go (Turns). Every picture
/// held makes each new image view dearer for the driver.
///
/// While FRITCHII_SMALL_CARD's part Fit is on, prepared images and the textures in use together
/// stay within what the textures in use may take without the switch: RoomBeside, GiveWay.
namespace VideoCommon::TextureAhead {

inline constexpr int MaxMicroseconds = 8000;
/// A table entry must have stood unchanged this long (host frames).
inline constexpr u32 SettleFrames = 30;
/// Table entries looked at in a frame.
inline constexpr u32 ScanSlots = 1024;
inline constexpr u32 ReadSlots = 128;
/// Larger tables are not followed.
inline constexpr u32 MaxSlots = 1U << 20;
/// Larger textures would pass a frame's budget several times over on their own.
inline constexpr u32 MaxTextureBytes = 4 * 1024 * 1024;
/// Prepared images checked in a frame for writes, unmaps and a changed table entry.
inline constexpr size_t CheckImages = 32;
/// How often one entry is prepared again after a write to its memory.
inline constexpr u8 MaxRetries = 2;
/// Nothing is prepared in the frame after one in which draws made this many themselves.
inline constexpr u32 BusyTextures = 4;
inline constexpr size_t MaxDropsPerFrame = 64;
inline constexpr u64 MaxHeldBytes = u64{4} << 30;
/// After an image that could not be made: no preparing for this many frames.
inline constexpr u64 FailedPauseFrames = 1800;

// HEADCHI_TEXTURE_AHEAD_NEAR.
/// Every Vulkan device takes arrays of this many layers (maxImageArrayLayers).
inline constexpr u32 MaxArrayLayers = 256;
inline constexpr long MaxNearMiB = 8192;
/// Table entries are compared in groups of this many: "near" is at most NearGroups away.
inline constexpr u32 GroupSlots = 16;
inline constexpr u32 CloseGroups = 1;
inline constexpr u32 NearGroups = 3;
/// An entry or a size counts as drawn for this long after its last draw.
inline constexpr u32 DrawnFrames = 1800;
/// A prepared image no draw used is let go after this long, whatever is drawn near it.
inline constexpr u64 UnusedFrames = 18000;
/// One let go for room stays away this long, then twice as long, and so on.
inline constexpr u32 RoomPauseFrames = 600;
inline constexpr u32 MaxNearTextureBytes = 16 * 1024 * 1024;
/// Textures taking more device memory than this come last, one a frame.
inline constexpr u64 LargeDeviceBytes = 4 * 1024 * 1024;
/// Whether an entry was drawn is looked up in every fourth pass over the table, or in every one
/// if a pass takes longer than this.
inline constexpr u32 LookupPasses = 4;
inline constexpr u32 LongPassFrames = 120;
/// Counting only: a drawn texture counts as drawn this much later, so that the others of the same
/// turn are not judged by it.
inline constexpr u32 CountDelayFrames = 60;

// HEADCHI_TEXTURE_AHEAD_KEEP. From the logs of 34 launches: a frame in which a place appears used or
// made 327 textures or more, one of a turn 125 at most. In the 31 that made the turn, 386 to 827
// prepared ones were used from the place to the first quiet stretch, and 0 to 171 in all after it.
/// So many textures new to the draws in one frame: another place appeared.
inline constexpr u32 PlaceTextures = 200;
/// First uses of prepared images since then that a full turn makes, and a small one does not.
inline constexpr u32 TurnTextures = 384;
/// The turns are over when a stretch of this many frames had fewer new textures than that.
inline constexpr u32 QuietFrames = 600;
inline constexpr u32 QuietTextures = 32;
/// Draws made this many of those let go themselves within QuietFrames: letting go was wrong here.
inline constexpr u32 MissedTextures = 128;
/// The table holds this many more textures to prepare than when fewer were kept: other scenery.
inline constexpr u32 NewTextures = 1024;
/// They go this slowly, so that no frame pays for it.
inline constexpr size_t PassedDropsPerFrame = 4;
inline constexpr size_t PassedMarks = 64;
inline constexpr long MaxKeep = 65536;

// HEADCHI_TEXTURE_LEARN (texture_learned.h).
inline constexpr long MaxLearnMiB = 4096;
/// Its time in a frame.
inline constexpr int LearnMicroseconds = 1500;
/// An entry the list does not know is compared again after this long, this often in all: the game
/// may fill the entry before the texture's memory.
inline constexpr u32 LookAgainFrames = 120;
inline constexpr u8 LearnLooks = 3;

/// Microseconds a frame; 0 = off, -1 = only count.
[[nodiscard]] inline int ParseMode(const char* value) noexcept {
    const long number = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return number < 0 ? -1 : static_cast<int>((std::min)(number, long{MaxMicroseconds}));
}

/// HEADCHI_TEXTURE_LEARN: MiB, 0 = off, -1 = only learn and count.
[[nodiscard]] inline long ParseLearn(const char* value) noexcept {
    const long number = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return (std::clamp)(number, -1L, MaxLearnMiB);
}

/// Textures ahead, if set, makes all the list would choose, and stays as it is.
[[nodiscard]] constexpr int ModeOf(int ahead, long learn) noexcept {
    return ahead != 0 || learn == 0 ? ahead : learn < 0 ? -1 : LearnMicroseconds;
}

/// As ParseLearn, 0 while HEADCHI_TEXTURE_AHEAD is set.
[[nodiscard]] inline long Learn() noexcept {
    static const long learn = ParseMode(std::getenv("HEADCHI_TEXTURE_AHEAD")) != 0
                                  ? 0
                                  : ParseLearn(std::getenv("HEADCHI_TEXTURE_LEARN"));
    return learn;
}

[[nodiscard]] inline int Mode() noexcept {
    static const int mode = ModeOf(ParseMode(std::getenv("HEADCHI_TEXTURE_AHEAD")), Learn());
    return mode;
}

[[nodiscard]] inline u64 ParseNear(const char* value) noexcept {
    const long number = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return static_cast<u64>((std::clamp)(number, 0L, MaxNearMiB)) << 20;
}

/// The most bytes that may be held; 0 = off.
[[nodiscard]] inline u64 NearBytes() noexcept {
    static const u64 bytes =
        Learn() != 0 ? 0 : ParseNear(std::getenv("HEADCHI_TEXTURE_AHEAD_NEAR"));
    return bytes;
}

[[nodiscard]] inline size_t ParseKeep(const char* value) noexcept {
    const long number = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
    return static_cast<size_t>((std::clamp)(number, 0L, MaxKeep));
}

/// How many unused prepared images stay after the turns; 0 = off.
[[nodiscard]] inline size_t KeepPictures() noexcept {
    static const size_t pictures =
        NearBytes() != 0 ? ParseKeep(std::getenv("HEADCHI_TEXTURE_AHEAD_KEEP")) : 0;
    return pictures;
}

/// Why an entry is left to the draw that uses it.
enum class Refusal : u8 {
    None,
    Format,   ///< not block-compressed, or a combination the format table does not know
    Shape,    ///< not one plain 2D block-linear texture
    Size,     ///< over MaxTextureBytes
    Unmapped, ///< its memory is not one mapped range
    Overlap,  ///< another image lies in its memory
    Written,  ///< the GPU wrote, or may have written, its memory
    Count
};

[[nodiscard]] inline Refusal CheckFormat(const TICEntry& header) noexcept {
    using Tegra::Texture::ComponentType;
    using Tegra::Texture::TextureFormat;
    const ComponentType type = header.r_type;
    if (header.g_type != type || header.b_type != type || header.a_type != type) {
        return Refusal::Format;
    }
    const bool srgb = header.srgb_conversion != 0;
    bool known = false;
    switch (header.format.Value()) {
    case TextureFormat::DXT1:
    case TextureFormat::DXT23:
    case TextureFormat::DXT45:
    case TextureFormat::BC7U:
    case TextureFormat::ASTC_2D_4X4:
    case TextureFormat::ASTC_2D_5X4:
    case TextureFormat::ASTC_2D_5X5:
    case TextureFormat::ASTC_2D_6X5:
    case TextureFormat::ASTC_2D_6X6:
    case TextureFormat::ASTC_2D_8X5:
    case TextureFormat::ASTC_2D_8X6:
    case TextureFormat::ASTC_2D_8X8:
    case TextureFormat::ASTC_2D_10X5:
    case TextureFormat::ASTC_2D_10X6:
    case TextureFormat::ASTC_2D_10X8:
    case TextureFormat::ASTC_2D_10X10:
    case TextureFormat::ASTC_2D_12X10:
    case TextureFormat::ASTC_2D_12X12:
        known = type == ComponentType::UNORM;
        break;
    case TextureFormat::DXN1:
    case TextureFormat::DXN2:
        known = !srgb && (type == ComponentType::UNORM || type == ComponentType::SNORM);
        break;
    case TextureFormat::BC6H_S16:
    case TextureFormat::BC6H_U16:
        known = !srgb && type == ComponentType::FLOAT;
        break;
    default:
        break;
    }
    return known ? Refusal::None : Refusal::Format;
}

[[nodiscard]] inline bool IsArray(const TICEntry& header) noexcept {
    return header.texture_type == Tegra::Texture::TextureType::Texture2DArray;
}

/// What the header alone says (as TextureViewHeader returns it). A block-compressed image can never
/// be a render target, and only a plain one is made; with `arrays` also a 2D array from layer 0 on.
[[nodiscard]] inline Refusal CheckHeader(const TICEntry& header, bool arrays = false) noexcept {
    using Tegra::Texture::MsaaMode;
    using Tegra::Texture::TextureType;
    if (const Refusal refusal = CheckFormat(header); refusal != Refusal::None) {
        return refusal;
    }
    const TextureType type = header.texture_type;
    const bool single =
        (type == TextureType::Texture2D || type == TextureType::Texture2DNoMipmap) &&
        header.Depth() == 1;
    const bool array = arrays && IsArray(header) && header.Depth() <= MaxArrayLayers;
    if (!header.IsBlockLinear() || (!single && !array) ||
        header.BaseLayer() != 0 || header.block_depth != 0 ||
        header.msaa_mode != MsaaMode::Msaa1x1) {
        return Refusal::Shape;
    }
    const u32 longest = (std::max)(header.Width(), header.Height());
    if (longest > 16384 || (longest >> header.max_mip_level.Value()) == 0) {
        return Refusal::Shape;
    }
    return Refusal::None;
}

/// An image prepared ahead may only be taken by the very texture it was made for.
[[nodiscard]] inline bool SameTexture(const ImageInfo& a, const ImageInfo& b) noexcept {
    return a.format == b.format && a.type == b.type && a.type == ImageType::e2D &&
           a.resources.levels == b.resources.levels && a.resources.layers == b.resources.layers &&
           a.size.width == b.size.width && a.size.height == b.size.height &&
           a.size.depth == b.size.depth && a.block.width == b.block.width &&
           a.block.height == b.block.height && a.block.depth == b.block.depth &&
           a.layer_stride == b.layer_stride && a.num_samples == b.num_samples &&
           a.tile_width_spacing == b.tile_width_spacing && a.is_sparse == b.is_sparse;
}

/// Device memory the unused prepared images may hold: an eighth of what the program may use, at
/// most 4 GiB, and only while a quarter of it stays free. `usage` includes the `held` bytes. With
/// no budget reported (0) the card's own memory is the measure.
[[nodiscard]] inline u64 HeldLimit(u64 budget, u64 usage, u64 local, u64 held) noexcept {
    const u64 limit = (std::min)(MaxHeldBytes, (budget != 0 ? budget : local) / 8);
    if (budget == 0) {
        return limit;
    }
    const u64 ceiling = budget - budget / 4;
    const u64 others = usage - (std::min)(usage, held);
    return (std::min)(limit, ceiling - (std::min)(ceiling, others));
}

/// The same for HEADCHI_TEXTURE_AHEAD_NEAR: half of what is free beyond a reserve of a quarter of
/// the budget, at least 2 GiB, and at most `most`. Nothing if the driver reports no budget.
[[nodiscard]] inline u64 NearLimit(u64 budget, u64 usage, u64 held, u64 most) noexcept {
    const u64 others = usage - (std::min)(usage, held);
    const u64 unused = budget - (std::min)(budget, others);
    const u64 reserve = (std::max)(u64{2} << 30, budget / 4);
    return (std::min)(most, (unused - (std::min)(unused, reserve)) / 2);
}

/// Windows charges device memory to the system's commit limit (host_memory_limit.h). Prepared images
/// leave this much of it: 1 GiB more than the cache does for textures in use (HostCommitReserve), so
/// that prepared images go before any texture in use has to.
inline constexpr u64 CommitReserve = u64{3} << 30;

/// What prepared images may hold with `commit_room` left while they hold `held`.
[[nodiscard]] constexpr u64 CommitLimit(u64 held, u64 commit_room) noexcept {
    const u64 most = commit_room > ~u64{0} - held ? ~u64{0} : held + commit_room;
    return most - (std::min)(most, CommitReserve);
}

/// What prepared images may hold beside textures in use of `live` bytes, and `incoming` ones a draw
/// is about to make, so that all of them stay within `critical`.
[[nodiscard]] inline u64 RoomBeside(u64 live, u64 incoming, u64 critical) noexcept {
    const u64 room = critical - (std::min)(critical, live);
    return room - (std::min)(room, incoming);
}

/// What of a usage `over` its target is left once `prepared` bytes are gone: unused prepared images,
/// held or on their way out. Only that has to come from the textures in use.
[[nodiscard]] constexpr u64 OverWithoutPrepared(u64 over, u64 prepared) noexcept {
    return over - (std::min)(over, prepared);
}

/// Room is made in steps of this much, so that not every texture has to make its own.
[[nodiscard]] inline u64 RoomStep(u64 limit) noexcept {
    return (std::min)(limit / 4, u64{64} << 20);
}

/// An image's size in guest memory, and unswizzled. util.h counts in 32 bits: an array of 1025
/// layers of 4 MiB is 4 MiB there.
struct ImageBytes {
    u64 guest{};
    u64 unswizzled{};
};
[[nodiscard]] inline ImageBytes BytesOf(const ImageInfo& info) noexcept {
    if (info.type == ImageType::Linear || info.resources.layers <= 1) {
        return {.guest = CalculateGuestSizeInBytes(info),
                .unswizzled = CalculateUnswizzledSizeBytes(info)};
    }
    ImageInfo layer = info;
    layer.resources.layers = 1;
    const u64 layers = static_cast<u64>(info.resources.layers);
    return {.guest = info.layer_stride * layers,
            .unswizzled = CalculateUnswizzledSizeBytes(layer) * layers};
}

/// The device memory an image takes, as the texture cache counts it. `decoded`: the device gets it
/// decoded, not as the game stores it. `kept_rgba8` (HEADCHI_BC7): an ASTC picture that stays
/// RGBA8 although the recompression setting compresses; it counts at its RGBA8 size.
[[nodiscard]] inline u64 DeviceBytes(u64 guest, u64 unswizzled, PixelFormat format, bool decoded,
                                     bool kept_rgba8 = false) {
    const u64 bytes = (std::max)(guest, unswizzled);
    if (!decoded) {
        return Common::AlignUp(bytes, 1024);
    }
    return Common::AlignUp(kept_rgba8 ? VideoCore::Surface::DecodedAstcSize(bytes, format)
                                      : VideoCore::Surface::TranscodedAstcSize(bytes, format),
                           1024);
}

[[nodiscard]] inline u64 HashHeader(const TICEntry& header) noexcept {
    if (std::ranges::all_of(header.raw, [](u64 word) { return word == 0; })) {
        return 0;
    }
    const u64 hash = Common::CityHash64(reinterpret_cast<const char*>(header.raw.data()),
                                        sizeof(header.raw));
    return hash != 0 ? hash : 1;
}

enum class SlotState : u8 {
    New,     ///< empty, not looked at yet, or changed less than SettleFrames ago
    Waiting, ///< known, not tried yet (At reports it once it has settled)
    Drawn,   ///< a draw had made its view already
    Made,    ///< prepared
    Refused,
    Dropped, ///< prepared, and deleted before a draw used it
    Unlearned, ///< not in the list of HEADCHI_TEXTURE_LEARN
    Count
};

/// Why a prepared image was let go before a draw used it.
enum class Gone : u8 {
    Changed, ///< its memory or its entry changed, or something else took its place
    Far,     ///< nothing near is drawn any more
    Old,     ///< not used for UnusedFrames
    Room,    ///< for better ones, or because the limit fell
    Passed,  ///< the turns it was made for are over (HEADCHI_TEXTURE_AHEAD_KEEP)
    Count
};

/// With Gone::Changed: what changed.
enum class Change : u8 {
    Written,  ///< its memory
    Unmapped, ///< its memory was unmapped or mapped anew
    Replaced, ///< another texture stands in its entry
    Count
};
/// From the flags of a prepared image. An unmap sets both, a write only the one.
[[nodiscard]] inline Change WhatChanged(bool remapped, bool modified) noexcept {
    return remapped ? Change::Unmapped : modified ? Change::Written : Change::Replaced;
}

/// Where a texture stands to what is drawn, best first. Those up to Large are prepared.
enum class Tier : u8 {
    Close, ///< at most CloseGroups from an entry drawn lately, and of a size drawn lately
    Near,  ///< at most NearGroups
    Large, ///< the same, and over LargeDeviceBytes
    Other, ///< near, but nothing of its size was drawn lately
    Far,
    Count
};
inline constexpr size_t Tiers = static_cast<size_t>(Tier::Count);
inline constexpr size_t PreparedTiers = static_cast<size_t>(Tier::Other);

/// Which parts of the table and which sizes are being drawn, and which tier's turn it is. Frames
/// are host frames.
class Neighbours {
public:
    struct Left {
        std::array<u32, PreparedTiers> count{};
        std::array<u64, PreparedTiers> bytes{}; ///< device memory, estimated
    };

    /// For the table `Slots` follows now.
    void Match(u32 generation_, u32 slots, u32 frame) {
        const size_t size = (size_t{slots} + GroupSlots - 1) / GroupSlots;
        if (generation != generation_) {
            *this = Neighbours{};
            generation = generation_;
            pass_start = frame;
        }
        if (groups.size() != size) {
            groups.resize(size);
        }
    }

    /// The entry was drawn in frame `drawn`, with a texture of `guest` bytes. It counts from the
    /// Flush `delay` frames after `frame` on.
    void NoteDrawn(u32 slot, u32 guest, u32 drawn, u32 frame) {
        notes.push_back(Note{.slot = slot, .guest = guest, .drawn = drawn, .noted = frame});
    }
    void Flush(u32 frame, u32 delay) {
        size_t done = 0;
        for (; done < notes.size() && frame - notes[done].noted >= delay; ++done) {
            const Note& note = notes[done];
            if (frame - note.drawn >= DrawnFrames) {
                continue;
            }
            if (const size_t group = note.slot / GroupSlots; group < groups.size()) {
                Renew(groups[group], note.drawn, frame);
            }
            if (sizes.size() >= MaxSizes) {
                sizes.clear(); // the draws and lookups fill it again
            }
            Renew(sizes[note.guest], note.drawn, frame);
        }
        notes.erase(notes.begin(), notes.begin() + static_cast<std::ptrdiff_t>(done));
    }

    [[nodiscard]] bool IsNear(u32 slot, u32 frame) const noexcept {
        return Distance(slot, frame) <= NearGroups;
    }

    /// `any_size`: it need not have the size of one drawn lately.
    [[nodiscard]] Tier Of(u32 slot, u32 guest, u64 device, u32 frame, bool any_size = false) const {
        const u32 distance = Distance(slot, frame);
        if (distance > NearGroups) {
            return Tier::Far;
        }
        if (!any_size) {
            const auto it = sizes.find(guest);
            if (it == sizes.end() || !Lately(it->second, frame)) {
                return Tier::Other;
            }
        }
        if (device > LargeDeviceBytes) {
            return Tier::Large;
        }
        return distance <= CloseGroups ? Tier::Close : Tier::Near;
    }

    /// Whether this pass looks up if the entry was drawn.
    [[nodiscard]] bool LookupDue(u32 slot) const noexcept {
        return last_pass_frames > LongPassFrames || (slot / ReadSlots + pass) % LookupPasses == 0;
    }

    /// The marks are renewed as the table is read. While that takes very long, an old one does not
    /// mean that nothing is drawn there.
    [[nodiscard]] bool KnowsFar(u32 frame) const noexcept {
        return last_pass_frames < DrawnFrames / 2 && frame - pass_start < DrawnFrames / 2;
    }

    /// The last tier whose turn it is: one is reached when a pass over the table found nothing left
    /// to make of the better ones, or when there is room for all it left.
    [[nodiscard]] Tier Step() const noexcept {
        return step;
    }
    /// There was room for all the last pass left: their order saves no memory, and one large one a
    /// frame would only make them late.
    [[nodiscard]] bool AllFit() const noexcept {
        return all_fit;
    }
    /// The pass saw a texture to prepare and left it.
    void Leave(Tier tier, u64 device) noexcept {
        ++left.count[static_cast<size_t>(tier)];
        left.bytes[static_cast<size_t>(tier)] += device;
    }
    /// `room`: how much more may be held.
    void EndPass(u32 frame, u64 room = 0) noexcept {
        step = Tier::Large;
        u64 bytes = 0;
        for (size_t i = PreparedTiers; i-- > 0;) {
            bytes += left.bytes[i];
            if (left.count[i] != 0) {
                step = static_cast<Tier>(i);
            }
        }
        all_fit = room != 0 && bytes <= room;
        if (all_fit) {
            step = Tier::Large;
        }
        last_left = left;
        left = {};
        last_pass_frames = frame - pass_start;
        pass_start = frame;
        ++pass;
    }
    [[nodiscard]] const Left& LastLeft() const noexcept {
        return last_left;
    }
    [[nodiscard]] u32 LastPassFrames() const noexcept {
        return last_pass_frames;
    }

private:
    static constexpr size_t MaxSizes = 4096;

    struct Note {
        u32 slot;
        u32 guest;
        u32 drawn;
        u32 noted;
    };

    // A mark is the frame of the last draw plus one, 0 = none.
    [[nodiscard]] static bool Lately(u32 mark, u32 frame) noexcept {
        return mark != 0 && frame - (mark - 1) < DrawnFrames;
    }
    static void Renew(u32& mark, u32 drawn, u32 frame) noexcept {
        if (!Lately(mark, frame) || frame - drawn < frame - (mark - 1)) {
            mark = drawn + 1;
        }
    }

    /// In groups, to the nearest one drawn lately; NearGroups + 1 if there is none that near.
    [[nodiscard]] u32 Distance(u32 slot, u32 frame) const noexcept {
        const size_t group = slot / GroupSlots;
        for (u32 distance = 0; distance <= NearGroups; ++distance) {
            if ((group + distance < groups.size() && Lately(groups[group + distance], frame)) ||
                (group >= distance && group - distance < groups.size() &&
                 Lately(groups[group - distance], frame))) {
                return distance;
            }
        }
        return NearGroups + 1;
    }

    std::vector<u32> groups;
    std::unordered_map<u32, u32> sizes;
    std::vector<Note> notes;
    Left left{};
    Left last_left{};
    u32 generation{};
    u32 pass{};
    u32 pass_start{};
    u32 last_pass_frames{};
    Tier step{Tier::Close};
    bool all_fit{};
};

/// What is known of each entry of the texture table being followed.
class Slots {
public:
    /// Whether the table is the one to look at now. Another table is taken once the present one has
    /// not been bound for 60 frames, or at once if it is larger.
    [[nodiscard]] bool Follow(size_t space_, GPUVAddr address_, u32 limit, u32 frame) {
        if (limit >= MaxSlots) {
            return false;
        }
        const size_t size = size_t{limit} + 1;
        if (!entries.empty() && space == space_ && address == address_) {
            last_bound = frame;
            if (entries.size() != size) {
                entries.resize(size);
                cursor = cursor < size ? cursor : 0;
            }
            return true;
        }
        if (!entries.empty() && size <= entries.size() && frame - last_bound < 60) {
            return false;
        }
        entries.assign(size, Slot{});
        space = space_;
        address = address_;
        last_bound = frame;
        cursor = 0;
        ++generation;
        return true;
    }

    [[nodiscard]] bool Follows(size_t space_, GPUVAddr address_) const noexcept {
        return !entries.empty() && space == space_ && address == address_;
    }

    /// Notes what the entry holds now. True when it has settled and nothing was tried with it yet.
    [[nodiscard]] bool Ready(u32 index, u64 hash, u32 frame) noexcept {
        Slot& slot = entries[index];
        if (slot.hash != hash) {
            slot = Slot{.hash = hash, .since = frame, .state = SlotState::Waiting};
            return false;
        }
        if (slot.state == SlotState::Unlearned && slot.looks < LearnLooks &&
            frame - slot.since >= LookAgainFrames) {
            slot.state = SlotState::Waiting;
        }
        return hash != 0 && slot.state == SlotState::Waiting && !slot.wished &&
               frame - slot.since >= SettleFrames;
    }

    void Set(u32 index, u64 hash, SlotState state) noexcept {
        if (Holds(index, hash)) {
            entries[index].state = state;
            entries[index].wished = false;
        }
    }

    /// HEADCHI_TEXTURE_LEARN: the list knows the entry's texture, and it waits among the wishes.
    void MarkWished(u32 index, u64 hash) noexcept {
        if (Holds(index, hash)) {
            entries[index].wished = true;
        }
    }
    [[nodiscard]] bool Wished(u32 index, u64 hash) const noexcept {
        return Holds(index, hash) && entries[index].state == SlotState::Waiting &&
               entries[index].wished;
    }

    /// HEADCHI_TEXTURE_LEARN: the list does not know the entry's texture, as its memory is now.
    void NotLearned(u32 index, u64 hash, u32 frame) noexcept {
        if (Holds(index, hash)) {
            Slot& slot = entries[index];
            slot.state = SlotState::Unlearned;
            slot.wished = false;
            slot.since = frame;
            ++slot.looks;
        }
    }

    /// The entry's memory was written after it was prepared: once more, when it has settled again.
    void Retry(u32 index, u64 hash, u32 frame) noexcept {
        if (!Holds(index, hash)) {
            return;
        }
        Slot& slot = entries[index];
        if (slot.retries >= MaxRetries) {
            slot.state = SlotState::Dropped;
            return;
        }
        ++slot.retries;
        slot.since = frame;
        slot.state = SlotState::Waiting;
    }

    [[nodiscard]] bool Holds(u32 index, u64 hash) const noexcept {
        return index < entries.size() && entries[index].hash == hash;
    }

    /// For a draw's own look at the entry: `hash` is what the draw read.
    [[nodiscard]] SlotState At(u32 index, u64 hash, u32 frame) const noexcept {
        if (!Holds(index, hash)) {
            return SlotState::New;
        }
        const Slot& slot = entries[index];
        return slot.state == SlotState::Waiting && frame - slot.since < SettleFrames
                   ? SlotState::New
                   : slot.state;
    }

    [[nodiscard]] SlotState State(u32 index) const noexcept {
        return entries[index].state;
    }

    /// What was prepared for the entry is deleted.
    void Drop(u32 index, u64 hash, u32 frame, Gone why) noexcept {
        if (!Holds(index, hash)) {
            return;
        }
        Slot& slot = entries[index];
        slot.state = SlotState::Dropped;
        slot.since = frame;
        slot.gone = why;
        if (why == Gone::Room && slot.room_drops < 0xFF) {
            ++slot.room_drops;
        }
    }
    /// Whether a dropped one has to stay away yet; `beside`: something near it is drawn. Without a
    /// pause, making it could itself be what has it dropped again, over and over.
    [[nodiscard]] bool Rests(u32 index, u32 frame, bool beside) const noexcept {
        const Slot& slot = entries[index];
        u64 pause = beside ? UnusedFrames : 0;
        if (slot.gone == Gone::Far || slot.gone == Gone::Passed) {
            // LookNear waits until something near is drawn, and while Room::few is set.
            pause = 0;
        } else if (slot.gone == Gone::Room) {
            const u32 doubled = (std::min)(u32{slot.room_drops}, 16U) - 1;
            pause = (std::min)(UnusedFrames, u64{RoomPauseFrames} << doubled);
        }
        return frame - slot.since < pause;
    }
    [[nodiscard]] bool WasDroppedForRoom(u32 index) const noexcept {
        return entries[index].room_drops != 0;
    }
    /// A dropped one may be tried again.
    void Again(u32 index) noexcept {
        if (Slot& slot = entries[index]; slot.state == SlotState::Dropped) {
            slot.state = SlotState::Waiting;
        }
    }

    /// HEADCHI_TEXTURE_LEARN: one let go for room is looked at again after its pause.
    void AgainAfterRoom(u32 index, u32 frame) noexcept {
        const Slot& slot = entries[index];
        if (slot.state == SlotState::Dropped && slot.gone == Gone::Room &&
            !Rests(index, frame, false)) {
            Again(index);
        }
    }

    /// The texture's bytes in guest and device memory, kept while the entry stays the same; 0 =
    /// not worked out yet.
    struct Sizes {
        u32 guest{};
        u32 device{};
        bool any_size{}; ///< as for Neighbours::Of
    };
    [[nodiscard]] Sizes SizesOf(u32 index) const noexcept {
        return entries[index].sizes;
    }
    void SetSizes(u32 index, Sizes sizes) noexcept {
        entries[index].sizes = sizes;
    }

    [[nodiscard]] u32 Cursor() const noexcept {
        return cursor;
    }
    void MoveTo(u32 index) noexcept {
        cursor = index < entries.size() ? index : 0;
    }
    [[nodiscard]] u32 Size() const noexcept {
        return static_cast<u32>(entries.size());
    }
    /// Changes with every other table followed; never 0 once one is.
    [[nodiscard]] u32 Generation() const noexcept {
        return generation;
    }

private:
    struct Slot {
        u64 hash{};
        u32 since{};
        SlotState state{};
        u8 retries{};
        Gone gone{};     ///< why it was dropped last
        u8 room_drops{}; ///< how often for room, while the entry stays the same
        u8 looks{};      ///< how often the list did not know it
        bool wished{};   ///< while Waiting: the list knows it, and it is among the wishes
        Sizes sizes{};
    };
    std::vector<Slot> entries;
    size_t space{};
    GPUVAddr address{};
    u32 last_bound{};
    u32 cursor{};
    u32 generation{};
};

/// One image prepared and not used yet. ImageBase::ahead_index is its place in the list, plus one.
struct Prepared {
    ImageId image_id{};
    u32 slot{};
    u32 generation{};
    u64 hash{};
    u64 bytes{}; ///< device memory, as the cache estimates it
    u64 ns{};    ///< what making it took: the time that leaves the frame of its first use
    u64 frame{}; ///< frame_tick when made
    u32 guest{}; ///< its bytes in guest memory
    bool drop{};
    bool retry{}; ///< with `drop`: its memory was written
    Gone gone{};  ///< with `drop`: why
    Tier tier{};  ///< as MarkForRoom last found it
    bool any_size{}; ///< as for Neighbours::Of
    Change change{}; ///< with Gone::Changed
    u64 mark{};      ///< its name in the list of HEADCHI_TEXTURE_LEARN
    u32 turn{};      ///< and the turn it is for
};

/// HEADCHI_TEXTURE_LEARN: a table entry whose texture the list knows and that is not made yet.
struct Wish {
    u64 hash{};
    u64 device{}; ///< device memory, as DeviceBytes works it out
    u32 slot{};
    u32 turn{}; ///< TextureLearned::List::TurnOf
};

/// How far off a turn is when the run is at turn `reached`. Those that are over come last of all.
[[nodiscard]] constexpr u32 TurnsAway(u32 turn, u32 reached) noexcept {
    return turn - reached;
}

/// Takes out those that are none any more. The next one to make comes last: of the nearest turn
/// the one that takes the least memory.
inline void SortWishes(std::vector<Wish>& wishes, const Slots& slots, u32 reached) {
    std::erase_if(wishes, [&](const Wish& wish) { return !slots.Wished(wish.slot, wish.hash); });
    std::ranges::sort(wishes, [reached](const Wish& a, const Wish& b) {
        return a.turn != b.turn       ? TurnsAway(a.turn, reached) > TurnsAway(b.turn, reached)
               : a.device != b.device ? a.device > b.device
                                      : a.slot > b.slot;
    });
}

/// Makes sorted wishes, the next one first, until `fits(wish)` says that there is no room for one:
/// that one is returned, and none after it is tried. `make(wish)` leaves in the slots what became
/// of it, and says whether the frame has time for another.
template <class Fits, class Make>
[[nodiscard]] std::optional<Wish> MakeWished(std::vector<Wish>& wishes, const Slots& slots,
                                             Fits&& fits, Make&& make) {
    for (size_t i = wishes.size(); i-- > 0;) {
        const Wish wish = wishes[i];
        bool time = true;
        if (slots.Wished(wish.slot, wish.hash)) {
            if (!fits(wish)) {
                return wish;
            }
            time = make(wish);
        }
        if (!slots.Wished(wish.slot, wish.hash)) {
            wishes.erase(wishes.begin() + static_cast<std::ptrdiff_t>(i));
        }
        if (!time) {
            break;
        }
    }
    return std::nullopt;
}

/// Marks prepared images of turns farther off than `turn`, the farthest first and of these the
/// largest, until the marked ones hold `bytes`. Returns how many it marked.
[[nodiscard]] inline u32 MarkFartherTurns(std::span<Prepared> images, u32 turn, u32 reached,
                                          u64 bytes) {
    const auto away = [reached](u32 of) { return TurnsAway(of, reached); };
    u64 marked_bytes = 0;
    for (const Prepared& prepared : images) {
        marked_bytes += prepared.drop ? prepared.bytes : 0;
    }
    u32 marked = 0;
    while (marked_bytes < bytes) {
        Prepared* last = nullptr;
        for (Prepared& prepared : images) {
            if (!prepared.drop && away(prepared.turn) > away(turn) &&
                (last == nullptr || away(prepared.turn) > away(last->turn) ||
                 (prepared.turn == last->turn && prepared.bytes > last->bytes))) {
                last = &prepared;
            }
        }
        if (last == nullptr) {
            break;
        }
        last->drop = true;
        last->gone = Gone::Room;
        marked_bytes += last->bytes;
        ++marked;
    }
    return marked;
}

/// Work that left the frame it would have been in, and work that did not.
struct Work {
    u32 ready{}; ///< first uses of prepared images
    u32 rewritten{}; ///< of `ready`: written since, so uploaded again at the draw
    u64 ready_bytes{};
    u64 ready_ns{};
    u32 made{}; ///< block-compressed textures the draws made themselves
    u64 made_bytes{};
    u64 made_ns{};
    std::array<u32, static_cast<size_t>(SlotState::Count)> made_state{};
    std::array<u64, static_cast<size_t>(SlotState::Count)> made_state_bytes{};
    u32 other{}; ///< other images made by a texture lookup of a draw
    u64 other_ns{};
    // HEADCHI_TEXTURE_AHEAD_NEAR, of `made`:
    std::array<u32, Tiers> made_tier{};
    std::array<u64, Tiers> made_tier_ns{};
    u32 unplaced{}; ///< with a table that is not followed
    u32 unseen{};   ///< the entry had not been read with this texture in it at all

    void Add(const Work& work) noexcept {
        ready += work.ready;
        rewritten += work.rewritten;
        ready_bytes += work.ready_bytes;
        ready_ns += work.ready_ns;
        made += work.made;
        made_bytes += work.made_bytes;
        made_ns += work.made_ns;
        for (size_t i = 0; i < made_state.size(); ++i) {
            made_state[i] += work.made_state[i];
            made_state_bytes[i] += work.made_state_bytes[i];
        }
        other += work.other;
        other_ns += work.other_ns;
        for (size_t i = 0; i < Tiers; ++i) {
            made_tier[i] += work.made_tier[i];
            made_tier_ns[i] += work.made_tier_ns[i];
        }
        unplaced += work.unplaced;
        unseen += work.unseen;
    }
};

/// Since the last report, every 600 frames.
struct Counts {
    Work work{};
    u64 frame_ready_ns{}; ///< most in one frame
    u64 frame_made_ns{};
    u32 prepared{};
    u64 prepared_bytes{};
    u64 prepared_ns{};
    u64 longest_ns{}; ///< one texture
    u64 look_ns{};    ///< the whole step, without the making
    u64 frame_ns{};   ///< the whole step, most in one frame
    u32 frames{};     ///< the step ran
    u32 busy{};       ///< of `frames`: paused after a frame whose draws made textures
    u32 full{};       ///< of `frames`: no room for more
    u32 failed{};
    u32 deleted{}; ///< prepared images that went unused
    u64 deleted_bytes{};
    std::array<u32, static_cast<size_t>(Refusal::Count)> refused{};
    u32 lines{}; ///< frames reported on their own
    // HEADCHI_TEXTURE_AHEAD_NEAR:
    u32 lookups{};
    /// Prepared images TickTexturesAhead deleted. One that is marked and used after all is none.
    std::array<u32, static_cast<size_t>(Gone::Count)> gone{};
    std::array<u32, static_cast<size_t>(Change::Count)> changed{}; ///< of gone[Gone::Changed]
    u32 gave_way{}; ///< of gone[Gone::Room]: at once, for textures in use on a small card
    u64 over{};     ///< most that prepared ones were past that limit at a frame's end, before
    u32 paused{};   ///< of `frames`: memory had run out
    u32 back{}; ///< dropped ones near something drawn that may be prepared again
    u32 refused_lines{};
    // HEADCHI_TEXTURE_AHEAD_KEEP:
    u32 places{};      ///< a place appeared
    u32 fewer{};       ///< from here on few were kept
    u32 all_again{};   ///< and no longer
    u32 missed{};      ///< of those let go: draws made them themselves while few were kept
    u64 let_go_ns{};   ///< deleting prepared images while few were kept
    u64 frame_let_go_ns{}; ///< most in one frame
};

/// The memory for prepared images at one moment.
struct Room {
    u64 held{};
    u64 limit{};
    bool making{}; ///< whether anything may be made now
    bool few{};    ///< Turns::Few: none that was let go comes back
};

/// One entry's step with HEADCHI_TEXTURE_AHEAD_NEAR; `ready` as Slots::Ready says. `drawn()` says
/// whether there is a view of its texture, `measure(sizes)` works out its sizes, `make()` prepares
/// it and notes that in `slots`. `want` becomes the best tier that found no room. Returns whether
/// it came to make().
template <class Drawn, class Measure, class Make>
[[nodiscard]] std::optional<Tier> LookNear(Slots& slots, Neighbours& neighbours, Counts& counts,
                                           Tier& want, const Room& room, u32 slot, u64 hash,
                                           bool ready, u32 frame, Drawn&& drawn, Measure&& measure,
                                           Make&& make) {
    const SlotState state = slots.State(slot);
    if ((ready || state == SlotState::Drawn) && neighbours.LookupDue(slot) && drawn()) {
        slots.Set(slot, hash, SlotState::Drawn);
        return std::nullopt;
    }
    if (!ready) {
        if (state == SlotState::Dropped && !room.few) {
            const bool beside = neighbours.IsNear(slot, frame);
            if (!slots.Rests(slot, frame, beside)) {
                slots.Again(slot);
                counts.back += beside ? 1 : 0;
            }
        }
        return std::nullopt;
    }
    if (!neighbours.IsNear(slot, frame)) {
        return std::nullopt;
    }
    const auto refuse = [&](Refusal refusal) {
        ++counts.refused[static_cast<size_t>(refusal)];
        slots.Set(slot, hash, SlotState::Refused);
        return std::nullopt;
    };
    Slots::Sizes sizes = slots.SizesOf(slot);
    if (sizes.guest == 0) {
        if (const Refusal refusal = measure(sizes); refusal != Refusal::None) {
            return refuse(refusal);
        }
        slots.SetSizes(slot, sizes);
    }
    const Tier tier = neighbours.Of(slot, sizes.guest, sizes.device, frame, sizes.any_size);
    if (tier > Tier::Large) {
        return std::nullopt;
    }
    if (!room.making || tier > neighbours.Step()) {
        neighbours.Leave(tier, sizes.device);
        return std::nullopt;
    }
    // One that had to go for room before leaves half a step of it free, for new ones.
    const u64 spare = slots.WasDroppedForRoom(slot) ? RoomStep(room.limit) / 2 : 0;
    if (room.held + sizes.device + spare > room.limit) {
        neighbours.Leave(tier, sizes.device);
        want = (std::min)(want, tier);
        return std::nullopt;
    }
    if (const Refusal refusal = make(); refusal != Refusal::None) {
        return refuse(refusal);
    }
    if (slots.State(slot) == SlotState::Waiting) {
        neighbours.Leave(tier, sizes.device); // its memory is being written
        return std::nullopt;
    }
    return tier;
}

/// Marks prepared images, the worst tier first and none better than `best`, until the others hold
/// at most `target`. True if it marked any.
[[nodiscard]] inline bool MarkForRoom(std::span<Prepared> images, const Slots& slots,
                                      const Neighbours& neighbours, u64 target, size_t best,
                                      u32 frame) {
    u64 held = 0;
    for (Prepared& prepared : images) {
        if (prepared.drop) {
            continue;
        }
        held += prepared.bytes;
        prepared.tier = prepared.generation == slots.Generation()
                            ? neighbours.Of(prepared.slot, prepared.guest, prepared.bytes, frame,
                                            prepared.any_size)
                            : Tier::Far;
    }
    bool marked = false;
    for (size_t tier = Tiers; tier-- > best && held > target;) {
        for (size_t i = images.size(); i-- > 0 && held > target;) {
            Prepared& prepared = images[i];
            if (prepared.drop || prepared.tier != static_cast<Tier>(tier)) {
                continue;
            }
            prepared.drop = true;
            prepared.gone = Gone::Room;
            held -= prepared.bytes;
            marked = true;
        }
    }
    return marked;
}

/// The same when there is only `room` for them beside the textures in use: until a RoomStep of it
/// is free, so that not every texture a draw makes has to look through them all.
[[nodiscard]] inline bool GiveWay(std::span<Prepared> images, const Slots& slots,
                                  const Neighbours& neighbours, u64 room, u32 frame) {
    return MarkForRoom(images, slots, neighbours, room - RoomStep(room), 0, frame);
}

/// Marks prepared images for room, the worst tier first, at the end of a frame: until the others
/// fit if the limit fell, or a RoomStep below it if one of tier `want` found none, then only of
/// worse tiers. True if it marked any.
[[nodiscard]] inline bool MakeRoom(std::span<Prepared> images, const Slots& slots,
                                   const Neighbours& neighbours, Tier& want, u64 held, u64 limit,
                                   u32 frame) {
    u64 target = limit;
    size_t best = 0;
    if (held <= limit + (limit != 0 ? u64{64} << 20 : 0)) {
        if (want == Tier::Count || frame % 32 != 0) {
            return false;
        }
        target -= RoomStep(limit);
        best = static_cast<size_t>(want) + 1;
        want = Tier::Count;
    }
    return MarkForRoom(images, slots, neighbours, target, best, frame);
}

/// HEADCHI_TEXTURE_AHEAD_KEEP: marks prepared images, the worst tier first, until only `keep` are
/// left unmarked, at most PassedMarks at a time. True if it marked any.
[[nodiscard]] inline bool MarkPassed(std::span<Prepared> images, const Slots& slots,
                                     const Neighbours& neighbours, size_t keep, u32 frame) {
    const auto stay = static_cast<size_t>(
        std::ranges::count_if(images, [](const Prepared& prepared) { return !prepared.drop; }));
    if (stay <= keep) {
        return false;
    }
    for (Prepared& prepared : images) {
        prepared.tier = prepared.generation == slots.Generation()
                            ? neighbours.Of(prepared.slot, prepared.guest, prepared.bytes, frame,
                                            prepared.any_size)
                            : Tier::Far;
    }
    size_t left = (std::min)(stay - keep, PassedMarks);
    for (size_t tier = Tiers; tier-- > 0 && left != 0;) {
        for (size_t i = images.size(); i-- > 0 && left != 0;) {
            Prepared& prepared = images[i];
            if (prepared.drop || prepared.tier != static_cast<Tier>(tier)) {
                continue;
            }
            prepared.drop = true;
            prepared.gone = Gone::Passed;
            --left;
        }
    }
    return true;
}

/// HEADCHI_TEXTURE_AHEAD_KEEP: whether the turns the prepared images are for have been made. Standing
/// still never says so, however long it lasts: what counts is that many were used, and then none.
class Turns {
public:
    enum class Event : u8 {
        None,
        Place, ///< a place appeared, or another table is followed: all are kept from here on
        Fewer, ///< the turns are over
        All,   ///< they are not: all are kept again
    };

    /// At the end of a frame, with its work. `left`: how many textures the last pass over the
    /// table wanted and did not make.
    [[nodiscard]] Event Frame(const Work& work, u32 generation_, u32 left) noexcept {
        if (generation != generation_ || work.ready + work.made >= PlaceTextures) {
            *this = Turns{};
            generation = generation_;
            return Event::Place;
        }
        used += work.ready;
        fresh += work.ready + work.made;
        if (few) {
            missed += work.made_state[static_cast<size_t>(SlotState::Dropped)];
            if (missed >= MissedTextures || left >= left_then + NewTextures) {
                *this = Turns{};
                generation = generation_;
                return Event::All;
            }
        }
        if (++frames < QuietFrames) {
            return Event::None;
        }
        const bool over = !few && used >= TurnTextures && fresh < QuietTextures;
        if (over) {
            few = true;
            left_then = left;
        }
        frames = 0;
        fresh = 0;
        missed = 0;
        return over ? Event::Fewer : Event::None;
    }

    [[nodiscard]] bool Few() const noexcept {
        return few;
    }
    /// First uses of prepared images since the last Event::Place or All.
    [[nodiscard]] u32 Used() const noexcept {
        return used;
    }

private:
    u32 generation{};
    u32 used{};
    u32 frames{}; ///< of the present stretch, as `fresh` and `missed`
    u32 fresh{};
    u32 missed{};
    u32 left_then{};
    bool few{};
};

/// Whether an unused prepared image is to be let go although there is room.
[[nodiscard]] inline std::optional<Gone> WhyLetGo(const Prepared& prepared, const Slots& slots,
                                                  const Neighbours& neighbours, u64 frame_tick) {
    const u32 frame = static_cast<u32>(frame_tick);
    if (prepared.generation == slots.Generation() && neighbours.KnowsFar(frame) &&
        !neighbours.IsNear(prepared.slot, frame)) {
        return Gone::Far;
    }
    if (frame_tick - prepared.frame >= UnusedFrames) {
        return Gone::Old;
    }
    return std::nullopt;
}

} // namespace VideoCommon::TextureAhead
