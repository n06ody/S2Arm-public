// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(set=0, binding=0) uniform texture2D source_image;
layout(set=0, binding=2) uniform sampler source_sampler;
layout(set=0, binding=1) uniform Tint { vec4 rgba; } tint;
layout(location=0) out vec4 color;
void main() {
    if (gl_FragCoord.x < 0.0) return;
    color = texture(sampler2D(source_image, source_sampler), vec2(0.25)) * tint.rgba;
}
