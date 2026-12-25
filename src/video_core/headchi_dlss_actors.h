// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// HEADCHI_DLSS_ACTORS (boot; not set = 3 in Ocarina of Time with NVIDIA DLSS, 0 with everything
// else; a value that is set wins, 0 too): adult Link gets motion of his own for DLSS and FSR, as
// young Link's body has it. With it come what he holds and wears, and the parts of young Link his
// own replay leaves out (that replay stays, and is drawn after this one).
//   0: as before.
//   1: on.
//   2: count only. The same planning runs, nothing is recorded for the card, the picture is made as
//      at 0. The log says what 1 would have copied and drawn.
//   3: on for every figure: enemies, villagers and Epona too.
//   4: count only, for 3.
//
// How a draw's data is known to be its own: the render thread notes a skinned draw that writes the
// scene depth once it is recorded. When the render pass with the draw ends, the card copies the
// draw's bone table, object position, indices and vertices to buffers of this switch, right behind
// the pass in the same command buffer. Nothing can write the originals in between (no copy, fill or
// dispatch is allowed inside a pass, an upload is moved ahead only of draws that do not use the
// range, and the copies wait for the writes of every stage: SkinnedCopyWait), and nothing but this
// switch writes the copies. The replay reads the copies alone.
//
// How the mesh of the frame before is known to be the same: the game's addresses only name the
// draw to compare with. Last frame's vertices are kept as well as this frame's, and the vertex
// program compares the two copies, corner by corner: place, weights and joints. A triangle with one
// corner that differs keeps the camera's motion.
//
// How a figure is known to be the same: the game does not name figures, so a mesh is paired only
// when one figure had it in this frame and one in the frame before, not more than MostStep away.
// At 3 several figures of one mesh are told apart by their places: a figure is paired when one
// figure alone of the frame before was within CrowdStep of it, and no other of this frame is within
// CrowdStep of that one. So no two figures get one earlier figure. Whatever is not clear keeps the
// camera's motion for the frame. As long as no figure moves more than CrowdStep in a frame, a wrong
// pair needs one to go and another to come within CrowdStep in the same frame. The vertex program
// refuses every vertex that would move more than CrowdStep, so even then no motion is longer.
// This part has no Vulkan in it, so the tests can run it.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon::DlssActors {

enum class Switch { Off, On, Count, Everyone, CountEveryone };

/// `value`: the environment's, null when unset. Anything but 1 to 4 is off.
constexpr Switch ParseSwitch(const char* value) {
    if (value == nullptr) {
        return Switch::Off;
    }
    const std::string_view text{value};
    return text == "1"   ? Switch::On
           : text == "2" ? Switch::Count
           : text == "3" ? Switch::Everyone
           : text == "4" ? Switch::CountEveryone
                         : Switch::Off;
}
/// Whether the card copies and draws, and whether every figure is taken.
constexpr bool Records(Switch mode) {
    return mode == Switch::On || mode == Switch::Everyone;
}
constexpr bool TakesEveryone(Switch mode) {
    return mode == Switch::Everyone || mode == Switch::CountEveryone;
}

/// The mode of a session. Not set (null or empty): 3 when `ocarina_dlss`, else off.
constexpr Switch Choose(const char* value, bool ocarina_dlss) {
    if (value == nullptr || value[0] == '\0') {
        return ocarina_dlss ? Switch::Everyone : Switch::Off;
    }
    return ParseSwitch(value);
}

inline std::atomic<Switch> g_mode{Switch::Off};

/// Once a session, when the rasterizer is made and before any draw. `ocarina_dlss`: Ocarina of Time
/// runs with NVIDIA DLSS as its upscaler.
inline Switch Settle(bool ocarina_dlss) {
    const Switch mode = Choose(std::getenv("HEADCHI_DLSS_ACTORS"), ocarina_dlss);
    g_mode.store(mode, std::memory_order_relaxed);
    return mode;
}

