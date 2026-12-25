// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// HEADCHI_DLSS_COUNT=1 (boot, default 0): counts for the log whether motion of their own for adult
// Link, enemies, villagers and Epona is worth making for DLSS and FSR. It draws nothing, copies
// nothing on the card and changes no pose, mesh or picture: Link's replay stays as it is.
//   probe: every 600th frame the skinned draws into the scene's depth, one line each, with the
//          numbers Link's replay knows a body by.
//   link:  how often young Link's replay used a pose or a mesh that was not the draw's own.
//   kinds: how many skinned draws and triangles could be paired with the frame before, and why the
//          others could not.
//
// Taken is made where the draw's packet is filled, from the bytes the draw is filled with, and goes
// with the packet: the render thread, which plays the packet later, compares against it.
// This part has no Vulkan in it, so the tests can run it.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "common/cityhash.h"
#include "common/common_types.h"

namespace VideoCommon::DlssCount {

/// `value`: the environment's, null when unset. Anything but 1 is off.
[[nodiscard]] constexpr bool ParseSwitch(const char* value) {
    return value != nullptr && std::string_view{value} == "1";
}

inline bool On() {
    static const bool on = ParseSwitch(std::getenv("HEADCHI_DLSS_COUNT"));
    return on;
}

constexpr u32 LogFrames = 600; ///< frames a set of lines is for, and between two probes
constexpr u32 ProbeLines = 300;

/// What the game's skinned programs read: the camera in uniform slot 3, the object in 4 with its
/// origin, the bones (3x4 matrices) in 6, or in 7 behind a list of objects.
constexpr u32 CameraSlot = 3;
constexpr u32 CameraBytes = 176;
constexpr u32 ObjectSlot = 4;
constexpr u32 ObjectBytes = 80;
constexpr u32 OriginOffset = 0x40;
constexpr u32 OriginBytes = 12;
constexpr u32 BoneBytes = 48;
constexpr u32 IndexedBufferBytes = 65536; ///< Info's size of a buffer read at a computed place
constexpr u32 FigureBytes = 16 * BoneBytes; ///< of the bones that tell figures apart

/// Young Link's body, as his replay knows it.
constexpr u64 BodyProgram = 0x28c6e527634f814aULL;
constexpr u32 BodyIndices = 9702;
constexpr u32 BodyTable = 13568;
constexpr u32 BodyBones = 280 * BoneBytes; ///< what the replay's pose holds
constexpr u32 BodyStride = 48;

/// The uniform slot of a skinned program's bones by its mask of slots and the bytes it reads of
/// each; 0: not one of them.
template <typename Sizes>
[[nodiscard]] constexpr u32 BoneSlot(u32 mask, const Sizes& sizes) {
    const auto size_of = [&](u32 slot) { return ((mask >> slot) & 1) != 0 ? sizes[slot] : 0U; };
    if (size_of(CameraSlot) != CameraBytes || size_of(ObjectSlot) != ObjectBytes) {
        return 0;
    }
    return size_of(7) == IndexedBufferBytes ? 7U : size_of(6) == IndexedBufferBytes ? 6U : 0U;
}

/// The bones a vertex of a skinned program has (1 to 8); 0: not one of them.
template <typename Info>
[[nodiscard]] constexpr u32 Influences(const Info& info) {
    const auto components = [&info](size_t attribute) {
        u32 mask = 0;
        for (size_t i = 0; i < 4; ++i) {
            mask |= (info.loads.Generic(attribute, i) ? 1U : 0U) << i;
        }
        return mask;
    };
    const u32 joints = components(6) | (components(7) << 4);
    const u32 weights = components(4) | (components(5) << 4);
    const u32 count = static_cast<u32>(std::popcount(joints));
    if (joints == 0 || joints != (1U << count) - 1 || components(0) == 0 ||
        BoneSlot(info.constant_buffer_mask, info.constant_buffer_used_sizes) == 0) {
        return 0;
    }
    // One bone needs no weight.
    const bool weighted = weights == joints || (count == 1 && weights == 0);
    return weighted ? count : 0;
}

/// Never 0, which stands for "not known".
[[nodiscard]] inline u64 Hash(std::span<const u8> first, std::span<const u8> second) {
    const u64 hash = Common::CityHash64WithSeed(
        reinterpret_cast<const char*>(second.data()), second.size(),
        Common::CityHash64(reinterpret_cast<const char*>(first.data()), first.size()));
    return hash != 0 ? hash : 1;
}

/// The mesh of a body as the replay holds it: indices from 0 on, and the vertices they use.
[[nodiscard]] inline u64 MeshHash(std::span<const u16> indices, std::span<const u8> vertices) {
    return Hash({reinterpret_cast<const u8*>(indices.data()), indices.size_bytes()}, vertices);
}

/// Of one draw of a skinned program, from the bytes it was filled with.
struct Taken {
    u64 figure{};            ///< hash of the place and the first bones; 0: not readable
    u64 pose{};              ///< young Link's body: hash of the place and of all the replay's bones
    u64 mesh{};              ///< young Link's body: MeshHash
    u32 table{};             ///< bytes of the bone table
    std::array<f32, 3> at{}; ///< the place and the first bone's, a hint for the probe
};
static_assert(sizeof(Taken) == 40);

/// Young Link's replay as it is, against what his draws were filled with.
class Link {
public:
    struct Counts {
        u64 bodies{};       ///< draws of his body
        u64 bodies_unread{}; ///< of these, with a pose that could not be taken at the fill
        u64 frames{};       ///< upscaled frames
        u64 replayed{};     ///< of these, with his replay in the motion picture
        u64 right{};        ///< of these, with nothing wrong and nothing unknown
        u64 wrong{};        ///< of these, with one or more of the next four
        u64 stale{};        ///< a pose of this frame or the last was not the draw's
        u64 second{};       ///< another figure had the body, now or in the last frame
        u64 mesh_late{};    ///< the mesh read for the replay was not the draw's
        u64 mesh_other{};   ///< the last frame's draw had another mesh in the same place
        u64 unknown{};      ///< of `replayed`, neither right nor wrong: something was not readable
        u64 no_bytes{};     ///< a repair that takes the pose from the packet would give these up
    };

