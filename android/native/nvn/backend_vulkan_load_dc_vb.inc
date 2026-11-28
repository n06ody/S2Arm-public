// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

// A witness is for host-published bytes of this Vulkan allocation. A recorded
// GPU write loses the overlapping proof even if the command is later aborted.
// Pool mirror publications follow replay's read reservation and prior-fence rule.
static pthread_mutex_t load_dc_vb_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t load_dc_cmd_id, load_dc_vb_epoch, load_dc_vb_unknown_writer;
static unsigned load_dc_vb_unknown_pending;
static struct load_dc_vb_event load_dc_vb_unknown_event;

enum load_dc_vb_write_kind {
    LDC_WRITE_NONE, LDC_WRITE_HOST_INIT, LDC_WRITE_HOST_BEGIN, LDC_WRITE_HOST_PUBLISH,
    LDC_WRITE_HOST_BLOCKED, LDC_WRITE_UPLOAD, LDC_WRITE_TRANSFER, LDC_WRITE_COMPUTE,
    LDC_WRITE_GRAPHICS, LDC_WRITE_UNKNOWN, LDC_WRITE_KIND_COUNT
};
enum load_dc_vb_phase { LDC_VB_PHASE_NONE, LDC_VB_DRAW, LDC_VB_CLOSE, LDC_VB_SUBMIT, LDC_VB_PHASE_COUNT };
enum load_dc_vb_version {
    LDC_VBV_OK, LDC_VBV_UNMAPPED, LDC_VBV_EXPOSED, LDC_VBV_UNPUBLISHED, LDC_VBV_GAP,
    LDC_VBV_PENDING, LDC_VBV_LOST, LDC_VBV_GLOBAL, LDC_VBV_NEWER, LDC_VBV_QUEUE_FULL,
    LDC_VBV_QUEUE_OOM, LDC_VBV_ABORTED, LDC_VBV_COUNT
};
enum { LOAD_DC_GPU_WRITE_LIMIT = 2048, LOAD_DC_VB_HISTORY_CAP = 8 };
struct load_dc_vb_history {
    unsigned next, count;
    struct load_dc_vb_event entries[LOAD_DC_VB_HISTORY_CAP];
};
struct load_dc_gpu_write {
    struct load_dc_gpu_write *next_cmd, *next_buf, **prev_buf;
    nvn_gpu_buf buf;
    uint64_t off, end;
    struct load_dc_vb_event event;
};

void nvn_vk_load_dc_cmd_scope(nvn_gpu_cmd c, uint64_t replay, uint64_t segment, int pre) {
    if (!g.load_dc_diag_on || !c) return;
    c->load_dc_order.replay = replay;
    c->load_dc_order.segment = segment;
    c->load_dc_order.part = pre ? LDC_PART_PRE : LDC_PART_MAIN;
}

static const struct load_dc_gpu_write *load_dc_vb_overlap(const struct nvn_gpu_buf_s *b, uint64_t off, uint64_t end) {
    for (const struct load_dc_gpu_write *w = b->load_dc_gpu_writes; w; w = w->next_buf)
        if (w->off < end && off < w->end) return w;
    return NULL;
}

// 环满只损失归因样本。证书仍由原区间账和完整挂起写链判定。
static struct load_dc_vb_event load_dc_vb_last(const struct nvn_gpu_buf_s *b, uint64_t off, uint64_t end, uint64_t cmd) {
    const struct load_dc_vb_history *h = b->load_dc_vb_history;
    if (h) for (unsigned i = 0; i < h->count; i++) {
        const struct load_dc_vb_event *e = &h->entries[(h->next + LOAD_DC_VB_HISTORY_CAP - 1 - i) % LOAD_DC_VB_HISTORY_CAP];
        if (e->off < end && off < e->end && (!cmd || e->order.cmd == cmd)) return *e;
    }
    return (struct load_dc_vb_event){0};
}

