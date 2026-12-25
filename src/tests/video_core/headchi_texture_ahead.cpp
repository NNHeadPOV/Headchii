// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/host_memory_limit.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/texture_ahead.h"
#include "video_core/texture_cache/util.h"
#include "video_core/textures/texture.h"

namespace {

using namespace VideoCommon;
using namespace VideoCommon::TextureAhead;
using Tegra::Texture::ComponentType;
using Tegra::Texture::MsaaMode;
using Tegra::Texture::TextureFormat;
using Tegra::Texture::TextureType;
using Tegra::Texture::TICHeaderVersion;

TICEntry Header(TextureFormat format = TextureFormat::ASTC_2D_6X6) {
    TICEntry header{};
    header.raw = {};
    header.format.Assign(format);
    header.r_type.Assign(ComponentType::UNORM);
    header.g_type.Assign(ComponentType::UNORM);
    header.b_type.Assign(ComponentType::UNORM);
    header.a_type.Assign(ComponentType::UNORM);
    header.address_low = 0x10000;
    header.header_version.Assign(TICHeaderVersion::BlockLinear);
    header.texture_type.Assign(TextureType::Texture2D);
    header.block_height.Assign(3);
    header.width_minus_one.Assign(255);
    header.height_minus_1.Assign(127);
    header.max_mip_level.Assign(8);
    return header;
}

void SetTypes(TICEntry& header, ComponentType type) {
    header.r_type.Assign(type);
    header.g_type.Assign(type);
    header.b_type.Assign(type);
    header.a_type.Assign(type);
}

constexpr GPUVAddr Table = 0x1000;
constexpr u64 MiB = u64{1} << 20;

/// A texture cache's frames around the real LookNear, WhyLetGo and MakeRoom. Entry 0 is drawn in
/// every frame, so entries 1 to 31 are close to a drawn one and 32 to 63 near one. All textures
/// have the same size, and time never runs out.
struct World {
    static constexpr u32 Entries = 64;
    static constexpr u32 Guest = 87552;
    static constexpr u64 Bytes = 4 * MiB;

    explicit World(u64 limit_) : limit{limit_} {
        known.fill(true);
    }

    void Frame() {
        ++frame_tick;
        const u32 frame = static_cast<u32>(frame_tick);
        REQUIRE(slots.Follow(1, Table, Entries - 1, frame));
        neighbours.Match(slots.Generation(), slots.Size(), frame);
        for (Prepared& prepared : images) {
            if (prepared.drop) {
                continue;
            }
            if (const auto gone = WhyLetGo(prepared, slots, neighbours, frame_tick)) {
                prepared.drop = true;
                prepared.gone = *gone;
            }
        }
        for (u32 slot = 0; slot < Entries; ++slot) {
            const u64 hash = known[slot] ? slot + 1 : 0;
            const bool ready = slots.Ready(slot, hash, frame);
            if (hash == 0) {
                continue;
            }
            (void)LookNear(
                slots, neighbours, counts, want,
                Room{.held = held,
                     .limit = limit,
                     .making = !few || images.size() < keep,
                     .few = few},
                slot, hash, ready, frame,
                [&] { return slot == 0; },
                [](Slots::Sizes& sizes) {
                    sizes = {.guest = Guest, .device = static_cast<u32>(Bytes)};
                    return Refusal::None;
                },
                [&] {
                    if (slot == 0) { // as PrepareTextureAhead when a view of it is there
                        slots.Set(slot, hash, SlotState::Drawn);
                        return Refusal::None;
                    }
                    images.push_back(Prepared{.slot = slot,
                                              .generation = slots.Generation(),
                                              .hash = hash,
                                              .bytes = Bytes,
                                              .frame = frame_tick,
                                              .guest = Guest});
                    held += Bytes;
                    slots.Set(slot, hash, SlotState::Made);
                    ++makes[slot];
                    return Refusal::None;
                });
        }
        neighbours.EndPass(frame);
        neighbours.NoteDrawn(0, Guest, frame, frame);
        if (draw != 0) {
            const auto it = std::ranges::find(images, draw, &Prepared::slot);
            REQUIRE(it != images.end());
            marked_when_drawn = it->drop;
            slots.Set(it->slot, it->hash, SlotState::Drawn);
            held -= it->bytes;
            images.erase(it);
            draw = 0;
        }
        neighbours.Flush(frame, 0);
        const bool marked = MakeRoom(images, slots, neighbours, want, held, limit, frame);
        REQUIRE(marked == std::ranges::any_of(images, [](const Prepared& prepared) {
            return prepared.drop && prepared.gone == Gone::Room;
        }));
        if (few) {
            const size_t before = images.size();
            REQUIRE(MarkPassed(images, slots, neighbours, keep, frame) == (before > keep));
        }
        std::erase_if(images, [&](const Prepared& prepared) {
            if (prepared.drop) {
                ++counts.gone[static_cast<size_t>(prepared.gone)];
                slots.Drop(prepared.slot, prepared.hash, frame, prepared.gone);
                held -= prepared.bytes;
            }
            return prepared.drop;
        });
    }
    void Run(u32 frames) {
        for (u32 i = 0; i < frames; ++i) {
            Frame();
        }
    }

    [[nodiscard]] u32 LetGo(Gone why) const {
        return counts.gone[static_cast<size_t>(why)];
    }
    /// Prepared now, of entries `first` to `last`.
    [[nodiscard]] size_t Held(u32 first = 1, u32 last = Entries - 1) const {
        return static_cast<size_t>(std::ranges::count_if(images, [&](const Prepared& prepared) {
            return prepared.slot >= first && prepared.slot <= last;
        }));
    }
    [[nodiscard]] u32 MostMakes(u32 first = 1, u32 last = Entries - 1) const {
        return *std::max_element(makes.begin() + first, makes.begin() + last + 1);
    }
    [[nodiscard]] u32 FewestMakes(u32 first = 1, u32 last = Entries - 1) const {
        return *std::min_element(makes.begin() + first, makes.begin() + last + 1);
    }

    Slots slots;
    Neighbours neighbours;
    Counts counts;
    Tier want = Tier::Count;
    std::vector<Prepared> images;
    std::array<bool, Entries> known{};
    std::array<u32, Entries> makes{};
    u64 held{};
    u64 limit{};
    u64 frame_tick{};
    bool few{}; ///< as Turns::Few
    size_t keep{};
    u32 draw{}; ///< an entry a draw uses in the next frame
    bool marked_when_drawn{};
};

} // Anonymous namespace

TEST_CASE("TextureAhead: switch values", "[video_core]") {
    REQUIRE(ParseMode(nullptr) == 0);
    REQUIRE(ParseMode("") == 0);
    REQUIRE(ParseMode("0") == 0);
    REQUIRE(ParseMode("text") == 0);
    REQUIRE(ParseMode("1000") == 1000);
    REQUIRE(ParseMode("99999999") == MaxMicroseconds);
    REQUIRE(ParseMode("-1") == -1);
    REQUIRE(ParseMode("-500") == -1);
}

