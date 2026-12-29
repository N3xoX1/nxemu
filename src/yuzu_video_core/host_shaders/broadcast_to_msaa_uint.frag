// SPDX-License-Identifier: GPL-2.0-or-later

#version 450
layout(binding = 0) uniform usampler2D source_tex;
layout(location = 0) out uvec4 color;
layout(push_constant) uniform PushConstants {
    ivec2 dst_offset;
    ivec2 src_offset;
};

void main() {
    // Runs once per pixel: every sample takes the same color. Reading gl_SampleID here would
    // shade each sample apart.
    color = texelFetch(source_tex, src_offset + ivec2(gl_FragCoord.xy) - dst_offset, 0);
}
