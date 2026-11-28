// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450

layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform sampler2D source_image;
layout(push_constant) uniform Composition {
    vec2 src_origin;
    vec2 src_step;
    vec2 dst_origin;
    vec2 src_mip_size;
    vec2 upright_size;
    uint transform;
    uint encode_srgb;
} pc;

void main() {
    vec2 dst = gl_FragCoord.xy;
    // 物理像素中心 → 旋转前的窗口坐标，Y 朝下，与 blit 的矩形约定相同。
    if (pc.transform == 2u) dst = vec2(dst.y, pc.upright_size.y - dst.x);
    if (pc.transform == 4u) dst = pc.upright_size - dst;
    if (pc.transform == 8u) dst = vec2(pc.upright_size.x - dst.y, dst.x);
    vec2 src = pc.src_origin + (dst - pc.dst_origin) * pc.src_step;
    color = textureLod(source_image, src / pc.src_mip_size, 0.0);
    // 非线性色域上的 UNORM 交换链需要编码后的 RGB 字节。Alpha 不做编码。
    if (pc.encode_srgb != 0u) {
        vec3 linear = color.rgb;
        color.rgb = mix(1.055 * pow(linear, vec3(1.0 / 2.4)) - 0.055,
                        12.92 * linear, lessThanEqual(linear, vec3(0.0031308)));
    }
}
