// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(set = 0, binding = 0, std430) writeonly buffer Output { uint words[4]; } dst;
void main() {
    uint i = uint(gl_VertexIndex);
    dst.words[i] = i + 1u;
    vec2 corner = vec2((i << 1) & 2u, i & 2u);
    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
