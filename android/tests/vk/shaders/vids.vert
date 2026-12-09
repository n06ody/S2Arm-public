// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(location=0) in vec4 pos;
void main() { gl_Position = vec4(pos.xy, 0, 1); }
