// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(location = 0) in vec4 from_vertex;
layout(location = 0) out vec4 color0;
layout(location = 1) out vec4 color1;
layout(location = 2) out vec4 color2;
layout(location = 3) out vec4 color3;
#ifdef MIRROR_PREFIX_FEEDBACK
layout(set = 0, binding = 0) uniform sampler2D history;
#endif
void main() {
    const float blue = 0.0;
    float r = from_vertex.r > 0.5 ? 1.0 : 0.0;
#ifdef MIRROR_PREFIX_FEEDBACK
    if (texelFetch(history, ivec2(0, 0), 0).r < 0.5) r = 1.0 - r;
#endif
    float g = 1.0 - r;
    color0 = vec4(r, g, blue, 1.0);
    color1 = vec4(g, blue, r, 1.0);
    color2 = vec4(blue, r, g, 1.0);
    color3 = vec4(r, 1.0, g, 1.0);
    gl_FragDepth = r > 0.5 ? 0.25 : 0.75;
}
