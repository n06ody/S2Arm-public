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
static struct nvn_gpu_cmd_s *g_diag_readers;
struct diag_shadow_cost {
    uint64_t count, bytes, hits[DIAG_READ_PRECISIONS];
    uint64_t by_type[DIAG_READ_TYPES][DIAG_READ_PRECISIONS];
};
struct diag_hazard_cost {
    struct diag_shadow_cost writes[NVN_GPU_SHADOW_COUNT];
    uint64_t unobserved, conservative;
};

struct diag_land_cost {
    uint64_t n, bytes, ns, bucket_bytes[DIAG_LAND_BUCKETS], bucket_ns[DIAG_LAND_BUCKETS];
};
static struct {
    struct diag_fence_sample fences[DIAG_FENCES];
    unsigned count;
    uint64_t omitted;
    struct diag_land_cost land;
    struct diag_hazard_cost hazard;
} g_diag_win;
static struct diag_hazard_cost g_diag_hazard_total;
struct nvn_gpu_diag_hooks nvn_vk_diag_hooks;
extern unsigned nvn_vk_diag_longframe_take(struct nvn_lf_sample out[NVN_LF_NUM]) __attribute__((weak));

// Serialize window emission across present and close. IDs are process-wide.
static pthread_mutex_t g_diag_report_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_diag_win_id;
struct diag_window_key { uint64_t id; int final; };
static void dirty_probe_report(struct nvn_gpu_vk *vk, struct diag_window_key window);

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

static void diag_hazard_read(struct nvn_gpu_cmd_s *c, nvn_gpu_buf buf, uint64_t off, uint64_t bytes,
                             enum diag_read_type type, enum diag_read_precision precision) {
    if (!buf || !buf->mapped || !bytes) return;
    if (off > buf->bytes || bytes > buf->bytes - off) {
        pthread_mutex_lock(&g_diag_mu);
        g_diag_win.hazard.unobserved++;
        pthread_mutex_unlock(&g_diag_mu);
        return;
    }
    const uint64_t end = off + bytes;
    for (uint32_t i = c->diag_read_count; i > 0; i--) {
        struct diag_read_range *r = &c->diag_reads[i - 1];
        if (r->buf != buf || r->type != type || r->precision != precision || end < r->lo || r->hi < off) continue;
        if (r->lo > off) r->lo = off;
        if (r->hi < end) r->hi = end;
        return;
    }
    if (c->diag_read_count == c->diag_read_cap) {
        const uint32_t cap = c->diag_read_cap ? c->diag_read_cap * 2 : 16;
        struct diag_read_range *r = cap <= 4096 ? realloc(c->diag_reads, cap * sizeof *r) : NULL;
        if (!r) {
            pthread_mutex_lock(&g_diag_mu);
            g_diag_win.hazard.unobserved++;
            pthread_mutex_unlock(&g_diag_mu);
            return;
        }
        c->diag_reads = r;
        c->diag_read_cap = cap;
    }
    c->diag_reads[c->diag_read_count++] = (struct diag_read_range){buf, off, end, type, precision};
    if (precision != DIAG_EXACT) {
        pthread_mutex_lock(&g_diag_mu);
        g_diag_win.hazard.conservative++;
        pthread_mutex_unlock(&g_diag_mu);
    }
}

static void diag_hazard_submit(struct nvn_gpu_cmd_s *c) {
    pthread_mutex_lock(&g_diag_mu);
    c->diag_read_next = g_diag_readers;
    g_diag_readers = c;
    pthread_mutex_unlock(&g_diag_mu);
}

static void diag_hazard_retire(struct nvn_gpu_cmd_s *c) {
    pthread_mutex_lock(&g_diag_mu);
    struct nvn_gpu_cmd_s **link = &g_diag_readers;
    while (*link && *link != c) link = &(*link)->diag_read_next;
    if (*link) *link = c->diag_read_next;
    c->diag_read_next = NULL;
    pthread_mutex_unlock(&g_diag_mu);
}

static void diag_shadow_write(nvn_gpu_buf buf, uint64_t off, uint64_t bytes,
                              enum nvn_gpu_shadow_write_kind kind) {
    if (!diag_on(NVN_DIAG_HAZARD_SHADOW)) return;
    uint8_t precision = DIAG_NO_READ;
    uint8_t by_type[DIAG_READ_TYPES] = {0};
    pthread_mutex_lock(&g_diag_mu);
    for (const struct nvn_gpu_cmd_s *c = g_diag_readers; c; c = c->diag_read_next)
        for (uint32_t i = 0; i < c->diag_read_count; i++) {
            const struct diag_read_range *r = &c->diag_reads[i];
            if (r->buf != buf || off >= r->hi || r->lo >= off + bytes) continue;
            if (r->precision > precision) precision = r->precision;
            if (r->precision > by_type[r->type]) by_type[r->type] = r->precision;
        }
    struct diag_shadow_cost *cost = &g_diag_win.hazard.writes[kind];
    cost->count++;
    cost->bytes += bytes;
    if (precision) cost->hits[precision]++;
    for (unsigned i = 0; i < DIAG_READ_TYPES; i++)
        if (by_type[i]) cost->by_type[i][by_type[i]]++;
    pthread_mutex_unlock(&g_diag_mu);
}

