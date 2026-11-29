// Entry keys and the last bound descriptor belong to the submission thread.
// Keep the complete normalized descriptor for equality, including stage handles.
// The entry holds no ownership of handles and never submits work through them.
enum { PIPE_PREVIEW_MAX = 16 };
static struct pipe_preview {
    const void *record;
    unsigned ordinal;
    int miss;
    uint8_t identity[32];
    uint64_t captured_ns;
    nvn_gpu_pipe_desc key;
} preview_entries[PIPE_PREVIEW_MAX];
static uint64_t preview_submit;
static const uint64_t *preview_live_submit;
static const unsigned *preview_live_ordinal;
static const struct rp_pipe_scan *preview_scan_result;
static unsigned preview_count;
static int preview_active;

void rp_pipe_preview_begin(const uint64_t *submit, const unsigned *ordinal, const struct rp_pipe_scan *scan, int mode) {
    preview_submit = *submit;
    preview_live_submit = submit;
    preview_live_ordinal = ordinal;
    preview_scan_result = scan;
    preview_count = 0;
    preview_active = mode;
}

static void preview_normalize(nvn_gpu_pipe_desc *key) {
    if (nvn_vk_pipe_desc_normalize) nvn_vk_pipe_desc_normalize(key);
}

// Only predict ordinary attachment views. Color-to-depth or block-format
// shadows depend on resource creation, and an idle DS may disappear at pass begin.
static int preview_attachments(const struct rp_state *state, const p_set_rt *rt,
                               uint32_t writes, uint8_t *attached) {
    uint8_t wanted = 0;
    for (int i = 0; i < rt->n; ++i)
        if ((writes >> (4 * i)) & 15u) wanted |= (uint8_t)(1u << i);
    *attached = rp_target_select_colors(rt, wanted);
    if (!*attached && !rt->depth) return RP_PERF_MISS_OTHER;
    for (int i = 0; i < rt->n; ++i) {
        if (!(*attached & (1u << i))) continue;
        const tex_t *t = rt->color[i];
        nvn_fmt_info base, view;
        uint32_t fmt = rt->has_cview[i] && rt->cview[i].set_format ? rt->cview[i].format : t->d.format;
        if ((t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) || !nvn_fmt_info_of(t->d.format, &base) ||
            base.bw != 1 || base.bh != 1 || base.depth || base.stencil ||
            !nvn_fmt_info_of(fmt, &view) || view.bw != 1 || view.bh != 1 || view.depth || view.stencil)
            return rt->n > 1 ? RP_PERF_MISS_MRT : RP_PERF_MISS_RESOURCE;
    }
    if (rt->depth) {
        static int omit_idle = -1;
        if (omit_idle < 0) omit_idle = nvn_plat_flag("nvk_pass_idle_ds_drop", 0) != 0;
        const tex_t *t = rt->depth;
        nvn_fmt_info fi;
        if ((t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) || !nvn_fmt_info_of(t->d.format, &fi) ||
            !(fi.depth || fi.stencil) ||
            (rt->has_dview && rt->dview.set_format && rt->dview.format != (uint32_t)t->d.format) ||
            (omit_idle && *attached && !(state->ds.dt || state->ds.dw || state->ds.st)))
            return RP_PERF_MISS_DEPTH;
    }
    return 0;
}

void rp_pipe_preview_draw(const struct rp_state *state, const struct rp_shader_req *q, const p_set_rt *rt,
                          const void *record, unsigned ordinal, int dynamic) {
    if (preview_count >= PIPE_PREVIEW_MAX) return;
    struct pipe_preview *entry = &preview_entries[preview_count++];
    entry->record = record;
    entry->ordinal = ordinal;
    entry->miss = dynamic ? RP_PERF_MISS_DYNAMIC : RP_PERF_MISS_OTHER;
    if (dynamic || !rp_shader_preview_borrow || !rp_shader_prog_return ||
        q->prim > NVN_DRAW_PRIMITIVE_TRIANGLE_FAN || state->tf_on || state->restart.on) return;
    const struct rp_prog *prog = NULL;
    int borrowed = rp_shader_preview_borrow(state, q, rt, &prog);
    if (borrowed != 1) {
        if (!borrowed) entry->miss = RP_PERF_MISS_UNPUB;
        else if (borrowed == -RP_LOOKAHEAD_RESOURCE) entry->miss = RP_PERF_MISS_RESOURCE;
        else if (borrowed == -RP_LOOKAHEAD_DYNAMIC_UBO || borrowed == -RP_LOOKAHEAD_DESCRIPTOR_CHANGED)
            entry->miss = RP_PERF_MISS_DYNAMIC;
        return;
    }
    uint32_t writes = pipe_color_writes(state, prog);
    if (prog->cold || prog->layer_out || prog->sh[3] || prog->sh[4]) goto release;
    for (int i = 0; i < 16; ++i) if (prog->attr_mask & (1u << i)) {
        if (i >= state->nattr) goto release;
        const va_st *attr = &state->attr[i];
        if (!attr->fmt || attr->stream >= 16 ||
            (rp_fmt_caps(attr->fmt) & NVN_GPU_FMT_VERTEX_CPU) ||
            (nvn_vattr_must_cpu_decode && nvn_vattr_must_cpu_decode(attr->fmt))) goto release;
    }
    uint8_t attached;
    entry->miss = preview_attachments(state, rt, writes, &attached);
    if (entry->miss) goto release;
    struct recipe_env env = recipe_environment(state, rt, attached, rt->depth != NULL, writes);
    struct rp_vertex_decode decoded = {0};
    uint8_t refused = 0;
    entry->key = make_pipe_desc(state, prog, &env, rt, q->prim, 0, 0, -1, &decoded,
                                !rp_depth_zero(), writes, &refused);
    entry->captured_ns = dt_now();
    memcpy(entry->identity, prog->identity, sizeof entry->identity);
    if (preview_active == 2 && nvn_vk_pipe_demand_preview)
        nvn_vk_pipe_demand_preview(&entry->key, entry->identity);
    preview_normalize(&entry->key);
    rp_perf_add(RP_PERF_PREVIEW_KEYS, 1);
release:
    rp_shader_prog_return(prog->identity);
}