TEST_CASE("TextureAhead: only plain block-compressed textures", "[video_core]") {
    REQUIRE(CheckHeader(Header()) == Refusal::None);

    TICEntry header = Header(TextureFormat::A8B8G8R8);
    REQUIRE(CheckHeader(header) == Refusal::Format);
    header = Header(TextureFormat::Z32);
    REQUIRE(CheckHeader(header) == Refusal::Format);

    // Combinations the format table does not know must not reach it.
    header = Header();
    header.g_type.Assign(ComponentType::FLOAT);
    REQUIRE(CheckHeader(header) == Refusal::Format);
    header = Header(TextureFormat::DXN1);
    REQUIRE(CheckHeader(header) == Refusal::None);
    header.srgb_conversion.Assign(1);
    REQUIRE(CheckHeader(header) == Refusal::Format);
    header = Header(TextureFormat::BC6H_U16);
    REQUIRE(CheckHeader(header) == Refusal::Format);
    SetTypes(header, ComponentType::FLOAT);
    REQUIRE(CheckHeader(header) == Refusal::None);

    header = Header();
    header.texture_type.Assign(TextureType::TextureCubemap);
    REQUIRE(CheckHeader(header) == Refusal::Shape);
    header = Header();
    header.header_version.Assign(TICHeaderVersion::Pitch);
    REQUIRE(CheckHeader(header) == Refusal::Shape);
    header = Header();
    header.depth_minus_1.Assign(1);
    REQUIRE(CheckHeader(header) == Refusal::Shape);
    header = Header();
    header.layer_base_0_2.Assign(1);
    REQUIRE(CheckHeader(header) == Refusal::Shape);
    header = Header();
    header.block_depth.Assign(1);
    REQUIRE(CheckHeader(header) == Refusal::Shape);
    header = Header();
    header.msaa_mode.Assign(MsaaMode::Msaa2x2);
    REQUIRE(CheckHeader(header) == Refusal::Shape);
    // 256 wide has nine levels (0 to 8).
    header = Header();
    header.max_mip_level.Assign(9);
    REQUIRE(CheckHeader(header) == Refusal::Shape);
}

TEST_CASE("TextureAhead near: plain 2D arrays too", "[video_core]") {
    TICEntry array = Header();
    REQUIRE_FALSE(IsArray(array));
    REQUIRE(CheckHeader(array, true) == Refusal::None);
    array.texture_type.Assign(TextureType::Texture2DArray);
    array.depth_minus_1.Assign(3);
    REQUIRE(IsArray(array));
    REQUIRE(CheckHeader(array) == Refusal::Shape);
    REQUIRE(CheckHeader(array, true) == Refusal::None);
    REQUIRE(ImageInfo{array}.resources.layers == 4);
    REQUIRE(ImageInfo{array}.size.depth == 1);

    // Only as many layers as every device takes.
    array.depth_minus_1.Assign(MaxArrayLayers - 1);
    REQUIRE(CheckHeader(array, true) == Refusal::None);
    array.depth_minus_1.Assign(MaxArrayLayers);
    REQUIRE(CheckHeader(array, true) == Refusal::Shape);
    array.depth_minus_1.Assign(3);

    // Not a part of one, a volume's blocks, cubes, or a plain header with a depth.
    TICEntry header = array;
    header.layer_base_0_2.Assign(1);
    REQUIRE(CheckHeader(header, true) == Refusal::Shape);
    header = array;
    header.block_depth.Assign(1);
    REQUIRE(CheckHeader(header, true) == Refusal::Shape);
    header = array;
    header.msaa_mode.Assign(MsaaMode::Msaa2x2);
    REQUIRE(CheckHeader(header, true) == Refusal::Shape);
    for (const TextureType type : {TextureType::Texture2D, TextureType::TextureCubemap,
                                   TextureType::TextureCubeArray, TextureType::Texture3D}) {
        header = array;
        header.texture_type.Assign(type);
        REQUIRE(CheckHeader(header, true) == Refusal::Shape);
    }
}

TEST_CASE("TextureAhead near: the size of an array does not wrap around", "[video_core]") {
    TICEntry header = Header(TextureFormat::BC7U);
    const ImageInfo plain{header};
    REQUIRE(BytesOf(plain).guest == CalculateGuestSizeInBytes(plain));
    REQUIRE(BytesOf(plain).unswizzled == CalculateUnswizzledSizeBytes(plain));

    header.texture_type.Assign(TextureType::Texture2DArray);
    header.depth_minus_1.Assign(6);
    const ImageInfo seven{header};
    REQUIRE(BytesOf(seven).guest == CalculateGuestSizeInBytes(seven));
    REQUIRE(BytesOf(seven).unswizzled == CalculateUnswizzledSizeBytes(seven));

    // 1025 layers of 4 MiB: 4 MiB in 32 bits.
    header.width_minus_one.Assign(2047);
    header.height_minus_1.Assign(2047);
    header.block_height.Assign(4);
    header.max_mip_level.Assign(0);
    header.depth_minus_1.Assign(1024);
    const ImageInfo many{header};
    REQUIRE(CalculateGuestSizeInBytes(many) == 4 * MiB);
    REQUIRE(BytesOf(many).guest == 1025 * 4 * MiB);
    REQUIRE(BytesOf(many).unswizzled == 1025 * 4 * MiB);
    REQUIRE(DeviceBytes(BytesOf(many).guest, BytesOf(many).unswizzled, PixelFormat::BC7_UNORM,
                        false) == 1025 * 4 * MiB);
}

TEST_CASE("TextureAhead: what changed under a prepared image", "[video_core]") {
    REQUIRE(WhatChanged(false, true) == Change::Written);
    REQUIRE(WhatChanged(true, true) == Change::Unmapped); // an unmap sets both flags
    REQUIRE(WhatChanged(true, false) == Change::Unmapped);
    REQUIRE(WhatChanged(false, false) == Change::Replaced);
}

