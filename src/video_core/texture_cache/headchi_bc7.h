// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>

#include "common/common_types.h"
#include "common/div_ceil.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/types.h"
#include "video_core/textures/astc.h"

/// HEADCHI_BC7=<0, 1 or 2> (boot, default 0 = as before): with "BC7" chosen as the ASTC
/// recompression method, ASTC textures are decoded on the card as with "Uncompressed" and then
/// encoded to BC7 on the card (bc7_encoder.comp, quality 1 for every texture), a quarter of the
/// memory. 0: the BC7 entry acts as BC3. 2 is kept for the check that compares each
/// encoded picture with its RGBA8 picture; until that is in, 2 acts as 1.
///
/// A picture that stays RGBA8 (Keep) takes the route it takes with Uncompressed, in every respect.
///
/// HEADCHI_BC7_LA=1 (boot, default 0): pictures whose ASTC data holds luminance and alpha only
/// (two numbers a texel, as a normal map stored in ASTC does) are encoded too.
///
/// HEADCHI_BC7_AHEAD_MS=<milliseconds> (boot, default 1.0, 0 = no limit, at most 16): the card
/// time a frame that textures made ahead (HEADCHI_TEXTURE_AHEAD) may spend on encoding, by the
/// measured cost of a block. A texture a draw is waiting for is never held back.
///
/// HEADCHI_BC7_FRAME_MS=<milliseconds> (boot, default 0 = no cap, at most 1000): the card time a
/// frame may spend on encoding (FrameCap). A picture whose encode would go over it is made RGBA8
/// and stays so: nothing is shown late, the format of a picture in use never changes, and only
/// memory pays.
///
/// HEADCHI_BC7_GIANTS=1 (boot, default 0 = the cap decides, as for every picture): a giant (from
/// GiantBlocks on) made during or just after a loading screen (LoadingScreen) is always BC7, and
/// one made in play is RGBA8 however long its frame has lasted. With 0 a giant is BC7 only if its
/// frame is 100 ms old when it is made, so chance decides over 643 MiB. Needs a cap.
namespace VideoCommon::HeadchiBc7 {

/// bc7_encoder.comp's quality, for every picture: the same texels give the same blocks whether
/// a draw waited for the picture or it was made ahead.
inline constexpr u32 Quality = 1;
/// A picture whose shorter side is under this many texels stays RGBA8 (ramps, lookup strips).
inline constexpr u32 SmallSide = 32;
/// Blocks of ASTC data looked at to tell two-channel data.
inline constexpr u32 TwoChannelSamples = 256;

[[nodiscard]] constexpr int ParseMode(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0' || value[1] != '\0') {
        return 0;
    }
    return value[0] == '1' ? 1 : value[0] == '2' ? 2 : 0;
}

[[nodiscard]] inline int Mode() noexcept {
    static const int mode = ParseMode(std::getenv("HEADCHI_BC7"));
    return mode;
}

[[nodiscard]] constexpr bool ParseTwoChannelThrough(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

[[nodiscard]] inline bool TwoChannelThrough() noexcept {
    static const bool through = ParseTwoChannelThrough(std::getenv("HEADCHI_BC7_LA"));
    return through;
}

inline constexpr u64 DefaultAheadNs = 1'000'000;
inline constexpr u64 MaxAheadNs = 16'000'000;

/// Nanoseconds a frame; 0 = no limit. Anything that is not a number from 0 on is the default.
[[nodiscard]] inline u64 ParseAheadNs(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0') {
        return DefaultAheadNs;
    }
    char* end = nullptr;
    const double ms = std::strtod(value, &end);
    if (end == value || *end != '\0' || !(ms >= 0.0)) {
        return DefaultAheadNs;
    }
    return ms >= 16.0 ? MaxAheadNs : static_cast<u64>(ms * 1'000'000.0 + 0.5);
}

[[nodiscard]] inline u64 AheadNs() noexcept {
    static const u64 ns = ParseAheadNs(std::getenv("HEADCHI_BC7_AHEAD_MS"));
    return ns;
}

inline constexpr u64 MaxFrameNs = 1'000'000'000;

/// Nanoseconds a frame; 0 = no cap. Anything that is not a number from 0 on is no cap.
[[nodiscard]] inline u64 ParseFrameNs(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0') {
        return 0;
    }
    char* end = nullptr;
    const double ms = std::strtod(value, &end);
    if (end == value || *end != '\0' || !(ms >= 0.0)) {
        return 0;
    }
    return ms >= 1000.0 ? MaxFrameNs : static_cast<u64>(ms * 1'000'000.0 + 0.5);
}

