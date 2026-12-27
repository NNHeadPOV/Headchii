// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <unordered_map>
#include <utility>

#include "common/cityhash.h"
#include "common/common_types.h"
#include "video_core/nvn/record.h"

namespace Vulkan::Nvn {

struct DrawShape {
    enum Kind : u64 { None, Arrays, Indexed, Mesh };

    std::array<u64, 9> words{};

    [[nodiscard]] static constexpr u64 Pair(u32 low, u32 high) {
        return u64{low} | u64{high} << 32;
    }

    [[nodiscard]] static constexpr DrawShape Of(const VideoCommon::Nvn::DrawPayload& p,
                                                u64 first_stream) {
        return {{Arrays, first_stream, p.indirect, p.count_address, Pair(p.mode, p.count),
                 Pair(static_cast<u32>(p.first), p.base_instance), p.instance_count}};
    }

    [[nodiscard]] static constexpr DrawShape Of(const VideoCommon::Nvn::DrawIndexedPayload& p) {
        return {{Indexed, p.index_address, p.indirect, p.count_address, Pair(p.mode, p.count),
                 Pair(static_cast<u32>(p.base_vertex), p.base_instance),
                 Pair(p.instance_count, p.index_type)}};
    }

    [[nodiscard]] static constexpr DrawShape Of(const VideoCommon::Nvn::DrawMeshTasksPayload& p) {
        return {{Mesh, p.first, p.indirect, p.count_address, Pair(p.dims, p.x), Pair(p.y, p.z)}};
    }

    [[nodiscard]] constexpr bool Known() const {
        return words[0] != None;
    }

    [[nodiscard]] u64 Key(u32 depth_width, u32 depth_height) const {
        DrawShape shape = *this;
        shape.words[7] = Pair(depth_width, depth_height);
        return Common::CityHash64(reinterpret_cast<const char*>(shape.words.data()),
                                  sizeof(shape.words));
    }
};

struct DepthGroups {
    u64 mesh{};
    u64 program{};

    [[nodiscard]] static DepthGroups Of(const DrawShape& shape, u64 program, u32 depth_width,
                                        u32 depth_height) {
        const std::array<u64, 4> whole{program, DrawShape::Pair(depth_width, depth_height)};
        const std::array<u64, 4> part{whole[0], whole[1], shape.words[0], shape.words[1]};
        return {HashWords(part), HashWords(whole)};
    }

private:
    [[nodiscard]] static u64 HashWords(const std::array<u64, 4>& words) {
        return Common::CityHash64(reinterpret_cast<const char*>(words.data()), sizeof(words));
    }
};

class AbsentShapes {
public:
    enum class Partner { LeftOut, Drawn, Unknown };

    void Hide(u64 shape, u64 frame) {
        hidden[shape] = frame;
        watched_until = frame + FRAMES_WATCHED;
    }

    [[nodiscard]] bool Hides(u64 shape, u64 frame) const {
        const auto it = hidden.find(shape);
        return it != hidden.end() && Within(it->second, frame, 1);
    }

    void NoteReady(u64 shape, u64 frame) {
        ready[shape] = frame;
    }

    [[nodiscard]] bool HidesGroups(u64 frame) const {
        return std::ranges::any_of(hidden_groups, [&](const auto& entry) {
            return Within(entry.second, frame, 1);
        });
    }

    [[nodiscard]] u64 HiddenGroup(u64 shape, const DepthGroups& groups, u64 frame) const {
        const auto known = ready.find(shape);
        if (known != ready.end() && Within(known->second, frame, 1)) {
            return 0;
        }
        for (const u64 group : {groups.mesh, groups.program}) {
            const auto it = hidden_groups.find(group);
            if (it != hidden_groups.end() && Within(it->second, frame, 1)) {
                return group;
            }
        }
        return 0;
    }

    void NoteDepthPass(u64 shape, u64 frame, bool left_out, const DepthGroups& groups = {},
                       u64 hidden_group = 0) {
        Prune(frame);
        depth_passes[shape] = {frame, left_out, groups, hidden_group};
    }

    [[nodiscard]] Partner DepthPassOf(u64 shape, u64 frame) const {
        const auto it = depth_passes.find(shape);
        if (it == depth_passes.end() || !Within(it->second.frame, frame, 1)) {
            return Partner::Unknown;
        }
        return it->second.left_out ? Partner::LeftOut : Partner::Drawn;
    }

    void NoteLeftOut(u64 shape, u64 pipeline, u64 frame) {
        Hide(shape, frame);
        missed[pipeline] = frame;
        const auto pass = depth_passes.find(shape);
        if (pass == depth_passes.end() || !Within(pass->second.frame, frame, 1)) {
            return;
        }
        if (pass->second.left_out) {
            if (pass->second.hidden_group != 0) {
                hidden_groups[pass->second.hidden_group] = frame;
            }
            return;
        }
        OpenRun& run = open_runs[pipeline];
        if (run.frame != frame) {
            run.frames = run.frames != 0 && Within(run.frame, frame, 1) ? run.frames + 1 : 1;
            run.frame = frame;
        }
        if (run.frames > OPEN_FRAMES) {
            hidden_groups[pass->second.groups.program] = frame;
        } else if (run.frames == OPEN_FRAMES) {
            hidden_groups[pass->second.groups.mesh] = frame;
        }
    }

    [[nodiscard]] bool MissedLately(u64 pipeline, u64 frame) const {
        const auto it = missed.find(pipeline);
        return it != missed.end() && Within(it->second, frame, 1);
    }

    [[nodiscard]] bool Watches(u64 frame) const {
        return frame <= watched_until;
    }

private:
    struct DepthPass {
        u64 frame{};
        bool left_out{};
        DepthGroups groups;
        u64 hidden_group{};
    };
    struct OpenRun {
        u64 frame{};
        u32 frames{};
    };

    static constexpr u32 OPEN_FRAMES = 2;
    static constexpr u64 FRAMES_WATCHED = 3;
    static constexpr u64 FRAMES_BETWEEN_PRUNES = 60;

    [[nodiscard]] static constexpr bool Within(u64 noted, u64 frame, u64 frames) {
        return frame >= noted && frame - noted <= frames;
    }

    void Prune(u64 frame) {
        if (Within(pruned, frame, FRAMES_BETWEEN_PRUNES)) {
            return;
        }
        pruned = frame;
        const auto old_frame = [&](const auto& entry) { return !Within(entry.second, frame, 1); };
        std::erase_if(hidden, old_frame);
        std::erase_if(missed, old_frame);
        std::erase_if(ready, old_frame);
        std::erase_if(hidden_groups, old_frame);
        const auto old_entry = [&](const auto& entry) {
            return !Within(entry.second.frame, frame, 1);
        };
        std::erase_if(depth_passes, old_entry);
        std::erase_if(open_runs, old_entry);
    }

    std::unordered_map<u64, u64> hidden;
    std::unordered_map<u64, u64> missed;
    std::unordered_map<u64, u64> ready;
    std::unordered_map<u64, u64> hidden_groups;
    std::unordered_map<u64, OpenRun> open_runs;
    std::unordered_map<u64, DepthPass> depth_passes;
    u64 watched_until{};
    u64 pruned{};
};

[[nodiscard]] constexpr const char* PartnerName(AbsentShapes::Partner partner) {
    switch (partner) {
    case AbsentShapes::Partner::LeftOut:
        return "its depth pass was left out";
    case AbsentShapes::Partner::Drawn:
        return "its depth pass was drawn";
    case AbsentShapes::Partner::Unknown:
        return "no depth pass of its shape found";
    }
    return "";
}

}