TEST_CASE("TextureAhead: only its own texture takes an image", "[video_core]") {
    const ImageInfo info{Header()};
    REQUIRE(SameTexture(info, ImageInfo{Header()}));

    TICEntry other = Header(TextureFormat::ASTC_2D_8X8);
    REQUIRE_FALSE(SameTexture(info, ImageInfo{other}));
    other = Header();
    other.srgb_conversion.Assign(1);
    REQUIRE_FALSE(SameTexture(info, ImageInfo{other}));
    other = Header();
    other.width_minus_one.Assign(511);
    REQUIRE_FALSE(SameTexture(info, ImageInfo{other}));
    other = Header();
    other.max_mip_level.Assign(3);
    REQUIRE_FALSE(SameTexture(info, ImageInfo{other}));
    other = Header();
    other.block_height.Assign(2);
    REQUIRE_FALSE(SameTexture(info, ImageInfo{other}));
    // An array is taken only as the whole array it was made as.
    TICEntry array = Header();
    array.texture_type.Assign(TextureType::Texture2DArray);
    array.depth_minus_1.Assign(3);
    other = array;
    REQUIRE(SameTexture(ImageInfo{array}, ImageInfo{other}));
    REQUIRE_FALSE(SameTexture(info, ImageInfo{array}));
    other.depth_minus_1.Assign(2);
    REQUIRE_FALSE(SameTexture(ImageInfo{array}, ImageInfo{other}));
    // The channel order of a view is not part of the image.
    other = Header();
    other.x_source.Assign(Tegra::Texture::SwizzleSource::A);
    REQUIRE(SameTexture(info, ImageInfo{other}));
}

TEST_CASE("TextureAhead: an entry settles before it is tried", "[video_core]") {
    Slots table;
    REQUIRE(table.Follow(1, Table, 9, 100));
    REQUIRE(table.Size() == 10);
    REQUIRE_FALSE(table.Ready(4, 77, 100));
    REQUIRE_FALSE(table.Ready(4, 77, 100 + SettleFrames - 1));
    REQUIRE(table.At(4, 77, 100 + SettleFrames - 1) == SlotState::New);
    REQUIRE(table.Ready(4, 77, 100 + SettleFrames));
    REQUIRE(table.At(4, 77, 100 + SettleFrames) == SlotState::Waiting);

    // Changed: it settles again.
    REQUIRE_FALSE(table.Ready(4, 78, 140));
    REQUIRE_FALSE(table.Ready(4, 78, 141));
    REQUIRE(table.Ready(4, 78, 140 + SettleFrames));

    // Tried once only, until it changes.
    table.Set(4, 78, SlotState::Made);
    REQUIRE_FALSE(table.Ready(4, 78, 1000));
    REQUIRE(table.At(4, 78, 1000) == SlotState::Made);
    REQUIRE(table.At(4, 79, 1000) == SlotState::New);
    // News about an older content of the entry is ignored.
    table.Set(4, 77, SlotState::Dropped);
    REQUIRE(table.At(4, 78, 1000) == SlotState::Made);

    // An empty entry is never tried.
    REQUIRE_FALSE(table.Ready(5, 0, 100));
    REQUIRE_FALSE(table.Ready(5, 0, 1000));
    REQUIRE(table.At(500, 1, 1000) == SlotState::New);
}

TEST_CASE("TextureAhead: rewritten memory is tried again, not for ever", "[video_core]") {
    Slots table;
    REQUIRE(table.Follow(1, Table, 9, 0));
    REQUIRE_FALSE(table.Ready(0, 5, 0));
    u32 frame = SettleFrames;
    for (u32 i = 0; i <= MaxRetries; ++i) {
        REQUIRE(table.Ready(0, 5, frame));
        table.Set(0, 5, SlotState::Made);
        table.Set(0, 5, SlotState::Dropped);
        table.Retry(0, 5, frame);
        REQUIRE_FALSE(table.Ready(0, 5, frame));
        frame += SettleFrames;
    }
    REQUIRE_FALSE(table.Ready(0, 5, frame + 1000));
    REQUIRE(table.At(0, 5, frame) == SlotState::Dropped);
}

TEST_CASE("TextureAhead: which table is followed", "[video_core]") {
    Slots table;
    REQUIRE_FALSE(table.Follow(1, Table, MaxSlots, 0));
    REQUIRE_FALSE(table.Follows(1, Table));
    REQUIRE(table.Follow(1, Table, 99, 0));
    const u32 first = table.Generation();
    REQUIRE(first != 0);
    REQUIRE_FALSE(table.Ready(50, 5, 0));
    table.MoveTo(60);

    // A small table bound in between changes nothing.
    REQUIRE_FALSE(table.Follow(1, Table + 0x10000, 9, 1));
    REQUIRE(table.Follow(1, Table, 99, 2));
    REQUIRE(table.Generation() == first);
    REQUIRE(table.Cursor() == 60);
    REQUIRE(table.Ready(50, 5, SettleFrames));

    // Grown and shrunk in place: what is known stays, and the place stays inside.
    REQUIRE(table.Follow(1, Table, 199, 3));
    REQUIRE(table.Generation() == first);
    REQUIRE(table.Ready(50, 5, SettleFrames));
    REQUIRE(table.Follow(1, Table, 54, 4));
    REQUIRE(table.Cursor() == 0);

    // A larger one at once, and any other when this one is gone.
    REQUIRE(table.Follow(2, Table, 299, 5));
    REQUIRE(table.Generation() != first);
    REQUIRE(table.At(50, 5, 1000) == SlotState::New);
    REQUIRE_FALSE(table.Follow(1, Table, 9, 64));
    REQUIRE(table.Follow(1, Table, 9, 65));
    REQUIRE(table.Size() == 10);
    table.MoveTo(10);
    REQUIRE(table.Cursor() == 0);
}

TEST_CASE("TextureAhead: device memory limit", "[video_core]") {
    constexpr u64 GiB = u64{1} << 30;
    // A large card: the fixed limit.
    REQUIRE(HeldLimit(40 * GiB, 8 * GiB, 48 * GiB, 0) == MaxHeldBytes);
    REQUIRE(HeldLimit(16 * GiB, 4 * GiB, 16 * GiB, 0) == 2 * GiB);
    // Others may use three quarters; what is held already is not counted against itself.
    REQUIRE(HeldLimit(16 * GiB, 11 * GiB, 16 * GiB, 0) == 1 * GiB);
    REQUIRE(HeldLimit(16 * GiB, 12 * GiB, 16 * GiB, 1 * GiB) == 1 * GiB);
    REQUIRE(HeldLimit(16 * GiB, 15 * GiB, 16 * GiB, 1 * GiB) == 0);
    REQUIRE(HeldLimit(0, 0, 8 * GiB, 0) == 1 * GiB);
    REQUIRE(HeldLimit(0, 0, 0, 0) == 0);
}

TEST_CASE("TextureAhead: header hash", "[video_core]") {
    TICEntry empty{};
    empty.raw = {};
    REQUIRE(HashHeader(empty) == 0);
    TICEntry a = Header();
    TICEntry b = Header();
    REQUIRE(HashHeader(a) != 0);
    REQUIRE(HashHeader(a) == HashHeader(b));
    b.address_low = 0x20000;
    REQUIRE(HashHeader(a) != HashHeader(b));
}

TEST_CASE("TextureAhead near: switch values", "[video_core]") {
    REQUIRE(ParseNear(nullptr) == 0);
    REQUIRE(ParseNear("0") == 0);
    REQUIRE(ParseNear("-1") == 0);
    REQUIRE(ParseNear("text") == 0);
    REQUIRE(ParseNear("2560") == u64{2560} << 20);
    REQUIRE(ParseNear("99999999") == static_cast<u64>(MaxNearMiB) << 20);
}

