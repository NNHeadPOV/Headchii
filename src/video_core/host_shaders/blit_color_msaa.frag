// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450 core

layout(binding = 0) uniform sampler2DMS tex;

layout(location = 0) in vec2 texcoord;
layout(location = 0) out vec4 color;

void main() {
    // At the pixel centre: gl_SampleID lets the driver interpolate at each sample, which can land on
    // the next texel when the scale is not a whole number.
    const ivec2 coord = ivec2(interpolateAtOffset(texcoord, vec2(0.0)));
    color = texelFetch(tex, coord, gl_SampleID);
}
