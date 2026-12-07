// 描述符绑定按阶段跳过的判据（android/native/nvn/nvn_vk_bind_skip.h）真值表：
// 干净阶段才跳；脏组 / 动态 UBO / 纹素缓冲 / 空阶段带绑定四类不跳。纯宿主 C，不需要 GPU。
#include "nvn_vk_bind_skip.h"
#include <stdio.h>

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("【红】 %s:%d  %s\n", __FILE__, __LINE__, #c); fflush(stdout); } } while (0)

int main(void) {
    // 这一阶段干净（脏位落在别的组）：跳过
    CHECK(nvn_vk_bind_stage_skip(0x2u, 0x1u, 0, -1, 2, 5) == 1);
    CHECK(nvn_vk_bind_stage_skip(0u, 0x3u, 0, -1, 2, 5) == 1);
    // 脏组落在这一阶段：不跳
    CHECK(nvn_vk_bind_stage_skip(0x1u, 0x1u, 0, -1, 2, 5) == 0);
    CHECK(nvn_vk_bind_stage_skip(0x3u, 0x3u, 0, -1, 2, 5) == 0);
    // 有动态 UBO 偏移：组不脏也要更新偏移，不跳
    CHECK(nvn_vk_bind_stage_skip(0u, 0x1u, 1, -1, 2, 5) == 0);
    // 有纹素缓冲项：每次绑定要按反射重核格式，不跳（0 = 还没数完，同样不跳）
    CHECK(nvn_vk_bind_stage_skip(0u, 0x1u, 0, 1, 2, 5) == 0);
    CHECK(nvn_vk_bind_stage_skip(0u, 0x1u, 0, 0, 2, 5) == 0);
    // 阶段没有布局项却带着绑定：write_binds 要报红，不跳
    CHECK(nvn_vk_bind_stage_skip(0u, 0u, 0, -1, 0, 3) == 0);
    // 没有布局项、也没有绑定：空转，跳
    CHECK(nvn_vk_bind_stage_skip(0u, 0u, 0, -1, 0, 0) == 1);
    // 空阶段带着动态表：状态不对，不跳
    CHECK(nvn_vk_bind_stage_skip(0u, 0u, 1, -1, 0, 0) == 0);
    printf("bind skip: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail != 0;
}
