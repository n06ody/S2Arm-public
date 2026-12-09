// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

#ifdef __ANDROID__
#include <android/trace.h>
#endif

#include "nvn_longframe.h"

enum { DIAG_FENCES = 8, DIAG_LINE_CAP = 720 };

struct diag_fence_sample {
    uint64_t fence, commit_begin_ns, commit_ns, guest_begin_ns, guest_ns, published_ns;
    unsigned commit_n, guest_n, guest_already_n, guest_overlap_n;
    int guest_rc;
};

static pthread_mutex_t g_diag_mu = PTHREAD_MUTEX_INITIALIZER;
struct diag_land_cost {
    uint64_t n, bytes, ns, bucket_bytes[DIAG_LAND_BUCKETS], bucket_ns[DIAG_LAND_BUCKETS];
};
static struct {
    struct diag_fence_sample fences[DIAG_FENCES];
    unsigned count;
    uint64_t omitted;
    struct diag_land_cost land;
} g_diag_win;
struct nvn_gpu_diag_hooks nvn_vk_diag_hooks;
extern unsigned nvn_vk_diag_longframe_take(struct nvn_lf_sample out[NVN_LF_NUM]) __attribute__((weak));

// Serialize window emission across present and close. IDs are process-wide.
static pthread_mutex_t g_diag_report_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_diag_win_id;
struct diag_window_key { uint64_t id; int final; };

