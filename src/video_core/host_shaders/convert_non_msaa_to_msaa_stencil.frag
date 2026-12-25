// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450 core

// Without VK_EXT_shader_stencil_export: one draw per stencil bit, with only that bit writable.

layout(binding = 0) uniform usampler2D stencil_in;

layout(push_constant) uniform PushConstants {
    ivec2 dst_offset;
    ivec2 src_offset;
    ivec2 scale;
    uint stencil_bit;
};

void main() {
    const ivec2 msaa_coord = ivec2(gl_FragCoord.xy) - dst_offset;
    const ivec2 sample_offset = ivec2(gl_SampleID % scale.x, gl_SampleID / scale.x);
    const uint texel =
        texelFetch(stencil_in, msaa_coord * scale + sample_offset + src_offset, 0).r;
    if ((texel & stencil_bit) == 0u) {
        discard;
    }
}
