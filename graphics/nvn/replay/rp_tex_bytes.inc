// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

// The dirty log observes protection chunks, including writes outside a texture.
// Keep bounded exact page slices of the uploaded source. Hashes can reject a
// changed slice quickly, but only byte equality can validate a dirty hit.
enum {
    TEX_BYTES_ONE_MAX = 8 * 1024 * 1024,
    TEX_BYTES_TOTAL_MAX = 16 * 1024 * 1024,
    TEX_BYTES_WINDOW_MIN = 512 * 1024,
    TEX_BYTES_WINDOW_MAX = 1024 * 1024,
    TEX_BYTES_MAX_RUNS = 32,
};
struct tex_byte_cache {
    struct rp_tex *owner;
    struct tex_byte_cache *newer, *older;
    const uint8_t *mem;
    size_t len, page, first, npage;
    size_t start, kept, hint;
    uint64_t map, log_id, cursor, failure_epoch;
    uint64_t hash[];   // Exact slices follow the digests, packed without boundary padding.
};
static struct tex_byte_cache *g_tex_bytes_newest, *g_tex_bytes_oldest;
static size_t g_tex_bytes_live;
#ifdef S2A_TEST_TEX_BYTES
size_t rp_test_tex_bytes_live(void) { return g_tex_bytes_live; }
#endif
static uint64_t g_tex_bytes_upload_sub;
static struct rp_auto_window g_tex_auto;
static int g_tex_bytes_on = -1;   // g_rmu; latched for the session
static _Atomic uint64_t g_tex_bytes_failure_epoch;

// A completion can run while the replay thread owns g_rmu. Invalidate
// snapshots lazily at the next resolve instead of waiting for that lock.
void rp_res_byte_upload_failed(void) {
    atomic_fetch_add_explicit(&g_tex_bytes_failure_epoch, 1, memory_order_release);
    // 先发布失效的上传，再让整池快照下一次取用时进入逐图解析。
    atomic_fetch_add_explicit(&g_pool_backing_gen, 1, memory_order_release);
}

static uint64_t tex_bytes_failure_epoch(void) {
    return atomic_load_explicit(&g_tex_bytes_failure_epoch, memory_order_acquire);
}

static void tex_bytes_unlink(struct tex_byte_cache *b) {
    if (b->newer) b->newer->older = b->older;
    else g_tex_bytes_newest = b->older;
    if (b->older) b->older->newer = b->newer;
    else g_tex_bytes_oldest = b->newer;
}

static void tex_bytes_promote(struct tex_byte_cache *b) {
    b->newer = NULL;
    b->older = g_tex_bytes_newest;
    if (b->older) b->older->newer = b;
    else g_tex_bytes_oldest = b;
    g_tex_bytes_newest = b;
}

static size_t tex_bytes_size(const struct tex_byte_cache *b) {
    return sizeof *b + b->npage * sizeof b->hash[0] + b->kept;
}

static uint8_t *tex_bytes_data(struct tex_byte_cache *b) {
    return (uint8_t *)(b->hash + b->npage);
}

static void tex_bytes_free(struct tex_byte_cache *b) {
    if (!b) return;
    g_tex_bytes_live -= tex_bytes_size(b);
    free(b);
}

static void tex_bytes_drop(struct rp_tex *x) {
    struct tex_byte_cache *b = x->byte_cache;
    if (!b) return;
    x->byte_cache = NULL;
    tex_bytes_unlink(b);
    tex_bytes_free(b);
}

struct tex_byte_run { uintptr_t lo, hi; };
struct tex_byte_runs {
    unsigned n;
    int overflow;
    struct tex_byte_run ranges[TEX_BYTES_MAX_RUNS];
};

// Clip to the texture window in the caller. Merge overlapping or adjacent
// intervals before comparing, including repeated events for the same chunk.
static void tex_bytes_add(struct tex_byte_runs *r, uintptr_t lo, uintptr_t hi) {
    if (r->overflow) return;
    for (unsigned i = 0; i < r->n; ) {
        struct tex_byte_run run = r->ranges[i];
        if (lo > run.hi || run.lo > hi) { i++; continue; }
        if (run.lo < lo) lo = run.lo;
        if (run.hi > hi) hi = run.hi;
        r->ranges[i] = r->ranges[--r->n];
        i = 0;   // the extended interval can now join an earlier one
    }
    if (r->n == TEX_BYTES_MAX_RUNS) { r->overflow = 1; return; }
    r->ranges[r->n++] = (struct tex_byte_run){lo, hi};
}