static struct load_dc_vb_event load_dc_vb_trace(nvn_gpu_buf b, uint64_t off, uint64_t end,
                                                enum load_dc_vb_write_kind kind, struct load_dc_order order) {
    const struct load_dc_vb_event event = {.order = order, .epoch = ++load_dc_vb_epoch,
                                           .off = off, .end = end, .kind = (uint8_t)kind};
    if (!b->load_dc_vb_history) b->load_dc_vb_history = calloc(1, sizeof *b->load_dc_vb_history);
    struct load_dc_vb_history *h = b->load_dc_vb_history;
    if (h) {
        h->entries[h->next] = event;
        h->next = (h->next + 1) % LOAD_DC_VB_HISTORY_CAP;
        if (h->count < LOAD_DC_VB_HISTORY_CAP) h->count++;
    }
    return event;
}

static void load_dc_vb_write(nvn_gpu_buf b, uint64_t off, uint64_t bytes, enum load_dc_vb_write_kind kind,
                              struct load_dc_order order) {
    if (!g.load_dc_diag_on || !b || !b->mapped || !bytes) return;
    int host = kind == LDC_WRITE_HOST_INIT || kind == LDC_WRITE_HOST_PUBLISH;
    if (off > b->bytes || bytes > b->bytes - off) {
        off = 0;
        bytes = b->bytes;
        host = 0;
        kind = LDC_WRITE_UNKNOWN;
    }
    pthread_mutex_lock(&load_dc_vb_mu);
    if (kind == LDC_WRITE_HOST_PUBLISH) {
        const struct load_dc_vb_event begin = load_dc_vb_last(b, off, off + bytes, 0);
        if (begin.kind == LDC_WRITE_HOST_BEGIN && begin.off == off && begin.end == off + bytes) order = begin.order;
    }
    if (host && (b->load_dc_gpu_writes_lost || load_dc_vb_unknown_pending || load_dc_vb_overlap(b, off, off + bytes))) {
        host = 0;
        kind = LDC_WRITE_HOST_BLOCKED;
    }
    const struct load_dc_vb_event event = load_dc_vb_trace(b, off, off + bytes, kind, order);
    if (host && !b->load_dc_vb && !b->load_dc_cpu_exposed)
        b->load_dc_vb = calloc(1, sizeof *b->load_dc_vb);
    if (b->load_dc_vb && b->load_dc_writer_epoch != load_dc_vb_unknown_writer) {
        b->load_dc_vb->n = 0;
        b->load_dc_writer_epoch = load_dc_vb_unknown_writer;
    }
    if (b->load_dc_vb && (!host || !b->load_dc_cpu_exposed))
        cold_ledger_write(b->load_dc_vb, off, off + bytes, event.epoch, host ? COLD_READ_HOST : 0, host);
    pthread_mutex_unlock(&load_dc_vb_mu);
}

void nvn_vk_load_dc_mirror_write_begin(nvn_gpu_buf b, uint64_t off, uint64_t bytes, uint64_t replay, uint64_t segment) {
    load_dc_vb_write(b, off, bytes, LDC_WRITE_HOST_BEGIN,
                     (struct load_dc_order){.replay = replay, .segment = segment, .part = LDC_PART_HOST});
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
    load_dc_vb_unknown_event = (struct load_dc_vb_event){.order = c->load_dc_order,
        .epoch = load_dc_vb_unknown_writer, .kind = LDC_WRITE_UNKNOWN};
    pthread_mutex_unlock(&load_dc_vb_mu);
}