TEST_CASE("TextureAhead near: only beside what is drawn, and of a size drawn", "[video_core]") {
    constexpr u32 Guest = 87552;
    Neighbours near_drawn;
    near_drawn.Match(1, 1000, 5);
    REQUIRE(near_drawn.Of(400, Guest, 1, 5) == Tier::Far);

    // Entry 400 stands in group 25.
    near_drawn.NoteDrawn(400, Guest, 5, 5);
    REQUIRE(near_drawn.Of(400, Guest, 1, 5) == Tier::Far); // not before the flush
    near_drawn.Flush(5, 0);
    REQUIRE(near_drawn.Of(415, Guest, 1, 5) == Tier::Close);
    REQUIRE(near_drawn.Of(431, Guest, 1, 5) == Tier::Close);
    REQUIRE(near_drawn.Of(432, Guest, 1, 5) == Tier::Near);
    REQUIRE(near_drawn.Of(384, Guest, 1, 5) == Tier::Close);
    REQUIRE(near_drawn.Of(383, Guest, 1, 5) == Tier::Near);
    REQUIRE(near_drawn.Of(352, Guest, 1, 5) == Tier::Near);
    REQUIRE(near_drawn.Of(351, Guest, 1, 5) == Tier::Far);
    REQUIRE(near_drawn.Of(463, Guest, 1, 5) == Tier::Near);
    REQUIRE(near_drawn.Of(464, Guest, 1, 5) == Tier::Far);
    REQUIRE(near_drawn.Of(400, Guest + 1, 1, 5) == Tier::Other);
    REQUIRE(near_drawn.Of(400, Guest + 1, 1, 5, true) == Tier::Close); // an array
    REQUIRE(near_drawn.Of(400, Guest + 1, LargeDeviceBytes + 1, 5, true) == Tier::Large);
    REQUIRE(near_drawn.Of(464, Guest + 1, 1, 5, true) == Tier::Far);
    REQUIRE(near_drawn.Of(400, Guest, LargeDeviceBytes, 5) == Tier::Close);
    REQUIRE(near_drawn.Of(400, Guest, LargeDeviceBytes + 1, 5) == Tier::Large);

    // It is forgotten after a while, unless it is drawn again.
    REQUIRE(near_drawn.IsNear(400, 5 + DrawnFrames - 1));
    REQUIRE_FALSE(near_drawn.IsNear(400, 5 + DrawnFrames));
    near_drawn.NoteDrawn(400, Guest, 1000, 1000);
    // An older use, looked up later, does not take the newer one's place.
    near_drawn.NoteDrawn(401, Guest, 200, 1001);
    near_drawn.Flush(1001, 0);
    REQUIRE(near_drawn.Of(400, Guest, 1, 1000 + DrawnFrames - 1) == Tier::Close);
    REQUIRE(near_drawn.Of(400, Guest, 1, 1000 + DrawnFrames) == Tier::Far);

    // Both ends of the table, and an entry past its end.
    near_drawn.NoteDrawn(0, Guest, 3000, 3000);
    near_drawn.NoteDrawn(999, Guest, 3000, 3000);
    near_drawn.NoteDrawn(5000, Guest, 3000, 3000);
    near_drawn.Flush(3000, 0);
    REQUIRE(near_drawn.Of(0, Guest, 1, 3000) == Tier::Close);
    REQUIRE(near_drawn.Of(999, Guest, 1, 3000) == Tier::Close);
    REQUIRE(near_drawn.Of(5000, Guest, 1, 3000) == Tier::Far);

    // Another table: nothing is known of it.
    near_drawn.Match(2, 1000, 3001);
    REQUIRE(near_drawn.Of(0, Guest, 1, 3001) == Tier::Far);
}

TEST_CASE("TextureAhead near: counting does not judge a turn by itself", "[video_core]") {
    Neighbours near_drawn;
    near_drawn.Match(1, 100, 0);
    near_drawn.NoteDrawn(10, 64, 100, 100);
    near_drawn.NoteDrawn(90, 64, 110, 110);
    near_drawn.Flush(100 + CountDelayFrames - 1, CountDelayFrames);
    REQUIRE_FALSE(near_drawn.IsNear(10, 159));
    near_drawn.Flush(100 + CountDelayFrames, CountDelayFrames);
    REQUIRE(near_drawn.IsNear(10, 160));
    REQUIRE_FALSE(near_drawn.IsNear(90, 160));
    near_drawn.Flush(110 + CountDelayFrames, CountDelayFrames);
    REQUIRE(near_drawn.IsNear(90, 170));
}

TEST_CASE("TextureAhead near: a worse tier waits for the better ones", "[video_core]") {
    Neighbours near_drawn;
    near_drawn.Match(1, 1000, 0);
    REQUIRE(near_drawn.Step() == Tier::Close);
    near_drawn.Leave(Tier::Large, 9);
    near_drawn.Leave(Tier::Close, 5);
    near_drawn.Leave(Tier::Close, 6);
    near_drawn.EndPass(33);
    REQUIRE(near_drawn.Step() == Tier::Close);
    REQUIRE(near_drawn.LastLeft().count[0] == 2);
    REQUIRE(near_drawn.LastLeft().bytes[0] == 11);
    REQUIRE(near_drawn.LastLeft().count[1] == 0);
    REQUIRE(near_drawn.LastLeft().count[2] == 1);
    REQUIRE(near_drawn.LastPassFrames() == 33);
    near_drawn.Leave(Tier::Near, 1);
    near_drawn.Leave(Tier::Large, 1);
    near_drawn.EndPass(66);
    REQUIRE(near_drawn.Step() == Tier::Near);
    near_drawn.EndPass(99); // nothing left: whatever comes is made at once
    REQUIRE(near_drawn.Step() == Tier::Large);
    near_drawn.Leave(Tier::Close, 1);
    near_drawn.EndPass(132);
    REQUIRE(near_drawn.Step() == Tier::Close);
}

TEST_CASE("TextureAhead near: no tier waits when there is room for all", "[video_core]") {
    Neighbours near_drawn;
    near_drawn.Match(1, 1000, 0);
    REQUIRE_FALSE(near_drawn.AllFit());
    near_drawn.Leave(Tier::Close, 5);
    near_drawn.Leave(Tier::Large, 9);
    near_drawn.EndPass(33, 13);
    REQUIRE_FALSE(near_drawn.AllFit());
    REQUIRE(near_drawn.Step() == Tier::Close);
    near_drawn.Leave(Tier::Close, 5);
    near_drawn.Leave(Tier::Large, 9);
    near_drawn.EndPass(66, 14);
    REQUIRE(near_drawn.AllFit());
    REQUIRE(near_drawn.Step() == Tier::Large);
    REQUIRE(near_drawn.LastLeft().bytes[0] == 5);
    // Nothing left, but no room either.
    near_drawn.EndPass(99, 0);
    REQUIRE_FALSE(near_drawn.AllFit());
    REQUIRE(near_drawn.Step() == Tier::Large);
    near_drawn.EndPass(132, 1);
    REQUIRE(near_drawn.AllFit());
}

