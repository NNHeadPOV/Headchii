// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/headchi_dlss_actors.h"
#include "video_core/renderer_vulkan/vk_pass_end_hook.h"

namespace Actors = VideoCommon::DlssActors;
using Actors::Doubt;
using Actors::Planner;

namespace {
/// The parts of Shader::Info the header reads.
struct FakeLoads {
    std::bitset<128> mask;
    bool Generic(size_t index, size_t component) const {
        return mask[index * 4 + component];
    }
};
struct FakeDescriptor {
    u32 index;
    u32 count;
};
struct FakeInfo {
    FakeLoads loads;
    u32 constant_buffer_mask{};
    std::array<u32, 18> constant_buffer_used_sizes{};
    std::vector<FakeDescriptor> constant_buffer_descriptors;
    std::vector<FakeDescriptor> storage_buffers_descriptors;
    std::vector<FakeDescriptor> texture_buffer_descriptors;
    std::vector<FakeDescriptor> image_buffer_descriptors;
    std::vector<FakeDescriptor> texture_descriptors;
    std::vector<FakeDescriptor> image_descriptors;

    void Load(size_t attribute, u32 components) {
        for (u32 i = 0; i < components; ++i) {
            loads.mask[attribute * 4 + i] = true;
        }
    }
    void Uniform(u32 slot, u32 size) {
        constant_buffer_mask |= 1U << slot;
        constant_buffer_used_sizes[slot] = size;
        constant_buffer_descriptors.push_back({slot, 1});
    }
};

/// A skinned program of the game with `influences` bones a vertex.
FakeInfo Skinned(u32 influences, u32 bone_slot = 6) {
    FakeInfo info;
    info.Load(0, 3);
    info.Load(6, influences < 4 ? influences : 4);
    if (influences > 1) {
        info.Load(4, influences < 4 ? influences : 4);
    }
    if (influences > 4) {
        info.Load(5, influences - 4);
        info.Load(7, influences - 4);
    }
    info.Uniform(3, 176);
    info.Uniform(4, 80);
    if (bone_slot == 7) {
        info.Uniform(6, 912);
    }
    info.Uniform(bone_slot, 65536);
    return info;
}

constexpr u64 SceneDepth = 900;
constexpr u64 TableBuffer = 1;
constexpr u64 MeshBuffer = 2;
constexpr u32 Stride = 48;
constexpr u32 Vertices = 100;

/// Mesh `mesh` drawn by figure `figure` (not 0) with a bone table of `table` bytes. The figure's
/// data is at a place of its own in the ring of tables.
Actors::Draw DrawOf(u64 mesh, u64 figure, f32 x = 0, u32 table = Actors::LinkTable) {
    const u64 at = figure * 65536;
    Actors::Draw draw{
        .mesh{.vertices = mesh, .indices = 1, .index_count = 3},
        .depth = SceneDepth,
        .figure = figure,
        .table = table,
        .place{x, 0, 0},
        .layout{.influences = 4, .vertices = Vertices},
        .bones{TableBuffer, at, table / Actors::BoneBytes * Actors::BoneBytes},
        .origin{TableBuffer, at + 32768, Actors::OriginBytes},
    };
    draw.layout.strides.fill(Stride);
    for (size_t i = 0; i < Actors::Inputs; ++i) {
        draw.ranges[i] = {MeshBuffer, mesh * 65536, u64{Vertices} * Stride};
    }
    draw.ranges[Actors::Inputs] = {MeshBuffer, mesh * 65536 + 8192, 6};
    return draw;
}

Actors::Draw InDepth(Actors::Draw draw, u64 depth) {
    draw.depth = depth;
    return draw;
}

/// One frame with one pass.
std::vector<Actors::Copy> Frame(Planner& planner, u64 frame, const std::vector<Actors::Draw>& draws,
                                bool follows = true) {
    for (const Actors::Draw& draw : draws) {
        planner.Note(frame, draw);
    }
    const auto copies = planner.EndPass();
    std::vector<Actors::Copy> made{copies.begin(), copies.end()};
    planner.Pair(frame, SceneDepth, follows);
    return made;
}

/// The card, as far as this switch uses it: host buffers with the game's data, and the copies.
struct Card {
    std::map<u64, std::vector<u8>> game;
    std::vector<u8> tables = std::vector<u8>(Actors::TablesBytes);
    std::vector<u8> meshes = std::vector<u8>(Actors::MeshesBytes);

