// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/settings.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/types.h"
#include "video_core/textures/texture.h"

/// Textures the game has put in its texture table but not drawn with yet are made and uploaded a
/// few in each frame, so that a turn towards them does not make a hundred in one. Off by default
/// (Settings::values.prepare_textures): it holds up to 6 GiB of device memory for them, and only
/// what the game itself leaves free. Switch 2 titles only: the pages the GPU wrote are known for
/// them alone (Nx2MayBeGpuWritten).
///
/// All of it runs where a draw would make the texture: on the thread, under the lock and at the
/// place in the command stream of the frame's first texture lookup. The image is made by the code a
/// draw uses and is watched for writes from then on. One whose memory was written since is deleted
/// and made anew, so a draw never sees anything else than without this.
///
/// EDEN_NX2_TEXTURE_AHEAD=<MiB> overrides the setting: 0 is off, at most 8192.
namespace VideoCommon::TextureAhead {

using Tegra::Texture::TICEntry;

/// A table entry must have stood unchanged this long (host frames): the game may still be loading.
constexpr u32 SettleFrames = 30;
/// Table entries looked at in a frame, and in one read.
constexpr u32 ScanEntries = 1024;
constexpr u32 ReadEntries = 128;
/// Larger tables are not followed.
constexpr u32 MaxEntries = 1U << 20;
constexpr u64 MaxTextureBytes = u64{16} << 20;
/// A texture over this only comes first in a frame: it takes about a frame's time on its own.
constexpr u64 LargeTextureBytes = u64{4} << 20;
/// The time for it in a frame.
constexpr u64 FrameNanoseconds = 1'500'000;
/// Nothing is made in the frame after one in which draws made this many themselves.
constexpr u32 BusyTextures = 4;
/// After device memory ran out: nothing is made for this many frames.
constexpr u64 PauseFrames = 1800;
/// Entries are compared in groups of this many. One is beside a drawn one when its group is at
/// most BesideGroups away from a group with an entry drawn in the last DrawnFrames.
constexpr u32 GroupEntries = 16;
constexpr u32 BesideGroups = 3;
constexpr u32 DrawnFrames = 1800;
/// How often an entry's texture is made again after a write to its memory.
constexpr u8 MaxRepeats = 2;
constexpr size_t DropsPerFrame = 64;
/// Room is made in steps of this much, and the limit may be passed by as much before images go.
constexpr u64 RoomStep = u64{64} << 20;

constexpr u64 SettingBytes = u64{6} << 30;
constexpr long MaxOverrideMiB = 8192;

/// EDEN_NX2_TEXTURE_AHEAD in bytes; nothing if it isn't set.
[[nodiscard]] inline std::optional<u64> ParseOverride(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0') {
        return std::nullopt;
    }
    const long mib = (std::clamp)(std::strtol(value, nullptr, 10), 0L, MaxOverrideMiB);
    return static_cast<u64>(mib) << 20;
}

/// The most device memory textures made ahead may hold; 0 = off.
[[nodiscard]] inline u64 MostHeld() {
    static const std::optional<u64> override_bytes =
        ParseOverride(std::getenv("EDEN_NX2_TEXTURE_AHEAD"));
    if (override_bytes) {
        return *override_bytes;
    }
    return Settings::values.prepare_textures.GetValue() ? SettingBytes : 0;
}

/// What they may hold now: a quarter of the budget, at least 2 GiB, stays free, and so does what
/// the collector keeps free (`expected`). `used` is what everything else holds. Nothing while the
/// driver reports no budget.
[[nodiscard]] constexpr u64 HeldLimit(u64 most, u64 budget, u64 expected, u64 used) noexcept {
    const u64 reserve = (std::max)(u64{2} << 30, budget / 4);
    const u64 ceiling = (std::min)(budget - (std::min)(budget, reserve), expected);
    return (std::min)(most, ceiling - (std::min)(ceiling, used));
}