/// What Settle chose, on any thread. Off before it.
inline Switch Mode() {
    return g_mode.load(std::memory_order_relaxed);
}

constexpr u32 MaxDraws = 256; ///< skinned meshes noted a frame

/// A bone is a 3x4 matrix, a row of the tables' buffer. A table is followed by a row with the
/// object's origin.
constexpr u32 BoneBytes = 48;
constexpr u32 MostBones = 343;
constexpr u32 FrameRows = 96 * 1024;                      ///< of one frame
constexpr u64 TablesBytes = u64{FrameRows} * BoneBytes * 2; ///< of this frame and the last
constexpr u64 FrameMeshBytes = 16ULL << 20;               ///< vertices and indices of one frame
constexpr u64 MeshesBytes = FrameMeshBytes * 2;
constexpr u64 MaxRangeBytes = 2ULL << 20; ///< one vertex or index buffer of a mesh

/// What the game's skinned programs read. All 406 of the prepared shader file place a vertex by
/// projection * (view * (bones * vertex) + view * origin); about 20 move it a little further (a
/// wave), which the replay's depth test then leaves to the camera's motion.
constexpr u32 CameraSlot = 3;
constexpr u32 CameraBytes = 176;
constexpr u32 ObjectSlot = 4;
constexpr u32 ObjectBytes = 80;
constexpr u32 OriginOffset = 0x40;
constexpr u32 OriginBytes = 12;
constexpr u32 IndexedBufferBytes = 65536; ///< Info's size of a buffer read at a computed place

/// Link by the bytes of his bone tables. Measured in the field and in fights (HEADCHI_DLSS_COUNT):
/// adult Link is drawn with two whole skeletons at one place, and what he holds and wears with
/// tables of 1 to 16 bones, all within 5 m of him. Young Link's body has the first one's size.
constexpr u32 LinkTable = 13568;
constexpr u32 LinkSecondTable = 5632;
constexpr u32 LinkThingTable = 1024; ///< at most
constexpr f32 LinkReach = 6.0f;      ///< in the game's unit, a metre
/// A figure that is further from its last place is taken for another one (one went and one of its
/// kind came), or was put there: its pixels keep the camera's motion for the frame.
constexpr f32 MostStep = 2.0f;
/// The same where several figures have the mesh: every one within it could be the right one.
constexpr f32 CrowdStep = 0.5f;

struct Skin {
    u32 bone_slot;  ///< uniform slot of the bone table: 6, or 7 in programs with a list of objects
    u32 influences; ///< bones a vertex: 1 to 8
    bool operator==(const Skin&) const = default;
};

/// Whether a vertex program (its Shader::Info) is one of the game's skinned ones.
template <typename Info>
[[nodiscard]] constexpr std::optional<Skin> SkinOf(const Info& info) {
    const auto components = [&info](size_t attribute) {
        u32 mask = 0;
        for (size_t i = 0; i < 4; ++i) {
            mask |= (info.loads.Generic(attribute, i) ? 1U : 0U) << i;
        }
        return mask;
    };
    // Nearly every other program stops at the first test: no joints.
    const u32 joints = components(6);
    if (joints == 0) {
        return std::nullopt;
    }
    const auto size_of = [&info](u32 slot) {
        return ((info.constant_buffer_mask >> slot) & 1) != 0 ? info.constant_buffer_used_sizes[slot]
                                                             : 0U;
    };
    if (size_of(CameraSlot) != CameraBytes || size_of(ObjectSlot) != ObjectBytes) {
        return std::nullopt;
    }
    const u32 bone_slot = size_of(7) == IndexedBufferBytes   ? 7U
                          : size_of(6) == IndexedBufferBytes ? 6U
                                                             : 0U;
    if (bone_slot == 0 || components(0) == 0) {
        return std::nullopt;
    }
    // Joints and weights fill their components from the first on, the second four after the first.
    const u32 all_joints = joints | (components(7) << 4);
    const u32 all_weights = components(4) | (components(5) << 4);
    const u32 influences = static_cast<u32>(std::popcount(all_joints));
    if (all_joints != (1U << influences) - 1) {
        return std::nullopt;
    }
    // One bone needs no weight.
    if (all_weights != all_joints && !(influences == 1 && all_weights == 0)) {
        return std::nullopt;
    }
    return Skin{bone_slot, influences};
}

