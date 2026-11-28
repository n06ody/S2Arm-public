// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450

#ifdef QUAD_VB
layout(location=0) in vec4 position;
#endif
#ifdef QUAD_VARYING
layout(location=0) in vec4 payload;
layout(location=0) out vec4 vColor;
#endif
#ifdef QUAD_UBO
layout(set=0, binding=0) uniform Shift { vec4 delta; } shift;
#endif

void main() {
#if defined(QUAD_VB)
    gl_Position = position;
#elif defined(QUAD_FAN)
    const vec2 corners[4] = vec2[](vec2(-0.5,-0.5), vec2(0.5,-0.5), vec2(0.5,0.5), vec2(-0.5,0.5));
    gl_Position = vec4(corners[gl_VertexIndex] * 2.0, 1.0, 2.0);
#elif defined(QUAD_SIX)
    const vec2 corners[6] = vec2[](vec2(-1,-1), vec2(1,-1), vec2(-1,1), vec2(1,-1), vec2(1,1), vec2(-1,1));
    gl_Position = vec4(corners[gl_VertexIndex], 0.0, 1.0);
#else
    vec2 corner = vec2(gl_VertexIndex & 1, uint(gl_VertexIndex) >> 1) * 2.0 - 1.0;
    gl_Position = vec4(corner, 0.0, 1.0);
#ifdef QUAD_VARYING
    vColor = payload;
#endif
#ifdef QUAD_UBO
    gl_Position += shift.delta;
#endif
#endif
}
