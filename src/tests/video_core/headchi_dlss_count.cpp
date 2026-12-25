// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bitset>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/headchi_dlss_count.h"

namespace Count = VideoCommon::DlssCount;
using Count::Why;

namespace {
/// The parts of Shader::Info the header reads.
struct FakeLoads {
    std::bitset<128> mask;
    bool Generic(size_t index, size_t component) const {
        return mask[index * 4 + component];
    }
};
struct FakeInfo {
    FakeLoads loads;
    u32 constant_buffer_mask{};
    std::array<u32, 18> constant_buffer_used_sizes{};

    void Load(size_t attribute, u32 components) {
        for (u32 i = 0; i < components; ++i) {
            loads.mask[attribute * 4 + i] = true;
        }
    }
    void Uniform(u32 slot, u32 size) {
        constant_buffer_mask |= 1U << slot;
        constant_buffer_used_sizes[slot] = size;
    }
};

FakeInfo SkinnedProgram(u32 influences, u32 bone_slot) {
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
    info.Uniform(bone_slot, 65536);
    return info;
}

Count::Taken Pose(u64 pose, u64 mesh = 70) {
    return {.figure = pose, .pose = pose, .mesh = mesh, .table = Count::BodyTable};
}

constexpr u64 SceneDepth = 900;

/// `mesh` drawn by `figure`, 10 triangles.
Count::Draw DrawOf(u64 mesh, u64 figure, u64 depth = SceneDepth) {
    return {
        .mesh{.vertices = mesh, .index_count = 30},
        .kind{.program = mesh, .indices = 30, .table = 480},
        .depth = depth,
        .figure = figure,
        .triangles = 10,
    };
}

/// One upscaled frame alone in the counts.
Count::Skinned::Counts Frame(Count::Skinned& skinned, u64 frame,
                             const std::vector<Count::Draw>& draws, bool follows = true) {
    skinned.counts = {};
    for (const Count::Draw& draw : draws) {
        skinned.Note(frame, draw);
    }
    skinned.End(frame, SceneDepth, follows, true);
    return skinned.counts;
}
} // Anonymous namespace

TEST_CASE("HEADCHI_DLSS_COUNT is off unless it is 1", "[dlss_count]") {
    REQUIRE_FALSE(Count::ParseSwitch(nullptr));
    REQUIRE_FALSE(Count::ParseSwitch(""));
    REQUIRE_FALSE(Count::ParseSwitch("0"));
    REQUIRE_FALSE(Count::ParseSwitch("2"));
    REQUIRE(Count::ParseSwitch("1"));
}

TEST_CASE("DlssCount: skinned programs are known by what they read", "[dlss_count]") {
    for (u32 influences = 1; influences <= 8; ++influences) {
        REQUIRE(Count::Influences(SkinnedProgram(influences, 6)) == influences);
        REQUIRE(Count::Influences(SkinnedProgram(influences, 7)) == influences);
    }
    const FakeInfo seven = SkinnedProgram(4, 7);
    REQUIRE(Count::BoneSlot(seven.constant_buffer_mask, seven.constant_buffer_used_sizes) == 7);
    FakeInfo camera = SkinnedProgram(4, 6);
    camera.constant_buffer_used_sizes[3] = 336;
    REQUIRE(Count::Influences(camera) == 0);
    FakeInfo unbound = SkinnedProgram(4, 6);
    unbound.constant_buffer_mask &= ~(1U << 6);
    REQUIRE(Count::Influences(unbound) == 0);
    FakeInfo weights = SkinnedProgram(3, 6);
    weights.Load(4, 4);
    REQUIRE(Count::Influences(weights) == 0);
}

TEST_CASE("DlssCount: a hash is of both parts and never 0", "[dlss_count]") {
    const std::array<u8, 4> a{1, 2, 3, 4};
    const std::array<u8, 4> b{1, 2, 3, 5};
    REQUIRE(Count::Hash(a, a) != 0);
    REQUIRE(Count::Hash(a, b) != Count::Hash(a, a));
    REQUIRE(Count::Hash(b, a) != Count::Hash(a, a));
    REQUIRE(Count::Hash(a, a) == Count::Hash(a, a));
}

