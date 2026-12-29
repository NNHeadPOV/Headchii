// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450 core
#extension GL_ARB_shader_stencil_export : require

layout(binding = 0) uniform sampler2DMS depth_tex;
layout(binding = 1) uniform usampler2DMS stencil_tex;

layout(location = 0) in vec2 texcoord;

void main() {
    // At the pixel centre: gl_SampleID lets the driver interpolate at each sample, which can land on
    // the next texel when the scale is not a whole number.
    const ivec2 coord = ivec2(interpolateAtOffset(texcoord, vec2(0.0)));
    gl_FragDepth = texelFetch(depth_tex, coord, gl_SampleID).r;
    gl_FragStencilRefARB = int(texelFetch(stencil_tex, coord, gl_SampleID).r);
}
