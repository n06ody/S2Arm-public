// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(location = 0) out vec4 color;
layout(location = 2) out vec4 second;
void main() {
    color = vec4(0.0, 1.0, 0.0, 1.0);
    second = color;
}
