// Based on CMAA2 by Intel Corporation and the ReShade port by Pascal Gilcher.
// CMAA2 is licensed under Apache-2.0; see cmaa2_license.txt.
// Modified for Lichii's GLSL presentation pass.
#version 460

layout(location = 0) in vec4 posPos;
layout(location = 0) out vec4 fragColor;

layout(binding = 0) uniform sampler2D deferredItems0;
layout(binding = 1) uniform sampler2D deferredItems1;
layout(binding = 2) uniform sampler2D deferredItems2;
layout(binding = 3) uniform sampler2D deferredItems3;

void main() {
    vec4 items[4] = vec4[4](
        texelFetch(deferredItems0, ivec2(gl_FragCoord.xy), 0),
        texelFetch(deferredItems1, ivec2(gl_FragCoord.xy), 0),
        texelFetch(deferredItems2, ivec2(gl_FragCoord.xy), 0),
        texelFetch(deferredItems3, ivec2(gl_FragCoord.xy), 0));
    vec4 simpleShapes = vec4(0.0);
    vec4 complexShapes = vec4(0.0);
    for (int i = 0; i < 4; ++i) {
        simpleShapes += items[i].a < 0.5 ? vec4(items[i].rgb, 1.0) : vec4(0.0);
        complexShapes += items[i].a > 0.5 ? vec4(items[i].rgb, 1.0) : vec4(0.0);
    }

    if (simpleShapes.a > 0.5) {
        simpleShapes /= simpleShapes.a;
    }
    simpleShapes = simpleShapes * 0.8 + 1.8 * complexShapes;
    fragColor = vec4(simpleShapes.rgb / simpleShapes.a, 1.0);
}