    /// A draw of his body was played. `used`: the hash of the pose the replay took from it, when
    /// it took it from this one.
    void Body(u64 frame, const std::optional<Taken>& taken, std::optional<u64> used) {
        if (frames[current].number != frame) {
            current ^= 1;
            frames[current] = {.number = frame};
        }
        Frame& now = frames[current];
        const u64 pose = taken ? taken->pose : 0;
        ++counts.bodies;
        counts.bodies_unread += pose == 0 ? 1 : 0;
        if (used) {
            now.pose = pose == 0 ? Pose::Unknown : pose == *used ? Pose::Right : Pose::Wrong;
            now.mesh = taken ? taken->mesh : 0;
        }
        if (pose == 0) {
            now.unread = true;
        } else if (now.first == 0) {
            now.first = pose;
        } else if (now.first != pose) {
            now.second = true;
        }
    }

    /// The upscaler took the frame. `replayed`: with his replay. `mesh`: MeshHash of the one it
    /// drew (0: not to be compared).
    void Upscaled(u64 frame, bool replayed, u64 mesh) {
        ++counts.frames;
        if (!replayed) {
            return;
        }
        ++counts.replayed;
        const Frame none{};
        const Frame& now = frames[current].number == frame ? frames[current] : none;
        const Frame& before =
            frames[current ^ 1].number + 1 == frame ? frames[current ^ 1] : none;
        const bool stale = now.pose == Pose::Wrong || before.pose == Pose::Wrong;
        const bool second = now.second || before.second;
        const bool late = now.mesh != 0 && mesh != 0 && now.mesh != mesh;
        const bool other = now.mesh != 0 && before.mesh != 0 && now.mesh != before.mesh;
        const bool no_bytes = now.pose == Pose::Unknown || before.pose == Pose::Unknown;
        const bool unknown = no_bytes || now.unread || before.unread || now.mesh == 0 ||
                             before.mesh == 0 || mesh == 0;
        const bool wrong = stale || second || late || other;
        counts.stale += stale ? 1 : 0;
        counts.second += second ? 1 : 0;
        counts.mesh_late += late ? 1 : 0;
        counts.mesh_other += other ? 1 : 0;
        counts.no_bytes += no_bytes ? 1 : 0;
        counts.wrong += wrong ? 1 : 0;
        counts.unknown += !wrong && unknown ? 1 : 0;
        counts.right += !wrong && !unknown ? 1 : 0;
    }