    Card() {
        game[TableBuffer].resize(64 * 65536);
        game[MeshBuffer].resize(64 * 65536);
    }
    void Run(const std::vector<Actors::Copy>& copies) {
        for (const Actors::Copy& copy : copies) {
            std::vector<u8>& to = copy.table ? tables : meshes;
            const std::vector<u8>& from = game.at(copy.from.buffer);
            REQUIRE(copy.from.offset + copy.from.bytes <= from.size());
            REQUIRE(copy.to + copy.from.bytes <= to.size());
            std::memcpy(to.data() + copy.to, from.data() + copy.from.offset, copy.from.bytes);
        }
    }
    /// The game writes mesh `mesh`, every byte from `seed`.
    void WriteMesh(u64 mesh, u8 seed) {
        for (u32 i = 0; i < Vertices * Stride; ++i) {
            game[MeshBuffer][mesh * 65536 + i] = static_cast<u8>(seed + i * 7);
        }
    }
    /// ocarina_skinned_motion.vert's test of a corner: whole in both copies, and the same in both.
    bool Known(const Planner& planner, const Planner::Kept& kept, u32 vertex) const {
        const Planner::Kept& last = planner.Previous(kept);
        const Actors::Layout& now = kept.draw.layout;
        const Actors::Layout& before = last.draw.layout;
        if (vertex >= std::min(now.vertices, before.vertices)) {
            return false;
        }
        for (size_t i = 0; i < Actors::Inputs; ++i) {
            const u64 a = kept.at[i] + now.offsets[i] + u64{vertex} * now.strides[i];
            const u64 b = last.at[i] + before.offsets[i] + u64{vertex} * before.strides[i];
            if (std::memcmp(meshes.data() + a, meshes.data() + b, 12) != 0) {
                return false;
            }
        }
        return true;
    }
};

/// The stages a mask of a barrier stands for.
bool Covers(VkPipelineStageFlags mask, VkPipelineStageFlagBits stage) {
    constexpr VkPipelineStageFlags graphics =
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
        VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT |
        VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    if ((mask & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) != 0 || (mask & stage) != 0) {
        return true;
    }
    return (mask & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT) != 0 && (graphics & stage) != 0;
}
} // Anonymous namespace

TEST_CASE("HEADCHI_DLSS_ACTORS not set is 3 with DLSS in Ocarina and off elsewhere",
          "[dlss_actors]") {
    using Actors::Switch;
    STATIC_REQUIRE(Actors::Choose(nullptr, true) == Switch::Everyone);
    STATIC_REQUIRE(Actors::Choose("", true) == Switch::Everyone);
    STATIC_REQUIRE(Actors::Choose(nullptr, false) == Switch::Off);
    STATIC_REQUIRE(Actors::Choose("", false) == Switch::Off);
    // A value that is set wins, with DLSS and without.
    STATIC_REQUIRE(Actors::Choose("0", true) == Switch::Off);
    STATIC_REQUIRE(Actors::Choose("0", false) == Switch::Off);
    STATIC_REQUIRE(Actors::Choose("1", true) == Switch::On);
    STATIC_REQUIRE(Actors::Choose("3", false) == Switch::Everyone);
    STATIC_REQUIRE(Actors::Choose("9", true) == Switch::Off);
}

TEST_CASE("HEADCHI_DLSS_ACTORS set to anything but 1 to 4 is off", "[dlss_actors]") {
    using Actors::Switch;
    STATIC_REQUIRE(Actors::ParseSwitch(nullptr) == Switch::Off);
    STATIC_REQUIRE(Actors::ParseSwitch("") == Switch::Off);
    STATIC_REQUIRE(Actors::ParseSwitch("0") == Switch::Off);
    STATIC_REQUIRE(Actors::ParseSwitch("1") == Switch::On);
    STATIC_REQUIRE(Actors::ParseSwitch("2") == Switch::Count);
    STATIC_REQUIRE(Actors::ParseSwitch("3") == Switch::Everyone);
    STATIC_REQUIRE(Actors::ParseSwitch("4") == Switch::CountEveryone);
    STATIC_REQUIRE(Actors::ParseSwitch("5") == Switch::Off);
    STATIC_REQUIRE(Actors::ParseSwitch("11") == Switch::Off);
    STATIC_REQUIRE(Actors::Records(Switch::On));
    STATIC_REQUIRE(Actors::Records(Switch::Everyone));
    STATIC_REQUIRE_FALSE(Actors::Records(Switch::Count));
    STATIC_REQUIRE_FALSE(Actors::Records(Switch::CountEveryone));
    STATIC_REQUIRE_FALSE(Actors::TakesEveryone(Switch::On));
    STATIC_REQUIRE(Actors::TakesEveryone(Switch::CountEveryone));
}

TEST_CASE("The game's skinned programs are known by what they read", "[dlss_actors]") {
    for (u32 influences = 1; influences <= 8; ++influences) {
        REQUIRE(Actors::SkinOf(Skinned(influences)) == Actors::Skin{6, influences});
        REQUIRE(Actors::SkinOf(Skinned(influences, 7)) == Actors::Skin{7, influences});
    }
    // No joints, another camera or object block, a small table, weights that do not match.
    FakeInfo still;
    still.Load(0, 3);
    still.Uniform(3, 176);
    still.Uniform(4, 80);
    still.Uniform(6, 65536);
    REQUIRE_FALSE(Actors::SkinOf(still));
    FakeInfo camera = Skinned(4);
    camera.constant_buffer_used_sizes[3] = 336;
    REQUIRE_FALSE(Actors::SkinOf(camera));
    FakeInfo object = Skinned(4);
    object.constant_buffer_used_sizes[4] = 144;
    REQUIRE_FALSE(Actors::SkinOf(object));
    FakeInfo table = Skinned(4);
    table.constant_buffer_used_sizes[6] = 912;
    REQUIRE_FALSE(Actors::SkinOf(table));
    FakeInfo weights = Skinned(3);
    weights.Load(4, 4);
    REQUIRE_FALSE(Actors::SkinOf(weights));
    FakeInfo gap = Skinned(5);
    gap.loads.mask[6 * 4 + 1] = false;
    gap.loads.mask[4 * 4 + 1] = false;
    REQUIRE_FALSE(Actors::SkinOf(gap));
}