/// The place of uniform slot `slot` among the descriptors of the first stage, in
/// DescriptorLayoutBuilder's order (constant buffers come first).
template <typename Info>
[[nodiscard]] constexpr std::optional<size_t> UniformEntry(const Info& info, u32 slot) {
    size_t at = 0;
    for (const auto& desc : info.constant_buffer_descriptors) {
        if (desc.index == slot && desc.count == 1) {
            return at;
        }
        at += desc.count;
    }
    return std::nullopt;
}

/// The descriptors all stages of a pipeline need: another number means the queue holds another
/// draw's.
template <typename Stages>
[[nodiscard]] constexpr size_t DescriptorTotal(const Stages& stages) {
    size_t total = 0;
    const auto add = [&total](const auto& descriptors) {
        for (const auto& desc : descriptors) {
            total += desc.count;
        }
    };
    for (const auto& info : stages) {
        add(info.constant_buffer_descriptors);
        add(info.storage_buffers_descriptors);
        add(info.texture_buffer_descriptors);
        add(info.image_buffer_descriptors);
        add(info.texture_descriptors);
        add(info.image_descriptors);
    }
    return total;
}

/// The vertices that lie whole inside a bound range, for an input of `bytes` bytes at `offset` in
/// each vertex.
[[nodiscard]] constexpr u32 VerticesIn(u64 range, u32 stride, u32 offset, u32 bytes) {
    if (stride == 0 || range < u64{offset} + bytes) {
        return 0;
    }
    return static_cast<u32>((std::min<u64>)((range - offset - bytes) / stride + 1, 0xffffffff));
}

/// A mesh as the game names it. Two enemies of one kind draw the same one, and the game may put
/// another mesh in its place: the names find the draw to compare with, no more.
struct Mesh {
    const void* channel{};
    u64 vertices{};
    u64 indices{};
    u32 first_index{};
    u32 index_count{};
    s32 base_vertex{};
    bool operator==(const Mesh&) const = default;
};

/// A part of a host buffer.
struct Range {
    u64 buffer{};
    u64 offset{};
    u64 bytes{};
    bool operator==(const Range&) const = default;
};

/// Vertex inputs of one frame: place, weights 0-3 and 4-7, joints 0-3 and 4-7
/// (ocarina_skinned_motion.vert takes them twice, of this frame and of the last).
constexpr size_t Inputs = 5;
constexpr size_t Ranges = Inputs + 1; ///< and the indices

/// How a draw reads its copied ranges.
struct Layout {
    u32 index_type{}; ///< VkIndexType
    u32 influences{};
    u32 vertices{}; ///< that lie whole in every input's range
    std::array<u32, Inputs> offsets{}; ///< of the input in a vertex
    std::array<u32, Inputs> strides{};
    std::array<u32, Inputs> formats{}; ///< VkFormat
};

/// What a skinned draw was recorded with.
struct Draw {
    Mesh mesh{};
    u64 depth{};      ///< the depth image it wrote
    bool known{true}; ///< false: only the mesh is known, not the figure or its data
    u64 figure{};     ///< the same for all draws of a figure in a frame (DlssCount::Taken)
    u32 table{};      ///< bytes of the bone table as the game bound it
    std::array<f32, 3> place{};
    Layout layout{};
    Range bones{}; ///< whole bones
    Range origin{};
    std::array<Range, Ranges> ranges{};
};

struct Copy {
    Range from{};
    u64 to{};
    bool table{}; ///< to the bone tables, not to the meshes
    bool operator==(const Copy&) const = default;
};

