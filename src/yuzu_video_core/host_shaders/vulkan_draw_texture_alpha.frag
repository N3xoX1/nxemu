// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

// blit_color_float.frag for textured draws with the alpha test on

layout(binding = 0) uniform sampler2D tex;

layout(push_constant) uniform PushConstants {
    // The first 16 bytes belong to full_screen_triangle.vert
    layout(offset = 16) uint compare; // an IR::CompareOp
    layout(offset = 20) float reference;
};

layout(location = 0) in vec2 texcoord;
layout(location = 0) out vec4 color;

bool PassesAlphaTest(float alpha) {
    switch (compare) {
    case 0:
        return false;
    case 1:
        return alpha < reference;
    case 2:
        return alpha == reference;
    case 3:
        return alpha <= reference;
    case 4:
        return alpha > reference;
    case 5:
        return alpha != reference;
    case 6:
        return alpha >= reference;
    default:
        return true;
    }
}

void main() {
    color = textureLod(tex, texcoord, 0);
    if (!PassesAlphaTest(color.a)) {
        discard;
    }
}