static uint64_t diag_hit_count(const uint64_t hits[DIAG_READ_PRECISIONS]) {
    return hits[DIAG_EXACT] + hits[DIAG_BOUNDED] + hits[DIAG_TAIL];
}
static void diag_hazard_log(struct diag_window_key window, const char *scope, const struct diag_hazard_cost *cost) {
    static const char *const arms[NVN_GPU_SHADOW_COUNT] = {"direct", "vetoed"};
    static const char *const types[DIAG_READ_TYPES] = {"vertex", "index", "indirect", "ssbo", "ubo", "tbuf", "copy", "other"};
#define DIAG_HITS_FMT "\"hits\":%llu,\"exact_hits\":%llu,\"bounded_hits\":%llu,\"conservative_tail_hits\":%llu"
#define DIAG_HITS_ARG(h) (unsigned long long)diag_hit_count(h), (unsigned long long)(h)[DIAG_EXACT], \
                         (unsigned long long)(h)[DIAG_BOUNDED], (unsigned long long)(h)[DIAG_TAIL]
    for (unsigned arm = 0; arm < NVN_GPU_SHADOW_COUNT; arm++) {
        const struct diag_shadow_cost *writes = &cost->writes[arm];
        diag_emit("diag_v1_hazard", window,
                  "\"scope\":\"%s\",\"arm\":\"%s\",\"attempts\":%llu,\"bytes\":%llu,"
                  "\"unobserved\":%llu,\"conservative\":%llu," DIAG_HITS_FMT,
                  scope, arms[arm], (unsigned long long)writes->count, (unsigned long long)writes->bytes,
                  (unsigned long long)cost->unobserved, (unsigned long long)cost->conservative,
                  DIAG_HITS_ARG(writes->hits));
        for (unsigned type = 0; type < DIAG_READ_TYPES; type++) {
            const uint64_t *hits = writes->by_type[type];
            if (!diag_hit_count(hits)) continue;
            diag_emit("diag_v1_hazard_read", window,
                      "\"scope\":\"%s\",\"arm\":\"%s\",\"read_type\":\"%s\"," DIAG_HITS_FMT,
                      scope, arms[arm], types[type], DIAG_HITS_ARG(hits));
        }
    }
#undef DIAG_HITS_ARG
#undef DIAG_HITS_FMT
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
    nvn_vk_diag_hooks = (struct nvn_gpu_diag_hooks){
        .land_span = diag_on(NVN_DIAG_LAND) ? diag_land_span : NULL,
        .guest_fast = diag_on(NVN_DIAG_SYNC) ? diag_guest_fast : NULL,
        .shadow_write = diag_on(NVN_DIAG_HAZARD_SHADOW) ? diag_shadow_write : NULL,
    };
    memset(&g_diag_win, 0, sizeof g_diag_win);
    g_diag_hazard_total = (struct diag_hazard_cost){0};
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
    const struct diag_hazard_cost hazard = g_diag_win.hazard;
    for (unsigned arm = 0; arm < NVN_GPU_SHADOW_COUNT; arm++) {
        struct diag_shadow_cost *total = &g_diag_hazard_total.writes[arm];
        const struct diag_shadow_cost *delta = &hazard.writes[arm];
        total->count += delta->count;
        total->bytes += delta->bytes;
        for (unsigned p = DIAG_TAIL; p < DIAG_READ_PRECISIONS; p++) {
            total->hits[p] += delta->hits[p];
            for (unsigned type = 0; type < DIAG_READ_TYPES; type++)
                total->by_type[type][p] += delta->by_type[type][p];
        }
    }
    g_diag_hazard_total.unobserved += hazard.unobserved;
    g_diag_hazard_total.conservative += hazard.conservative;
    const struct diag_hazard_cost hazard_total = g_diag_hazard_total;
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
    if (diag_on(NVN_DIAG_HAZARD_SHADOW)) {
        diag_hazard_log(window, "window", &hazard);
        diag_hazard_log(window, "total", &hazard_total);
#ifdef __ANDROID__
        if (ATrace_isEnabled()) {
            ATrace_setCounter("S2A.NVN.HazardDirectHits",
                              (int64_t)diag_hit_count(hazard_total.writes[NVN_GPU_SHADOW_DIRECT].hits));
            ATrace_setCounter("S2A.NVN.HazardVetoedHits",
                              (int64_t)diag_hit_count(hazard_total.writes[NVN_GPU_SHADOW_VETOED].hits));
        }
#endif
    }
    if (diag_on(NVN_DIAG_DIRTY_PROBE)) dirty_probe_report(&g, window);
    pthread_mutex_unlock(&g_diag_report_mu);
}

void nvn_vk_diag_report_window(void) { diag_report_window(0); }
