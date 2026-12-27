// SPDX-License-Identifier: GPL-3.0-or-later

#version 460 core

layout(push_constant) uniform PushConstants {
    TEXEL_TYPE clear_color;
};

layout(location = 0) out TEXEL_TYPE color;

void main() {
    color = clear_color;
}
