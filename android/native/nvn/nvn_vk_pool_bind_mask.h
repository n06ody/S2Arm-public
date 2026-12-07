// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
#include <stdint.h>
#include "nvn_backend.h"

// 换管线时清池绑定表：只清 mask 里置位的槽（其余槽按约定本来就是 NULL）。
// 原来 memset 整张 6×64 表（3KB）：8E 每帧换管线 3.6k 次 ≈ 10.7MB/f，是 __memset_aarch64_nt 的大头。
// mask 每位对应 pool_binds[st][ent] 非空；nvn_gpu_pool_bind 置位，本函数清槽并清 mask。
static inline unsigned nvn_vk_pool_binds_drop(nvn_gpu_pool_table slots[6][64], uint64_t mask[6]) {
    unsigned n = 0;
    for (int st = 0; st < 6; st++) {
        uint64_t m = mask[st];
        while (m) {
            const unsigned e = (unsigned)__builtin_ctzll(m);
            m &= m - 1;
            slots[st][e] = NULL;
            n++;
        }
        mask[st] = 0;
    }
    return n;
}