/// Whether a texture is one to make ahead, by its header (as TextureViewHeader returns it): a
/// plain block-compressed 2D texture. Such an image can't be a render target.
[[nodiscard]] inline bool Suits(const TICEntry& header) noexcept {
    using Tegra::Texture::ComponentType;
    using Tegra::Texture::MsaaMode;
    using Tegra::Texture::TextureFormat;
    using Tegra::Texture::TextureType;
    const ComponentType type = header.r_type;
    if (header.g_type != type || header.b_type != type || header.a_type != type) {
        return false;
    }
    const bool srgb = header.srgb_conversion != 0;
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
        if (type != ComponentType::UNORM) {
            return false;
        }
        break;
    case TextureFormat::DXN1:
    case TextureFormat::DXN2:
        if (srgb || (type != ComponentType::UNORM && type != ComponentType::SNORM)) {
            return false;
        }
        break;
    case TextureFormat::BC6H_S16:
    case TextureFormat::BC6H_U16:
        if (srgb || type != ComponentType::FLOAT) {
            return false;
        }
        break;
    default:
        return false;
    }
    const TextureType shape = header.texture_type;
    if ((shape != TextureType::Texture2D && shape != TextureType::Texture2DNoMipmap) ||
        header.Depth() != 1 || !header.IsBlockLinear() || header.BaseLayer() != 0 ||
        header.block_depth != 0 || header.msaa_mode != MsaaMode::Msaa1x1) {
        return false;
    }
    const u32 longest = (std::max)(header.Width(), header.Height());
    return longest <= 16384 && (longest >> header.max_mip_level.Value()) != 0;
}

/// An image made ahead is only for the texture it was made for: any other lookup of its memory
/// goes on as if it weren't there.
[[nodiscard]] inline bool SameTexture(const ImageInfo& a, const ImageInfo& b) noexcept {
    return a.format == b.format && a.type == b.type && a.type == ImageType::e2D &&
           a.resources == b.resources && a.size == b.size && a.block == b.block &&
           a.layer_stride == b.layer_stride && a.num_samples == b.num_samples &&
           a.tile_width_spacing == b.tile_width_spacing && a.is_sparse == b.is_sparse;
}

/// 0 for an empty entry.
[[nodiscard]] inline u64 HashOf(const TICEntry& header) noexcept {
    if (std::ranges::all_of(header.raw, [](u64 word) { return word == 0; })) {
        return 0;
    }
    const u64 hash = std::hash<TICEntry>{}(header);
    return hash != 0 ? hash : 1;
}

enum class State : u8 {
    New,     ///< Not read yet
    Waiting, ///< Nothing was tried with it yet
    Made,    ///< Its texture is made and waits for a draw
    LetGo,   ///< Its texture was made and deleted unused: again only beside a drawn one
    Done,    ///< A draw has it, or it is left to the draw
};

/// What is known of the texture table being followed.
class Table {
public:
    /// Whether the bound table is the one to look at now. Another one is taken once the present
    /// one has not been bound for 60 frames, or at once if it is larger.
    [[nodiscard]] bool Follow(size_t space_, GPUVAddr address_, u32 limit, u32 frame) {
        if (limit >= MaxEntries) {
            return false;
        }
        const size_t size = size_t{limit} + 1;
        if (Follows(space_, address_)) {
            last_bound = frame;
            if (entries.size() != size) {
                entries.resize(size);
                groups.resize(size / GroupEntries + 1);
                cursor = cursor < size ? cursor : 0;
            }
            return true;
        }
        if (!entries.empty() && size <= entries.size() && frame - last_bound < 60) {
            return false;
        }
        entries.assign(size, Entry{});
        groups.assign(size / GroupEntries + 1, 0);
        space = space_;
        address = address_;
        last_bound = frame;
        cursor = 0;
        beside_first = beside_waiting = false;
        return true;
    }

    [[nodiscard]] bool Follows(size_t space_, GPUVAddr address_) const noexcept {
        return !entries.empty() && space == space_ && address == address_;
    }

    /// Takes note of what the entry holds now. Whether its texture is to be made now: those beside
    /// drawn ones come first, the others when a pass over the table found none of these left.
    [[nodiscard]] bool Look(u32 index, u64 hash, u32 frame) noexcept {
        Entry& entry = entries[index];
        if (entry.state == State::New || entry.hash != hash) {
            entry = Entry{.hash = hash, .since = frame, .state = State::Waiting};
            return false;
        }
        if (hash == 0 || (entry.state != State::Waiting && entry.state != State::LetGo) ||
            frame - entry.since < SettleFrames) {
            return false;
        }
        const bool beside = IsBeside(index, frame);
        beside_waiting |= beside;
        return beside || (entry.state == State::Waiting && !beside_first);
    }

