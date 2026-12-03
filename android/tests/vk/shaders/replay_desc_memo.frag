// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(set = 0, binding = 0, std140) uniform Params { vec4 color; } params;
layout(set = 0, binding = 1) uniform sampler2D source_tex;
layout(set = 1, binding = 0, std140) uniform Aux { vec4 color; } aux;
layout(location = 0) out vec4 color;
void main() {
    color = vec4(texelFetch(source_tex, ivec2(0), 0).r, params.color.g, aux.color.b, 1.0);
}