    Counts counts; ///< since the caller cleared them

private:
    enum class Pose { Unknown, Right, Wrong };
    struct Frame {
        u64 number{~u64{0} - 1}; ///< none
        Pose pose{Pose::Unknown};
        u64 mesh{};
        u64 first{}; ///< the first pose known in the frame
        bool second{};
        bool unread{};
    };
    std::array<Frame, 2> frames{};
    u32 current{};
};

/// A mesh as the game names it. Two enemies of one kind draw the same one.
struct Mesh {
    const void* channel{};
    u64 vertices{};
    u64 indices{};
    u32 first_index{};
    u32 index_count{};
    s32 base_vertex{};
    bool operator==(const Mesh&) const = default;
};

/// What the log adds draws up by, and what Link's replay knows a body by.
struct Kind {
    u64 program{};
    u32 indices{};
    u32 table{};
    bool operator==(const Kind&) const = default;
};

enum class Why : u32 {
    Paired,       ///< one figure had the mesh now and one in the frame before
    Several,      ///< more than one had it, now or in the frame before
    New,          ///< not drawn in the frame before
    Break,        ///< the frame before was not upscaled, or the camera was cut
    OtherTable,   ///< the bone table had another size
    NoPose,       ///< place and bones could not be read at the fill, now or in the frame before
    OtherDraw,    ///< not plain indexed triangles with a vertex buffer for every input
    OtherProgram, ///< reads joints, but is not laid out as the known skinned programs
};
constexpr size_t Whys = 8;

struct Draw {
    Mesh mesh{};
    Kind kind{};
    u64 depth{};  ///< the depth image it wrote
    u64 figure{}; ///< Taken's; 0: not known
    u32 triangles{};
    Why refused{Why::Paired}; ///< OtherDraw or OtherProgram: known already when it is noted
};

struct Amount {
    u64 draws{};
    u64 triangles{};
    void Add(u32 count) {
        ++draws;
        triangles += count;
    }
};

/// The skinned draws into the scene's depth, over upscaled frames only.
class Skinned {
public:
    struct Row {
        Kind kind{};
        std::array<Amount, Whys> why{};
        u32 figures_most{}; ///< that had one mesh of the kind in one frame
    };
    struct Counts {
        u64 frames{};   ///< upscaled: all of the following is of these
        u64 declined{}; ///< the upscaler was asked and did not take the frame
        u64 missed{};   ///< frames with skinned draws that never came to the upscaler
        std::array<Amount, Whys> why{};
        u64 other_depth{}; ///< draws into a depth image of the same size that is not the scene's
        u32 draws_most{};  ///< in one frame, and different figures in one frame
        u32 figures_most{};
        u64 rows_left_out{}; ///< draws of kinds past MaxRows
        std::vector<Row> rows;

        [[nodiscard]] u64 Seen() const {
            return frames + declined + missed;
        }
        [[nodiscard]] Amount Total() const {
            Amount total{};
            for (const Amount& amount : why) {
                total.draws += amount.draws;
                total.triangles += amount.triangles;
            }
            return total;
        }
        [[nodiscard]] const Amount& Of(Why reason) const {
            return why[static_cast<size_t>(reason)];
        }
    };
    static constexpr size_t MaxRows = 128;
    static constexpr size_t MaxDraws = 4096; ///< far past any frame; more are left out and break

    /// A skinned draw was recorded. False: the same mesh of the same figure is noted already.
    bool Note(u64 frame, const Draw& draw) {
        Begin(frame);
        Frame& now = frames[current];
        if (draw.figure != 0 && std::ranges::any_of(now.draws, [&](const Draw& other) {
                return other.figure == draw.figure && other.mesh == draw.mesh &&
                       other.depth == draw.depth;
            })) {
            return false;
        }
        if (now.draws.size() >= MaxDraws) {
            now.full = true;
            return false;
        }
        now.draws.push_back(draw);
        return true;
    }