TEST_CASE("TextureAhead small card: textures in use come first", "[video_core]") {
    REQUIRE(RoomBeside(0, 0, 100) == 100);
    REQUIRE(RoomBeside(60, 0, 100) == 40);
    REQUIRE(RoomBeside(60, 30, 100) == 10);
    REQUIRE(RoomBeside(60, 41, 100) == 0);
    REQUIRE(RoomBeside(101, 0, 100) == 0);
    REQUIRE(RoomBeside(101, ~u64{0}, 100) == 0);

    // Entries 1 to 31 are close to a drawn one, 32 to 63 near, the rest far.
    constexpr u32 Guest = 87552;
    constexpr u32 Frame = 100;
    Slots slots;
    REQUIRE(slots.Follow(1, Table, 95, Frame));
    Neighbours neighbours;
    neighbours.Match(slots.Generation(), slots.Size(), Frame);
    neighbours.NoteDrawn(0, Guest, Frame, Frame);
    neighbours.Flush(Frame, 0);
    std::vector<Prepared> images;
    u64 held = 0;
    for (u32 slot = 1; slot < 96; ++slot) {
        images.push_back(Prepared{.slot = slot,
                                  .generation = slots.Generation(),
                                  .bytes = 4 * MiB,
                                  .guest = Guest});
        held += 4 * MiB;
    }
    const auto least = [&images](u32 first, u32 last) {
        return std::ranges::count_if(images, [&](const Prepared& prepared) {
            return prepared.slot >= first && prepared.slot <= last;
        });
    };

    // Draws make 4 MiB textures one after another, as when the world appears, within one frame:
    // the sum stays within the limit before each, and the worst ones go first.
    constexpr u64 Critical = 1024 * MiB;
    u64 live = 600 * MiB;
    u32 looked = 0;
    while (live + 4 * MiB <= Critical) {
        const u64 room = RoomBeside(live, 4 * MiB, Critical);
        if (held > room) {
            ++looked;
            REQUIRE(GiveWay(images, slots, neighbours, room, Frame));
            std::erase_if(images, [&held](const Prepared& prepared) {
                held -= prepared.drop ? prepared.bytes : 0;
                return prepared.drop;
            });
        }
        live += 4 * MiB;
        REQUIRE(live + held <= Critical);
        REQUIRE((least(64, 95) == 0 || least(32, 63) == 32));
        REQUIRE((least(32, 63) == 0 || least(1, 31) == 31));
    }
    REQUIRE(live == Critical);
    REQUIRE(images.empty());
    REQUIRE(looked < 25); // 95 textures gave way

    // Ones marked before are leaving anyway.
    images.assign(2, Prepared{.slot = 1,
                              .generation = slots.Generation(),
                              .bytes = 4 * MiB,
                              .guest = Guest});
    images[0].drop = true;
    images[0].gone = Gone::Changed;
    REQUIRE_FALSE(GiveWay(images, slots, neighbours, 6 * MiB, Frame));
    REQUIRE(images[0].gone == Gone::Changed);
    REQUIRE(GiveWay(images, slots, neighbours, 0, Frame));
    REQUIRE(images[1].drop);
}

TEST_CASE("TextureAhead near: each entry is looked up in time", "[video_core]") {
    Neighbours near_drawn;
    near_drawn.Match(1, 1000, 0);
    u32 due_300 = 0;
    u32 due_0 = 0;
    u32 frame = 0;
    for (u32 pass = 0; pass < LookupPasses; ++pass) {
        due_300 += near_drawn.LookupDue(300) ? 1 : 0;
        due_0 += near_drawn.LookupDue(0) ? 1 : 0;
        near_drawn.EndPass(frame += 33);
    }
    REQUIRE(due_300 == 1);
    REQUIRE(due_0 == 1);
    REQUIRE(near_drawn.KnowsFar(frame));
    REQUIRE_FALSE(near_drawn.KnowsFar(frame + DrawnFrames / 2));

    // A long pass: every one looks, and after a very long one no entry is called far.
    near_drawn.EndPass(frame += LongPassFrames + 1);
    REQUIRE(near_drawn.KnowsFar(frame));
    for (u32 pass = 0; pass < LookupPasses; ++pass) {
        REQUIRE(near_drawn.LookupDue(300));
        near_drawn.EndPass(frame += LongPassFrames + 1);
    }
    near_drawn.EndPass(frame += DrawnFrames);
    REQUIRE_FALSE(near_drawn.KnowsFar(frame));
}

TEST_CASE("TextureAhead near: how long a dropped entry stays away", "[video_core]") {
    Slots table;
    REQUIRE(table.Follow(1, Table, 9, 0));
    REQUIRE_FALSE(table.Ready(3, 7, 0));
    REQUIRE(table.SizesOf(3).guest == 0);
    table.SetSizes(3, {.guest = 10, .device = 80});
    const u32 unused = static_cast<u32>(UnusedFrames);

    // Because nothing near was drawn: not at all, something near is asked for anyway.
    table.Drop(3, 7, 100, Gone::Far);
    REQUIRE(table.State(3) == SlotState::Dropped);
    REQUIRE_FALSE(table.Ready(3, 7, 1000));
    REQUIRE_FALSE(table.Rests(3, 100, true));
    REQUIRE_FALSE(table.WasDroppedForRoom(3));
    // For its age or a change: long, or until nothing near is drawn.
    for (const Gone why : {Gone::Old, Gone::Changed}) {
        table.Drop(3, 7, 100, why);
        REQUIRE(table.Rests(3, 100 + unused - 1, true));
        REQUIRE_FALSE(table.Rests(3, 100 + unused, true));
        REQUIRE_FALSE(table.Rests(3, 101, false));
    }
    // For room: twice as long each time, whatever is drawn.
    for (const u32 pause : {600U, 1200U, 2400U, 4800U, 9600U, unused, unused}) {
        table.Drop(3, 7, 100, Gone::Room);
        REQUIRE(table.Rests(3, 100 + pause - 1, true));
        REQUIRE(table.Rests(3, 100 + pause - 1, false));
        REQUIRE_FALSE(table.Rests(3, 100 + pause, true));
    }
    for (u32 i = 0; i < 300; ++i) {
        table.Drop(3, 7, 100, Gone::Room);
    }
    REQUIRE(table.Rests(3, 100 + unused - 1, true));
    REQUIRE_FALSE(table.Rests(3, 100 + unused, true));
    REQUIRE(table.WasDroppedForRoom(3));

    table.Again(3);
    REQUIRE(table.State(3) == SlotState::Waiting);
    REQUIRE(table.Ready(3, 7, 1000));
    REQUIRE(table.SizesOf(3).device == 80);
    // Only a dropped one; news about an older content is ignored; another texture starts anew.
    table.Set(3, 7, SlotState::Refused);
    table.Again(3);
    table.Drop(3, 6, 1000, Gone::Room);
    REQUIRE(table.State(3) == SlotState::Refused);
    REQUIRE_FALSE(table.Ready(3, 8, 1001));
    REQUIRE(table.SizesOf(3).guest == 0);
    REQUIRE_FALSE(table.WasDroppedForRoom(3));
}

