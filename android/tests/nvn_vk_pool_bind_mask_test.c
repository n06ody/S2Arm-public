// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 换管线按位清池绑定表（nvn_vk_pool_bind_mask.h）：只清 mask 置位的槽，未置位的槽不碰，mask 清零。
#include "nvn_vk_pool_bind_mask.h"
#include "s2a_t_result.h"
#include <stdint.h>
#include <stdio.h>

static int checks, fails;
#define CK(expr) do { checks++; if (!(expr)) { fails++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #expr); } } while (0)
#define SLOT(st, e) (nvn_gpu_pool_table)(uintptr_t)(0x10000u + (unsigned)(st) * 0x100u + (unsigned)(e))

int main(void) {
    nvn_gpu_pool_table slots[6][64] = {{0}};
    uint64_t mask[6] = {0};
    const unsigned bits[6] = {3, 1, 0, 1, 1, 2};
    static const unsigned which[6][3] = {{0, 7, 63}, {3, 0, 0}, {0, 0, 0}, {12, 0, 0}, {31, 0, 0}, {1, 2, 0}};
    unsigned want = 0;
    for (int st = 0; st < 6; st++) {
        for (unsigned k = 0; k < bits[st]; k++) {
            const unsigned e = which[st][k];
            mask[st] |= UINT64_C(1) << e;
            slots[st][e] = SLOT(st, e);
            want++;
        }
    }
    // 未置位的槽放哨兵：按位清不能碰它们（整表 memset 会把它们清掉，变异体由此红）
    slots[0][1] = SLOT(0, 1);
    slots[1][2] = SLOT(1, 2);
    slots[3][13] = SLOT(3, 13);
    slots[5][3] = SLOT(5, 3);

    CK(nvn_vk_pool_binds_drop(slots, mask) == want);
    for (int st = 0; st < 6; st++) {
        CK(mask[st] == 0);
        for (unsigned k = 0; k < bits[st]; k++) CK(slots[st][which[st][k]] == NULL);
    }
    CK(slots[0][1] == SLOT(0, 1) && slots[1][2] == SLOT(1, 2) && slots[3][13] == SLOT(3, 13) && slots[5][3] == SLOT(5, 3));
    CK(nvn_vk_pool_binds_drop(slots, mask) == 0);   // 幂等：没有置位项就什么都不做

    printf("t_nvn_vk_pool_bind_mask：%d 项检查，%d 项红\n", checks, fails);
    return S2A_T_RESULT("t_nvn_vk_pool_bind_mask", fails);
}