static void diag_emit(const char *kind, struct diag_window_key window, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void diag_emit(const char *kind, struct diag_window_key window, const char *fmt, ...) {
    char line[DIAG_LINE_CAP];
    const int head = snprintf(line, sizeof line, "{\"v\":1,\"win_id\":%llu,\"final\":%d,",
                              (unsigned long long)window.id, window.final);
    const size_t cap = sizeof line - (size_t)head;
    va_list args;
    va_start(args, fmt);
    const int body = vsnprintf(line + head, cap, fmt, args);
    va_end(args);
    if (body < 0 || (size_t)body >= cap - 1) {
        char error[128];
        snprintf(error, sizeof error, "{\"v\":1,\"win_id\":%llu,\"final\":%d,\"kind\":\"%s\"}",
                 (unsigned long long)window.id, window.final, kind);
        nvn_plat_log(NVN_PLAT_LOG_RED, "diag_v1_oversize", error);
        return;
    }
    line[head + body] = '}';
    line[head + body + 1] = '\0';
    nvn_plat_log(NVN_PLAT_LOG_INFO, kind, line);
}

static void diag_land_span(nvn_gpu_cmd cmd, unsigned sources, uint64_t bytes) {
    unsigned bucket = DIAG_LAND_BUCKETS - 1;
    if (!sources) sources = NVN_GPU_LAND_OTHER;
    if (!(sources & (sources - 1))) bucket = (unsigned)__builtin_ctz(sources);
    if (bucket >= DIAG_LAND_BUCKETS) bucket = DIAG_LAND_BUCKETS - 1;
    cmd->diag_land_bytes[bucket] += bytes;
}

static void diag_land_note(const struct nvn_gpu_cmd_s *c, uint64_t ns) {
    pthread_mutex_lock(&g_diag_mu);
    struct diag_land_cost *d = &g_diag_win.land;
    d->n++;
    d->bytes += c->land_invalidate_bytes;
    d->ns += ns;
    uint64_t tagged = 0;
    for (unsigned i = 0; i < DIAG_LAND_BUCKETS; i++) {
        const uint64_t bytes = c->diag_land_bytes[i];
        tagged += bytes;
        d->bucket_bytes[i] += bytes;
        // Vulkan invalidates the batch in one call. Only the total time is measured.
        d->bucket_ns[i] += (uint64_t)((unsigned __int128)ns * bytes / c->land_invalidate_bytes);
    }
    const uint64_t other = tagged < c->land_invalidate_bytes ? c->land_invalidate_bytes - tagged : 0;
    d->bucket_bytes[4] += other;   // Includes atom padding and unattributed spans.
    d->bucket_ns[4] += (uint64_t)((unsigned __int128)ns * other / c->land_invalidate_bytes);
    pthread_mutex_unlock(&g_diag_mu);
}

static int diag_begin_section(const char *name) {
#ifdef __ANDROID__
    if (ATrace_isEnabled()) {
        ATrace_beginSection(name);
        return 1;
    }
#else
    (void)name;
#endif
    return 0;
}

static void diag_end_section(int traced) {
#ifdef __ANDROID__
    if (traced) ATrace_endSection();
#else
    (void)traced;
#endif
}

static int diag_begin_fence(uint64_t fence) {
#ifdef __ANDROID__
    if (ATrace_isEnabled()) {
        // NDK cookies are 32-bit. The window keeps the full 64-bit fence.
        ATrace_beginAsyncSection("S2A.NVN.Fence", (int32_t)(uint32_t)fence);
        return 1;
    }
#else
    (void)fence;
#endif
    return 0;
}

static void diag_end_fence(uint64_t fence) {
#ifdef __ANDROID__
    ATrace_endAsyncSection("S2A.NVN.Fence", (int32_t)(uint32_t)fence);
#else
    (void)fence;
#endif
}

enum diag_fence_phase { DIAG_COMMIT, DIAG_GUEST, DIAG_GUEST_ALREADY, DIAG_GUEST_OVERLAP, DIAG_PUBLISHED };

static void diag_fence_note(uint64_t fence, enum diag_fence_phase phase, uint64_t begin, uint64_t ns, int rc_code) {
    if (!fence) return;
    pthread_mutex_lock(&g_diag_mu);
    unsigned i = 0;
    while (i < g_diag_win.count && g_diag_win.fences[i].fence != fence) i++;
    if (i == DIAG_FENCES) {
        g_diag_win.omitted++;
        pthread_mutex_unlock(&g_diag_mu);
        return;
    }
    struct diag_fence_sample *sample = &g_diag_win.fences[i];
    if (i == g_diag_win.count) {
        *sample = (struct diag_fence_sample){.fence = fence};
        g_diag_win.count++;
    }
    if (phase == DIAG_COMMIT) {
        sample->commit_begin_ns = begin;
        sample->commit_ns += ns;
        sample->commit_n++;
    } else if (phase != DIAG_PUBLISHED) {
        if (!sample->guest_n) sample->guest_begin_ns = begin;
        sample->guest_ns += ns;
        sample->guest_n++;
        sample->guest_already_n += phase == DIAG_GUEST_ALREADY;
        sample->guest_overlap_n += phase == DIAG_GUEST_OVERLAP;
        sample->guest_rc = rc_code;
    } else {
        sample->published_ns = begin;
    }
    pthread_mutex_unlock(&g_diag_mu);
}

static void diag_guest_fast(uint64_t fence, uint64_t begin_ns, uint64_t ns, int overlapped) {
    diag_fence_note(fence, overlapped ? DIAG_GUEST_OVERLAP : DIAG_GUEST_ALREADY, begin_ns, ns, 0);
}

static void diag_open(void) {
    g_nvn_diag = (uint32_t)nvn_plat_flag("nvk_diag", 0) & NVN_DIAG_ALL;
    g_draw_tm = diag_on(NVN_DIAG_GPUTIME);
    g_hitch_tm = nvn_plat_flag("nvk_hitch_log", 0) != 0;
    g_life_tm = g_draw_tm || g_hitch_tm;
    nvn_vk_diag_hooks = (struct nvn_gpu_diag_hooks){
        .land_span = diag_on(NVN_DIAG_LAND) ? diag_land_span : NULL,
        .guest_fast = diag_on(NVN_DIAG_SYNC) ? diag_guest_fast : NULL,
    };
    memset(&g_diag_win, 0, sizeof g_diag_win);
    for (unsigned i = SEGC_DIAG_FIRST; i < SEGC_N; i++) __atomic_store_n(&g_segc[i], 0, __ATOMIC_RELAXED);
}

static void diag_report_window(int final) {
    if (!g_nvn_diag) return;
    pthread_mutex_lock(&g_diag_report_mu);
    const struct diag_window_key window = {++g_diag_win_id, final};
    uint64_t seg[SEGC_N - SEGC_DIAG_FIRST];
    for (unsigned i = SEGC_DIAG_FIRST; i < SEGC_N; i++)
        seg[i - SEGC_DIAG_FIRST] = __atomic_exchange_n(&g_segc[i], 0, __ATOMIC_RELAXED);

    pthread_mutex_lock(&g_diag_mu);
    const unsigned count = g_diag_win.count;
    const uint64_t omitted = g_diag_win.omitted;
    const struct diag_land_cost land = g_diag_win.land;
    struct diag_fence_sample fences[DIAG_FENCES];
    memcpy(fences, g_diag_win.fences, count * sizeof *fences);
    memset(&g_diag_win, 0, sizeof g_diag_win);
    pthread_mutex_unlock(&g_diag_mu);

    struct nvn_lf_sample longframe[NVN_LF_NUM];
    const unsigned longframe_n = diag_on(NVN_DIAG_LONGFRAME) && nvn_vk_diag_longframe_take
        ? nvn_vk_diag_longframe_take(longframe) : 0;
#define DIAG_SEG(index) (unsigned long long)seg[(index) - SEGC_DIAG_FIRST]
    diag_emit("diag_v1_core", window,
              "\"mask\":%u,\"submit_mu_ns\":%llu,\"qsubmit_ns\":%llu,"
              "\"sync_omitted\":%llu,\"sync_n\":%u,\"longframe_n\":%u",
              g_nvn_diag, DIAG_SEG(SEGC_SUBMIT_MU_NS), DIAG_SEG(SEGC_QSUBMIT_NS),
              (unsigned long long)omitted, count, longframe_n);
#ifdef __ANDROID__
    if (diag_on(NVN_DIAG_SYNC) && ATrace_isEnabled()) {
        ATrace_setCounter("S2A.NVN.SubmitMutexNs", (int64_t)DIAG_SEG(SEGC_SUBMIT_MU_NS));
        ATrace_setCounter("S2A.NVN.QueueSubmitNs", (int64_t)DIAG_SEG(SEGC_QSUBMIT_NS));
    }
    if (diag_on(NVN_DIAG_LAND) && ATrace_isEnabled())
        ATrace_setCounter("S2A.NVN.LandInvalidateBytes", (int64_t)land.bytes);
#endif
#undef DIAG_SEG
    if (diag_on(NVN_DIAG_LAND)) {
#define DIAG_LAND_FMT(source) "\"" source "\":{\"bytes\":%llu,\"ns_prorated\":%llu}"
#define DIAG_LAND_ARG(i) (unsigned long long)land.bucket_bytes[i], (unsigned long long)land.bucket_ns[i]
        diag_emit("diag_v1_land", window,
                  "\"land_invalidate_n\":%llu,\"land_invalidate_bytes\":%llu,\"land_invalidate_ns\":%llu,\"land\":{"
                  DIAG_LAND_FMT("cs_ssbo") "," DIAG_LAND_FMT("cs_prefix") "," DIAG_LAND_FMT("copy") ","
                  DIAG_LAND_FMT("image") "," DIAG_LAND_FMT("other") "," DIAG_LAND_FMT("mixed") "}",
                  (unsigned long long)land.n, (unsigned long long)land.bytes, (unsigned long long)land.ns,
                  DIAG_LAND_ARG(0), DIAG_LAND_ARG(1), DIAG_LAND_ARG(2), DIAG_LAND_ARG(3), DIAG_LAND_ARG(4), DIAG_LAND_ARG(5));
#undef DIAG_LAND_ARG
#undef DIAG_LAND_FMT
    }
    for (unsigned i = 0; i < count; i++) {
        const struct diag_fence_sample *s = &fences[i];
        diag_emit("diag_v1_sync", window,
                  "\"fence\":%llu,\"commit_n\":%u,\"guest_n\":%u,\"commit_begin_ns\":%llu,"
                  "\"commit_ns\":%llu,\"guest_begin_ns\":%llu,\"guest_ns\":%llu,\"guest_rc\":%d,"
                  "\"guest_already_n\":%u,\"guest_overlap_n\":%u,\"published_ns\":%llu",
                  (unsigned long long)s->fence, s->commit_n, s->guest_n,
                  (unsigned long long)s->commit_begin_ns, (unsigned long long)s->commit_ns,
                  (unsigned long long)s->guest_begin_ns, (unsigned long long)s->guest_ns, s->guest_rc,
                  s->guest_already_n, s->guest_overlap_n, (unsigned long long)s->published_ns);
    }
    for (unsigned i = 0; i < longframe_n; i++)
        diag_emit("diag_v1_longframe", window, "\"event\":\"%s\",\"n\":%llu,\"ns\":%llu,\"failed\":%llu",
                  longframe[i].event, (unsigned long long)longframe[i].n,
                  (unsigned long long)longframe[i].ns, (unsigned long long)longframe[i].failed);
    pthread_mutex_unlock(&g_diag_report_mu);
}

void nvn_vk_diag_report_window(void) { diag_report_window(0); }
