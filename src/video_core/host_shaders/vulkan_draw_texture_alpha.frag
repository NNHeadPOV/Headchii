// SPDX-FileCopyrightText: Copyright 2026 the ScarletNX contributors
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from ScarletNX src/nx/gpu/vk/draw_texture_shader.c at e1ceb819bd2b48d11322bafc7852584c6c0a5c84
// VkCompareOp test adapted from Eglantine blit_color_float.frag at 556ca226d8 (kraibse).

#version 450

layout(binding = 0) uniform sampler2D tex;
layout(location = 0) in vec2 texcoord;
layout(location = 0) out vec4 color;
layout(push_constant) uniform AlphaTest {
    layout(offset = 16) uint compare;
    float reference;
};

bool AlphaPasses(float alpha) {
    switch (compare) {
    case 0: return false;
    case 1: return alpha < reference;
    case 2: return alpha == reference;
    case 3: return alpha <= reference;
    case 4: return alpha > reference;
    case 5: return alpha != reference;
    case 6: return alpha >= reference;
    default: return true;
    }
}

void main() {
    color = textureLod(tex, texcoord, 0);
    if (!AlphaPasses(color.a)) {
        discard;
    }
}