TEST_CASE("TextureAhead near: after a short squeeze all are prepared again", "[video_core]") {
    World world{512 * MiB};
    world.Run(200);
    REQUIRE(world.Held() == 63);
    world.limit = 0;
    world.Run(40);
    REQUIRE(world.Held() == 0);
    REQUIRE(world.LetGo(Gone::Room) == 63);
    world.limit = 512 * MiB;
    world.Run(500);
    REQUIRE(world.Held() == 0); // the pause
    world.Run(200);
    REQUIRE(world.Held() == 63);
    REQUIRE(world.counts.back == 63);
    REQUIRE(world.FewestMakes() == 2);
    REQUIRE(world.MostMakes() == 2);
}

TEST_CASE("TextureAhead near: nothing is made over and over while memory is short",
          "[video_core]") {
    // Room for 40, then for 20: the ones that lost their place never find room.
    World world{160 * MiB};
    world.Run(15000);
    REQUIRE(world.Held() == 40);
    REQUIRE(world.Held(1, 31) == 31);
    REQUIRE(world.LetGo(Gone::Room) == 0);
    world.limit = 80 * MiB;
    world.Run(2000);
    REQUIRE(world.Held() == 20);
    REQUIRE(world.Held(1, 31) == 20); // the closest stayed
    REQUIRE(world.LetGo(Gone::Room) == 20);
    REQUIRE(world.MostMakes() == 1);

    // Room that comes and goes, as when holding them is what makes memory short: 50 times here.
    World flapping{512 * MiB};
    for (u32 i = 0; i < 100; ++i) {
        flapping.limit = i % 2 == 0 ? 512 * MiB : 0;
        flapping.Run(1000);
    }
    REQUIRE(flapping.FewestMakes() > 1);
    REQUIRE(flapping.MostMakes() <= 11);
}

TEST_CASE("TextureAhead near: better ones take the place of worse ones once", "[video_core]") {
    World world{160 * MiB};
    for (u32 slot = 1; slot < 32; ++slot) {
        world.known[slot] = false;
    }
    world.Run(200);
    REQUIRE(world.Held(32, 63) == 32);
    world.known.fill(true);
    world.Run(200);
    REQUIRE(world.Held(1, 31) == 31);
    REQUIRE(world.Held() <= 40);
    world.Run(5000);
    REQUIRE(world.Held(1, 31) == 31);
    REQUIRE(world.Held() <= 40);
    REQUIRE(world.MostMakes(1, 31) == 1);
    REQUIRE(world.MostMakes(32, 63) <= 2);
    REQUIRE(world.LetGo(Gone::Room) <= 32);
    // More room: the worse ones come back too.
    world.limit = 512 * MiB;
    world.Run(1300);
    REQUIRE(world.Held() == 63);
}

TEST_CASE("TextureAhead near: unused for long, away as long, then prepared again",
          "[video_core]") {
    World world{512 * MiB};
    world.Run(17000);
    REQUIRE(world.Held() == 63);
    world.Run(2000);
    REQUIRE(world.Held() == 0);
    REQUIRE(world.LetGo(Gone::Old) == 63);
    world.Run(16000);
    REQUIRE(world.Held() == 0);
    world.Run(2000);
    REQUIRE(world.Held() == 63);
    REQUIRE(world.MostMakes() == 2);
    REQUIRE(world.LetGo(Gone::Room) == 0);
}

TEST_CASE("TextureAhead near: one marked and then drawn was not let go", "[video_core]") {
    World world{512 * MiB};
    world.Run(100);
    REQUIRE(world.Held() == 63);
    world.Run(static_cast<u32>(world.images.front().frame + UnusedFrames - world.frame_tick - 1));
    REQUIRE(world.Held() == 63);
    world.draw = world.images.front().slot;
    const u32 drawn = world.draw;
    world.Frame();
    REQUIRE(world.marked_when_drawn);
    REQUIRE(world.slots.State(drawn) == SlotState::Drawn);
    REQUIRE(world.Held() == 0);
    REQUIRE(world.LetGo(Gone::Old) == 62);
}

namespace {

/// A frame's work: `ready` first uses, `made` by draws, of these `dropped` let go before.
Work FrameWork(u32 ready, u32 made = 0, u32 dropped = 0) {
    Work work{.ready = ready, .made = made};
    work.made_state[static_cast<size_t>(SlotState::Dropped)] = dropped;
    return work;
}

/// `frames` frames with nothing new; the last event that was one.
Turns::Event Stand(Turns& turns, u32 frames, u32 left = 0) {
    Turns::Event last = Turns::Event::None;
    for (u32 i = 0; i < frames; ++i) {
        if (const auto event = turns.Frame(FrameWork(0), 1, left); event != Turns::Event::None) {
            last = event;
        }
    }
    return last;
}

/// A turn as measured: `uses` first uses, 40 a frame.
void Turn(Turns& turns, u32 uses) {
    for (; uses > 0; uses -= (std::min)(uses, 40U)) {
        REQUIRE(turns.Frame(FrameWork((std::min)(uses, 40U)), 1, 0) == Turns::Event::None);
    }
}

} // Anonymous namespace

TEST_CASE("TextureAhead keep: switch values", "[video_core]") {
    REQUIRE(ParseKeep(nullptr) == 0);
    REQUIRE(ParseKeep("") == 0);
    REQUIRE(ParseKeep("0") == 0);
    REQUIRE(ParseKeep("-1") == 0);
    REQUIRE(ParseKeep("512") == 512);
    REQUIRE(ParseKeep("99999999") == static_cast<size_t>(MaxKeep));
}

