// SPDX-License-Identifier: GPL-2.0-or-later

#version 460 core

// The masked colour clear. Built once per numeric type (TEXEL_TYPE: vec4, uvec4 or ivec4) and
// colour slot (CLEAR_SLOT): each variant has a single output, of its type and at its slot, and
// the pass's other colour attachments get no output. Metal refuses a pipeline whose output type
// doesn't match its attachment's format, even with a zero write mask on that slot, and can't
// place an output array at colour attachments either.
#ifndef TEXEL_TYPE
#define TEXEL_TYPE vec4
#endif
#ifndef CLEAR_SLOT
#define CLEAR_SLOT 0
#endif

// The clear value: floats for float and normalized targets, the integer bits otherwise.
layout (push_constant) uniform PushConstants {
    TEXEL_TYPE clear_color;
};

layout(location = CLEAR_SLOT) out TEXEL_TYPE color;

void main() {
    color = clear_color;
}