TEST_CASE("Uniform slots are found in descriptor order", "[dlss_actors]") {
    const FakeInfo info = Skinned(4, 7);
    REQUIRE(Actors::UniformEntry(info, 3) == 0U);
    REQUIRE(Actors::UniformEntry(info, 4) == 1U);
    REQUIRE(Actors::UniformEntry(info, 7) == 3U);
    REQUIRE_FALSE(Actors::UniformEntry(info, 5));
    std::array<FakeInfo, 2> stages{info, FakeInfo{}};
    stages[1].texture_descriptors.push_back({0, 4});
    stages[1].storage_buffers_descriptors.push_back({0, 1});
    REQUIRE(Actors::DescriptorTotal(stages) == 9U);
}

// Fault 1: the copies wait for the writes of every shader stage, and later writes for the copies.
TEST_CASE("The waits around the copies cover every stage that can write", "[dlss_actors]") {
    constexpr std::array writers{
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
        VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT,
        VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT,
        VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT,
    };
    constexpr VkAccessFlags all_writes = VK_ACCESS_MEMORY_WRITE_BIT;
    const auto& before = Vulkan::WaitBeforeSkinnedCopies;
    const auto& after = Vulkan::WaitAfterSkinnedCopies;
    for (const VkPipelineStageFlagBits writer : writers) {
        REQUIRE(Covers(before.from, writer));
        REQUIRE(Covers(after.to, writer));
    }
    REQUIRE((before.written & all_writes) != 0);
    REQUIRE((after.used & all_writes) != 0);
    REQUIRE(Covers(before.to, VK_PIPELINE_STAGE_TRANSFER_BIT));
    REQUIRE((before.used & VK_ACCESS_TRANSFER_READ_BIT) != 0);
    REQUIRE((before.used & VK_ACCESS_TRANSFER_WRITE_BIT) != 0);
    REQUIRE(Covers(after.from, VK_PIPELINE_STAGE_TRANSFER_BIT));
    REQUIRE((after.written & VK_ACCESS_TRANSFER_WRITE_BIT) != 0);
    // The last replay reads the places the next copies write, and the copies read the originals.
    REQUIRE(Covers(before.from, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT));
    for (const VkAccessFlagBits read : {VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT,
                                        VK_ACCESS_INDEX_READ_BIT, VK_ACCESS_SHADER_READ_BIT}) {
        REQUIRE((before.written & read) != 0);
    }
    REQUIRE((after.written & VK_ACCESS_TRANSFER_READ_BIT) != 0);
}

// Fault 2: the earlier mesh is known by its content.
TEST_CASE("The same mesh in both frames is known at every corner", "[dlss_actors]") {
    Planner planner;
    Card card;
    card.WriteMesh(10, 3);
    card.Run(Frame(planner, 1, {DrawOf(10, 1)}));
    card.Run(Frame(planner, 2, {DrawOf(10, 2)}));
    const Planner::Kept& kept = planner.Draws()[0];
    REQUIRE(kept.doubt == Doubt::None);
    for (u32 vertex = 0; vertex < Vertices; ++vertex) {
        REQUIRE(card.Known(planner, kept, vertex));
    }
    REQUIRE_FALSE(card.Known(planner, kept, Vertices));
}

TEST_CASE("Another mesh at the same addresses is not taken for the last one", "[dlss_actors]") {
    Planner planner;
    Card card;
    card.WriteMesh(10, 3);
    card.Run(Frame(planner, 1, {DrawOf(10, 1)}));
    // The game puts another mesh in its place: every address, size and count stays.
    card.WriteMesh(10, 4);
    card.Run(Frame(planner, 2, {DrawOf(10, 2)}));
    const Planner::Kept& kept = planner.Draws()[0];
    REQUIRE(kept.doubt == Doubt::None); // the addresses cannot tell
    for (u32 vertex = 0; vertex < Vertices; ++vertex) {
        REQUIRE_FALSE(card.Known(planner, kept, vertex));
    }
    // It is known from the next frame on.
    card.Run(Frame(planner, 3, {DrawOf(10, 1)}));
    REQUIRE(card.Known(planner, planner.Draws()[0], 0));
}

TEST_CASE("A mesh changed in one vertex loses that corner alone", "[dlss_actors]") {
    Planner planner;
    Card card;
    card.WriteMesh(10, 3);
    card.Run(Frame(planner, 1, {DrawOf(10, 1)}));
    card.game[MeshBuffer][10 * 65536 + 7 * Stride] ^= 1;
    card.Run(Frame(planner, 2, {DrawOf(10, 2)}));
    for (u32 vertex = 0; vertex < Vertices; ++vertex) {
        REQUIRE(card.Known(planner, planner.Draws()[0], vertex) == (vertex != 7));
    }
}