[[nodiscard]] inline u64 FrameNs() noexcept {
    static const u64 ns = ParseFrameNs(std::getenv("HEADCHI_BC7_FRAME_MS"));
    return ns;
}

[[nodiscard]] constexpr bool ParseGiants(const char* value) noexcept {
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

[[nodiscard]] inline bool Giants() noexcept {
    static const bool giants = ParseGiants(std::getenv("HEADCHI_BC7_GIANTS"));
    return giants;
}

/// 4x4 blocks from which on a picture is a giant: 64 MiB as RGBA8. Those of Ocarina of Time have
/// 14.05 million (857 MiB as RGBA8, 214 MiB as BC7) and take the card about 110 ms to encode.
inline constexpr u64 GiantBlocks = u64{1} << 20;

/// A frame that has lasted this long already is one of a loading screen, or a stall the player
/// sees anyway: from then on the cap lets everything through (memory counts for more there).
inline constexpr u32 LoadingAfterMs = 100;

/// Why an ASTC picture stays RGBA8 although BC7 is on.
enum class Keep : u8 {
    No,         ///< it is encoded to BC7
    Small,      ///< shorter side under SmallSide
    TwoChannel, ///< luminance and alpha only (ImageInfo::astc_rgba8)
    NotPlain2D, ///< not a 2D picture or array: the card's decode-and-encode route does not take it
    Uneven,     ///< uneven block mips on an AMD driver (as with BC1/BC3)
    Huge,       ///< an array over 1 GiB decoded (as with BC1/BC3)
    Capped,     ///< over the frame's card time (HEADCHI_BC7_FRAME_MS) or joined with one that is
                ///< RGBA8 (ImageInfo::astc_rgba8_cap)
    Count
};

inline constexpr std::array<const char*, static_cast<size_t>(Keep::Count)> KeepNames{
    "BC7", "small", "two-channel", "not plain 2D", "uneven mips", "huge", "frame cap",
};

/// What the picture's shape alone says. The same for a picture's description before it is made
/// (the texture table's entry) and after.
[[nodiscard]] constexpr Keep KeepByShape(const ImageInfo& info) noexcept {
    if (info.type != ImageType::e2D || info.size.depth != 1) {
        return Keep::NotPlain2D;
    }
    if ((std::min)(info.size.width, info.size.height) < SmallSide) {
        return Keep::Small;
    }
    return Keep::No;
}

/// Shape and data: KeepByShape, then the flag the texture cache set from the game's ASTC bytes or
/// for the frame's card time (MarkCapped).
[[nodiscard]] constexpr Keep KeepOf(const ImageInfo& info) noexcept {
    const Keep shape = KeepByShape(info);
    if (shape != Keep::No || !info.astc_rgba8) {
        return shape;
    }
    return info.astc_rgba8_cap ? Keep::Capped : Keep::TwoChannel;
}

/// HEADCHI_BC7_FRAME_MS: the picture about to be made stays RGBA8, by the flag every place that
/// tells an RGBA8 picture from a BC7 one looks at.
constexpr void MarkCapped(ImageInfo& info) noexcept {
    info.astc_rgba8 = true;
    info.astc_rgba8_cap = true;
}

/// Whether ASTC data of `size` bytes holds luminance and alpha only (two numbers a texel, as a
/// normal map stored in ASTC does): no block looked at holds colour, and one at least holds
/// alpha. `read(offset, block)` gives the 16 bytes at `offset`; up to about `blocks` blocks,
/// evenly spread, are looked at, and the first one with colour ends it. So a picture that is
/// grey nearly everywhere can be taken for two-channel data (it then stays RGBA8), and one with
/// colour in a block that is read never is.
template <typename Read>
[[nodiscard]] bool LooksTwoChannel(size_t size, u32 blocks, Read&& read) noexcept {
    using Tegra::Texture::ASTC::LumaAlpha;
    const size_t total = size / 16;
    if (total == 0 || blocks == 0) {
        return false;
    }
    const size_t step = (std::max)(total / blocks, size_t{1});
    bool both = false;
    std::array<u8, 16> block;
    for (size_t index = 0; index < total; index += step) {
        read(index * 16, block);
        switch (Tegra::Texture::ASTC::BlockLumaAlpha(block)) {
        case LumaAlpha::Neither:
            return false;
        case LumaAlpha::Both:
            both = true;
            break;
        case LumaAlpha::Luma:
            break;
        }
    }
    return both;
}

/// The same for bytes already read.
[[nodiscard]] inline bool DataLooksTwoChannel(std::span<const u8> data, u32 blocks) noexcept {
    return LooksTwoChannel(data.size(), blocks, [data](size_t offset, std::array<u8, 16>& block) {
        std::memcpy(block.data(), data.data() + offset, block.size());
    });
}

/// 4x4 blocks of every level and layer of a 2D picture or array.
[[nodiscard]] constexpr u64 Blocks(const ImageInfo& info) noexcept {
    u64 blocks = 0;
    for (s32 level = 0; level < info.resources.levels; ++level) {
        blocks += u64{Common::DivCeil((std::max)(info.size.width >> level, 1U), 4U)} *
                  Common::DivCeil((std::max)(info.size.height >> level, 1U), 4U);
    }
    return blocks * static_cast<u64>((std::max)(info.resources.layers, 1));
}

/// Bytes of the picture as BC7: 16 a block, as BC3.
[[nodiscard]] constexpr u64 Bc7Bytes(const ImageInfo& info) noexcept {
    return Blocks(info) * 16;
}

/// Bytes of the picture as RGBA8.
[[nodiscard]] constexpr u64 Rgba8Bytes(const ImageInfo& info) noexcept {
    u64 texels = 0;
    for (s32 level = 0; level < info.resources.levels; ++level) {
        texels += u64{(std::max)(info.size.width >> level, 1U)} *
                  (std::max)(info.size.height >> level, 1U) *
                  (std::max)(info.size.depth >> level, 1U);
    }
    return texels * 4 * static_cast<u64>((std::max)(info.resources.layers, 1));
}

/// What the frames told about the cost of a block since the last line.
struct PriceCounts {
    u64 frames{};     ///< counted
    u64 few{};        ///< left out: under BlockPrice::FewBlocks
    u64 flat{};       ///< left out: under BlockPrice::FlatPs
    u64 dearest_ps{}; ///< the cost of a block in the dearest of those counted

    [[nodiscard]] constexpr bool Any() const noexcept {
        return (frames | few | flat) != 0;
    }
};

/// What encoding a block is taken to cost, in picoseconds: the middle one of the last Votes
/// frames, and never less than StartPs. A frame is one vote however many encodes it has, as what
/// disturbs one of them disturbs all. (A mean of all blocks was off for a minute after one frame:
/// 26 encodes at 36 ns a block, with 3 to 10 in the others.) Up to four bad frames of the last
/// nine change nothing, and a fast card has the same price in every run. A card that really is
/// slow has its own after five frames.
class BlockPrice {
public:
    /// 5 ns a block. Also stands for the frames that have not been.
    static constexpr u64 StartPs = 5'000;
    static constexpr u32 Votes = 9;
    /// A frame with fewer blocks is mostly the start and the end of its encodes.
    static constexpr u64 FewBlocks = 16'384;
    /// The encoder is done at once with a block of one colour. A frame of such pictures (0.05 to
    /// 0.2 ns a block were seen) says nothing about the next one, and on a slow card a few of
    /// them would hide its price.
    static constexpr u64 FlatPs = StartPs / 2;
    static constexpr u64 MaxPs = u64{1} << 31;

    constexpr BlockPrice() noexcept {
        votes.fill(StartPs);
        sorted.fill(StartPs);
    }

    /// One encode recorded in `frame` took `ns` for `blocks` blocks. They come in the order they
    /// were recorded.
    constexpr void Add(u64 frame, u64 ns, u64 blocks) noexcept {
        FramesDoneBefore(frame);
        if (blocks == 0) {
            return;
        }
        open_frame = frame;
        open_ns += ns;
        open_blocks += blocks;
    }

    /// Frames before `frame` are complete: no encode of theirs is still to come.
    constexpr void FramesDoneBefore(u64 frame) noexcept {
        if (open_blocks == 0 || open_frame >= frame) {
            return;
        }
        const u64 ps = (std::min)((std::min)(open_ns, u64{1} << 50) * 1000 / open_blocks, MaxPs);
        const bool few = open_blocks < FewBlocks;
        open_ns = open_blocks = 0;
        if (few) {
            ++counts.few;
            return;
        }
        if (ps < FlatPs) {
            ++counts.flat;
            return;
        }
        ++counts.frames;
        counts.dearest_ps = (std::max)(counts.dearest_ps, ps);
        votes[next] = ps;
        next = (next + 1) % Votes;
        sorted = votes;
        std::sort(sorted.begin(), sorted.end());
    }

    [[nodiscard]] constexpr u64 PsPerBlock() const noexcept {
        return (std::max)(MiddlePs(), StartPs);
    }

    [[nodiscard]] constexpr u64 MiddlePs() const noexcept {
        return sorted[Votes / 2];
    }

    [[nodiscard]] constexpr u64 LowestPs() const noexcept {
        return sorted.front();
    }

    [[nodiscard]] constexpr u64 HighestPs() const noexcept {
        return sorted.back();
    }

    [[nodiscard]] constexpr PriceCounts Take() noexcept {
        const PriceCounts window = counts;
        counts = PriceCounts{};
        return window;
    }

private:
    std::array<u64, Votes> votes;  ///< in turn
    std::array<u64, Votes> sorted; ///< the same by size
    u32 next{};
    u64 open_frame{};
    u64 open_ns{};
    u64 open_blocks{};
    PriceCounts counts;
};

/// The card time textures made ahead may spend on encoding in a frame. An allowance a frame, in
/// nanoseconds; every encode is charged its blocks at the measured cost of a block; a texture
/// made ahead waits while the balance is used up. Unused allowance is not saved up, and a long
/// frame of textures draws waited for holds the ones made ahead back for MaxDebtFrames at most.
class AheadBudget {
public:
    static constexpr s64 MaxDebtFrames = 60;

    constexpr explicit AheadBudget(u64 ns_a_frame) noexcept
        : limit_ns{static_cast<s64>((std::min)(ns_a_frame, MaxAheadNs))}, balance_ns{limit_ns} {}

    [[nodiscard]] constexpr bool Limited() const noexcept {
        return limit_ns != 0;
    }

    constexpr void NextFrame() noexcept {
        balance_ns = (std::min)(balance_ns + limit_ns, limit_ns);
        held_back_now = false;
    }

    /// An encode of `blocks` blocks was recorded (made ahead or not).
    constexpr void Charge(u64 blocks) noexcept {
        if (!Limited()) {
            return;
        }
        const u64 ns = (std::min)(blocks, u64{1} << 32) * PsPerBlock() / 1000;
        balance_ns -= static_cast<s64>((std::min)(ns, u64{1} << 40));
        balance_ns = (std::max)(balance_ns, -MaxDebtFrames * limit_ns);
    }

    /// Whether a texture made ahead has to wait for a later frame.
    [[nodiscard]] constexpr bool Spent() const noexcept {
        return Limited() && balance_ns <= 0;
    }

    /// Spent, and counts the frame as one that held a texture back.
    [[nodiscard]] constexpr bool HoldBack() noexcept {
        if (!Spent()) {
            return false;
        }
        held_back_frames += held_back_now ? 0 : 1;
        held_back_now = true;
        return true;
    }

    /// The card's times go in here.
    [[nodiscard]] constexpr BlockPrice& Price() noexcept {
        return price;
    }

    /// Never 0.
    [[nodiscard]] constexpr u64 PsPerBlock() const noexcept {
        return price.PsPerBlock();
    }

    /// Blocks a frame's allowance buys at the present cost; 0 without a limit.
    [[nodiscard]] constexpr u64 BlocksAFrame() const noexcept {
        return Limited() ? static_cast<u64>(limit_ns) * 1000 / PsPerBlock() : 0;
    }

    [[nodiscard]] constexpr u64 LimitNs() const noexcept {
        return static_cast<u64>(limit_ns);
    }

    [[nodiscard]] constexpr s64 BalanceNs() const noexcept {
        return balance_ns;
    }

    [[nodiscard]] constexpr u64 TakeHeldBackFrames() noexcept {
        const u64 frames = held_back_frames;
        held_back_frames = 0;
        return frames;
    }

private:
    s64 limit_ns;
    s64 balance_ns;
    BlockPrice price;
    u64 held_back_frames{};
    bool held_back_now{};
};

/// What the pictures joined with a new one (in the same guest memory) ask of it.
enum class Beside : u8 {
    Free,    ///< nothing
    Bc7,     ///< BC7, whatever the frame has spent
    Capped,  ///< RGBA8, as the one made so for the cap
    Written, ///< RGBA8, cap or not: the card wrote an RGBA8 one, whose texels are copied
};

/// Whether a copy between two pictures is refused; `dst_bc7`, `src_bc7`: that one is encoded to
/// BC7. The host cannot copy between a BC7 picture and any other. A pair without a BC7 picture gets
/// the answer it always got: the texture cache's own copies (`by_flag`) refuse one of two-channel
/// data (ImageInfo::astc_rgba8) and one that is not, a join does not. A picture made RGBA8 for the
/// cap or a join (astc_rgba8_cap) has that flag for another reason, and is copied as with
/// Uncompressed.
[[nodiscard]] constexpr bool RefusesCopy(const ImageInfo& dst, bool dst_bc7, const ImageInfo& src,
                                         bool src_bc7, bool by_flag) noexcept {
    if (dst_bc7 != src_bc7) {
        return true;
    }
    return by_flag && dst.astc_rgba8 != src.astc_rgba8 && !dst.astc_rgba8_cap &&
           !src.astc_rgba8_cap;
}

/// Where a copy is refused (RefusesCopy) the new picture shows what guest memory holds, which is
/// older than what the card wrote. So a new picture takes the kind of the ASTC picture the card
/// wrote. That leaves out one only where the card wrote one of each kind, or where it wrote one
/// that is no ASTC picture and the new one is BC7.
class JoinedKinds {
public:
    enum class Kind : u8 {
        Bc7,    ///< an ASTC picture that is encoded
        Capped, ///< an ASTC picture made RGBA8 for the cap
        Raw,    ///< an ASTC picture that is RGBA8 for another reason
        Other,  ///< no ASTC picture: its texels fit neither kind, so it asks for nothing
    };

    constexpr void Add(Kind kind, bool gpu_written) noexcept {
        bc7 |= kind == Kind::Bc7;
        capped |= kind == Kind::Capped;
        bc7_written |= gpu_written && kind == Kind::Bc7;
        raw_written |= gpu_written && (kind == Kind::Capped || kind == Kind::Raw);
    }

    [[nodiscard]] constexpr Beside Ask() const noexcept {
        if (bc7_written) {
            return Beside::Bc7;
        }
        if (raw_written) {
            return Beside::Written;
        }
        return bc7 ? Beside::Bc7 : capped ? Beside::Capped : Beside::Free;
    }

private:
    bool bc7{};
    bool capped{};
    bool bc7_written{};
    bool raw_written{};
};

/// The two cases of a join the card wrote into, counted with a cap and without.
struct WrittenCounts {
    u64 raw{};     ///< new pictures made RGBA8 for Beside::Written
    u64 refused{}; ///< pictures the card wrote that were not copied (RefusesCopy)

    [[nodiscard]] constexpr bool Any() const noexcept {
        return (raw | refused) != 0;
    }

    constexpr void Add(const WrittenCounts& other) noexcept {
        raw += other.raw;
        refused += other.refused;
    }
};

/// What the cap did, by picture.
struct CapCounts {
    u64 raw{};           ///< made RGBA8
    u64 raw_alone{};     ///< of those: over the cap even as the only one of its frame
    u64 raw_beside{};    ///< of those: joined with one that is RGBA8 (Beside::Capped, Written)
    u64 through_load{};  ///< over the cap, encoded all the same: loading
    u64 through_join{};  ///< ... : joined with a BC7 picture
    u64 through_room{};  ///< ... : too little card memory left for RGBA8
    u64 ahead_frames{};  ///< frames in which a texture made ahead waited for the next one

    [[nodiscard]] constexpr bool Any() const noexcept {
        return (raw | through_load | through_join | through_room | ahead_frames) != 0;
    }

    constexpr void Add(const CapCounts& other) noexcept {
        raw += other.raw;
        raw_alone += other.raw_alone;
        raw_beside += other.raw_beside;
        through_load += other.through_load;
        through_join += other.through_join;
        through_room += other.through_room;
        ahead_frames += other.ahead_frames;
    }
};

/// HEADCHI_BC7_FRAME_MS: the card time encodes may take in one frame. Decided when a picture is
/// made, which is when its format is chosen, by its blocks at the measured cost of a block
/// (AheadBudget::PsPerBlock). A picture that alone is over the cap is made RGBA8 even as the first
/// of its frame. Every encode is charged; one that uploads a BC7 picture again cannot be held to
/// the cap, as its format stands.
class FrameCap {
public:
    constexpr explicit FrameCap(u64 ns_a_frame) noexcept
        : limit_ns{(std::min)(ns_a_frame, MaxFrameNs)} {}

    [[nodiscard]] constexpr bool Limited() const noexcept {
        return limit_ns != 0;
    }

    [[nodiscard]] static constexpr u64 CostNs(u64 blocks, u64 ps_per_block) noexcept {
        return (std::min)(blocks, u64{1} << 32) * (std::min)(ps_per_block, u64{1} << 31) / 1000;
    }

    constexpr void NextFrame() noexcept {
        spent_ns = 0;
        ahead_waited = false;
    }

    /// An encode was recorded.
    constexpr void Charge(u64 blocks, u64 ps_per_block) noexcept {
        if (Limited()) {
            spent_ns = (std::min)(spent_ns + CostNs(blocks, ps_per_block), u64{1} << 62);
        }
    }

    /// Whether a new picture of so many blocks, which would be encoded, is made RGBA8 instead.
    /// `loading`: the frame has lasted LoadingAfterMs. `room`: the card has memory for it.
    [[nodiscard]] constexpr bool MakeRaw(u64 blocks, u64 ps_per_block, Beside beside, bool loading,
                                         bool room) noexcept {
        if (!Limited()) {
            return beside == Beside::Written;
        }
        const u64 cost = CostNs(blocks, ps_per_block);
        if (beside == Beside::Capped || beside == Beside::Written) {
            ++counts.raw;
            ++counts.raw_beside;
            return true;
        }
        if (spent_ns + cost <= limit_ns) {
            return false;
        }
        if (beside == Beside::Bc7) {
            ++counts.through_join;
            return false;
        }
        if (loading) {
            ++counts.through_load;
            return false;
        }
        if (!room) {
            ++counts.through_room;
            return false;
        }
        ++counts.raw;
        counts.raw_alone += cost > limit_ns ? 1 : 0;
        return true;
    }

    /// Whether a texture made ahead waits for a later frame: it goes over the cap now and fits in
    /// a frame of its own. One that never fits is made at once, as RGBA8.
    [[nodiscard]] constexpr bool HoldAhead(u64 blocks, u64 ps_per_block, bool loading) noexcept {
        const u64 cost = CostNs(blocks, ps_per_block);
        if (!Limited() || loading || spent_ns + cost <= limit_ns || cost > limit_ns) {
            return false;
        }
        counts.ahead_frames += ahead_waited ? 0 : 1;
        ahead_waited = true;
        return true;
    }

    [[nodiscard]] constexpr u64 LimitNs() const noexcept {
        return limit_ns;
    }

    [[nodiscard]] constexpr u64 SpentNs() const noexcept {
        return spent_ns;
    }

    [[nodiscard]] constexpr CapCounts Take() noexcept {
        const CapCounts window = counts;
        counts = CapCounts{};
        return window;
    }

private:
    u64 limit_ns;
    u64 spent_ns{}; ///< by this frame's encodes, at the measured cost
    CapCounts counts;
    bool ahead_waited{};
};

/// Whether the player looks at a loading screen, known when a frame starts. A black screen or a
/// menu is a few draws a frame (Ocarina of Time: 162 at most, 985 at least in play, averages of
/// 10 s). The first frames of the new scene draw all of it, but are shown black as well.
class LoadingScreen {
public:
    static constexpr u32 FewDraws = 500;    ///< a frame with fewer is one of a loading screen
    static constexpr u32 FramesInRow = 10;  ///< so many of them; a single one can be an empty frame
    static constexpr u64 LongNs = u64{LoadingAfterMs} * 1'000'000;
    /// So long after the last frame of few draws, or the last long one that followed it, it is
    /// still loading. In 498 loads the giants' frame began 0.43 s after it at most. The scene is
    /// seen from 1.3 s on when a save is loaded, from 0.6 s on when the area changes.
    static constexpr u64 HoldNs = 1'000'000'000;

    /// A frame of `draws` draws ended after `ns`.
    constexpr void NextFrame(u32 draws, u64 ns) noexcept {
        few = draws < FewDraws ? (std::min)(few + 1, FramesInRow) : 0;
        if (few == FramesInRow || (left_ns != 0 && ns >= LongNs)) {
            left_ns = HoldNs;
        } else {
            left_ns -= (std::min)(left_ns, ns);
        }
    }

    /// For the frame that has begun, all of it.
    [[nodiscard]] constexpr bool On() const noexcept {
        return left_ns != 0;
    }

private:
    u32 few{};
    u64 left_ns{HoldNs}; ///< the start of the game is one
};

/// New giants by what they were made as.
struct GiantCounts {
    u64 bc7{};
    u64 raw{};
    u64 raw_loading{}; ///< of raw: made during a loading screen (0 expected with the switch on)
    u64 bc7_play{};    ///< of bc7: made in play (0 expected with the switch on)
    u64 raw_bytes{};         ///< of raw
    u64 raw_loading_bytes{}; ///< of raw_loading

    constexpr void Made(bool made_raw, bool loading, u64 rgba8_bytes) noexcept {
        ++(made_raw ? raw : bc7);
        raw_bytes += made_raw ? rgba8_bytes : 0;
        raw_loading += made_raw && loading ? 1 : 0;
        raw_loading_bytes += made_raw && loading ? rgba8_bytes : 0;
        bc7_play += !made_raw && !loading ? 1 : 0;
    }
};

/// One frame's encodes on the card.
struct FrameTime {
    u64 ns{};
    u64 blocks{};
    u64 encodes{};

    /// Keeps the longer of the two.
    constexpr void Longest(const FrameTime& other) noexcept {
        if (other.ns > ns) {
            *this = other;
        }
    }
};

/// The card time of the encodes, from the timestamps around them, by frame. Results come in the
/// order the encodes were recorded.
struct CardTime {
    u64 frames{};     ///< frames with at least one timed encode, finished
    u64 total_ns{};   ///< of those frames
    u64 longest_ns{}; ///< the frame that took the most
    u64 blocks{};     ///< of those frames
    u64 encodes{};    ///< timed encodes of those frames
    u64 untimed{};    ///< encodes that got no timestamps, or whose timestamps never arrived
    u64 load_frames{};       ///< of the frames: those with an encode while loading
    FrameTime longest{};     ///< the frame of longest_ns
    FrameTime longest_play{}; ///< the longest one without an encode while loading

    u64 open_frame{~u64{0}};
    u64 open_ns{};
    u64 open_blocks{};
    u64 open_encodes{};
    bool open_load{};

    constexpr void CloseFrame() noexcept {
        if (open_encodes == 0) {
            return;
        }
        ++frames;
        total_ns += open_ns;
        longest_ns = (std::max)(longest_ns, open_ns);
        blocks += open_blocks;
        encodes += open_encodes;
        const FrameTime frame{.ns = open_ns, .blocks = open_blocks, .encodes = open_encodes};
        longest.Longest(frame);
        if (open_load) {
            ++load_frames;
        } else {
            longest_play.Longest(frame);
        }
        open_ns = open_blocks = open_encodes = 0;
        open_load = false;
    }

    /// One encode recorded in `frame` took `ns` for `blocks` blocks. `loading`: the frame had
    /// lasted LoadingAfterMs when it was recorded.
    constexpr void Add(u64 frame, u64 ns, u64 block_count, bool loading = false) noexcept {
        if (frame != open_frame) {
            CloseFrame();
            open_frame = frame;
        }
        open_ns += ns;
        open_blocks += block_count;
        ++open_encodes;
        open_load |= loading;
    }

    /// Frames before `frame` are complete: no encode of theirs is still to come.
    constexpr void FramesDoneBefore(u64 frame) noexcept {
        if (open_frame != ~u64{0} && open_frame < frame) {
            CloseFrame();
            open_frame = ~u64{0};
        }
    }

    /// The finished frames since the last call; the open frame stays.
    [[nodiscard]] constexpr CardTime Take() noexcept {
        CardTime window = *this;
        window.open_frame = ~u64{0};
        window.open_ns = window.open_blocks = window.open_encodes = 0;
        window.open_load = false;
        frames = total_ns = longest_ns = blocks = encodes = untimed = load_frames = 0;
        longest = longest_play = FrameTime{};
        return window;
    }

    [[nodiscard]] constexpr double MsAFrame() const noexcept {
        return frames != 0 ? static_cast<double>(total_ns) / 1e6 / static_cast<double>(frames)
                           : 0.0;
    }

    [[nodiscard]] constexpr double MsPerMillionBlocks() const noexcept {
        return blocks != 0 ? static_cast<double>(total_ns) / static_cast<double>(blocks) : 0.0;
    }
};

/// One timed encode the card has finished.
struct TimedEncode {
    u64 frame{};  ///< the frame it was recorded in
    u64 ns{};     ///< from the timestamp before its first dispatch to the one after its last
    u64 blocks{}; ///< its 4x4 blocks
    bool loading{}; ///< the frame had lasted LoadingAfterMs when it was recorded
};

/// The pairs of timestamps on their way back, oldest first. Every pair taken ends as a time or as
/// a lost one, so the slots cannot stay used up by pairs that never arrive.
template <u32 Slots>
class TimedQueue {
public:
    /// What reading a pair gave.
    enum class Read : u8 {
        Ready,  ///< both stamps are there
        NotYet, ///< one is missing
        Failed, ///< the query itself failed: no pair is read any more
    };
    /// So many polls (one a frame) may find the oldest pair missing although the card has finished
    /// its commands. Then it is lost, and so is every finished pair missing after it, until one
    /// is there again.
    static constexpr u32 MaxMisses = 8;

    [[nodiscard]] constexpr bool Full() const noexcept {
        return next - read >= Slots;
    }

    /// Whether a pair is still to come.
    [[nodiscard]] constexpr bool Any() const noexcept {
        return next != read;
    }

    [[nodiscard]] constexpr bool HasFailed() const noexcept {
        return failed;
    }

    /// The slot of the next pair. It is taken by Close alone: an encode given up between the two
    /// leaves the slot free.
    [[nodiscard]] constexpr u32 Open(u64 frame, u64 blocks, bool loading = false) noexcept {
        const u32 slot = NextSlot();
        entries[slot] = Entry{.tick = 0, .frame = frame, .blocks = blocks, .loading = loading};
        return slot;
    }

    [[nodiscard]] constexpr u32 NextSlot() const noexcept {
        return static_cast<u32>(next % Slots);
    }

    /// The pair is recorded; the card is done with it once `tick` is free.
    constexpr void Close(u64 tick) noexcept {
        entries[NextSlot()].tick = tick;
        ++next;
    }

    /// The next encode with a time; false if there is none yet. `is_free(tick)`: whether the card
    /// is past it. `read_pair(slot, ns)` reads a pair. Does not wait.
    template <typename IsFree, typename ReadPair>
    [[nodiscard]] constexpr bool Poll(TimedEncode& out, IsFree&& is_free, ReadPair&& read_pair) {
        while (Any() && !failed) {
            const u32 slot = static_cast<u32>(read % Slots);
            const Entry& entry = entries[slot];
            if (!is_free(entry.tick)) {
                return false;
            }
            u64 ns = 0;
            switch (read_pair(slot, ns)) {
            case Read::Ready:
                out = TimedEncode{.frame = entry.frame,
                                  .ns = ns,
                                  .blocks = entry.blocks,
                                  .loading = entry.loading};
                misses = 0;
                ++read;
                return true;
            case Read::NotYet:
                if (misses < MaxMisses) {
                    ++misses;
                    return false; // the next frame looks again
                }
                ++lost;
                ++read;
                break;
            case Read::Failed:
                failed = true;
                lost += next - read;
                read = next;
                break;
            }
        }
        return false;
    }

    /// The pairs given up since the last call: encodes without a time.
    [[nodiscard]] constexpr u64 TakeLost() noexcept {
        const u64 count = lost;
        lost = 0;
        return count;
    }

private:
    struct Entry {
        u64 tick;
        u64 frame;
        u64 blocks;
        bool loading;
    };
    std::array<Entry, Slots> entries{};
    u64 next{}; ///< pairs taken
    u64 read{}; ///< pairs that came back or were given up
    u64 lost{};
    u32 misses{};
    bool failed{};
};

/// What the 10-second line counts.
struct Counts {
    struct Kept {
        u64 pictures{};
        u64 bytes{}; ///< as RGBA8
    };
    u64 pictures{};    ///< pictures made as BC7
    u64 bc7_bytes{};   ///< their size
    u64 rgba8_bytes{}; ///< what they would have taken as RGBA8
    std::array<Kept, static_cast<size_t>(Keep::Count)> kept{};
    u64 encodes{}; ///< uploads encoded (a picture's first and every later one, in batches or not)
    u64 again{};   ///< of those: not the picture's first
    u64 encoded_blocks{};

    constexpr void Made(const ImageInfo& info, Keep keep) noexcept {
        if (keep == Keep::No) {
            ++pictures;
            bc7_bytes += Bc7Bytes(info);
            rgba8_bytes += Rgba8Bytes(info);
        } else {
            Kept& entry = kept[static_cast<size_t>(keep)];
            ++entry.pictures;
            entry.bytes += Rgba8Bytes(info);
        }
    }

    constexpr void Encoded(u64 blocks, bool first) noexcept {
        ++encodes;
        again += first ? 0 : 1;
        encoded_blocks += blocks;
    }

    /// A later batch of the upload Encoded counted (HEADCHI_ASTC_BATCHES).
    constexpr void EncodedMore(u64 blocks) noexcept {
        encoded_blocks += blocks;
    }

    [[nodiscard]] constexpr u64 KeptBytes() const noexcept {
        u64 bytes = 0;
        for (const Kept& entry : kept) {
            bytes += entry.bytes;
        }
        return bytes;
    }

    [[nodiscard]] constexpr bool Any() const noexcept {
        return pictures != 0 || encodes != 0 || KeptBytes() != 0;
    }

    constexpr void Add(const Counts& other) noexcept {
        pictures += other.pictures;
        bc7_bytes += other.bc7_bytes;
        rgba8_bytes += other.rgba8_bytes;
        for (size_t i = 0; i < kept.size(); ++i) {
            kept[i].pictures += other.kept[i].pictures;
            kept[i].bytes += other.kept[i].bytes;
        }
        encodes += other.encodes;
        again += other.again;
        encoded_blocks += other.encoded_blocks;
    }
};

} // namespace VideoCommon::HeadchiBc7
