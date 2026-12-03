// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(location = 0) in vec4 aPos;
layout(location = 1) in vec4 aColor;
layout(location = 0) out vec4 vColor;
layout(set = 0, binding = 1, std140) uniform User { uvec4 v[4096]; } cb;
void main() {
    gl_Position = cb.v[4095].x == 7u ? aPos : vec4(4.0, 4.0, 0.0, 1.0);
    vColor = aColor;
}