// The head must still equal the fully consumed cursor sampled before
// re-protection. A new reservation, even before its write generation is
// published, can cover bytes outside the compared intervals. A gap in the
// log likewise leaves the consumed cursor behind the head.
static int tex_bytes_stable(const struct rp_tex *x, const tex_t *t, uint64_t map,
                            uint64_t cursor, uint64_t stamp) {
    uint64_t id, head;
    return x->span && x->log_span == x->span &&
           map == nvn_dirty_mapping_generation() &&
           !rp_buf_gpu_pending((uintptr_t)t->mem, t->L.size) &&
           tex_pages_armed(x, t) &&
           !nvn_dirty_since(t->mem, t->L.size, stamp) &&
           nvn_dirty_log_open(x->span, &id, &head) && id == x->log_id && head == cursor;
}

// nvn_mtl.m span_hash：四条独立的 64 位混合链，尾字节仍逐字节读。
static uint64_t tex_span_hash(const uint8_t *src, size_t n) {
#ifdef S2A_TEST_TEX_BYTES
    extern int rp_test_tex_hash_collision(void);
    if (rp_test_tex_hash_collision()) return 0;
#endif
    uint64_t a = 0x9e3779b97f4a7c15ull ^ n, b = 0xbf58476d1ce4e5b9ull ^ n;
    uint64_t c = 0x94d049bb133111ebull ^ n, d = 0x2545f4914f6cdd1dull ^ n, w;
    for (; n >= 32; src += 32, n -= 32) {
        memcpy(&w, src, 8);      a = (a ^ w) * 0xff51afd7ed558ccdull; a ^= a >> 32;
        memcpy(&w, src + 8, 8);  b = (b ^ w) * 0x2545f4914f6cdd1dull; b ^= b >> 32;
        memcpy(&w, src + 16, 8); c = (c ^ w) * 0x94d049bb133111ebull; c ^= c >> 32;
        memcpy(&w, src + 24, 8); d = (d ^ w) * 0x9e3779b97f4a7c15ull; d ^= d >> 32;
    }
    for (; n >= 8; src += 8, n -= 8) {
        memcpy(&w, src, 8); a = (a ^ w) * 0xff51afd7ed558ccdull; a ^= a >> 32;
    }
    for (; n; src++, n--) a = (a ^ *src) * 0x100000001b3ull;
    return a ^ b ^ c ^ d;
}

// Offsets are relative to the texture, but digest boundaries follow host pages.
static size_t tex_bytes_bias(const struct tex_byte_cache *b) {
    return (uintptr_t)b->mem % b->page;
}

static size_t tex_bytes_page_offset(const struct tex_byte_cache *b, size_t page) {
    const size_t offset = page * b->page, bias = tex_bytes_bias(b);
    return offset > bias ? offset - bias : 0;
}

static size_t tex_bytes_page_len(const struct tex_byte_cache *b, size_t page, size_t start) {
    const size_t end = tex_bytes_page_offset(b, page + 1);
    return (end < b->len ? end : b->len) - start;
}

static size_t tex_bytes_hint(const struct rp_tex *x, const tex_t *t) {
    const struct tex_byte_cache *b = x->byte_cache;
    if (!b || b->mem != t->mem || b->len != t->L.size ||
        b->log_id != x->log_id || b->map != nvn_dirty_mapping_generation()) return 0;
    return b->hint;
}

