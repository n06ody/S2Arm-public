// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

#ifdef __ANDROID__
#include <android/trace.h>
#endif

enum { DIAG_FENCES = 8 };

struct diag_fence_sample {
    uint64_t fence, commit_begin_ns, commit_ns, guest_begin_ns, guest_ns, published_ns;
    unsigned commit_n, guest_n, guest_already_n, guest_overlap_n;
    int guest_rc;
};

static pthread_mutex_t g_diag_mu = PTHREAD_MUTEX_INITIALIZER;
static struct nvn_gpu_cmd_s *g_diag_readers;
struct diag_land_cost {
    uint64_t n, bytes, ns, bucket_bytes[DIAG_LAND_BUCKETS], bucket_ns[DIAG_LAND_BUCKETS];
};
struct diag_shadow_cost {
    uint64_t count, hits, bytes;
};
struct diag_hazard_cost {
    struct diag_shadow_cost writes[NVN_GPU_SHADOW_COUNT];
    uint64_t unobserved, conservative;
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
extern size_t nvn_vk_diag_longframe_json(char *, size_t) __attribute__((weak));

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

static void diag_hazard_read(struct nvn_gpu_cmd_s *c, nvn_gpu_buf buf, uint64_t off, uint64_t bytes, int conservative) {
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
        if (r->buf != buf || end < r->lo || r->hi < off) continue;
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
    c->diag_reads[c->diag_read_count++] = (struct diag_read_range){buf, off, end};
    if (conservative) {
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
    int overlap = 0;
    pthread_mutex_lock(&g_diag_mu);
    for (const struct nvn_gpu_cmd_s *c = g_diag_readers; c && !overlap; c = c->diag_read_next)
        for (uint32_t i = 0; i < c->diag_read_count; i++) {
            const struct diag_read_range *r = &c->diag_reads[i];
            if (r->buf == buf && off < r->hi && r->lo < off + bytes) {
                overlap = 1;
                break;
            }
        }
    struct diag_shadow_cost *cost = &g_diag_win.hazard.writes[kind];
    cost->count++;
    cost->bytes += bytes;
    cost->hits += overlap;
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
    uint64_t seg[SEGC_N - SEGC_DIAG_FIRST];
    for (unsigned i = SEGC_DIAG_FIRST; i < SEGC_N; i++)
        seg[i - SEGC_DIAG_FIRST] = __atomic_exchange_n(&g_segc[i], 0, __ATOMIC_RELAXED);

    pthread_mutex_lock(&g_diag_mu);
    const unsigned count = g_diag_win.count;
    const uint64_t omitted = g_diag_win.omitted;
    const struct diag_land_cost land = g_diag_win.land;
    const struct diag_hazard_cost hazard = g_diag_win.hazard;
    for (unsigned i = 0; i < NVN_GPU_SHADOW_COUNT; i++) {
        g_diag_hazard_total.writes[i].count += hazard.writes[i].count;
        g_diag_hazard_total.writes[i].hits += hazard.writes[i].hits;
        g_diag_hazard_total.writes[i].bytes += hazard.writes[i].bytes;
    }
    g_diag_hazard_total.unobserved += hazard.unobserved;
    g_diag_hazard_total.conservative += hazard.conservative;
    const struct diag_hazard_cost hazard_total = g_diag_hazard_total;
    struct diag_fence_sample fences[DIAG_FENCES];
    memcpy(fences, g_diag_win.fences, count * sizeof *fences);
    memset(&g_diag_win, 0, sizeof g_diag_win);
    pthread_mutex_unlock(&g_diag_mu);

#define DIAG_SHADOW(window, kind) \
    (unsigned long long)(window).writes[kind].count, (unsigned long long)(window).writes[kind].hits, \
    (unsigned long long)(window).writes[kind].bytes
#define DIAG_SEG(index) (unsigned long long)seg[(index) - SEGC_DIAG_FIRST]
    char line[3840];
    int used = snprintf(line, sizeof line,
        "{\"v\":1,\"mask\":%u,\"final\":%d,\"submit_mu_ns\":%llu,"
        "\"qsubmit_ns\":%llu,\"sync_omitted\":%llu,"
        "\"hazard\":{\"direct_writes\":%llu,\"direct_hits\":%llu,\"direct_bytes\":%llu,"
        "\"vetoed_candidates\":%llu,\"vetoed_hits\":%llu,\"vetoed_bytes\":%llu,\"unobserved\":%llu,\"conservative\":%llu},"
        "\"hazard_total\":{\"direct_writes\":%llu,\"direct_hits\":%llu,\"direct_bytes\":%llu,"
        "\"vetoed_candidates\":%llu,\"vetoed_hits\":%llu,\"vetoed_bytes\":%llu,\"unobserved\":%llu,\"conservative\":%llu},"
        "\"land_invalidate_n\":%llu,\"land_invalidate_bytes\":%llu,\"land_invalidate_ns\":%llu,\"land\":{",
        g_nvn_diag, final, DIAG_SEG(SEGC_SUBMIT_MU_NS),
        DIAG_SEG(SEGC_QSUBMIT_NS), (unsigned long long)omitted,
        DIAG_SHADOW(hazard, NVN_GPU_SHADOW_DIRECT), DIAG_SHADOW(hazard, NVN_GPU_SHADOW_VETOED),
        (unsigned long long)hazard.unobserved, (unsigned long long)hazard.conservative,
        DIAG_SHADOW(hazard_total, NVN_GPU_SHADOW_DIRECT), DIAG_SHADOW(hazard_total, NVN_GPU_SHADOW_VETOED),
        (unsigned long long)hazard_total.unobserved, (unsigned long long)hazard_total.conservative,
        (unsigned long long)land.n, (unsigned long long)land.bytes, (unsigned long long)land.ns);
#ifdef __ANDROID__
    if (diag_on(NVN_DIAG_SYNC) && ATrace_isEnabled()) {
        ATrace_setCounter("S2A.NVN.SubmitMutexNs", (int64_t)DIAG_SEG(SEGC_SUBMIT_MU_NS));
        ATrace_setCounter("S2A.NVN.QueueSubmitNs", (int64_t)DIAG_SEG(SEGC_QSUBMIT_NS));
    }
    if (diag_on(NVN_DIAG_LAND) && ATrace_isEnabled())
        ATrace_setCounter("S2A.NVN.LandInvalidateBytes", (int64_t)land.bytes);
    if (diag_on(NVN_DIAG_HAZARD_SHADOW) && ATrace_isEnabled()) {
        ATrace_setCounter("S2A.NVN.HazardDirectHits", (int64_t)hazard_total.writes[NVN_GPU_SHADOW_DIRECT].hits);
        ATrace_setCounter("S2A.NVN.HazardVetoedHits", (int64_t)hazard_total.writes[NVN_GPU_SHADOW_VETOED].hits);
    }
#endif
#undef DIAG_SEG
#undef DIAG_SHADOW
    static const char *const sources[DIAG_LAND_BUCKETS] = {"cs_ssbo", "cs_prefix", "copy", "image", "other", "mixed"};
    for (unsigned i = 0; i < DIAG_LAND_BUCKETS; i++) {
        if (used < 0 || (size_t)used >= sizeof line - 120) return;
        used += snprintf(line + used, sizeof line - (size_t)used, "%s\"%s\":{\"bytes\":%llu,\"ns_prorated\":%llu}",
                         i ? "," : "", sources[i], (unsigned long long)land.bucket_bytes[i],
                         (unsigned long long)land.bucket_ns[i]);
    }
    if (used < 0 || (size_t)used >= sizeof line - 12) return;
    used += snprintf(line + used, sizeof line - (size_t)used, "},\"sync\":[");
    for (unsigned i = 0; i < count; i++) {
        if (used < 0 || (size_t)used >= sizeof line - 355) return;
        const struct diag_fence_sample *s = &fences[i];
        used += snprintf(line + used, sizeof line - (size_t)used,
            "%s{\"fence\":%llu,\"commit_n\":%u,\"guest_n\":%u,\"commit_begin_ns\":%llu,"
            "\"commit_ns\":%llu,\"guest_begin_ns\":%llu,\"guest_ns\":%llu,\"guest_rc\":%d,"
            "\"guest_already_n\":%u,\"guest_overlap_n\":%u,\"published_ns\":%llu}",
            i ? "," : "", (unsigned long long)s->fence, s->commit_n, s->guest_n,
            (unsigned long long)s->commit_begin_ns, (unsigned long long)s->commit_ns,
            (unsigned long long)s->guest_begin_ns, (unsigned long long)s->guest_ns, s->guest_rc,
            s->guest_already_n, s->guest_overlap_n,
            (unsigned long long)s->published_ns);
    }
    if (used < 0 || (size_t)used >= sizeof line - 2) return;
    line[used++] = ']';
    static const char longframe_key[] = ",\"longframe\":";
    if (diag_on(NVN_DIAG_LONGFRAME) && nvn_vk_diag_longframe_json &&
        (size_t)used + sizeof longframe_key + 2 < sizeof line) {
        const size_t offset = (size_t)used + sizeof longframe_key - 1;
        const size_t cap = sizeof line - offset - 1;
        const size_t size = nvn_vk_diag_longframe_json(line + offset, cap);
        if (size && size < cap) {
            memcpy(line + used, longframe_key, sizeof longframe_key - 1);
            used = (int)(offset + size);
        }
    }
    line[used++] = '}';
    line[used] = '\0';
    nvn_plat_log(NVN_PLAT_LOG_INFO, "diag", line);
}

void nvn_vk_diag_report_window(void) { diag_report_window(0); }