    /// The entry is known and holds what it did when `hash` was its hash.
    [[nodiscard]] bool Holds(u32 index, u64 hash) const noexcept {
        return index < entries.size() && entries[index].state != State::New &&
               entries[index].hash == hash;
    }
    /// The entry is known and holds something else.
    [[nodiscard]] bool Replaced(u32 index, u64 hash) const noexcept {
        return index >= entries.size() ||
               (entries[index].state != State::New && entries[index].hash != hash);
    }

    void Set(u32 index, u64 hash, State state) noexcept {
        if (Holds(index, hash)) {
            entries[index].state = state;
        }
    }

    /// The entry's memory was written after its texture was made: once more, when it has settled.
    void Again(u32 index, u64 hash, u32 frame) noexcept {
        if (!Holds(index, hash)) {
            return;
        }
        Entry& entry = entries[index];
        entry.state = entry.repeats < MaxRepeats ? State::Waiting : State::Done;
        entry.since = frame;
        ++entry.repeats;
    }

    /// A draw used the entry in frame `drawn`.
    void NoteDrawn(u32 index, u32 drawn, u32 frame) noexcept {
        const size_t group = index / GroupEntries;
        if (group >= groups.size()) {
            return;
        }
        if (!Lately(groups[group], frame)) {
            beside_first = beside_waiting = true;
        }
        groups[group] = drawn + 1;
    }
    [[nodiscard]] bool IsBeside(u32 index, u32 frame) const noexcept {
        const size_t group = index / GroupEntries;
        const size_t begin = group - (std::min)(group, size_t{BesideGroups});
        const size_t end = (std::min)(group + BesideGroups + 1, groups.size());
        for (size_t i = begin; i < end; ++i) {
            if (Lately(groups[i], frame)) {
                return true;
            }
        }
        return false;
    }
    /// The last draw noted for the entry's group is so long ago that it is time to look for a
    /// later one.
    [[nodiscard]] bool WantsLaterDraw(u32 index, u32 frame) const noexcept {
        const u32 mark = groups[index / GroupEntries];
        return Lately(mark, frame) && frame + 1 - mark >= DrawnFrames / 2;
    }

    [[nodiscard]] u32 Cursor() const noexcept {
        return cursor;
    }
    /// The next entry to look at; past the last one a new pass begins.
    void MoveTo(u32 index) noexcept {
        cursor = index;
        if (cursor >= entries.size()) {
            cursor = 0;
            beside_first = std::exchange(beside_waiting, false);
        }
    }
    [[nodiscard]] u32 Size() const noexcept {
        return static_cast<u32>(entries.size());
    }

private:
    struct Entry {
        u64 hash{};
        u32 since{};
        State state{};
        u8 repeats{};
    };

    /// A mark is the frame of the last draw plus one, 0 = none.
    [[nodiscard]] static bool Lately(u32 mark, u32 frame) noexcept {
        return mark != 0 && frame + 1 - mark < DrawnFrames;
    }

    std::vector<Entry> entries;
    std::vector<u32> groups;
    size_t space{};
    GPUVAddr address{};
    u32 last_bound{};
    u32 cursor{};
    bool beside_first{};   ///< Only those beside drawn ones are to be made in this pass
    bool beside_waiting{}; ///< This pass saw one of these
};

/// An image made ahead that no draw has used. ImageBase::ahead_index is its place in the list,
/// plus one.
struct Prepared {
    ImageId image_id{};
    u32 index{}; ///< Its table entry
    u64 hash{};
    u64 bytes{};        ///< Device allocation bytes (ImageAllocationBytes)
    u64 memory_bytes{}; ///< ImageMemoryBytes subtracted from total_used_memory
    bool drop{};        ///< To be deleted
    bool written{};     ///< With `drop`: because its memory was written
};

/// Since the last log line.
struct Counts {
    u32 made{};
    u64 made_ns{};
    u64 longest_ns{}; ///< The most in one frame, looking included
    u32 used{};
    u32 let_go{};
    u32 made_by_draws{};
};

} // namespace VideoCommon::TextureAhead