enum class Doubt {
    None,          ///< one figure now, one in the frame before
    NotLink,       ///< not near Link
    Unknown,       ///< this draw's or the last one's data could not be taken
    Reset,         ///< the frame does not follow the last one, or the camera was cut
    Overflow,      ///< the list was full in this frame or the last: figures are missing in it
    NoHistory,     ///< not drawn in the frame before
    SeveralBefore, ///< more than one figure had it in the frame before (at 3: one without a place)
    SeveralNow,    ///< more than one figure has it now (at 3: one without a place)
    Unclear,       ///< several figures have it, and more than one could be this one
    TooFar,        ///< more than MostStep from its last place, or CrowdStep among several
    OtherShape,    ///< another size of the bone table, or another number of bones a vertex
    NotCopied,     ///< its data was not copied, now or in the frame before
};
constexpr size_t Doubts = 12;

/// Which copies the card makes at the end of each render pass, and which draws of the frame are
/// drawn again from them. Both modes run this; at 2 nothing is recorded with the answers.
class Planner {
public:
    struct Kept {
        Draw draw{};
        bool copied{};    ///< all of it: the table to `row`, vertices and indices to `at`
        bool scene{true}; ///< it wrote the depth the upscaler uses
        u32 row{};        ///< of the first bone in the tables' buffer; the origin is behind them
        std::array<u64, Ranges> at{};
        Doubt doubt{Doubt::Unknown}; ///< after Pair
        u32 before{};                ///< after Pair without doubt: last frame's draw (Previous)
        bool by_place{};             ///< after Pair: several figures have the mesh
    };
    enum class Noted { New, Again, Full };

    /// `everyone_`: every figure is taken, else Link and what he has.
    explicit Planner(bool everyone_ = false) : everyone{everyone_} {}

    /// Whether a draw with a bone table of this size is to be noted.
    [[nodiscard]] bool Notes(u32 table) const noexcept {
        return everyone || Takes(table);
    }

    /// Whether a bone table of this size could be Link's. A draw with another one need not be
    /// noted: no mesh of his is drawn with two sizes.
    [[nodiscard]] static constexpr bool Takes(u32 table) noexcept {
        return table == LinkTable || table == LinkSecondTable || table <= LinkThingTable;
    }

    /// A draw that was just recorded in the open render pass. New: it is Draws().back().
    Noted Note(u64 frame, const Draw& draw) {
        Begin(frame);
        Frame& now = Now();
        // The pass is still open: what it reads does not change, so the same places are the same
        // data.
        for (size_t i = now.passed; i < now.draws.size(); ++i) {
            const Draw& other = now.draws[i].draw;
            if (draw.known && other.known && other.mesh == draw.mesh && other.bones == draw.bones &&
                other.origin == draw.origin && other.figure == draw.figure) {
                return Noted::Again;
            }
        }
        if (now.draws.size() == MaxDraws) {
            now.overflow = true;
            return Noted::Full;
        }
        now.draws.push_back({.draw = draw});
        return Noted::New;
    }

    /// A skinned draw whose mesh is not known either.
    void NoteLost(u64 frame) {
        Begin(frame);
        Now().overflow = true;
    }

    /// The render pass ended: the copies to record now. Valid until the next call.
    std::span<const Copy> EndPass() {
        copies.clear();
        pass_tables.clear();
        pass_ranges.clear();
        Frame& now = Now();
        for (size_t i = now.passed; i < now.draws.size(); ++i) {
            Kept& kept = now.draws[i];
            if (kept.draw.known && Wanted(kept.draw)) {
                kept.copied = CopyDraw(now, kept);
            }
        }
        now.passed = now.draws.size();
        for (const Copy& copy : copies) {
            (copy.table ? table_bytes : mesh_bytes) += copy.from.bytes;
        }
        return copies;
    }

