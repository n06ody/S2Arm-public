// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// P0 的 5 秒窗口取走读数。缺页线程只更新无锁原子量，ATrace 计数在安全线程发出。
#if defined(__ANDROID__)
#include <android/trace.h>
#endif
#include "nvn/nvn_diag.h"

_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2 && ATOMIC_LONG_LOCK_FREE == 2,
               "longframe fault counters must be signal-safe");
_Atomic int g_nvn_longframe;

struct lf_cost {
    uint64_t n, ns, failed;
};
static struct {
    _Atomic uint64_t n, ns, failed;
} g_lf_cost[NVN_LF_NUM];
static struct lf_cost g_lf_reported[NVN_LF_NUM];
static pthread_mutex_t g_lf_report_mu = PTHREAD_MUTEX_INITIALIZER;

enum { LF_KEYS = 2048, LF_SEARCH = 16 };
static struct lf_identity {
    uint32_t stages;
    uint8_t keys[6 * 8], sha[32];
} g_lf_identity[LF_KEYS];

static const char *const g_lf_fields[NVN_LF_NUM] = {
    "fu_late", "fu_stuck", "fu_budget", "mp_fault", "mp_proactive", "mp_rearm",
    "cache_miss", "identity_drift", "identity_unknown",
};
static const char *const g_lf_trace[NVN_LF_NUM] = {
    "S2A.NVN.fu_wait.late", "S2A.NVN.fu_wait.stuck", "S2A.NVN.fu_wait.budget",
    "S2A.NVN.mp.fault", "S2A.NVN.mp.proactive", "S2A.NVN.mp.rearm",
    "S2A.NVN.live_compile.cache_miss", "S2A.NVN.live_compile.identity_drift",
    "S2A.NVN.live_compile.identity_unknown",
};
static const char *const g_lf_trace_count[NVN_LF_NUM] = {
    "S2A.NVN.fu_wait.late.count", "S2A.NVN.fu_wait.stuck.count", "S2A.NVN.fu_wait.budget.count",
    "S2A.NVN.mp.fault.count", "S2A.NVN.mp.proactive.count", "S2A.NVN.mp.rearm.count",
    "S2A.NVN.live_compile.cache_miss.count", "S2A.NVN.live_compile.identity_drift.count",
    "S2A.NVN.live_compile.identity_unknown.count",
};

void nvn_longframe_open(void) {
    if (!diag_on(NVN_DIAG_LONGFRAME)) return;
    memset(g_lf_identity, 0, sizeof g_lf_identity);
    pthread_mutex_lock(&g_lf_report_mu);
    for (unsigned i = 0; i < NVN_LF_NUM; i++) {
        atomic_store_explicit(&g_lf_cost[i].n, 0, memory_order_relaxed);
        atomic_store_explicit(&g_lf_cost[i].ns, 0, memory_order_relaxed);
        atomic_store_explicit(&g_lf_cost[i].failed, 0, memory_order_relaxed);
    }
    memset(g_lf_reported, 0, sizeof g_lf_reported);
    pthread_mutex_unlock(&g_lf_report_mu);
    atomic_store_explicit(&g_nvn_longframe, 1, memory_order_relaxed);
}
void nvn_longframe_close(void) {
    if (nvn_longframe_on()) atomic_store_explicit(&g_nvn_longframe, 0, memory_order_relaxed);
}

int nvn_longframe_begin(enum nvn_lf_event event, int instant) {
    const int saved = errno;
    const int traced = ATrace_isEnabled();
    if (traced) {
        ATrace_beginSection(g_lf_trace[event]);
        if (instant) ATrace_endSection();
    }
    errno = saved;
    return traced && !instant;
}
void nvn_longframe_end(int traced) {
    if (!traced) return;
    const int saved = errno;
    ATrace_endSection();
    errno = saved;
}

