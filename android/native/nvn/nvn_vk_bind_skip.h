// SPDX-License-Identifier: Apache-2.0
// 描述符绑定按阶段跳过的判据（bind_descriptor_groups 里 write_binds 的近路）。
#pragma once
#include <stdint.h>

// 这一阶段一项都不脏、没有动态 UBO 偏移、没有纹素缓冲项：write_binds 只会把同样的绑定再核一遍、同样的描述符再写一遍，
// 整段跳过。三类例外各自的理由：
//   dirty & stage_set_mask：这一阶段有脏组，描述符要重写；
//   has_dyn：动态 UBO 的偏移在 write_binds 里从绑定表算进 dyn_off（组不脏也要更新）；
//   texel_binds：纹素缓冲每次绑定都要按管线反射重核格式（write_binds 对非脏组也会走这一支）。
// 阶段没有布局项却带着绑定是调用方错误（write_binds 要报红），这种阶段不跳。
// 判据单独放在头里：宿主单测直接捏真值表（android/tests/bind_skip_test.py）。
static inline int nvn_vk_bind_stage_skip(uint32_t dirty, uint32_t stage_set_mask, int has_dyn, int texel_binds,
                                         uint32_t stage_nent, uint32_t nbinds) {
    return !(dirty & stage_set_mask) && !has_dyn && texel_binds < 0 && (stage_nent || !nbinds);
}