    /// Once a frame, after the scene's passes: decides for each draw. `depth`: the depth image the
    /// upscaler uses. `follows`: the frame follows the last upscaled one without a camera cut.
    void Pair(u64 frame, u64 depth, bool follows) {
        Begin(frame);
        Frame& now = Now();
        for (Kept& kept : now.draws) {
            kept.scene = kept.draw.depth == depth;
        }
        now.paired = true;
        for (Kept& kept : now.draws) {
            kept.doubt = Decide(kept, follows);
        }
    }

    [[nodiscard]] std::span<const Kept> Draws() const noexcept {
        return {frames[current].draws};
    }
    /// The draw of the last frame a draw without doubt is paired with. Its copies are still there:
    /// a frame writes only its own half of the buffers.
    [[nodiscard]] const Kept& Previous(const Kept& kept) const {
        return Before().draws[kept.before];
    }

    u64 table_bytes{}; ///< planned by EndPass since the caller cleared them
    u64 mesh_bytes{};

private:
    struct Frame {
        std::optional<u64> number;
        std::vector<Kept> draws;
        size_t passed{}; ///< draws whose pass has ended
        u32 rows{};      ///< used of FrameRows
        u64 mesh_end{};  ///< used of FrameMeshBytes
        bool overflow{};
        bool paired{};   ///< Pair ran: `scene` is known
    };
    struct Seen {
        u32 figures{};
        const Kept* last{};
    };
    struct PlacedTable {
        Range bones{};
        Range origin{};
        u32 row{};
    };
    struct Placed {
        Range from{};
        u64 at{};
    };

    [[nodiscard]] Frame& Now() noexcept {
        return frames[current];
    }
    [[nodiscard]] const Frame& Before() const noexcept {
        return frames[current ^ 1];
    }

    void Begin(u64 frame) {
        if (Now().number == frame) {
            return;
        }
        current ^= 1;
        Frame& now = Now();
        now.number = frame;
        now.draws.clear();
        now.passed = 0;
        now.rows = 0;
        now.mesh_end = 0;
        now.overflow = false;
        now.paired = false;
    }

    /// Whether a draw is Link's or of something at his place. He is looked for in this frame's
    /// passes so far, then in the last frame.
    [[nodiscard]] bool Wanted(const Draw& draw) const {
        if (everyone || draw.table == LinkTable) {
            return true;
        }
        if (!Takes(draw.table)) {
            return false;
        }
        bool found = false;
        for (const Frame* const frame : {&frames[current], &Before()}) {
            for (const Kept& link : frame->draws) {
                if (!link.draw.known || link.draw.table != LinkTable) {
                    continue;
                }
                found = true;
                if (DistanceSquared(link.draw.place, draw.place) <= LinkReach * LinkReach) {
                    return true;
                }
            }
            if (found) {
                return false;
            }
        }
        return false;
    }

    [[nodiscard]] static f32 DistanceSquared(const std::array<f32, 3>& a,
                                             const std::array<f32, 3>& b) noexcept {
        f32 sum = 0;
        for (size_t i = 0; i < 3; ++i) {
            sum += (a[i] - b[i]) * (a[i] - b[i]);
        }
        return sum;
    }

    /// All of a draw's data or none. Two passes may have different data in one place, so a range is
    /// known again only within its pass.
    bool CopyDraw(Frame& now, Kept& kept) {
        const size_t copies_before = copies.size();
        const size_t ranges_before = pass_ranges.size();
        const size_t tables_before = pass_tables.size();
        const u64 end_before = now.mesh_end;
        const u32 rows_before = now.rows;
        if (CopyTable(now, kept) && CopyMesh(now, kept)) {
            return true;
        }
        copies.resize(copies_before);
        pass_ranges.resize(ranges_before);
        pass_tables.resize(tables_before);
        now.mesh_end = end_before;
        now.rows = rows_before;
        return false;
    }