TEST_CASE("Only vertices whole in both copies are known", "[dlss_actors]") {
    Planner planner;
    Card card;
    card.WriteMesh(10, 3);
    Actors::Draw shorter = DrawOf(10, 1);
    shorter.layout.vertices = 40;
    for (size_t i = 0; i < Actors::Inputs; ++i) {
        shorter.ranges[i].bytes = 40 * Stride;
    }
    card.Run(Frame(planner, 1, {shorter}));
    card.Run(Frame(planner, 2, {DrawOf(10, 2)}));
    REQUIRE(card.Known(planner, planner.Draws()[0], 39));
    REQUIRE_FALSE(card.Known(planner, planner.Draws()[0], 40));
}

TEST_CASE("Last frame's copies stay while this frame's are made", "[dlss_actors]") {
    Planner planner;
    Card card;
    for (u64 frame = 1; frame <= 6; ++frame) {
        // The game writes the table for each frame in the same place.
        card.game[TableBuffer][65536] = static_cast<u8>(frame);
        card.WriteMesh(10, 3);
        card.Run(Frame(planner, frame, {DrawOf(10, 1)}));
        if (frame == 1) {
            continue;
        }
        const Planner::Kept& kept = planner.Draws()[0];
        const Planner::Kept& last = planner.Previous(kept);
        REQUIRE(kept.doubt == Doubt::None);
        REQUIRE(card.tables[u64{kept.row} * Actors::BoneBytes] == frame);
        REQUIRE(card.tables[u64{last.row} * Actors::BoneBytes] == frame - 1);
        REQUIRE(card.Known(planner, kept, 0));
    }
}

TEST_CASE("A draw's data is copied when its pass ends", "[dlss_actors]") {
    Planner planner;
    planner.Note(1, DrawOf(10, 1));
    const auto copies = planner.EndPass();
    REQUIRE(copies.size() == 4); // table, origin, vertices once for five inputs, indices
    const u64 row = planner.Draws()[0].row;
    REQUIRE(copies[0] == Actors::Copy{DrawOf(10, 1).bones, row * Actors::BoneBytes, true});
    REQUIRE(copies[1].from == DrawOf(10, 1).origin);
    REQUIRE(copies[1].to == copies[0].to + copies[0].from.bytes);
    // Nothing is copied late.
    REQUIRE(planner.EndPass().empty());
}

TEST_CASE("A draw whose pass end was missed is not drawn again", "[dlss_actors]") {
    Planner planner;
    Frame(planner, 1, {DrawOf(10, 1)});
    planner.Note(2, DrawOf(10, 1));
    planner.Pair(2, SceneDepth, true);
    REQUIRE(planner.Draws()[0].doubt == Doubt::NotCopied);
}

TEST_CASE("The same place in another pass is other data", "[dlss_actors]") {
    Planner planner;
    planner.Note(1, DrawOf(10, 1));
    REQUIRE(planner.EndPass().size() == 4);
    planner.Note(1, DrawOf(10, 1)); // the table's place was written again in between
    REQUIRE(planner.EndPass().size() == 4);
    REQUIRE(planner.Draws()[0].row != planner.Draws()[1].row);
    REQUIRE(planner.Draws()[0].at[0] != planner.Draws()[1].at[0]);
}

TEST_CASE("Copies of two frames never share a place", "[dlss_actors]") {
    Planner planner;
    std::vector<Actors::Copy> all;
    for (u64 frame = 1; frame <= 2; ++frame) {
        for (u64 mesh = 10; mesh <= 12; ++mesh) {
            planner.Note(frame, DrawOf(mesh, mesh));
            const auto copies = planner.EndPass();
            all.insert(all.end(), copies.begin(), copies.end());
        }
    }
    REQUIRE(all.size() == 24);
    for (size_t a = 0; a < all.size(); ++a) {
        REQUIRE(all[a].to + all[a].from.bytes <=
                (all[a].table ? Actors::TablesBytes : Actors::MeshesBytes));
        REQUIRE(all[a].to % 4 == 0);
        for (size_t b = a + 1; b < all.size(); ++b) {
            const bool apart = all[a].table != all[b].table ||
                               all[a].to + all[a].from.bytes <= all[b].to ||
                               all[b].to + all[b].from.bytes <= all[a].to;
            REQUIRE(apart);
        }
    }
}

TEST_CASE("Vertices past the bound range are not known", "[dlss_actors]") {
    REQUIRE(Actors::VerticesIn(4800, 48, 0, 12) == 100);
    REQUIRE(Actors::VerticesIn(4800, 48, 44, 4) == 100);
    REQUIRE(Actors::VerticesIn(4799, 48, 44, 4) == 99);
    REQUIRE(Actors::VerticesIn(4764, 48, 0, 12) == 100);
    REQUIRE(Actors::VerticesIn(11, 48, 0, 12) == 0);
    REQUIRE(Actors::VerticesIn(0, 48, 0, 12) == 0);
    REQUIRE(Actors::VerticesIn(4800, 0, 0, 12) == 0);
}

