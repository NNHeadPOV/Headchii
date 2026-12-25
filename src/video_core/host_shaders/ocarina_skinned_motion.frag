// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

// HEADCHI_DLSS_ACTORS: the motion of a skinned mesh, only where the game's depth shows it.

#version 450

layout(location = 0) in vec4 previous_clip;
layout(location = 1) in float unknown;
layout(location = 0) out vec2 motion;

layout(std140, binding = 1, row_major) uniform Scene {
    mat4 view_projection;
    mat4 previous_view_projection;
    vec2 extent;
    vec2 jitter;
} scene;

layout(binding = 2) uniform sampler2D scene_depth;

layout(push_constant) uniform Draw {
    uint current;
    uint previous;
    uint bones;
    uint vertices;
    uint influences;
    uint depth_tolerance;
    float most_step;
} draw;

void main() {
    // A corner without a known place last frame: the camera's motion stays.
    if (!(unknown <= 0.0)) {
        discard;
    }
    const uint expected = floatBitsToUint(texelFetch(scene_depth, ivec2(gl_FragCoord.xy), 0).r);
    const uint actual = floatBitsToUint(gl_FragCoord.z);
    if (max(expected, actual) - min(expected, actual) > draw.depth_tolerance) {
        discard;
    }
    if (!(previous_clip.w > 1e-6)) {
        discard;
    }
    const vec2 before =
        (previous_clip.xy / previous_clip.w * vec2(0.5, -0.5) + 0.5) * scene.extent;
    // From the position without the scene's jitter, as the camera's motion is.
    const vec2 displacement = before - (gl_FragCoord.xy - scene.jitter);
    if (!all(lessThanEqual(abs(displacement), vec2(65504)))) {
        discard;
    }
    motion = displacement;
}