static void load_dc_vb_gpu_write(struct nvn_gpu_cmd_s *c, nvn_gpu_buf b, uint64_t off, uint64_t bytes,
                                  enum load_dc_vb_write_kind kind) {
    if (!g.load_dc_diag_on || !b || !b->mapped || !bytes) return;
    if (off > b->bytes || bytes > b->bytes - off) { off = 0; bytes = b->bytes; kind = LDC_WRITE_UNKNOWN; }
    const uint64_t end = off + bytes;
    pthread_mutex_lock(&load_dc_vb_mu);
    const struct load_dc_vb_event event = load_dc_vb_trace(b, off, end, kind, c->load_dc_order);
    if (b->load_dc_vb) cold_ledger_write(b->load_dc_vb, off, end, event.epoch, 0, 0);
    if ((!b->load_dc_vb && b->mem_kind != NVN_GPU_MEM_POOL_MIRROR) || b->load_dc_cpu_exposed ||
        b->load_dc_gpu_writes_lost) goto done;
    struct load_dc_gpu_write *w = c->load_dc_gpu_writes;
    if (w && w->buf == b && w->off <= end && off <= w->end) {
        if (off < w->off) w->off = off;
        if (end > w->end) w->end = end;
        w->event = event;
        goto done;
    }
    w = c->load_dc_gpu_write_count < LOAD_DC_GPU_WRITE_LIMIT ? malloc(sizeof *w) : NULL;
    if (!w) {
        b->load_dc_gpu_writes_lost = 1;
        goto done;
    }
    *w = (struct load_dc_gpu_write){.next_cmd = c->load_dc_gpu_writes, .next_buf = b->load_dc_gpu_writes,
                                   .prev_buf = &b->load_dc_gpu_writes, .buf = b, .off = off, .end = end, .event = event};
    if (w->next_buf) w->next_buf->prev_buf = &w->next_buf;
    b->load_dc_gpu_writes = c->load_dc_gpu_writes = w;
    c->load_dc_gpu_write_count++;
done:
    pthread_mutex_unlock(&load_dc_vb_mu);
}

static void load_dc_vb_submitted(struct nvn_gpu_cmd_s *c) {
    if (!c->load_dc_gpu_writes && !c->load_dc_unknown_write) return;
    pthread_mutex_lock(&load_dc_vb_mu);
    if (load_dc_vb_unknown_event.order.cmd == c->load_dc_order.cmd)
        load_dc_vb_unknown_event.fence = c->segment.signal;
    for (struct load_dc_gpu_write *w = c->load_dc_gpu_writes; w; w = w->next_cmd) {
        w->event.fence = c->segment.signal;
        struct load_dc_vb_history *h = w->buf->load_dc_vb_history;
        for (unsigned i = 0; h && i < h->count; i++)
            if (h->entries[i].order.cmd == c->load_dc_order.cmd) h->entries[i].fence = c->segment.signal;
    }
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
static enum load_dc_vb_version load_dc_vb_check(const struct load_dc_vb_guard *guard,
                                                struct load_dc_vb_event *event) {
    const struct nvn_gpu_buf_s *b = guard->buf;
    if (!b->mapped) return LDC_VBV_UNMAPPED;
    if (b->load_dc_cpu_exposed) return LDC_VBV_EXPOSED;
    if (b->load_dc_gpu_writes_lost) return LDC_VBV_LOST;
    if (b->load_dc_writer_epoch != load_dc_vb_unknown_writer || load_dc_vb_unknown_pending) {
        *event = load_dc_vb_unknown_event;
        return LDC_VBV_GLOBAL;
    }
    const struct load_dc_gpu_write *w = load_dc_vb_overlap(b, guard->off, guard->end);
    if (w) {
        *event = w->event.off < guard->end && guard->off < w->event.end ?
            w->event : load_dc_vb_last(b, guard->off, guard->end, w->event.order.cmd);
        return LDC_VBV_PENDING;
    }
    *event = load_dc_vb_last(b, guard->off, guard->end, 0);
    const struct cold_ledger *versions = b->load_dc_vb;
    if (!versions) return LDC_VBV_UNPUBLISHED;
    uint64_t off = guard->off;
    for (unsigned i = 0; i < versions->n; i++) {
        const struct cold_interval *v = &versions->span[i];
        if (v->hi <= off) continue;
        if (v->lo > off) return LDC_VBV_GAP;
        if (v->epoch > guard->epoch) return LDC_VBV_NEWER;
        if (v->epoch <= load_dc_vb_unknown_writer) {
            *event = load_dc_vb_unknown_event;
            return LDC_VBV_GLOBAL;
        }
        off = v->hi;
        if (off >= guard->end) return LDC_VBV_OK;
    }
    return LDC_VBV_GAP;
}