TEST_CASE("TextureAhead keep: nothing goes before a turn", "[video_core]") {
    // 2026-12-24_203128-ET, 02_on-1: 327 in the frame the place appeared, about 200 used until the
    // camera stood, a long stand, then the first turn with 511.
    Turns turns;
    REQUIRE(turns.Frame(FrameWork(0), 1, 0) == Turns::Event::Place); // the table is new
    Turn(turns, 1000);
    REQUIRE(turns.Frame(FrameWork(32, 295), 1, 0) == Turns::Event::Place);
    REQUIRE(turns.Used() == 0); // what the last place used does not count
    Turn(turns, 240);
    REQUIRE(Stand(turns, 100000) == Turns::Event::None);
    REQUIRE_FALSE(turns.Few());
    // Not during the turn either, nor just after it.
    Turn(turns, 511);
    REQUIRE_FALSE(turns.Few());
    REQUIRE(Stand(turns, QuietFrames - 30) == Turns::Event::None);
    REQUIRE(Stand(turns, QuietFrames) == Turns::Event::Fewer);
    REQUIRE(turns.Few());
    REQUIRE(turns.Used() == 751);
    REQUIRE(Stand(turns, 100000) == Turns::Event::None);
    REQUIRE(turns.Few());
}

TEST_CASE("TextureAhead keep: the turns are not over while textures keep coming", "[video_core]") {
    Turns turns;
    REQUIRE(turns.Frame(FrameWork(0), 1, 0) == Turns::Event::Place);
    Turn(turns, 400);
    REQUIRE(Stand(turns, QuietFrames - 10) == Turns::Event::None);
    // One every 10 frames, whether it was ready or a draw made it: 60 in each stretch.
    for (u32 i = 0; i < 6000; ++i) {
        REQUIRE(turns.Frame(i % 20 == 0 ? FrameWork(1) : FrameWork(0, i % 20 == 10 ? 1 : 0), 1,
                            0) == Turns::Event::None);
    }
    // One every 30 frames: 20 in a stretch.
    u32 fewer = 0;
    for (u32 i = 0; i < 2 * QuietFrames; ++i) {
        fewer += turns.Frame(FrameWork(i % 30 == 0 ? 1 : 0), 1, 0) == Turns::Event::Fewer ? 1 : 0;
    }
    REQUIRE(fewer == 1);
}

TEST_CASE("TextureAhead keep: when all are kept again", "[video_core]") {
    const auto passed = [](u32 left) {
        Turns turns;
        (void)turns.Frame(FrameWork(0), 1, 0);
        Turn(turns, 400);
        REQUIRE(Stand(turns, 2 * QuietFrames, left) == Turns::Event::Fewer);
        REQUIRE(turns.Few());
        return turns;
    };
    // Another place, or another table.
    Turns turns = passed(0);
    REQUIRE(turns.Frame(FrameWork(75, PlaceTextures - 76), 1, 0) == Turns::Event::None);
    REQUIRE(turns.Few());
    REQUIRE(turns.Frame(FrameWork(75, PlaceTextures - 75), 1, 0) == Turns::Event::Place);
    REQUIRE_FALSE(turns.Few());
    turns = passed(0);
    REQUIRE(turns.Frame(FrameWork(0), 2, 0) == Turns::Event::Place);
    REQUIRE_FALSE(turns.Few());

    // Draws make many of those let go, within one stretch; other textures do not count.
    turns = passed(0);
    for (u32 i = 0; i < 10; ++i) {
        REQUIRE(turns.Frame(FrameWork(0, 90, 0), 1, 0) == Turns::Event::None);
        REQUIRE(turns.Frame(FrameWork(0, 100, 100), 1, 0) == Turns::Event::None);
        REQUIRE(Stand(turns, QuietFrames) == Turns::Event::None);
    }
    REQUIRE(Stand(turns, QuietFrames - 20) == Turns::Event::None);
    REQUIRE(turns.Few());
    turns = passed(0);
    REQUIRE(turns.Frame(FrameWork(0, 100, MissedTextures / 2), 1, 0) == Turns::Event::None);
    REQUIRE(turns.Frame(FrameWork(0, 100, MissedTextures / 2), 1, 0) == Turns::Event::All);
    REQUIRE_FALSE(turns.Few());
    REQUIRE(turns.Used() == 0); // the next turns count from here
    REQUIRE(Stand(turns, 100000) == Turns::Event::None);

    // Many textures to prepare that were not there; a table that was full before is no news.
    turns = passed(2000);
    REQUIRE(Stand(turns, 5000, 2000 + NewTextures - 1) == Turns::Event::None);
    REQUIRE(turns.Few());
    REQUIRE(turns.Frame(FrameWork(0), 1, 2000 + NewTextures) == Turns::Event::All);
}

TEST_CASE("TextureAhead keep: the worst go first, a few at a time", "[video_core]") {
    constexpr u32 Guest = 87552;
    constexpr u32 Frame = 100;
    Slots slots;
    REQUIRE(slots.Follow(1, Table, 999, Frame));
    Neighbours neighbours;
    neighbours.Match(slots.Generation(), slots.Size(), Frame);
    neighbours.NoteDrawn(0, Guest, Frame, Frame);
    neighbours.Flush(Frame, 0);
    std::vector<Prepared> images;
    for (u32 slot = 1; slot < 200; ++slot) { // 31 close, 32 near, 136 far
        images.push_back(
            Prepared{.slot = slot, .generation = slots.Generation(), .bytes = 1024, .guest = Guest});
    }
    images[4].drop = true;
    images[4].gone = Gone::Changed;
    const auto marked = [&images](u32 first, u32 last) {
        return std::ranges::count_if(images, [&](const Prepared& prepared) {
            return prepared.drop && prepared.gone == Gone::Passed && prepared.slot >= first &&
                   prepared.slot <= last;
        });
    };
    REQUIRE_FALSE(MarkPassed(images, slots, neighbours, 198, Frame));
    REQUIRE(marked(1, 199) == 0);
    REQUIRE(MarkPassed(images, slots, neighbours, 20, Frame));
    REQUIRE(marked(64, 199) == static_cast<std::ptrdiff_t>(PassedMarks));
    REQUIRE(marked(1, 63) == 0);
    REQUIRE(MarkPassed(images, slots, neighbours, 20, Frame));
    REQUIRE(MarkPassed(images, slots, neighbours, 20, Frame)); // 178 in all
    REQUIRE(marked(64, 199) == 136);
    REQUIRE(marked(32, 63) == 32);
    REQUIRE(marked(1, 31) == 10);
    REQUIRE_FALSE(MarkPassed(images, slots, neighbours, 20, Frame));
    REQUIRE(images[4].gone == Gone::Changed);
}

TEST_CASE("TextureAhead keep: none let go is made again until all are kept", "[video_core]") {
    World world{512 * MiB};
    world.Run(200);
    REQUIRE(world.Held() == 63);
    world.few = true;
    world.keep = 8;
    world.Run(10);
    REQUIRE(world.Held() == 8);
    REQUIRE(world.Held(1, 31) == 8); // the closest stayed
    REQUIRE(world.LetGo(Gone::Passed) == 55);
    world.Run(5000);
    REQUIRE(world.Held() == 8);
    REQUIRE(world.MostMakes() == 1);
    REQUIRE(world.LetGo(Gone::Passed) == 55);
    // A place is free: still none of those comes back.
    world.draw = world.images.front().slot;
    world.Run(1000);
    REQUIRE(world.Held() == 7);
    REQUIRE(world.MostMakes() == 1);
    // Another place: all but the one drawn are prepared once more.
    world.few = false;
    world.Run(100);
    REQUIRE(world.Held() == 62);
    REQUIRE(world.MostMakes() == 2);
}

