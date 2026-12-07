// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 反馈环附件 image 布隆位（nvn_vk_att_mask.h）：只要求「附件一定在掩码里」，假阳性允许。
//   ① 每个附件 image 的位都在掩码里（无假阴性）；② 空掩码对任何 image 都答「不在」（过滤真的在过滤，
//   删掉过滤恒真会被这条抓住）；③ 两个不同 image 撞同一位时，掩码里只有其中一个也可能对另一个答「在」——
//   这是假阳性，feedback_add 后面还有 feedback_overlap 精确比较，结果不变。
#include "nvn_vk_att_mask.h"
#include "s2a_t_result.h"
#include <stdint.h>
#include <stdio.h>

static int checks, fails;
#define CK(expr) do { checks++; if (!(expr)) { fails++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #expr); } } while (0)

int main(void) {
    const uintptr_t att[4] = {0x10000, 0x23450, 0x37890, 0x4bcde};
    uint64_t mask = 0;
    for (int i = 0; i < 4; i++) {
        mask |= nvn_vk_att_img_bit(att[i]);
        CK(nvn_vk_att_img_maybe(mask, att[i]));   // 附件必须命中（掩码可假阳性，不可假阴性）
    }
    CK(!nvn_vk_att_img_maybe(0, att[0]));          // 空掩码 = 没有附件：过滤必须答不在（删过滤恒真会红）
    CK(!nvn_vk_att_img_maybe(0, 0xdeadbeef));

    // 找一对撞同一位的不同 image：掩码只放第一个，第二个也会答「在」——假阳性安全，精确比较会否掉。
    uintptr_t a = 0x50000, b = 0;
    for (uintptr_t x = a + 0x10; x < a + 0x100000; x += 0x10) {
        if (nvn_vk_att_img_bit(x) == nvn_vk_att_img_bit(a)) { b = x; break; }
    }
    CK(b != 0);
    const uint64_t one = nvn_vk_att_img_bit(a);
    CK(nvn_vk_att_img_maybe(one, a));
    CK(nvn_vk_att_img_maybe(one, b));               // 假阳性：过滤放行，交给 feedback_overlap
    CK(!nvn_vk_att_img_maybe(one, a + 0x20) || nvn_vk_att_img_bit(a + 0x20) == nvn_vk_att_img_bit(a));

    // 阶段级：已绑定图掩码 ∩ 附件掩码。同图必交（负对照：不许跳过），异图 / 空掩码必不交（正对照：跳过）。
    uintptr_t c = 0;
    for (uintptr_t x = a + 0x10; x < a + 0x100000; x += 0x10)
        if (nvn_vk_att_img_bit(x) != nvn_vk_att_img_bit(a)) { c = x; break; }
    CK(c != 0);
    CK(nvn_vk_att_stage_maybe(one, one));                          // 同图：必须扫描
    CK(!nvn_vk_att_stage_maybe(nvn_vk_att_img_bit(c), one));       // 异图：跳过
    CK(!nvn_vk_att_stage_maybe(0, one));                           // 空阶段掩码：跳过
    CK(!nvn_vk_att_stage_maybe(one, 0));                           // 空附件掩码：跳过
    CK(nvn_vk_att_stage_maybe(one | nvn_vk_att_img_bit(c), one));  // 多图阶段里有附件图：必须扫描

    printf("t_nvn_vk_att_mask：%d 项检查，%d 项红\n", checks, fails);
    return S2A_T_RESULT("t_nvn_vk_att_mask", fails);
}
