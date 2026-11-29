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
    LDC_VBV_QUEUE_OOM, LDC_VBV_ABORTED, LDC_VBV_UPLOAD_ORDER, LDC_VBV_UPLOAD_RANGE,
    LDC_VBV_UPLOAD_CHANGED, LDC_VBV_UPLOAD_UNSUBMITTED, LDC_VBV_COUNT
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
    // 暂存片在生产者退休前有效。消费者只在录制时复制顶点字节，提交时只查身份和栅栏。
    const uint8_t *staged;
    unsigned refs;
    uint8_t host_touched;
};

struct load_dc_upload_read {
    struct load_dc_upload_read *next, **prev;
    struct load_dc_gpu_write *writer;
    uint64_t off, end, unknown_epoch;
    uint8_t changed;
};

enum { LDC_UPLOAD_SUBMITTED = 1, LDC_UPLOAD_PRE = 2, LDC_UPLOAD_SAME_CMD = 3 };

static void load_dc_vb_invalidate_reads(nvn_gpu_buf b, uint64_t off, uint64_t end) {
    for (struct load_dc_upload_read *r = b->load_dc_upload_reads; r; r = r->next)
        if (r->off < end && off < r->end) r->changed = 1;
}

static void load_dc_vb_host_mutation(nvn_gpu_buf b, uint64_t off, uint64_t end) {
    load_dc_vb_invalidate_reads(b, off, end);
    for (struct load_dc_gpu_write *w = b->load_dc_gpu_writes; w; w = w->next_buf)
        if (w->staged && w->off < end && off < w->end) w->host_touched = 1;
}