static int tex_bytes_unchanged(struct rp_tex *x, const tex_t *t, const struct tex_byte_runs *r) {
    struct tex_byte_cache *b = x->byte_cache;
    if (!b || b->mem != t->mem || b->len != t->L.size || b->log_id != x->log_id ||
        b->map != nvn_dirty_mapping_generation() || r->overflow || !r->n ||
        rp_buf_gpu_pending((uintptr_t)t->mem, t->L.size)) return 0;

    // An uncovered dirty slice always requires a real upload. Capture a
    // window around that slice next time so repeated writes can hit.
    size_t missing = b->len;
    for (unsigned i = 0; i < r->n; i++) {
        const size_t lo = r->ranges[i].lo - (uintptr_t)b->mem;
        const size_t hi = r->ranges[i].hi - (uintptr_t)b->mem;
        if ((lo < b->start || hi > b->start + b->kept) && lo < missing) missing = lo;
    }
    if (missing < b->len) { b->hint = missing; return 0; }

    const uint64_t cursor = x->log_cur, stamp = nvn_dirty_now();
    nvn_dirty_protect(t->mem, t->L.size);
    if (!tex_bytes_stable(x, t, b->map, cursor, stamp)) return 0;
    int equal = 1;
    const size_t bias = tex_bytes_bias(b);
    for (unsigned i = 0; equal && i < r->n; i++) {
        const size_t first = (r->ranges[i].lo - (uintptr_t)b->mem + bias) / b->page;
        const size_t last = (r->ranges[i].hi - (uintptr_t)b->mem + bias - 1) / b->page;
        for (size_t page = first; page <= last; page++) {
            const size_t lo = tex_bytes_page_offset(b, page), len = tex_bytes_page_len(b, page, lo);
            const uint8_t *raw = b->mem + lo;
            if (tex_span_hash(raw, len) != b->hash[page - b->first] ||
                memcmp(raw, tex_bytes_data(b) + lo - b->start, len)) { equal = 0; break; }
        }
    }
    if (!tex_bytes_stable(x, t, b->map, cursor, stamp) ||
        b->failure_epoch != tex_bytes_failure_epoch()) return 0;
    if (!equal) { rp_perf_add(RP_PERF_TEX_BYTE_CHANGED, 1); return 0; }

    // Keep the pre-protect cursor and stamp, never the head after comparison.
    x->stamp = stamp;
    tex_bytes_unlink(b);
    tex_bytes_promote(b);
    if (g_tex_bytes_on == 2) rp_auto_observe(&g_tex_auto, b->len, b->len, 0);
    rp_perf_add(RP_PERF_TEX_BYTE_EQUAL, 1);
    rp_perf_add(RP_PERF_TEX_BYTE_SKIPPED, b->len);
    return 1;
}

// Multi-read encoders still consume one immutable source. Only their
// in-flight copy is full-sized when the exact retained window is smaller.
static struct tex_byte_cache *tex_bytes_capture(struct rp_tex *x, const tex_t *t, uint64_t stamp,
                                                size_t hint, uint8_t **upload_snapshot) {
    const uint64_t map = nvn_dirty_mapping_generation(), cursor = x->log_cur;
    if (!tex_bytes_stable(x, t, map, cursor, stamp)) return NULL;
    const size_t page = nvn_dirty_page_size();
    if (!page || page > TEX_BYTES_WINDOW_MAX || (page & (page - 1))) return NULL;
    struct tex_byte_cache layout = {
        .owner = x, .mem = t->mem, .len = (size_t)t->L.size, .page = page,
        .map = map, .log_id = x->log_id, .cursor = cursor, .failure_epoch = tex_bytes_failure_epoch(),
    };
    const size_t bias = tex_bytes_bias(&layout), pages = (bias + layout.len + page - 1) / page;
    size_t limit = 64 * page;
    if (limit < TEX_BYTES_WINDOW_MIN) limit = TEX_BYTES_WINDOW_MIN;
    if (limit > TEX_BYTES_WINDOW_MAX) limit = TEX_BYTES_WINDOW_MAX;
    layout.npage = pages < limit / page ? pages : limit / page;
    layout.first = (bias + hint) / page;
    if (layout.first > pages - layout.npage) layout.first = pages - layout.npage;
    layout.hint = layout.start = tex_bytes_page_offset(&layout, layout.first);
    const size_t end = tex_bytes_page_offset(&layout, layout.first + layout.npage);
    layout.kept = (end < layout.len ? end : layout.len) - layout.start;

    const size_t space = tex_bytes_size(&layout);
    while (g_tex_bytes_live > TEX_BYTES_TOTAL_MAX - space)
        tex_bytes_drop(g_tex_bytes_oldest->owner);
    struct tex_byte_cache *b = malloc(space);
    if (!b) return NULL;
    *b = layout;
    g_tex_bytes_live += space;
    uint8_t *snapshot = NULL;
    const uint8_t *source = t->mem;
    if (upload_snapshot && b->kept < b->len) {
        snapshot = malloc(b->len);
        if (!snapshot) { tex_bytes_free(b); return NULL; }
        memcpy(snapshot, t->mem, b->len);
        source = snapshot;
    }
    memcpy(tex_bytes_data(b), source + b->start, b->kept);
    if (!tex_bytes_stable(x, t, map, cursor, stamp)) {
        free(snapshot);
        tex_bytes_free(b);
        return NULL;
    }
    for (size_t i = 0; i < b->npage; i++) {
        const size_t p = b->first + i, lo = tex_bytes_page_offset(b, p);
        b->hash[i] = tex_span_hash(tex_bytes_data(b) + lo - b->start, tex_bytes_page_len(b, p, lo));
    }
    if (upload_snapshot) *upload_snapshot = snapshot;
    return b;
}
