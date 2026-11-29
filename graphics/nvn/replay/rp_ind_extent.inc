// Included by rp_buf.c. Access histories and sample windows are protected by
// g_bmu. These intervals never participate in mirror or ordering decisions.
enum { IND_OTHER, IND_VERTEX, IND_STORAGE, IND_INDEX, IND_UBOA, IND_CBUF, IND_MIXED,
       IND_UNKNOWN, IND_ROLES, IND_HISTORY = 128 };
struct ind_access { struct byte_range bytes; unsigned role; };
struct ind_history { uint64_t sub; unsigned n, overflow; struct ind_access accesses[IND_HISTORY]; };
static int ind_mode;
static pthread_once_t ind_once = PTHREAD_ONCE_INIT;
static void ind_read_mode(void) {
    int mode = nvn_plat_flag("nvk_ind_ibuf_extent", 0);
    ind_mode = mode == 1 || mode == 2 ? mode : 0;
}
int rp_ind_extent_mode(void) { pthread_once(&ind_once, ind_read_mode); return ind_mode; }
static struct ind_window {
    uint64_t sources[RP_IND_SOURCES], cuts[IND_ROLES], large[IND_ROLES];
    uint64_t old[65], candidate[65], paired_old[65], applied, hit, miss;
} ind_stats;

static unsigned ind_bucket(uint64_t bytes) {
    return bytes ? 64u - (unsigned)__builtin_clzll(bytes) : 0;
}
void rp_ind_measure(enum rp_ind_source source, uint64_t tail, uint64_t bound, int applied, int registry) {
    pthread_mutex_lock(&g_bmu);
    ++ind_stats.sources[source];
    ++ind_stats.old[ind_bucket(tail)];
    if (source == RP_IND_CPU || source == RP_IND_ALLOC) {
        ++ind_stats.paired_old[ind_bucket(tail)];
        ++ind_stats.candidate[ind_bucket(bound)];
    }
    ind_stats.applied += applied;
    ind_stats.hit += registry == 1;
    ind_stats.miss += registry == 0;
    pthread_mutex_unlock(&g_bmu);
}

static unsigned ind_quantile(const uint64_t *bins, unsigned percentile) {
    uint64_t n = 0, seen = 0;
    for (unsigned i = 0; i < 65; ++i) n += bins[i];
    for (unsigned i = 0; i < 65; ++i) {
        seen += bins[i];
        if (seen && seen * 100 >= n * percentile) return i;
    }
    return 0;
}
static void ind_log_window(void) {
    struct ind_window w;
    pthread_mutex_lock(&g_bmu);
    w = ind_stats;
    memset(&ind_stats, 0, sizeof ind_stats);
    pthread_mutex_unlock(&g_bmu);
    unsigned long long total = 0;
    for (unsigned i = 0; i < RP_IND_SOURCES; ++i) total += w.sources[i];
    char line[520];
    snprintf(line, sizeof line, "mode=%d draws=%llu cpu=%llu gpu=%llu mapping=%llu version=%llu limit=%llu invalid=%llu arena_fail=%llu applied=%llu registry_hit=%llu miss=%llu "
             "length_bit_width_p50_p90 all_tail=%u/%u paired_tail=%u/%u candidate=%u/%u",
             ind_mode, total, (unsigned long long)w.sources[RP_IND_CPU], (unsigned long long)w.sources[RP_IND_GPU],
             (unsigned long long)w.sources[RP_IND_MAPPING], (unsigned long long)w.sources[RP_IND_VERSION],
             (unsigned long long)w.sources[RP_IND_LIMIT], (unsigned long long)w.sources[RP_IND_INVALID],
             (unsigned long long)w.sources[RP_IND_ALLOC], (unsigned long long)w.applied, (unsigned long long)w.hit,
             (unsigned long long)w.miss, ind_quantile(w.old, 50), ind_quantile(w.old, 90),
             ind_quantile(w.paired_old, 50), ind_quantile(w.paired_old, 90),
             ind_quantile(w.candidate, 50), ind_quantile(w.candidate, 90));
    nvn_plat_log(NVN_PLAT_LOG_INFO, "ind-extent", line);
    static const char *const names[] = {"OTHER","VTX","SBUFP","INDEX","UBOA","CBUF","MIXED","UNKNOWN"};
    size_t pos = 0;
    for (unsigned r = 0; r < IND_ROLES; ++r)
        pos += (size_t)snprintf(line + pos, sizeof line - pos, " %s=%llu/%llu", names[r],
            (unsigned long long)w.large[r], (unsigned long long)w.cuts[r]);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "ind-extent large_1MiB_accesses/cuts", line);
}

static unsigned ind_role(int role) {
    switch (role) {
    case RP_SYNC_INDEX: return IND_INDEX;
    case RP_SYNC_STORAGE: return IND_STORAGE;
    case RP_SYNC_UBOA: return IND_UBOA;
    case RP_SYNC_VERTEX: return IND_VERTEX;
    case RP_SYNC_CBUF: return IND_CBUF;
    default: return IND_OTHER;
    }
}
static void ind_touch(struct mirror *m, uint64_t lo, uint64_t hi, int role) {
    if (lo >= hi) return;
    unsigned tag = ind_role(role);
    if (ind_mode && hi - lo >= 1024 * 1024) ++ind_stats.large[tag];
    if (!m->ind_history) m->ind_history = calloc(1, sizeof *m->ind_history);
    struct ind_history *h = m->ind_history;
    if (!h) return;
    uint64_t sub = rp_sub_serial();
    if (sub != h->sub) { h->sub = sub; h->n = h->overflow = 0; }
    for (unsigned i = 0; i < h->n;) {
        struct ind_access a = h->accesses[i];
        if (tag != a.role || a.bytes.hi < lo || a.bytes.lo > hi) { ++i; continue; }
        if (a.bytes.lo <= lo && hi <= a.bytes.hi) return;
        if (lo > a.bytes.lo) lo = a.bytes.lo;
        if (hi < a.bytes.hi) hi = a.bytes.hi;
        h->accesses[i] = h->accesses[--h->n];
    }
    if (h->n < IND_HISTORY) h->accesses[h->n++] = (struct ind_access){{lo, hi}, tag};
    else h->overflow = 1;
}
static unsigned ind_conflict(const struct mirror *m, uint64_t lo, uint64_t hi) {
    const struct ind_history *h = m->ind_history;
    if (!h || h->sub != rp_sub_serial() || h->overflow) {
        if (rp_cut_origin_enabled()) ++cut_ind_unknown[!h ? CUT_IND_NO_TABLE :
            h->sub != rp_sub_serial() ? CUT_IND_CROSS_SUB : CUT_IND_OVERFLOW];
        return IND_UNKNOWN;
    }
    unsigned role = IND_UNKNOWN;
    for (unsigned i = 0; i < h->n; ++i) {
        const struct ind_access *a = &h->accesses[i];
        if (lo >= a->bytes.hi || hi <= a->bytes.lo) continue;
        if (role != IND_UNKNOWN && role != a->role) return IND_MIXED;
        role = a->role;
    }
    if (role == IND_UNKNOWN && rp_cut_origin_enabled()) ++cut_ind_unknown[CUT_IND_NO_OVERLAP];
    return role;
}