void nvn_longframe_note(enum nvn_lf_event event, uint64_t ns, int failed) {
    atomic_fetch_add_explicit(&g_lf_cost[event].ns, ns, memory_order_relaxed);
    if (failed) atomic_fetch_add_explicit(&g_lf_cost[event].failed, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_lf_cost[event].n, 1, memory_order_release);
}

// 只由提交线程观察完整阶段键组。发生碰撞时比对原始键；探查耗尽单列，避免把未知错报为缺缓存。
enum nvn_lf_event nvn_longframe_identity(uint32_t stages, const uint8_t *stage_keys,
                                        const uint8_t identity[32]) {
    const size_t bytes = (size_t)__builtin_popcount(stages) * 8;
    if (!bytes || bytes > sizeof g_lf_identity[0].keys) return NVN_LF_IDENTITY_UNKNOWN;
    uint64_t h = UINT64_C(1469598103934665603) ^ stages;
    for (size_t i = 0; i < bytes; i++) h = (h ^ stage_keys[i]) * UINT64_C(1099511628211);
    unsigned slot = (unsigned)(h ^ (h >> 32)) & (LF_KEYS - 1);
    for (unsigned i = 0; i < LF_SEARCH; i++, slot = (slot + 1) & (LF_KEYS - 1)) {
        struct lf_identity *e = &g_lf_identity[slot];
        if (e->stages && (e->stages != stages || memcmp(e->keys, stage_keys, bytes))) continue;
        const int changed = e->stages && memcmp(e->sha, identity, 32);
        if (!e->stages) {
            e->stages = stages;
            memcpy(e->keys, stage_keys, bytes);
        }
        memcpy(e->sha, identity, 32);
        return changed ? NVN_LF_IDENTITY_DRIFT : NVN_LF_CACHE_MISS;
    }
    return NVN_LF_IDENTITY_UNKNOWN;
}

size_t nvn_vk_diag_longframe_json(char *out, size_t cap) {
    if (!nvn_longframe_on() || !out || cap < 3) return 0;
    pthread_mutex_lock(&g_lf_report_mu);
    struct lf_cost snapshot[NVN_LF_NUM];
    int any = 0;
    for (unsigned i = 0; i < NVN_LF_NUM; i++) {
        snapshot[i].n = atomic_load_explicit(&g_lf_cost[i].n, memory_order_acquire);
        snapshot[i].ns = atomic_load_explicit(&g_lf_cost[i].ns, memory_order_relaxed);
        snapshot[i].failed = atomic_load_explicit(&g_lf_cost[i].failed, memory_order_relaxed);
        any |= snapshot[i].n != g_lf_reported[i].n || snapshot[i].ns != g_lf_reported[i].ns ||
               snapshot[i].failed != g_lf_reported[i].failed;
    }
    size_t used = 0;
    if (any) {
        out[used++] = '{';
        for (unsigned i = 0; i < NVN_LF_NUM; i++) {
            int n = snprintf(out + used, cap - used, "%s\"%s\":{\"n\":%llu,\"ns\":%llu,\"failed\":%llu}",
                             i ? "," : "", g_lf_fields[i],
                             (unsigned long long)(snapshot[i].n - g_lf_reported[i].n),
                             (unsigned long long)(snapshot[i].ns - g_lf_reported[i].ns),
                             (unsigned long long)(snapshot[i].failed - g_lf_reported[i].failed));
            if (n < 0 || (size_t)n >= cap - used - 2) {
                used = 0;
                break;
            }
            used += (size_t)n;
        }
        if (used) {
            out[used++] = '}';
            out[used] = 0;
            memcpy(g_lf_reported, snapshot, sizeof snapshot);
        }
    }
    pthread_mutex_unlock(&g_lf_report_mu);
    if (used && ATrace_isEnabled())
        for (unsigned i = 0; i < NVN_LF_NUM; i++) ATrace_setCounter(g_lf_trace_count[i], (int64_t)snapshot[i].n);
    return used;
}
