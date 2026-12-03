// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
#include <stddef.h>
#include <stdint.h>

enum nvn_lf_event {
    NVN_LF_FU_LATE, NVN_LF_FU_STUCK, NVN_LF_FU_BUDGET,
    NVN_LF_MP_FAULT, NVN_LF_MP_PROACTIVE, NVN_LF_MP_REARM,
    NVN_LF_CACHE_MISS, NVN_LF_IDENTITY_DRIFT, NVN_LF_IDENTITY_UNKNOWN, NVN_LF_NUM,
};
struct nvn_lf_sample {
    const char *event;
    uint64_t n, ns, failed;
};
#if (defined(__ANDROID__) && defined(S2A_ANDROID_DEBUG_ENV)) || defined(S2A_LONGFRAME_TEST)
#define NVN_LONGFRAME_DIAG 1
#include <stdatomic.h>
#include "nvn_first_use.h"
extern _Atomic int g_nvn_longframe;
static inline int nvn_longframe_on(void) {
    return atomic_load_explicit(&g_nvn_longframe, memory_order_relaxed);
}
static inline enum nvn_lf_event nvn_longframe_wait_event(int reason) {
    if (reason == S2A_FU_T_BUDGET) return NVN_LF_FU_BUDGET;
    if (reason == S2A_FU_T_STUCK) return NVN_LF_FU_STUCK;
    return NVN_LF_FU_LATE;
}
void nvn_longframe_open(void);
void nvn_longframe_close(void);
int nvn_longframe_begin(enum nvn_lf_event, int instant);
void nvn_longframe_end(int traced);
// 无锁记账，也可从 guest 缺页回调调用。
void nvn_longframe_note(enum nvn_lf_event, uint64_t ns, int failed);
enum nvn_lf_event nvn_longframe_identity(uint32_t stages, const uint8_t *stage_keys,
                                         const uint8_t identity[32]);
unsigned nvn_vk_diag_longframe_take(struct nvn_lf_sample out[NVN_LF_NUM]);
#else
#define NVN_LONGFRAME_DIAG 0
#endif