void nvn_vk_load_dc_cmd_scope(nvn_gpu_cmd c, uint64_t replay, uint64_t segment, int pre) {
    if (!g.load_dc_track || !c) return;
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
    if (!g.load_dc_track || !b || !b->mapped || !bytes) return;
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
    load_dc_vb_host_mutation(b, off, off + bytes);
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
    if (!g.load_dc_track || !b || !b->mapped || b->mem_kind == NVN_GPU_MEM_POOL_MIRROR) return;
    pthread_mutex_lock(&load_dc_vb_mu);
    load_dc_vb_host_mutation(b, 0, b->bytes);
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

static void load_dc_vb_record_gpu_write(struct nvn_gpu_cmd_s *c, nvn_gpu_buf b, uint64_t off, uint64_t bytes,
                                         enum load_dc_vb_write_kind kind, const uint8_t *staged) {
    if (!g.load_dc_track || !b || !b->mapped || !bytes) return;
    if (off > b->bytes || bytes > b->bytes - off) {
        off = 0; bytes = b->bytes; kind = LDC_WRITE_UNKNOWN; staged = NULL;
    }
    const uint64_t end = off + bytes;
    pthread_mutex_lock(&load_dc_vb_mu);
    load_dc_vb_invalidate_reads(b, off, end);
    const struct load_dc_vb_event event = load_dc_vb_trace(b, off, end, kind, c->load_dc_order);
    if (b->load_dc_vb) cold_ledger_write(b->load_dc_vb, off, end, event.epoch, 0, 0);
    if (b->load_dc_cpu_exposed || b->load_dc_gpu_writes_lost) goto done;
    // 扩展证书也要看见先于首笔暂存登记的其他写入，即使还没有 host 发布。
    if (!g.load_dc_extended_proof && !b->load_dc_vb && b->mem_kind != NVN_GPU_MEM_POOL_MIRROR) goto done;
    struct load_dc_gpu_write *w = c->load_dc_gpu_writes;
    if (!staged && w && !w->staged && w->buf == b && w->off <= end && off <= w->end) {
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
                                   .prev_buf = &b->load_dc_gpu_writes, .buf = b, .off = off, .end = end,
                                   .event = event, .staged = staged, .refs = 1};
    if (w->next_buf) w->next_buf->prev_buf = &w->next_buf;
    b->load_dc_gpu_writes = c->load_dc_gpu_writes = w;
    c->load_dc_gpu_write_count++;
done:
    pthread_mutex_unlock(&load_dc_vb_mu);
}

static void load_dc_vb_gpu_write(struct nvn_gpu_cmd_s *c, nvn_gpu_buf b, uint64_t off, uint64_t bytes,
                                  enum load_dc_vb_write_kind kind) {
    load_dc_vb_record_gpu_write(c, b, off, bytes, kind, NULL);
}

static void load_dc_vb_capture_upload(struct nvn_gpu_cmd_s *c, nvn_gpu_buf b, uint64_t off, uint64_t bytes,
                                       const nvn_gpu_slice *slice) {
    // 顶点数据按 32 位读；精确拷贝片还必须落在专属、单调分配的 arena 内。
    const int exact = c->arena && slice->buf == c->arena && slice->off <= c->arena_used &&
                      bytes <= c->arena_used - slice->off && slice->cpu == c->arena->mapped + slice->off &&
                      !((off | slice->off | bytes) & 3u);
    load_dc_vb_record_gpu_write(c, b, off, bytes, LDC_WRITE_UPLOAD, exact ? slice->cpu : NULL);
}

static unsigned load_dc_upload_order(const struct nvn_gpu_cmd_s *consumer, const struct load_dc_gpu_write *writer) {
    const struct load_dc_order *r = &consumer->load_dc_order, *w = &writer->event.order;
    if (w->cmd && w->cmd == r->cmd) return LDC_UPLOAD_SAME_CMD;
    if (writer->event.fence) return LDC_UPLOAD_SUBMITTED;
    if (w->part == LDC_PART_PRE && r->part == LDC_PART_MAIN && w->replay &&
        w->replay == r->replay && w->segment == r->segment) return LDC_UPLOAD_PRE;
    return 0;
}

static int load_dc_upload_after(const struct load_dc_gpu_write *a, unsigned a_order,
                                const struct load_dc_gpu_write *b, unsigned b_order) {
    if (a_order != b_order) return a_order > b_order;
    if (a_order == LDC_UPLOAD_SUBMITTED && a->event.fence != b->event.fence) return a->event.fence > b->event.fence;
    return a->event.epoch > b->event.epoch;
}

// 借用源片只发生在锁内。随后登记读范围，任一真实或未知写入都可撤销旁证。
static enum load_dc_vb_version load_dc_vb_upload_read(struct nvn_gpu_cmd_s *c, struct load_dc_vb_guard *g0,
        struct load_dc_vb_event *producer, const uint8_t **bytes, unsigned *order) {
    nvn_gpu_buf b = g0->buf;
    struct load_dc_gpu_write *last = NULL;
    uint64_t pre_cmd = 0;
    for (struct load_dc_gpu_write *w = b->load_dc_gpu_writes; w; w = w->next_buf) {
        if (w->end <= g0->off || w->off >= g0->end) continue;
        const unsigned w_order = load_dc_upload_order(c, w);
        if (!w_order || (w_order == LDC_UPLOAD_PRE && pre_cmd && pre_cmd != w->event.order.cmd)) {
            *producer = w->event;
            return LDC_VBV_UPLOAD_ORDER;
        }
        if (w_order == LDC_UPLOAD_PRE) pre_cmd = w->event.order.cmd;
        if (!last || load_dc_upload_after(w, w_order, last, *order)) { last = w; *order = w_order; }
    }
    if (!last) return LDC_VBV_UNPUBLISHED;
    *producer = last->event;
    if (last->host_touched) return LDC_VBV_UPLOAD_CHANGED;
    if (!last->staged || last->off > g0->off || last->end < g0->end || (g0->off & 3u))
        return LDC_VBV_UPLOAD_RANGE;
    if (*order == LDC_UPLOAD_SAME_CMD && c->wb_active) return LDC_VBV_UPLOAD_ORDER;
    struct load_dc_upload_read *r = malloc(sizeof *r);
    if (!r) return LDC_VBV_UPLOAD_RANGE;
    *r = (struct load_dc_upload_read){.next = b->load_dc_upload_reads, .prev = &b->load_dc_upload_reads,
        .writer = last, .off = g0->off, .end = g0->end, .unknown_epoch = load_dc_vb_unknown_writer};
    if (r->next) r->next->prev = &r->next;
    b->load_dc_upload_reads = r;
    last->refs++;
    g0->upload = r;
    *bytes = last->staged + (g0->off - last->off);
    return LDC_VBV_OK;
}

static void load_dc_vb_drop_pass_locked(struct load_dc_pass *p) {
    for (unsigned i = 0; i < p->vb_count; i++) {
        struct load_dc_upload_read *r = p->vb[i].upload;
        if (!r) continue;
        *r->prev = r->next;
        if (r->next) r->next->prev = r->prev;
        if (!--r->writer->refs) free(r->writer);
        free(r);
    }
    p->vb_count = 0;
}

static void load_dc_vb_drop_pass(struct load_dc_pass *p) {
    if (!p->vb_count) return;
    pthread_mutex_lock(&load_dc_vb_mu);
    load_dc_vb_drop_pass_locked(p);
    pthread_mutex_unlock(&load_dc_vb_mu);
}

static enum load_dc_vb_version load_dc_vb_upload_check(const struct nvn_gpu_cmd_s *c,
        const struct load_dc_vb_guard *g0, struct load_dc_vb_event *producer) {
    const struct load_dc_upload_read *r = g0->upload;
    if (load_dc_vb_unknown_pending || r->unknown_epoch != load_dc_vb_unknown_writer) {
        *producer = load_dc_vb_unknown_event;
        return LDC_VBV_GLOBAL;
    }
    if (r->changed || g0->buf->load_dc_gpu_writes_lost || g0->buf->load_dc_cpu_exposed) {
        *producer = load_dc_vb_last(g0->buf, g0->off, g0->end, 0);
        return LDC_VBV_UPLOAD_CHANGED;
    }
    *producer = r->writer->event;
    if (!producer->fence) return LDC_VBV_UPLOAD_UNSUBMITTED;
    const uint64_t consumer = c->segment.signal;
    return (producer->order.cmd == c->load_dc_order.cmd ? producer->fence == consumer : producer->fence < consumer) ?
        LDC_VBV_OK : LDC_VBV_UPLOAD_ORDER;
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
        w->staged = NULL;
        if (!--w->refs) free(w);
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

/* Only a copy of private staging bytes in this command buffer fixes the vertex version before this draw.
 * A separately submitted producer or a CPU snapshot can still be superseded before this buffer executes. */
static int load_dc_vertices_ordered(const struct nvn_gpu_cmd_s *c, int external) {
    const struct load_dc_pass *p = &c->load_dc;
    if (!p->vb_count) return !external && p->quad_source == LDC_QUAD_STATIC;
    int ordered = 1;
    pthread_mutex_lock(&load_dc_vb_mu);
    for (unsigned i = 0; ordered && i < p->vb_count; i++) {
        const struct load_dc_vb_guard *v = &p->vb[i];
        const struct load_dc_upload_read *r = v->upload;
        ordered = r && !r->changed && !load_dc_vb_unknown_pending &&
            r->unknown_epoch == load_dc_vb_unknown_writer && !v->buf->load_dc_gpu_writes_lost &&
            !v->buf->load_dc_cpu_exposed && v->buf->mem_kind != NVN_GPU_MEM_POOL_MIRROR &&
            r->writer->staged && !r->writer->host_touched && c->load_dc_order.cmd &&
            (external ? r->writer->event.order.cmd != c->load_dc_order.cmd && load_dc_upload_order(c, r->writer) :
                        r->writer->event.order.cmd == c->load_dc_order.cmd);
        for (const struct load_dc_gpu_write *w = v->buf->load_dc_gpu_writes; ordered && w; w = w->next_buf)
            if (w != r->writer && w->off < v->end && v->off < w->end) ordered = 0;
    }
    pthread_mutex_unlock(&load_dc_vb_mu);
    return ordered;
}
