// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(location = 0) out vec4 color;
void main() {
    if (gl_FragCoord.x < 1.0) discard;
    color = vec4(0.0, 1.0, 0.0, 1.0);
}
