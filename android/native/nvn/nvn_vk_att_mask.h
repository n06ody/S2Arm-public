// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
#include <stdint.h>

// 反馈环过滤：本通道附件 image 的 64 位布隆位。feedback_add 对每个绑定先测一位，不在掩码里就直接
// 判「不与附件重叠」；位在掩码里也可能只是假阳性，照旧走 feedback_overlap 的精确比较。
// 只要求「附件一定在掩码里」（无假阴性），假阳性只多走原路、不改结果。
static inline uint64_t nvn_vk_att_img_bit(uintptr_t img) {
    return UINT64_C(1) << ((((img >> 4) * UINT64_C(0x9E3779B97F4A7C15)) >> 58) & 63);
}
static inline int nvn_vk_att_img_maybe(uint64_t mask, uintptr_t img) {
    return (mask & nvn_vk_att_img_bit(img)) != 0;
}
// 阶段级：该阶段已绑定视图的 image 掩码与附件 image 掩码有交，才可能反馈重叠。
// 空 = 这一阶段不可能与任何附件同图（pool 表另算，不走这里）。
static inline int nvn_vk_att_stage_maybe(uint64_t stage_mask, uint64_t att_mask) {
    return (stage_mask & att_mask) != 0;
}