TEST_CASE("DlssCount link: the draw's own pose and mesh are right", "[dlss_count]") {
    Count::Link link;
    link.Body(1, Pose(5), 5);
    link.Body(1, Pose(5), std::nullopt); // his other draws of the frame
    link.Upscaled(1, false, 0);
    link.Body(2, Pose(6), 6);
    link.Upscaled(2, true, 70);
    REQUIRE(link.counts.frames == 2);
    REQUIRE(link.counts.replayed == 1);
    REQUIRE(link.counts.right == 1);
    REQUIRE(link.counts.wrong == 0);
    REQUIRE(link.counts.unknown == 0);
    REQUIRE(link.counts.bodies == 3);
}

TEST_CASE("DlssCount link: a late pose is wrong in two frames", "[dlss_count]") {
    Count::Link link;
    link.Body(1, Pose(5), 5);
    link.Body(2, Pose(6), 7); // the replay read later bytes
    link.Upscaled(2, true, 70);
    link.Body(3, Pose(8), 8);
    link.Upscaled(3, true, 70); // its last pose is frame 2's
    link.Body(4, Pose(9), 9);
    link.Upscaled(4, true, 70);
    REQUIRE(link.counts.stale == 2);
    REQUIRE(link.counts.wrong == 2);
    REQUIRE(link.counts.right == 1);
}

// Review: mode 2 reported no missing bytes, whatever was missing.
TEST_CASE("DlssCount link: a pose that did not come is counted", "[dlss_count]") {
    Count::Link link;
    link.Body(1, Pose(5), 5);
    link.Body(2, std::nullopt, 6);
    link.Upscaled(2, true, 70);
    REQUIRE(link.counts.no_bytes == 1);
    REQUIRE(link.counts.unknown == 1);
    REQUIRE(link.counts.bodies_unread == 1);
    link.Body(3, Pose(0), 6);
    link.Upscaled(3, true, 70);
    REQUIRE(link.counts.no_bytes == 2);
    REQUIRE(link.counts.right == 0);
    REQUIRE(link.counts.wrong == 0);
}

// Review: a later body draw that cannot be read may be another figure's.
TEST_CASE("DlssCount link: an unread later draw leaves the frame open", "[dlss_count]") {
    Count::Link link;
    link.Body(1, Pose(5), 5);
    link.Body(2, Pose(6), 6);
    link.Body(2, std::nullopt, std::nullopt);
    link.Upscaled(2, true, 70);
    REQUIRE(link.counts.unknown == 1);
    REQUIRE(link.counts.no_bytes == 0);
    REQUIRE(link.counts.right == 0);
}

TEST_CASE("DlssCount link: a second figure is told by the draws' own poses", "[dlss_count]") {
    Count::Link link;
    link.Body(1, Pose(5), 5);
    link.Body(2, Pose(6), 6);
    link.Body(2, Pose(16), std::nullopt);
    link.Upscaled(2, true, 70);
    REQUIRE(link.counts.second == 1);
    REQUIRE(link.counts.wrong == 1);
}

// Review: two late reads can agree while the draw had another mesh.
TEST_CASE("DlssCount link: the mesh is compared with the draw's", "[dlss_count]") {
    Count::Link link;
    link.Body(1, Pose(5, 70), 5);
    link.Body(2, Pose(6, 70), 6);
    link.Upscaled(2, true, 71);
    REQUIRE(link.counts.mesh_late == 1);
    REQUIRE(link.counts.mesh_other == 0);
    link.Body(3, Pose(7, 71), 7);
    link.Upscaled(3, true, 71);
    REQUIRE(link.counts.mesh_late == 1);
    REQUIRE(link.counts.mesh_other == 1);
    REQUIRE(link.counts.wrong == 2);
}

TEST_CASE("DlssCount: one figure in two frames is paired", "[dlss_count]") {
    Count::Skinned skinned;
    REQUIRE(Frame(skinned, 1, {DrawOf(10, 1)}).Of(Why::Break).draws == 1); // nothing before
    const auto counts = Frame(skinned, 2, {DrawOf(10, 2), DrawOf(11, 2)});
    REQUIRE(counts.frames == 1);
    REQUIRE(counts.Of(Why::Paired).draws == 1);
    REQUIRE(counts.Of(Why::Paired).triangles == 10);
    REQUIRE(counts.Of(Why::New).draws == 1);
    REQUIRE(counts.Total().draws == 2);
    REQUIRE(counts.figures_most == 1);
}

