// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(location = 0) in vec4 vColor;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 1, std140) uniform User { uvec4 v[4096]; } cb;
layout(set = 0, binding = 2, std140) uniform Program { uvec4 v[144]; } c1;
void main() {
#ifdef DYNAMIC_INDEX
    uvec4 result = cb.v[uint(vColor.a * 4095.0)];
#else
    uvec4 result = cb.v[1];
#endif
    result.g += c1.v[143].x + c1.v[143].w;
    color = vec4(result) / 255.0;
}