    /// Once a frame, when the upscaler was asked. `depth`: the depth image it uses. `follows`: the
    /// frame follows the last upscaled one without a camera cut.
    void End(u64 frame, u64 depth, bool follows, bool accepted) {
        Begin(frame);
        Frame& now = frames[current];
        now.ended = true;
        std::erase_if(now.draws, [&](const Draw& draw) {
            const bool other = draw.depth != depth;
            counts.other_depth += other && accepted ? 1 : 0;
            return other;
        });
        if (!accepted) {
            ++counts.declined;
            return;
        }
        now.accepted = !now.full;
        ++counts.frames;
        counts.draws_most = (std::max)(counts.draws_most, static_cast<u32>(now.draws.size()));
        std::vector<u64> figures;
        for (const Draw& draw : now.draws) {
            const Seen seen = Look(now, draw.mesh);
            const size_t why = static_cast<size_t>(Decide(draw, seen, follows));
            counts.why[why].Add(draw.triangles);
            if (Row* const row = RowOf(draw.kind)) {
                row->why[why].Add(draw.triangles);
                row->figures_most = (std::max)(row->figures_most, seen.figures);
            } else {
                ++counts.rows_left_out;
            }
            if (std::ranges::find(figures, draw.figure) == figures.end()) {
                figures.push_back(draw.figure);
            }
        }
        counts.figures_most =
            (std::max)(counts.figures_most, static_cast<u32>(figures.size()));
    }

    Counts counts; ///< since the caller cleared them

private:
    struct Frame {
        std::optional<u64> number;
        std::vector<Draw> draws;
        bool ended{};
        bool accepted{};
        bool full{};
    };
    struct Seen {
        u32 figures{};
        const Draw* last{};
    };

    void Begin(u64 frame) {
        if (frames[current].number == frame) {
            return;
        }
        if (!frames[current].ended && !frames[current].draws.empty()) {
            ++counts.missed;
        }
        current ^= 1;
        Frame& now = frames[current];
        now.number = frame;
        now.draws.clear();
        now.ended = false;
        now.accepted = false;
        now.full = false;
    }

    /// The figures that drew `mesh` into the scene's depth. A draw whose figure is not known is one
    /// of its own.
    [[nodiscard]] static Seen Look(const Frame& frame, const Mesh& mesh) {
        Seen seen{};
        for (const Draw& draw : frame.draws) {
            if (draw.mesh == mesh) {
                ++seen.figures; // Note keeps one draw a figure
                seen.last = &draw;
            }
        }
        return seen;
    }

    [[nodiscard]] Why Decide(const Draw& draw, const Seen& seen, bool follows) const {
        const Frame& now = frames[current];
        const Frame& before = frames[current ^ 1];
        if (draw.refused != Why::Paired) {
            return draw.refused;
        }
        if (draw.figure == 0) {
            return Why::NoPose;
        }
        if (seen.figures > 1) {
            return Why::Several;
        }
        if (!follows || !now.accepted || !before.accepted || !before.number ||
            *before.number + 1 != *now.number) {
            return Why::Break;
        }
        const Seen then = Look(before, draw.mesh);
        if (then.figures == 0) {
            return Why::New;
        }
        if (then.figures > 1) {
            return Why::Several;
        }
        if (then.last->figure == 0 || then.last->refused != Why::Paired) {
            return Why::NoPose;
        }
        if (then.last->kind.table != draw.kind.table) {
            return Why::OtherTable;
        }
        return Why::Paired;
    }

    [[nodiscard]] Row* RowOf(const Kind& kind) {
        const auto it = std::ranges::find(counts.rows, kind, &Row::kind);
        if (it != counts.rows.end()) {
            return &*it;
        }
        if (counts.rows.size() == MaxRows) {
            return nullptr;
        }
        return &counts.rows.emplace_back(Row{.kind = kind});
    }

    std::array<Frame, 2> frames{};
    u32 current{};
};

/// Everything the render thread keeps for the counts.
struct State {
    Skinned skinned;
    Link link;
    u32 instances{1}; ///< of the draw being prepared
    std::optional<u64> body_pose_frame; ///< the frame whose pose `link` was told about
    u64 probe_frame{};
    u32 probe_lines{};
    std::optional<u64> upscaled_frame; ///< the last one, with its camera
    std::array<f32, 16> upscaled_camera{};

    /// The upscaler's own test for keeping its history.
    [[nodiscard]] bool Follows(u64 frame, const std::array<f32, 16>& previous) const {
        return upscaled_frame && *upscaled_frame + 1 == frame &&
               std::ranges::equal(previous, upscaled_camera,
                                  [](f32 a, f32 b) { return std::abs(a - b) < 0.001f; });
    }
};

} // namespace VideoCommon::DlssCount
