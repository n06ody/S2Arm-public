// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

// A witness is for host-published bytes of this Vulkan allocation. A recorded
// GPU write loses the overlapping proof even if the command is later aborted.
// Pool mirror publications follow replay's read reservation and prior-fence rule.
static pthread_mutex_t load_dc_vb_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t load_dc_vb_epoch, load_dc_vb_unknown_writer;
static unsigned load_dc_vb_unknown_pending;
enum { LOAD_DC_GPU_WRITE_LIMIT = 2048 };
struct load_dc_gpu_write {
    struct load_dc_gpu_write *next_cmd, *next_buf, **prev_buf;
    nvn_gpu_buf buf;
    uint64_t off, end;
};

static int load_dc_vb_pending(nvn_gpu_buf b, uint64_t off, uint64_t end) {
    if (b->load_dc_gpu_writes_lost || load_dc_vb_unknown_pending) return 1;
    for (const struct load_dc_gpu_write *w = b->load_dc_gpu_writes; w; w = w->next_buf)
        if (w->off < end && off < w->end) return 1;
    return 0;
}

static void load_dc_vb_write(nvn_gpu_buf b, uint64_t off, uint64_t bytes, int host) {
    if (!g.load_dc_diag_on || !b || !b->mapped || !bytes) return;
    if (off > b->bytes || bytes > b->bytes - off) {
        off = 0;
        bytes = b->bytes;
        host = 0;
    }
    pthread_mutex_lock(&load_dc_vb_mu);
    if (host && load_dc_vb_pending(b, off, off + bytes)) host = 0;
    if (host && !b->load_dc_vb && !b->load_dc_cpu_exposed)
        b->load_dc_vb = calloc(1, sizeof *b->load_dc_vb);
    if (b->load_dc_vb && b->load_dc_writer_epoch != load_dc_vb_unknown_writer) {
        b->load_dc_vb->n = 0;
        b->load_dc_writer_epoch = load_dc_vb_unknown_writer;
    }
    if (b->load_dc_vb && (!host || !b->load_dc_cpu_exposed))
        cold_ledger_write(b->load_dc_vb, off, off + bytes, ++load_dc_vb_epoch, host ? COLD_READ_HOST : 0, host);
    pthread_mutex_unlock(&load_dc_vb_mu);
}

void nvn_vk_load_dc_mirror_write_begin(nvn_gpu_buf b, uint64_t off, uint64_t bytes) {
    load_dc_vb_write(b, off, bytes, 0);
}

static void load_dc_vb_expose(nvn_gpu_buf b) {
    if (!g.load_dc_diag_on || !b || !b->mapped || b->mem_kind == NVN_GPU_MEM_POOL_MIRROR) return;
    pthread_mutex_lock(&load_dc_vb_mu);
    b->load_dc_cpu_exposed = 1;
    if (b->load_dc_vb) b->load_dc_vb->n = 0;
    pthread_mutex_unlock(&load_dc_vb_mu);
}

static void load_dc_vb_unknown_write(struct nvn_gpu_cmd_s *c) {
    if (c->load_dc_unknown_write) return;
    pthread_mutex_lock(&load_dc_vb_mu);
    c->load_dc_unknown_write = 1;
    load_dc_vb_unknown_pending++;
    load_dc_vb_unknown_writer = ++load_dc_vb_epoch;
    pthread_mutex_unlock(&load_dc_vb_mu);
}

static void load_dc_vb_gpu_write(struct nvn_gpu_cmd_s *c, nvn_gpu_buf b, uint64_t off, uint64_t bytes) {
    if (!g.load_dc_diag_on || !b || !b->mapped || !bytes) return;
    if (off > b->bytes || bytes > b->bytes - off) { off = 0; bytes = b->bytes; }
    const uint64_t end = off + bytes;
    pthread_mutex_lock(&load_dc_vb_mu);
    if (b->load_dc_vb) cold_ledger_write(b->load_dc_vb, off, end, ++load_dc_vb_epoch, 0, 0);
    if ((!b->load_dc_vb && b->mem_kind != NVN_GPU_MEM_POOL_MIRROR) || b->load_dc_cpu_exposed ||
        b->load_dc_gpu_writes_lost) goto done;
    struct load_dc_gpu_write *w = c->load_dc_gpu_writes;
    if (w && w->buf == b && w->off <= end && off <= w->end) {
        if (off < w->off) w->off = off;
        if (end > w->end) w->end = end;
        goto done;
    }
    w = c->load_dc_gpu_write_count < LOAD_DC_GPU_WRITE_LIMIT ? malloc(sizeof *w) : NULL;
    if (!w) {
        b->load_dc_gpu_writes_lost = 1;
        goto done;
    }
    *w = (struct load_dc_gpu_write){.next_cmd = c->load_dc_gpu_writes, .next_buf = b->load_dc_gpu_writes,
                                   .prev_buf = &b->load_dc_gpu_writes, .buf = b, .off = off, .end = end};
    if (w->next_buf) w->next_buf->prev_buf = &w->next_buf;
    b->load_dc_gpu_writes = c->load_dc_gpu_writes = w;
    c->load_dc_gpu_write_count++;
done:
    pthread_mutex_unlock(&load_dc_vb_mu);
}

// Command buffer references keep each affected allocation alive to retirement.
static void load_dc_finish_vb_writes(struct nvn_gpu_cmd_s *c) {
    if (!c->load_dc_gpu_writes && !c->load_dc_unknown_write) return;
    pthread_mutex_lock(&load_dc_vb_mu);
    while (c->load_dc_gpu_writes) {
        struct load_dc_gpu_write *w = c->load_dc_gpu_writes;
        c->load_dc_gpu_writes = w->next_cmd;
        *w->prev_buf = w->next_buf;
        if (w->next_buf) w->next_buf->prev_buf = w->prev_buf;
        free(w);
    }
    if (c->load_dc_unknown_write) load_dc_vb_unknown_pending--;
    pthread_mutex_unlock(&load_dc_vb_mu);
}

// Only called with load_dc_vb_mu held. The epoch is checked again in submission
// order so a producer recorded or submitted between draw and commit cannot
// silently turn the recorded CPU positions into a different GPU version.
static int load_dc_vb_published(const struct load_dc_vb_guard *guard) {
    const struct cold_ledger *versions = guard->buf->load_dc_vb;
    if (!versions || guard->buf->load_dc_writer_epoch != load_dc_vb_unknown_writer ||
        load_dc_vb_pending(guard->buf, guard->off, guard->end)) return 0;
    uint64_t off = guard->off;
    for (unsigned i = 0; i < versions->n; i++) {
        const struct cold_interval *v = &versions->span[i];
        if (v->hi <= off) continue;
        if (v->lo > off || v->epoch > guard->epoch || v->epoch <= load_dc_vb_unknown_writer) return 0;
        off = v->hi;
        if (off >= guard->end) return 1;
    }
    return 0;
}
