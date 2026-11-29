// Observational only. Called with g_bmu held at a physical mirror cut.
enum cut_page_origin {
    CUT_ENTRY, CUT_UPDATE, CUT_COPY, CUT_CLEAR, CUT_CONCURRENT, CUT_UNKNOWN, CUT_ORIGINS
};
static const char *const cut_origin_names[CUT_ORIGINS] = {
    "submit_entry_dirty", "in_submit_update_ubo", "in_submit_copy_buf",
    "in_submit_clear_buf", "in_submit_concurrent_cpu", "unknown",
};
enum { CUT_TOP = 4, CUT_LARGE = 1024 * 1024 };
struct cut_sample {
    nvn_gpu_buf mirror;
    uint64_t sub, seg, off, len;
    unsigned origins;
    int has_gw, has_land, repeat;
};
struct cut_sbufp {
    uint64_t raw, effective, off;
    unsigned stage, slot;
};
static struct cut_window {
    uint64_t pages[CUT_ORIGINS], cuts, raw_zero, raw_large, raw_small;
    unsigned nsamples, nbindings;
    struct cut_sample samples[CUT_TOP];
    struct cut_sbufp bindings[CUT_TOP];
} cut_window;

static int cut_main_hit(const struct mirror_exact *x, uint64_t lo, uint64_t hi) {
    if (g_exact_guard) {
        const unsigned first = exact_first_range(x, lo, 0);
        return first < x->n && x->ranges[first].lo < hi;
    }
    for (unsigned i = 0; i < x->n; i++)
        if (x->ranges[i].lo < hi && lo < x->ranges[i].hi) return 1;
    return 0;
}

static unsigned cut_page_origin(const struct shadow *s, const struct mirror *m, uint64_t page,
                                uint64_t begin, uint64_t end, uint64_t stamp) {
    uint64_t gen = 0;
    if (!s->span || s->untracked || cut_mapping != nvn_dirty_mapping_generation() ||
        nvn_dirty_page_gens(s->span, s->mem + begin, end - begin, &gen, 1) != 1 ||
        !gen || gen > stamp || gen <= m->synced[page]) return CUT_UNKNOWN;
    if (gen <= cut_entry_gen) return CUT_ENTRY;
    switch (nvn_dirty_cut_source ? nvn_dirty_cut_source(gen) : NVN_CUT_UNKNOWN) {
        case NVN_CUT_UPDATE: return CUT_UPDATE;
        case NVN_CUT_COPY: return CUT_COPY;
        case NVN_CUT_CLEAR: return CUT_CLEAR;
        case NVN_CUT_CPU_FAULT: return CUT_CONCURRENT;
        default: return CUT_UNKNOWN;
    }
}

static void cut_origin_record(const struct shadow *s, const struct mirror *m, uint64_t lo, uint64_t hi, uint64_t stamp) {
    const struct mirror_exact *x = m->cut_main;
    const uint64_t sub = rp_sub_serial(), page_bytes = nvn_dirty_page_size();
    if (!x || x->sub != sub || x->incomplete || (!g_exact_guard && x->n > EXACT_RANGES) || lo >= hi)
        return;
    struct cut_sample sample = {.mirror = m->buf, .sub = sub, .seg = rp_seg_serial(), .off = lo, .len = hi - lo};
    for (uint64_t begin = lo; begin < hi;) {
        const uintptr_t address = (uintptr_t)s->mem + begin;
        const uint64_t page = (address - s->page0) / page_bytes;
        uint64_t end = begin + page_bytes - (address - s->page0) % page_bytes;
        if (end > hi) end = hi;
        for (uint64_t a = begin; a < end;) {
            const struct sync_span span = sync_next_span(s, a, end);
            if (!span.gpu_owned && cut_main_hit(x, a, span.end)) {
                const unsigned origin = cut_page_origin(s, m, page, begin, end, stamp);
                ++cut_window.pages[origin];
                sample.origins |= 1u << origin;
                break;
            }
            a = span.end;
        }
        begin = end;
    }
    if (!sample.origins) return;
    ++cut_window.cuts;
    if (cut_window.nsamples >= CUT_TOP) return;
    sample.has_gw = gpu_write_hit(s, lo, hi);
    sample.has_land = landing_hit(s, lo, hi);
    for (unsigned i = 0; i < cut_window.nsamples; i++) {
        const struct cut_sample *old = &cut_window.samples[i];
        if (old->mirror == sample.mirror && old->sub == sub && old->seg == sample.seg &&
            lo < old->off + old->len && old->off < hi) sample.repeat = 1;
    }
    cut_window.samples[cut_window.nsamples++] = sample;
}

