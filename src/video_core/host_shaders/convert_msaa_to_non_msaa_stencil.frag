// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450 core

// Without VK_EXT_shader_stencil_export: one draw per stencil bit, with only that bit writable.

layout(binding = 0) uniform usampler2DMS stencil_in;

layout(push_constant) uniform PushConstants {
    ivec2 dst_offset;
    ivec2 src_offset;
    ivec2 scale;
    uint stencil_bit;
};

void main() {
    const ivec2 coord = ivec2(gl_FragCoord.xy) - dst_offset + src_offset;
    const ivec2 sample_offset = coord % scale;
    const int sample_id = sample_offset.x + scale.x * sample_offset.y;
    const uint texel = texelFetch(stencil_in, coord / scale, sample_id).r;
    if ((texel & stencil_bit) == 0u) {
        discard;
    }
}