TEST_CASE("DlssCount: a mesh drawn again by its figure counts once", "[dlss_count]") {
    Count::Skinned skinned;
    REQUIRE(skinned.Note(1, DrawOf(10, 1)));
    REQUIRE_FALSE(skinned.Note(1, DrawOf(10, 1)));
    REQUIRE(skinned.Note(1, DrawOf(10, 2)));
    REQUIRE(skinned.Note(1, DrawOf(10, 1, 901)));
}

TEST_CASE("DlssCount: several of a kind are told apart from the rest", "[dlss_count]") {
    Count::Skinned skinned;
    Frame(skinned, 1, {DrawOf(10, 1), DrawOf(10, 2), DrawOf(11, 3)});
    auto counts = Frame(skinned, 2, {DrawOf(10, 1), DrawOf(10, 2), DrawOf(11, 3)});
    REQUIRE(counts.Of(Why::Several).draws == 2);
    REQUIRE(counts.Of(Why::Paired).draws == 1);
    REQUIRE(counts.rows.size() == 2);
    REQUIRE(counts.rows[0].figures_most == 2);
    REQUIRE(counts.rows[1].figures_most == 1);
    counts = Frame(skinned, 3, {DrawOf(10, 1)}); // one went: which of the two is left?
    REQUIRE(counts.Of(Why::Several).draws == 1);
    counts = Frame(skinned, 4, {DrawOf(10, 1)});
    REQUIRE(counts.Of(Why::Paired).draws == 1);
}

TEST_CASE("DlssCount: every other reason has its own count", "[dlss_count]") {
    Count::Skinned skinned;
    Count::Draw unread = DrawOf(12, 0);
    Count::Draw instanced = DrawOf(13, 4);
    instanced.refused = Why::OtherDraw;
    Count::Draw strange = DrawOf(14, 0);
    strange.refused = Why::OtherProgram;
    Frame(skinned, 1, {DrawOf(10, 1), unread, instanced, strange});
    Count::Draw longer = DrawOf(10, 1);
    longer.kind.table = 960;
    const auto counts =
        Frame(skinned, 2, {longer, DrawOf(12, 5), instanced, strange, DrawOf(15, 6, 901)});
    REQUIRE(counts.Of(Why::OtherTable).draws == 1);
    REQUIRE(counts.Of(Why::NoPose).draws == 1); // the frame before could not be read
    REQUIRE(counts.Of(Why::OtherDraw).draws == 1);
    REQUIRE(counts.Of(Why::OtherProgram).draws == 1);
    REQUIRE(counts.other_depth == 1);
    REQUIRE(counts.Total().draws == 4);
}

// Review: frames the upscaler did not take must not be in the totals.
TEST_CASE("DlssCount: only upscaled frames are counted, the others apart", "[dlss_count]") {
    Count::Skinned skinned;
    skinned.Note(1, DrawOf(10, 1));
    skinned.End(1, SceneDepth, false, true);
    skinned.Note(2, DrawOf(10, 1)); // the upscaler is never asked
    skinned.Note(3, DrawOf(10, 1));
    skinned.End(3, SceneDepth, false, false); // asked, and it declines
    skinned.Note(4, DrawOf(10, 1));
    skinned.End(4, SceneDepth, true, true); // the frame before has no motion picture
    skinned.Note(5, DrawOf(10, 1));
    skinned.End(5, SceneDepth, false, true); // a camera cut
    skinned.Note(6, DrawOf(10, 1));
    skinned.End(6, SceneDepth, true, true);
    REQUIRE(skinned.counts.frames == 4);
    REQUIRE(skinned.counts.missed == 1);
    REQUIRE(skinned.counts.declined == 1);
    REQUIRE(skinned.counts.Seen() == 6);
    REQUIRE(skinned.counts.Total().draws == 4);
    REQUIRE(skinned.counts.Of(Why::Break).draws == 3);
    REQUIRE(skinned.counts.Of(Why::Paired).draws == 1);
}

TEST_CASE("DlssCount: a frame follows by number and camera", "[dlss_count]") {
    Count::State state;
    std::array<f32, 16> camera{};
    REQUIRE_FALSE(state.Follows(1, camera));
    state.upscaled_frame = 1;
    state.upscaled_camera = camera;
    REQUIRE(state.Follows(2, camera));
    REQUIRE_FALSE(state.Follows(3, camera));
    camera[5] = 0.01f;
    REQUIRE_FALSE(state.Follows(2, camera));
}