// Compare every emitted draw against its bound logical PSO, including repeated
// draws that reuse it. Keep one example per outcome for the five-second report.
static nvn_gpu_pipe_desc preview_bound;
enum preview_result { PREVIEW_MATCH, PREVIEW_WRONG, PREVIEW_MISS, PREVIEW_RESULTS };
struct preview_sample {
    uint64_t submit, lead_ns;
    unsigned draw;
    rp_pfail_k actual, predicted;
    uint8_t identity[32], predicted_identity[32];
};
static pthread_mutex_t preview_mu = PTHREAD_MUTEX_INITIALIZER;
static struct preview_sample preview_samples[PREVIEW_RESULTS];

static void preview_reset(void) {
    preview_active = 0;
    preview_count = 0;
    pthread_mutex_lock(&preview_mu);
    memset(preview_samples, 0, sizeof preview_samples);
    pthread_mutex_unlock(&preview_mu);
}

static void preview_compare(const void *record, const struct rp_prog *prog, uint64_t need_ns) {
    if (*preview_live_submit != preview_submit) return;
    const unsigned ordinal = *preview_live_ordinal;
    const struct pipe_preview *found = NULL;
    enum preview_result result = PREVIEW_MISS;
    int miss = ordinal > preview_scan_result->draws ? preview_scan_result->tail_reason : RP_PERF_MISS_OTHER;
    for (unsigned i = 0; i < preview_count; ++i) {
        struct pipe_preview *entry = &preview_entries[i];
        if (!record || entry->record != record || entry->ordinal != ordinal) continue;
        entry->record = NULL;
        if (entry->miss) { miss = entry->miss; break; }
        found = entry;
        result = !memcmp(entry->identity, prog->identity, sizeof entry->identity) &&
                 !memcmp(&preview_bound, &entry->key, sizeof preview_bound) ? PREVIEW_MATCH : PREVIEW_WRONG;
        break;
    }
    const uint64_t lead = found ? need_ns - found->captured_ns : 0;
    rp_perf_add(result == PREVIEW_MATCH ? RP_PERF_PREVIEW_MATCH :
                result == PREVIEW_WRONG ? RP_PERF_PREVIEW_WRONG : miss, 1);
    if (result == PREVIEW_MATCH) rp_perf_add(RP_PERF_PREVIEW_LEAD_NS, lead);
    pthread_mutex_lock(&preview_mu);
    struct preview_sample *sample = &preview_samples[result];
    if (!sample->draw) {
        sample->submit = preview_submit;
        sample->draw = ordinal;
        sample->lead_ns = lead;
        sample->actual = rp_pfail_key(&preview_bound);
        memcpy(sample->identity, prog->identity, sizeof sample->identity);
        if (found) {
            sample->predicted = rp_pfail_key(&found->key);
            memcpy(sample->predicted_identity, found->identity, sizeof sample->predicted_identity);
        }
    }
    pthread_mutex_unlock(&preview_mu);
}

static void preview_identity_hex(char out[65], const uint8_t id[32]) {
    const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32; ++i) {
        out[2 * i] = hex[id[i] >> 4];
        out[2 * i + 1] = hex[id[i] & 15];
    }
    out[64] = 0;
}

void rp_pipe_preview_samples(char *out, size_t size) {
    static const char *const labels[] = {"match", "wrong", "miss"};
    struct preview_sample samples[PREVIEW_RESULTS];
    pthread_mutex_lock(&preview_mu);
    memcpy(samples, preview_samples, sizeof samples);
    memset(preview_samples, 0, sizeof preview_samples);
    pthread_mutex_unlock(&preview_mu);
    size_t used = 0;
    for (unsigned i = 0; i < PREVIEW_RESULTS && used < size; ++i) {
        const struct preview_sample *s = &samples[i];
        if (!s->draw) continue;
        char id[65], predicted_id[65];
        preview_identity_hex(id, s->identity);
        preview_identity_hex(predicted_id, s->predicted_identity);
        int n = snprintf(out + used, size - used,
            " [%s submit=%llu draw=%u key=%016llx%016llx identity=%s lead_us=%llu",
            labels[i], (unsigned long long)s->submit, s->draw, (unsigned long long)s->actual.a,
            (unsigned long long)s->actual.b, id, (unsigned long long)(s->lead_ns / 1000));
        if (n < 0 || (size_t)n >= size - used) return;
        used += (size_t)n;
        if (i == PREVIEW_WRONG)
            n = snprintf(out + used, size - used, " preview_key=%016llx%016llx borrowed_identity=%s]",
                         (unsigned long long)s->predicted.a, (unsigned long long)s->predicted.b, predicted_id);
        else n = snprintf(out + used, size - used, "]");
        if (n < 0 || (size_t)n >= size - used) return;
        used += (size_t)n;
    }
}