    bool CopyTable(Frame& now, Kept& kept) {
        const Draw& draw = kept.draw;
        const auto same = std::ranges::find_if(pass_tables, [&](const PlacedTable& placed) {
            return placed.bones == draw.bones && placed.origin == draw.origin;
        });
        if (same != pass_tables.end()) {
            kept.row = same->row;
            return true;
        }
        const u64 bones = draw.bones.bytes / BoneBytes;
        if (bones == 0 || bones > MostBones || draw.bones.bytes % BoneBytes != 0 ||
            draw.origin.bytes != OriginBytes || now.rows + bones + 1 > FrameRows) {
            return false;
        }
        kept.row = current * FrameRows + now.rows;
        now.rows += static_cast<u32>(bones) + 1;
        copies.push_back({draw.bones, u64{kept.row} * BoneBytes, true});
        copies.push_back({draw.origin, (u64{kept.row} + bones) * BoneBytes, true});
        pass_tables.push_back({draw.bones, draw.origin, kept.row});
        return true;
    }

    bool CopyMesh(Frame& now, Kept& kept) {
        for (size_t i = 0; i < Ranges; ++i) {
            const Range& range = kept.draw.ranges[i];
            const auto same = std::ranges::find_if(
                pass_ranges, [&](const Placed& placed) { return placed.from == range; });
            if (same != pass_ranges.end()) {
                kept.at[i] = same->at;
                continue;
            }
            const u64 start = (now.mesh_end + 15) & ~u64{15};
            if (range.bytes == 0 || range.bytes > MaxRangeBytes ||
                start + range.bytes > FrameMeshBytes) {
                return false;
            }
            const u64 at = current * FrameMeshBytes + start;
            copies.push_back({range, at, false});
            pass_ranges.push_back({range, at});
            kept.at[i] = at;
            now.mesh_end = start + range.bytes;
        }
        return true;
    }

    /// The figures that drew `mesh` into the scene's depth. A draw without a known figure is one
    /// of its own.
    [[nodiscard]] static Seen Look(const Frame& frame, const Mesh& mesh) {
        Seen seen{};
        for (const Kept& kept : frame.draws) {
            if (!kept.scene || !(kept.draw.mesh == mesh)) {
                continue;
            }
            if (seen.last != nullptr && kept.draw.known && seen.last->draw.known &&
                kept.draw.figure == seen.last->draw.figure) {
                continue; // drawn in two passes
            }
            ++seen.figures;
            seen.last = &kept;
        }
        return seen;
    }

    [[nodiscard]] Doubt Decide(Kept& kept, bool follows) const {
        const Frame& now = frames[current];
        const Frame& before = Before();
        if (!kept.scene || !kept.draw.known) {
            return Doubt::Unknown;
        }
        if (!Wanted(kept.draw)) {
            return Doubt::NotLink;
        }
        if (!follows || !before.paired || !before.number || *before.number + 1 != *now.number) {
            return Doubt::Reset;
        }
        if (now.overflow || before.overflow) {
            return Doubt::Overflow;
        }
        const Seen then = Look(before, kept.draw.mesh);
        if (then.figures == 0) {
            return Doubt::NoHistory;
        }
        const bool several_now = Look(now, kept.draw.mesh).figures != 1;
        if (everyone && (then.figures > 1 || several_now)) {
            return DecideByPlace(kept);
        }
        if (then.figures > 1) {
            return Doubt::SeveralBefore;
        }
        if (several_now) {
            return Doubt::SeveralNow;
        }
        return Take(kept, *then.last, MostStep);
    }