// Called only for successfully resolved storage slots, after the resolve lock.
void rp_cut_origin_sbufp(unsigned stage, unsigned slot, uint64_t raw, uint64_t effective, uint64_t off) {
    if (effective < CUT_LARGE || !rp_cut_origin_enabled()) return;
    const struct cut_sbufp item = {raw, effective, off, stage, slot};
    pthread_mutex_lock(&g_bmu);
    if (!raw) ++cut_window.raw_zero;
    else if (raw >= CUT_LARGE) ++cut_window.raw_large;
    else ++cut_window.raw_small;
    unsigned insert = cut_window.nbindings;
    for (unsigned i = 0; i < cut_window.nbindings; i++) {
        const struct cut_sbufp *b = &cut_window.bindings[i];
        if (b->stage == stage && b->slot == slot && b->raw == raw && b->effective == effective && b->off == off) {
            pthread_mutex_unlock(&g_bmu);
            return;
        }
        if (insert == cut_window.nbindings && effective > b->effective) insert = i;
    }
    if (insert < CUT_TOP) {
        if (cut_window.nbindings < CUT_TOP) ++cut_window.nbindings;
        for (unsigned i = cut_window.nbindings - 1; i > insert; i--)
            cut_window.bindings[i] = cut_window.bindings[i - 1];
        cut_window.bindings[insert] = item;
    }
    pthread_mutex_unlock(&g_bmu);
}

static void cut_origin_log(void) {
    struct cut_window snapshot;
    uint64_t unknown[CUT_IND_CAUSES];
    pthread_mutex_lock(&g_bmu);
    snapshot = cut_window;
    memcpy(unknown, cut_ind_unknown, sizeof unknown);
    memset(&cut_window, 0, sizeof cut_window);
    memset(cut_ind_unknown, 0, sizeof cut_ind_unknown);
    pthread_mutex_unlock(&g_bmu);

    char line[512];
    snprintf(line, sizeof line,
             "cuts=%llu submit_entry_dirty=%llu in_submit_update_ubo=%llu in_submit_copy_buf=%llu "
             "in_submit_clear_buf=%llu in_submit_concurrent_cpu=%llu unknown=%llu "
             "raw_size_zero=%llu raw_size_explicit_ge1M=%llu raw_size_explicit_lt1M=%llu "
             "no_table=%llu cross_sub=%llu overflow=%llu no_overlap=%llu",
             (unsigned long long)snapshot.cuts, (unsigned long long)snapshot.pages[CUT_ENTRY],
             (unsigned long long)snapshot.pages[CUT_UPDATE], (unsigned long long)snapshot.pages[CUT_COPY],
             (unsigned long long)snapshot.pages[CUT_CLEAR], (unsigned long long)snapshot.pages[CUT_CONCURRENT],
             (unsigned long long)snapshot.pages[CUT_UNKNOWN], (unsigned long long)snapshot.raw_zero,
             (unsigned long long)snapshot.raw_large, (unsigned long long)snapshot.raw_small,
             (unsigned long long)unknown[CUT_IND_NO_TABLE], (unsigned long long)unknown[CUT_IND_CROSS_SUB],
             (unsigned long long)unknown[CUT_IND_OVERFLOW], (unsigned long long)unknown[CUT_IND_NO_OVERLAP]);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "cut-origin", line);
    for (unsigned i = 0; i < snapshot.nsamples; i++) {
        const struct cut_sample *a = &snapshot.samples[i];
        const char *origin = (a->origins & (a->origins - 1)) ? "mixed" : cut_origin_names[__builtin_ctz(a->origins)];
        snprintf(line, sizeof line, "hot=%u off=%llu len=%llu origin=%s has_gw=%d has_land=%d sub=%llu seg=%llu repeat=%d",
                 i + 1, (unsigned long long)a->off, (unsigned long long)a->len, origin, a->has_gw, a->has_land,
                 (unsigned long long)a->sub, (unsigned long long)a->seg, a->repeat);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "cut-origin", line);
    }
    for (unsigned i = 0; i < snapshot.nbindings; i++) {
        const struct cut_sbufp *b = &snapshot.bindings[i];
        snprintf(line, sizeof line, "sbufp=%u stage=%u slot=%u raw_size=%llu eff_len=%llu off=%llu",
                 i + 1, b->stage, b->slot, (unsigned long long)b->raw, (unsigned long long)b->effective,
                 (unsigned long long)b->off);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "cut-origin", line);
    }
}