TEST_CASE("Tables of two sizes and programs of two kinds are not paired", "[dlss_actors]") {
    Planner planner;
    Frame(planner, 1, {DrawOf(10, 1)});
    Frame(planner, 2, {DrawOf(10, 1, 0, Actors::LinkSecondTable), DrawOf(11, 2)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::OtherShape);
    Actors::Draw other = DrawOf(11, 2);
    other.layout.influences = 5;
    Frame(planner, 3, {other});
    REQUIRE(planner.Draws()[0].doubt == Doubt::OtherShape);
}

TEST_CASE("A mesh that cannot be copied whole is not drawn again", "[dlss_actors]") {
    Planner planner;
    Actors::Draw big = DrawOf(10, 1);
    big.ranges[Actors::Inputs].bytes = Actors::MaxRangeBytes + 1;
    REQUIRE(Frame(planner, 1, {big}).empty()); // no half of a draw
    REQUIRE(planner.table_bytes == 0);
    REQUIRE(planner.mesh_bytes == 0);
    Frame(planner, 2, {big, DrawOf(11, 2)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::NotCopied);
    // Copied now, but not in the frame before.
    Frame(planner, 3, {DrawOf(10, 1), DrawOf(11, 2)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::NotCopied);
    REQUIRE(planner.Draws()[1].doubt == Doubt::None);
}

TEST_CASE("Link's two skeletons and what he holds are taken, others are not", "[dlss_actors]") {
    STATIC_REQUIRE(Planner::Takes(Actors::LinkTable));
    STATIC_REQUIRE(Planner::Takes(Actors::LinkSecondTable));
    STATIC_REQUIRE(Planner::Takes(256));
    STATIC_REQUIRE(Planner::Takes(768));
    STATIC_REQUIRE_FALSE(Planner::Takes(4608)); // the Stalchildren of the fight
    Planner planner;
    const std::vector<Actors::Draw> draws{
        DrawOf(20, 1, 49, 256),                       // his sword, drawn before him
        DrawOf(10, 2, 45),                            // he
        DrawOf(11, 3, 45, Actors::LinkSecondTable),   // his second skeleton
        DrawOf(21, 4, 183, 256),                      // a thing far away
        DrawOf(12, 5, 130, Actors::LinkSecondTable),  // another figure with a table as large
    };
    REQUIRE(Frame(planner, 1, draws).size() == 12);
    Frame(planner, 2, draws);
    const auto kept = planner.Draws();
    REQUIRE(kept[0].doubt == Doubt::None);
    REQUIRE(kept[1].doubt == Doubt::None);
    REQUIRE(kept[2].doubt == Doubt::None);
    REQUIRE(kept[3].doubt == Doubt::NotLink);
    REQUIRE(kept[4].doubt == Doubt::NotLink);
    REQUIRE(planner.Previous(kept[2]).draw.mesh == kept[2].draw.mesh);
    // Without him nothing is his.
    Frame(planner, 3, {DrawOf(20, 1, 49, 256)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::None); // where he was a frame ago
    Frame(planner, 4, {DrawOf(20, 1, 49, 256)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::NotLink);
}

TEST_CASE("One figure in both frames is paired", "[dlss_actors]") {
    Planner planner;
    Frame(planner, 1, {DrawOf(11, 3), DrawOf(10, 5)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Reset); // nothing before
    Frame(planner, 2, {DrawOf(10, 8), DrawOf(11, 9)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::None);
    REQUIRE(planner.Previous(planner.Draws()[0]).draw.figure == 5);
    REQUIRE(planner.Draws()[1].doubt == Doubt::None);
    REQUIRE(planner.Previous(planner.Draws()[1]).draw.figure == 3);
}

TEST_CASE("Two of a kind are never paired", "[dlss_actors]") {
    Planner planner;
    Frame(planner, 1, {DrawOf(10, 1), DrawOf(10, 2)});
    Frame(planner, 2, {DrawOf(10, 1), DrawOf(10, 2)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::SeveralBefore);
    REQUIRE(planner.Draws()[1].doubt == Doubt::SeveralBefore);
    Frame(planner, 3, {DrawOf(10, 1)}); // one of them went
    REQUIRE(planner.Draws()[0].doubt == Doubt::SeveralBefore);
    Frame(planner, 4, {DrawOf(10, 1), DrawOf(10, 2)}); // one came: both would take one table
    REQUIRE(planner.Draws()[0].doubt == Doubt::SeveralNow);
    REQUIRE(planner.Draws()[1].doubt == Doubt::SeveralNow);
}

TEST_CASE("A figure drawn in two passes is one", "[dlss_actors]") {
    Planner planner;
    for (u64 frame = 1; frame <= 2; ++frame) {
        planner.Note(frame, DrawOf(10, 1));
        planner.EndPass();
        planner.Note(frame, DrawOf(10, 1));
        planner.EndPass();
        planner.Pair(frame, SceneDepth, true);
    }
    REQUIRE(planner.Draws().size() == 2);
    REQUIRE(planner.Draws()[0].doubt == Doubt::None);
    REQUIRE(planner.Draws()[1].doubt == Doubt::None);
}

TEST_CASE("A figure put somewhere else has no motion of its own", "[dlss_actors]") {
    Planner planner;
    Frame(planner, 1, {DrawOf(10, 1, 10)});
    Frame(planner, 2, {DrawOf(10, 1, 11.9f)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::None);
    Frame(planner, 3, {DrawOf(10, 1, 14)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::TooFar);
    Frame(planner, 4, {DrawOf(10, 1, std::numeric_limits<f32>::quiet_NaN())});
    REQUIRE(planner.Draws()[0].doubt == Doubt::TooFar);
}

TEST_CASE("A figure that could not be taken still counts", "[dlss_actors]") {
    Planner planner;
    Actors::Draw lost = DrawOf(10, 2);
    lost.known = false;
    Frame(planner, 1, {DrawOf(10, 1), lost});
    Frame(planner, 2, {DrawOf(10, 1)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::SeveralBefore);
    Frame(planner, 3, {lost});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Unknown);
    Frame(planner, 4, {DrawOf(10, 1)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Unknown);
}

TEST_CASE("A gap or a camera cut ends the history", "[dlss_actors]") {
    Planner planner;
    Frame(planner, 1, {DrawOf(10, 1)});
    Frame(planner, 3, {DrawOf(10, 1)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Reset);
    Frame(planner, 4, {DrawOf(10, 1)}, false);
    REQUIRE(planner.Draws()[0].doubt == Doubt::Reset);
    Frame(planner, 5, {DrawOf(10, 1)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::None);
    // A frame that was never upscaled is no history.
    planner.Note(6, DrawOf(10, 1));
    planner.EndPass();
    Frame(planner, 7, {DrawOf(10, 1)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Reset);
}

TEST_CASE("Another depth image of the scene's size does not count", "[dlss_actors]") {
    Planner planner;
    Frame(planner, 1, {InDepth(DrawOf(10, 1), 901)});
    REQUIRE_FALSE(planner.Draws()[0].scene);
    Frame(planner, 2, {DrawOf(10, 1), InDepth(DrawOf(10, 2), 901)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::NoHistory);
    Frame(planner, 3, {DrawOf(10, 1), InDepth(DrawOf(10, 2), 901)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::None);
    REQUIRE(planner.Draws()[1].doubt == Doubt::Unknown);
}

TEST_CASE("A full list pairs nothing, now and next", "[dlss_actors]") {
    Planner planner;
    Frame(planner, 1, {DrawOf(10, 1)});
    std::vector<Actors::Draw> crowd{DrawOf(10, 1)};
    for (u32 i = 0; i < Actors::MaxDraws; ++i) {
        crowd.push_back(DrawOf(11, i + 2, 0, 256));
    }
    Frame(planner, 2, crowd);
    REQUIRE(planner.Draws()[0].doubt == Doubt::Overflow);
    Frame(planner, 3, {DrawOf(10, 1)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Overflow);
    planner.NoteLost(4);
    Frame(planner, 4, {DrawOf(10, 1)});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Overflow);
}

TEST_CASE("The counts are the copies and draws that are made", "[dlss_actors]") {
    Planner planner;
    Actors::Counters counters;
    u64 tables = 0;
    u64 meshes = 0;
    u64 drawn = 0;
    const auto run = [&](u64 frame, const std::vector<Actors::Draw>& draws, bool recorded) {
        for (const Actors::Copy& copy : Frame(planner, frame, draws)) {
            (copy.table ? tables : meshes) += copy.from.bytes;
        }
        counters.Add(planner, recorded);
        for (const Planner::Kept& kept : planner.Draws()) {
            drawn += recorded && kept.doubt == Doubt::None ? 1 : 0;
        }
    };
    const std::vector<Actors::Draw> draws{DrawOf(10, 1), DrawOf(11, 1), DrawOf(12, 2),
                                          DrawOf(12, 3), InDepth(DrawOf(13, 4), 901)};
    run(1, draws, true);
    run(2, draws, true);
    run(3, draws, false);
    REQUIRE(planner.table_bytes == tables);
    REQUIRE(planner.mesh_bytes == meshes);
    REQUIRE(counters.again == drawn);
    REQUIRE(counters.again == 2); // 10 and 11 in frame 2; two of mesh 12 are no pair
    REQUIRE(counters.again_triangles == 2);
    REQUIRE(counters.frames == 3);
    REQUIRE(counters.declined == 1);
    REQUIRE(counters.draws == 12);
    REQUIRE(counters.other_depth == 3);
    REQUIRE(counters.Of(Doubt::Reset) == 4);
    REQUIRE(counters.Of(Doubt::SeveralBefore) == 4);
}

// Several figures of one mesh, told apart by their places. In these tests a figure's hash is
// `who + frame * 100`: it is another one in every frame, as in the game.
namespace {
constexpr u32 EnemyTable = 4608;
using Place = std::array<f32, 3>;

Actors::Draw Enemy(u64 frame, u64 who, const Place& place, u64 mesh = 10) {
    Actors::Draw draw = DrawOf(mesh, who, 0, EnemyTable);
    draw.figure = who + frame * 100;
    draw.place = place;
    return draw;
}
u64 WhoIs(const Planner::Kept& kept) {
    return kept.draw.figure % 100;
}
/// Every pair of the frame is right and of one earlier figure alone. Returns the pairs.
u32 RightPairs(const Planner& planner) {
    std::vector<const Planner::Kept*> taken;
    for (const Planner::Kept& kept : planner.Draws()) {
        if (kept.doubt != Doubt::None) {
            continue;
        }
        const Planner::Kept* const last = &planner.Previous(kept);
        REQUIRE(WhoIs(*last) == WhoIs(kept));
        REQUIRE(std::ranges::find(taken, last) == taken.end());
        taken.push_back(last);
    }
    return static_cast<u32>(taken.size());
}
} // Anonymous namespace

TEST_CASE("Enemies are noted for everyone alone", "[dlss_actors]") {
    const Planner link;
    const Planner everyone{true};
    REQUIRE_FALSE(link.Notes(EnemyTable));
    REQUIRE(everyone.Notes(EnemyTable));
    REQUIRE(link.Notes(Actors::LinkTable));
}

TEST_CASE("Five enemies of one mesh that walk are all paired", "[dlss_actors]") {
    Planner planner{true};
    for (u64 frame = 1; frame <= 30; ++frame) {
        std::vector<Actors::Draw> draws;
        for (u64 i = 0; i < 5; ++i) {
            // Drawn in another order every frame.
            const u64 who = (i + frame) % 5 + 1;
            const f32 step = 0.08f * static_cast<f32>(frame);
            draws.push_back(Enemy(frame, who, {static_cast<f32>(who) * 1.5f, step, 0}));
        }
        Frame(planner, frame, draws);
        REQUIRE(RightPairs(planner) == (frame == 1 ? 0 : 5));
    }
}

TEST_CASE("Five enemies that cross each other are never mixed up", "[dlss_actors]") {
    // All five run through one point at the same time, from five sides, 0.1 m a frame.
    constexpr std::array<Place, 5> way{{
        {1.0f, 0.0f, 0},
        {0.309f, 0.951f, 0},
        {-0.809f, 0.588f, 0},
        {-0.809f, -0.588f, 0},
        {0.309f, -0.951f, 0},
    }};
    Planner planner{true};
    u32 pairs = 0;
    u32 refused = 0;
    for (u64 frame = 1; frame <= 61; ++frame) {
        const f32 at = 0.1f * (static_cast<f32>(frame) - 31.0f); // -3 m to 3 m
        std::vector<Actors::Draw> draws;
        for (u64 who = 1; who <= 5; ++who) {
            // Not all exactly through the middle: each 0.02 m further to its side than the last.
            const Place& to = way[who - 1];
            const f32 side = 0.02f * static_cast<f32>(who);
            draws.push_back(
                Enemy(frame, who, {to[0] * at - to[1] * side, to[1] * at + to[0] * side, 0}));
        }
        Frame(planner, frame, draws);
        const u32 right = RightPairs(planner);
        pairs += right;
        if (frame > 1) {
            refused += static_cast<u32>(planner.Draws().size()) - right;
            // Far from the crossing nobody is refused.
            if (std::abs(at) > 0.6f) {
                REQUIRE(right == 5);
            }
        }
    }
    REQUIRE(pairs + refused == 300);
    REQUIRE(refused > 0); // in the middle it is not clear, and nothing is guessed
    REQUIRE(pairs > 200);
}

TEST_CASE("One enemy dies, one appears", "[dlss_actors]") {
    Planner planner{true};
    const auto row = [](u64 frame, std::vector<u64> who) {
        std::vector<Actors::Draw> draws;
        for (const u64 one : who) {
            draws.push_back(Enemy(frame, one, {static_cast<f32>(one) * 1.5f, 0, 0}));
        }
        return draws;
    };
    Frame(planner, 1, row(1, {1, 2, 3, 4, 5}));
    Frame(planner, 2, row(2, {1, 2, 4, 5})); // 3 died
    REQUIRE(RightPairs(planner) == 4);
    Frame(planner, 3, row(3, {1, 2, 4, 5, 6})); // 6 appears
    REQUIRE(RightPairs(planner) == 4);
    REQUIRE(planner.Draws()[4].doubt == Doubt::TooFar); // 5 is nearest, 1.5 m away
    Frame(planner, 4, row(4, {1, 2, 4, 5, 6}));
    REQUIRE(RightPairs(planner) == 5);
    // All but one die, and it is still the right one.
    Frame(planner, 5, row(5, {4}));
    REQUIRE(RightPairs(planner) == 1);
}

TEST_CASE("One that takes a dead one's place far away is not paired", "[dlss_actors]") {
    Planner planner{true};
    Frame(planner, 1, {Enemy(1, 1, {0, 0, 0}), Enemy(1, 2, {5, 0, 0})});
    // 2 died, 3 appears 0.6 m from its place.
    Frame(planner, 2, {Enemy(2, 1, {0, 0, 0}), Enemy(2, 3, {5.6f, 0, 0})});
    REQUIRE(planner.Draws()[0].doubt == Doubt::None);
    REQUIRE(planner.Draws()[1].doubt == Doubt::TooFar);
}

TEST_CASE("Two enemies that change places are not mixed up", "[dlss_actors]") {
    Planner planner{true};
    // Each is nearest to where the other was.
    Frame(planner, 1, {Enemy(1, 1, {0, 0, 0}), Enemy(1, 2, {0.3f, 0, 0})});
    Frame(planner, 2, {Enemy(2, 1, {0.3f, 0, 0}), Enemy(2, 2, {0, 0, 0})});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Unclear);
    REQUIRE(planner.Draws()[1].doubt == Doubt::Unclear);
}

TEST_CASE("An earlier enemy is not taken while another is as near to it", "[dlss_actors]") {
    Planner planner{true};
    Frame(planner, 1, {Enemy(1, 1, {0, 0, 0})});
    // 2 appears beside 1: each has 1's earlier place alone in reach.
    Frame(planner, 2, {Enemy(2, 1, {0.2f, 0, 0}), Enemy(2, 2, {-0.1f, 0, 0})});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Unclear);
    REQUIRE(planner.Draws()[1].doubt == Doubt::Unclear);
}

TEST_CASE("Two enemies at one place are not guessed", "[dlss_actors]") {
    Planner planner{true};
    Frame(planner, 1, {Enemy(1, 1, {0, 0, 0}), Enemy(1, 2, {0.04f, 0, 0})});
    Frame(planner, 2, {Enemy(2, 1, {0, 0, 0}), Enemy(2, 2, {0.04f, 0, 0})});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Unclear);
    REQUIRE(planner.Draws()[1].doubt == Doubt::Unclear);
}

TEST_CASE("A place that is not a number is not guessed", "[dlss_actors]") {
    constexpr f32 none = std::numeric_limits<f32>::quiet_NaN();
    Planner planner{true};
    Frame(planner, 1, {Enemy(1, 1, {0, 0, 0}), Enemy(1, 2, {none, 0, 0})});
    Frame(planner, 2, {Enemy(2, 1, {0, 0, 0}), Enemy(2, 2, {3, 0, 0})});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Unclear);
    REQUIRE(planner.Draws()[1].doubt == Doubt::Unclear);
    Frame(planner, 3, {Enemy(3, 1, {0, 0, 0}), Enemy(3, 2, {none, 0, 0})});
    REQUIRE(planner.Draws()[0].doubt == Doubt::Unclear);
    REQUIRE(planner.Draws()[1].doubt == Doubt::Unclear);
}

TEST_CASE("The camera cuts among enemies", "[dlss_actors]") {
    Planner planner{true};
    const auto both = [](u64 frame) {
        return std::vector{Enemy(frame, 1, {0, 0, 0}), Enemy(frame, 2, {2, 0, 0})};
    };
    Frame(planner, 1, both(1));
    Frame(planner, 2, both(2), false);
    REQUIRE(planner.Draws()[0].doubt == Doubt::Reset);
    REQUIRE(planner.Draws()[1].doubt == Doubt::Reset);
    Frame(planner, 3, both(3));
    REQUIRE(RightPairs(planner) == 2);
}

TEST_CASE("An enemy without a place makes its mesh unclear", "[dlss_actors]") {
    Planner planner{true};
    Actors::Draw lost = Enemy(1, 2, {2, 0, 0});
    lost.known = false;
    Frame(planner, 1, {Enemy(1, 1, {0, 0, 0}), lost});
    Frame(planner, 2, {Enemy(2, 1, {0, 0, 0}), Enemy(2, 2, {2, 0, 0})});
    REQUIRE(planner.Draws()[0].doubt == Doubt::SeveralBefore);
    REQUIRE(planner.Draws()[1].doubt == Doubt::SeveralBefore);
    lost.figure = 0;
    Frame(planner, 3, {Enemy(3, 1, {0, 0, 0}), lost});
    REQUIRE(planner.Draws()[0].doubt == Doubt::SeveralNow);
    REQUIRE(planner.Draws()[1].doubt == Doubt::Unknown);
}

TEST_CASE("All meshes of an enemy go with the same earlier one", "[dlss_actors]") {
    Planner planner{true};
    Actors::Counters counters;
    for (u64 frame = 1; frame <= 2; ++frame) {
        std::vector<Actors::Draw> draws;
        for (u64 who = 1; who <= 5; ++who) {
            for (u64 mesh = 10; mesh < 14; ++mesh) {
                draws.push_back(Enemy(frame, who, {static_cast<f32>(who), 0, 0}, mesh));
            }
        }
        draws.push_back(Enemy(frame, 6, {9, 0, 0}, 20)); // one of its kind
        // Five tables and one, with their origins; five meshes, vertices and indices.
        REQUIRE(Frame(planner, frame, draws).size() == 12 + 10);
        counters.Add(planner, true);
    }
    REQUIRE(RightPairs(planner) == 21);
    REQUIRE(counters.by_place == 20); // frame 1 has no history to look in
    REQUIRE(counters.again_by_place == 20);
    REQUIRE(counters.again == 21);
}

TEST_CASE("A mesh drawn twice in a pass is noted once", "[dlss_actors]") {
    Planner planner;
    REQUIRE(planner.Note(1, DrawOf(10, 1)) == Planner::Noted::New);
    REQUIRE(planner.Note(1, DrawOf(10, 1)) == Planner::Noted::Again);
    REQUIRE(planner.Draws().size() == 1);
}