    /// Several figures have the mesh, now or in the frame before.
    [[nodiscard]] Doubt DecideByPlace(Kept& kept) const {
        kept.by_place = true;
        const auto has_mesh = [&kept](const Kept& other) {
            return other.scene && other.draw.mesh == kept.draw.mesh;
        };
        // A place that is not a number could be anywhere.
        const auto out_of_reach = [](const Draw& a, const Draw& b) {
            return DistanceSquared(a.place, b.place) > CrowdStep * CrowdStep;
        };
        // One without a place could be the right one.
        const Kept* last = nullptr;
        bool several = false;
        for (const Kept& other : Before().draws) {
            if (!has_mesh(other)) {
                continue;
            }
            if (!other.draw.known) {
                return Doubt::SeveralBefore;
            }
            if (out_of_reach(other.draw, kept.draw)) {
                continue;
            }
            several |= last != nullptr && other.draw.figure != last->draw.figure;
            last = &other;
        }
        if (several) {
            return Doubt::Unclear;
        }
        if (last == nullptr) {
            return Doubt::TooFar;
        }
        for (const Kept& other : frames[current].draws) {
            if (!has_mesh(other)) {
                continue;
            }
            if (!other.draw.known) {
                return Doubt::SeveralNow;
            }
            if (other.draw.figure != kept.draw.figure && !out_of_reach(other.draw, last->draw)) {
                return Doubt::Unclear;
            }
        }
        return Take(kept, *last, CrowdStep);
    }

    /// `last` is the same figure's draw of the frame before, when it is not more than `most` away:
    /// whether both can be drawn from.
    [[nodiscard]] Doubt Take(Kept& kept, const Kept& last, f32 most) const {
        if (!last.draw.known) {
            return Doubt::Unknown;
        }
        if (last.draw.table != kept.draw.table ||
            last.draw.bones.bytes != kept.draw.bones.bytes ||
            last.draw.layout.influences != kept.draw.layout.influences) {
            return Doubt::OtherShape;
        }
        // Not a number is too far as well.
        if (!(DistanceSquared(last.draw.place, kept.draw.place) <= most * most)) {
            return Doubt::TooFar;
        }
        if (!kept.copied || !last.copied) {
            return Doubt::NotCopied;
        }
        kept.before = static_cast<u32>(&last - Before().draws.data());
        return Doubt::None;
    }

    const bool everyone;
    std::array<Frame, 2> frames{};
    u32 current{};
    std::vector<Copy> copies;
    std::vector<PlacedTable> pass_tables;
    std::vector<Placed> pass_ranges;
};

/// Counts for the log, over the frames since the last line.
struct Counters {
    u64 frames{};
    u64 declined{};    ///< frames the upscaler did not take: nothing drawn again
    u64 draws{};       ///< skinned draws into the scene's depth, each mesh and figure once a pass
    u64 again{};       ///< of `draws`, drawn again
    u64 again_triangles{};
    u64 by_place{};           ///< of `draws`: several figures had the mesh
    u64 again_by_place{};     ///< of these, drawn again
    std::array<u64, Doubts> doubts{};
    u64 other_depth{};  ///< wrote a depth image of the same size that is not the scene's
    u64 other_layout{}; ///< vertex input this replay does not take
    u64 other_table{};  ///< bone table or position not bound as expected
    u64 other_figure{}; ///< place and bones could not be read when the draw was filled

    /// `recorded`: the upscaler took the frame, so at 1 the draws without doubt were recorded.
    void Add(const Planner& planner, bool recorded) {
        ++frames;
        declined += recorded ? 0 : 1;
        for (const Planner::Kept& kept : planner.Draws()) {
            if (!kept.scene) {
                ++other_depth;
                continue;
            }
            ++draws;
            by_place += kept.by_place ? 1 : 0;
            if (kept.doubt != Doubt::None) {
                ++doubts[static_cast<size_t>(kept.doubt)];
            } else if (recorded) {
                ++again;
                again_by_place += kept.by_place ? 1 : 0;
                again_triangles += kept.draw.mesh.index_count / 3;
            }
        }
    }
    [[nodiscard]] u64 Of(Doubt doubt) const {
        return doubts[static_cast<size_t>(doubt)];
    }
};

} // namespace VideoCommon::DlssActors
