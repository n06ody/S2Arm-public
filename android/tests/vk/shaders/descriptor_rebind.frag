// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(set = 0, binding = 0) uniform sampler2D source;
layout(set = 1, binding = 0) uniform Constants { vec4 rgb_mul; };
layout(location = 0) out vec4 color;
void main() {
    color = vec4(texture(source, vec2(0.5)).rgb * rgb_mul.rgb, 1.0);
}