TEST_CASE("TextureAhead: over the budget, prepared images make up for it first", "[video_core]") {
    constexpr u64 GiB = u64{1} << 30;
    // Without prepared images nothing changes.
    REQUIRE(OverWithoutPrepared(GiB, 0) == GiB);
    // They cover it: no texture in use has to go.
    REQUIRE(OverWithoutPrepared(GiB, 3 * GiB) == 0);
    REQUIRE(OverWithoutPrepared(GiB, GiB) == 0);
    // They cover a part.
    REQUIRE(OverWithoutPrepared(2 * GiB, GiB / 2) == 3 * GiB / 2);
}

TEST_CASE("TextureAhead near: the memory of a texture", "[video_core]") {
    // As stored, whole KiB, the larger of the two sizes.
    REQUIRE(DeviceBytes(4096, 1000, PixelFormat::BC7_UNORM, false) == 4096);
    REQUIRE(DeviceBytes(1000, 4097, PixelFormat::BC7_UNORM, false) == 5120);
    // Decoded, as the cache's own function says, of the larger one.
    REQUIRE(DeviceBytes(16384, 32768, PixelFormat::ASTC_2D_6X6_UNORM, true) ==
            Common::AlignUp(VideoCore::Surface::TranscodedAstcSize(
                                32768, PixelFormat::ASTC_2D_6X6_UNORM),
                            1024));
}

TEST_CASE("TextureAhead near: the memory of an ASTC picture with HEADCHI_BC7", "[video_core]") {
    // The BC7 entry in effect, and the settings as they were at the end, whatever fails.
    struct Bc7Session {
        Bc7Session() {
            Settings::SetAstcRecompressionOverride(Settings::AstcRecompression::Bc7);
            Settings::AllowAstcBc7(true);
        }
        ~Bc7Session() {
            Settings::SetAstcRecompressionOverride(std::nullopt);
        }
    };
    {
        const Bc7Session session;
        REQUIRE(Settings::GetAstcRecompression() == Settings::AstcRecompression::Bc7);
        // 32768 bytes are 2048 blocks of 6x6 texels, 4 bytes a texel: 288 KiB decoded. An encoded
        // picture counts a quarter, one that stays RGBA8 all of it.
        REQUIRE(DeviceBytes(16384, 32768, PixelFormat::ASTC_2D_6X6_UNORM, true) == 72 * 1024);
        REQUIRE(DeviceBytes(16384, 32768, PixelFormat::ASTC_2D_6X6_UNORM, true, false) ==
                72 * 1024);
        REQUIRE(DeviceBytes(16384, 32768, PixelFormat::ASTC_2D_6X6_UNORM, true, true) ==
                288 * 1024);
        // The larger of the two sizes, in whole KiB: 2500 blocks of 8x8 texels are 625 KiB.
        REQUIRE(DeviceBytes(40000, 100, PixelFormat::ASTC_2D_8X8_SRGB, true, false) == 157 * 1024);
        REQUIRE(DeviceBytes(40000, 100, PixelFormat::ASTC_2D_8X8_SRGB, true, true) == 625 * 1024);
        // Stored as the game has it: the flag has no say.
        REQUIRE(DeviceBytes(4096, 1000, PixelFormat::BC7_UNORM, false, true) == 4096);
    }
    REQUIRE(Settings::GetAstcRecompression() != Settings::AstcRecompression::Bc7);
}

TEST_CASE("TextureAhead: the system's commit limit", "[video_core]") {
    constexpr u64 GiB = u64{1} << 30;
    // Room to spare: the other limits decide.
    REQUIRE(CommitLimit(0, 60 * GiB) == 57 * GiB);
    // What is held already does not count against itself.
    REQUIRE(CommitLimit(0, 5 * GiB) == 2 * GiB);
    REQUIRE(CommitLimit(2 * GiB, 3 * GiB) == 2 * GiB);
    REQUIRE(CommitLimit(6 * GiB, 1 * GiB) == 4 * GiB);
    REQUIRE(CommitLimit(1 * GiB, 1 * GiB) == 0);
    REQUIRE(CommitLimit(0, 0) == 0);
    REQUIRE(CommitLimit(2 * GiB, ~u64{0}) == ~u64{0} - CommitReserve);
}

TEST_CASE("TextureAhead: textures in use grow while commit is short", "[video_core]") {
    constexpr u64 GiB = u64{1} << 30;
    constexpr u64 Step = GiB / 16;
    // A 24 GB card: 5 GiB in use, 6 GiB prepared, 3 GiB of commit left.
    constexpr u64 Commit = 14 * GiB;
    u64 used = 5 * GiB;
    u64 held = 6 * GiB;
    // The bound with the prepared images in the usage let them grow past what the system has.
    REQUIRE(HostCriticalMemory(used + held, Commit - used - held) > Commit - held);
    for (int i = 0; i < 400; ++i) {
        held = (std::min)(held, CommitLimit(held, Commit - used - held));
        if (used + Step <= HostCriticalMemory(used, Commit - used - held)) {
            used += Step;
        }
        REQUIRE(used + held + HostCommitReserve <= Commit);
        // Nothing in use has to go while prepared images are held.
        REQUIRE((held == 0 || HostCriticalMemory(used, Commit - used - held) > used));
    }
    REQUIRE(held == 0);
    REQUIRE(used == Commit - HostCommitReserve);
}

TEST_CASE("TextureAhead near: device memory limit", "[video_core]") {
    constexpr u64 GiB = u64{1} << 30;
    constexpr u64 Most = 5 * GiB / 2;
    // 32 GB card.
    REQUIRE(NearLimit(31 * GiB, 9 * GiB, 0, Most) == Most);
    // 12 GB: 6 free, 3 kept, half of the rest. What is held already does not count against itself.
    REQUIRE(NearLimit(12 * GiB, 6 * GiB, 0, Most) == 3 * GiB / 2);
    REQUIRE(NearLimit(12 * GiB, 7 * GiB, 1 * GiB, Most) == 3 * GiB / 2);
    // 8 GB: 2 GiB are always kept.
    REQUIRE(NearLimit(8 * GiB, 5 * GiB, 0, Most) == GiB / 2);
    REQUIRE(NearLimit(8 * GiB, 6 * GiB, 0, Most) == 0);
    REQUIRE(NearLimit(8 * GiB, 9 * GiB, 0, Most) == 0);
    REQUIRE(NearLimit(0, 0, 0, Most) == 0);
}
