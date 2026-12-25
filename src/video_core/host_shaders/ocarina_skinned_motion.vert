// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// HEADCHI_DLSS_ACTORS: places a skinned mesh as the game does, with this frame's bone table and
// with last frame's (headchi_dlss_actors.h).

#version 450

// The mesh as it was copied behind this frame's draw.
layout(location = 0) in vec3 position;
layout(location = 1) in vec4 weights;
layout(location = 2) in vec4 more_weights;
layout(location = 3) in uvec4 joints;
layout(location = 4) in uvec4 more_joints;
// The mesh as it was copied behind last frame's draw.
layout(location = 5) in vec3 position_before;
layout(location = 6) in vec4 weights_before;
layout(location = 7) in vec4 more_weights_before;
layout(location = 8) in uvec4 joints_before;
layout(location = 9) in uvec4 more_joints_before;

layout(location = 0) out vec4 previous_clip; // the vertex last frame, for last frame's camera
layout(location = 1) out float unknown;      // above 0: a corner without a known place last frame

layout(std430, binding = 0, row_major) readonly buffer Tables {
    mat4x3 rows[];
} tables;

layout(std140, binding = 1, row_major) uniform Scene {
    mat4 view_projection;
    mat4 previous_view_projection;
    vec2 extent;
    vec2 jitter;
} scene;

layout(push_constant) uniform Draw {
    uint current;  // row of this frame's first bone
    uint previous; // of last frame's
    uint bones;    // of either table; the row behind them holds the object's origin
    uint vertices; // copied whole in both frames, for every input
    uint influences;
    uint depth_tolerance;
    float most_step; // no vertex moves further in a frame; 0: no limit
} draw;

vec3 origin(uint table) {
    const mat4x3 row = tables.rows[table + draw.bones];
    return vec3(row[0][0], row[1][0], row[2][0]);
}

void main() {
    // Only bytes that were copied, and only a vertex that is the same in both copies: the game can
    // put another mesh at the addresses of the last one.
    bool known = uint(gl_VertexIndex) < draw.vertices && position == position_before &&
                 weights == weights_before && more_weights == more_weights_before &&
                 joints == joints_before && more_joints == more_joints_before;
    const vec4 local = vec4(position, 1);
    vec3 now = vec3(0);
    vec3 before = vec3(0);
    for (uint i = 0u; i < draw.influences; ++i) {
        const uint joint = i < 4u ? joints[i] : more_joints[i - 4u];
        const float weight =
            draw.influences == 1u ? 1.0 : i < 4u ? weights[i] : more_weights[i - 4u];
        if (weight == 0) {
            continue;
        }
        // The rows past a table's length are not this draw's.
        if (joint >= draw.bones) {
            known = false;
            continue;
        }
        now += (tables.rows[draw.current + joint] * local) * weight;
        before += (tables.rows[draw.previous + joint] * local) * weight;
    }
    now += origin(draw.current);
    before += origin(draw.previous);
    if (draw.most_step > 0 && !(distance(now, before) <= draw.most_step)) {
        known = false;
    }
    gl_Position = scene.view_projection * vec4(now, 1);
    // Match Zelda's [-1, 1] clip depth before Vulkan rasterization.
    gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;
    previous_clip = scene.previous_view_projection * vec4(before, 1);
    unknown = known ? 0.0 : 1.0;
}
