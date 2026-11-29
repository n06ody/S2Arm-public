// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// 稀疏采整帧。相邻类别共享边界，只按同一命令段的整数 tick 分账。
// 完成边界含设备调度和等待，不能当作着色器占用或独立的屏障开销。
#include "nvn_vk_ts_math.h"


enum closed_kind { CLOSED_GAP, CLOSED_RENDER, CLOSED_COMPUTE, CLOSED_COPY, CLOSED_KINDS };
enum closed_lane { CLOSED_ORDINARY, CLOSED_WSI, CLOSED_PREFIX };
enum {
    CLOSED_FRAMES = 3, CLOSED_PERIOD = 240, CLOSED_RUNS = 512, CLOSED_PASSES = 256,
    CLOSED_BARRIERS = 192, CLOSED_SIZES = 128, CLOSED_TOP = 10, CLOSED_POOLS = 32,
    CLOSED_INIT = CLOSED_RUNS + 1, CLOSED_QUERIES = CLOSED_INIT + 2,
};
struct closed_attachment {
    uint32_t format, samples, aspects;
    uint32_t load, store, stencil_load, stencil_store;
    uint8_t slot;
};
struct closed_pass {
    VkRect2D area;
    uint32_t w, h, layers, draws, draws_indirect_count;
    uint32_t ds_aspects, ds_used;
    uint8_t count;
    struct closed_attachment attachments[9];
};
struct closed_run {
    uint8_t kind, has_barrier;
    uint16_t pass;
};
struct closed_barrier {
    const char *caller;
    uint64_t src_stage, src_access, dst_stage, dst_access;
    uint32_t line, lane, kind, count, regions;
};
struct closed_cmd {
    struct closed_cmd *next;
    VkQueryPool pool;
    uint64_t frame, submit_ns;
    unsigned runs, passes, barriers;
    int full, init, wsi, easu, in_pass;
    struct closed_run run[CLOSED_RUNS];
    struct closed_pass pass[CLOSED_PASSES];
    struct closed_barrier barrier[CLOSED_BARRIERS];
};
struct closed_size {
    uint64_t ticks;
    uint32_t w, h;
};
struct closed_detail {
    struct closed_pass pass;
    uint64_t ticks, frame, segment;
};
struct closed_window {
    unsigned frames, segments, missing, capped, order, barriers, sizes, details, easu_frames;
    unsigned stamps[CLOSED_FRAMES];
    uint64_t ordinary, init, wsi, land_staged_bytes, ticks[CLOSED_KINDS];
    uint64_t barrier_ticks, barrier_runs, runs[CLOSED_KINDS];
    struct closed_size size[CLOSED_SIZES];
    struct closed_detail detail[CLOSED_TOP];
    struct closed_barrier barrier[CLOSED_BARRIERS];
};
struct closed_session {
    _Atomic uint64_t recording_frame;
    unsigned bits, allocated;
    double period;
    struct closed_cmd *free;
    struct closed_window window;     // 完成线程独占，close 在 join 后读。
};
static pthread_mutex_t closed_pool_mu = PTHREAD_MUTEX_INITIALIZER;

static int closed_samples(uint64_t frame) {
    return frame && (frame - 1) % CLOSED_PERIOD < CLOSED_FRAMES;
}

static void closed_open(void) {
    if (!nvn_plat_flag("nvk_gputime_closed", 0)) return;
    uint32_t n = 0, bits = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &n, NULL);
    VkQueueFamilyProperties *props = calloc(n, sizeof *props);
    if (props) {
        vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &n, props);
        if (g.dev->queue_family < n) bits = props[g.dev->queue_family].timestampValidBits;
        free(props);
    }
    const double period = g.dev->properties.limits.timestampPeriod;
    if (!bits || bits > 64 || !isfinite(period) || period <= 0) {
        nvn_plat_log(NVN_PLAT_LOG_WARN, "gpu", "nvk-gputime-closed unavailable=queue_timestamp");
        return;
    }
    g.gpu_closed = calloc(1, sizeof *g.gpu_closed);
    if (!g.gpu_closed) {
        nvn_plat_log(NVN_PLAT_LOG_WARN, "gpu", "nvk-gputime-closed unavailable=host_memory");
        return;
    }
    g.gpu_closed->bits = bits;
    g.gpu_closed->period = period;
    atomic_init(&g.gpu_closed->recording_frame, 1);
}

// 与逐遍探针相同：池只在原有完成证明后回收，未提交段丢弃录制后也可归还。
static void closed_start(struct nvn_gpu_cmd_s *c) {
    struct closed_session *p = g.gpu_closed;
    uint64_t frame = atomic_load_explicit(&p->recording_frame, memory_order_relaxed);
    if (!closed_samples(frame)) return;
    pthread_mutex_lock(&closed_pool_mu);
    struct closed_cmd *q = p->free;
    if (q) {
        p->free = q->next;
    } else if (p->allocated < CLOSED_POOLS) {
        q = calloc(1, sizeof *q);
        const VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = CLOSED_QUERIES};
        if (q && vkCreateQueryPool(g.d, &info, NULL, &q->pool) != VK_SUCCESS) {
            free(q);
            q = NULL;
        }
        if (q) p->allocated++;
    }
    pthread_mutex_unlock(&closed_pool_mu);
    if (!q) return;
    q->frame = frame;
    q->submit_ns = 0;
    q->runs = 1;
    q->passes = q->barriers = 0;
    q->full = q->init = q->wsi = q->easu = q->in_pass = 0;
    q->run[0] = (struct closed_run){.kind = CLOSED_GAP};
    c->closed = q;
    // init CB 的两槽独立重置，避免主 CB 擦掉已经写过的前缀时间戳。
    vkCmdResetQueryPool(c->cb, q->pool, 0, CLOSED_INIT);
    vkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, q->pool, 0);
}

static void closed_release(struct closed_cmd *q) {
    pthread_mutex_lock(&closed_pool_mu);
    q->next = g.gpu_closed->free;
    g.gpu_closed->free = q;
    pthread_mutex_unlock(&closed_pool_mu);
}

static void closed_run(struct nvn_gpu_cmd_s *c, enum closed_kind kind) {
    struct closed_cmd *q = c->closed;
    if (q->wsi || q->full || q->in_pass) return;
    const unsigned i = q->runs;
    if (kind != CLOSED_RENDER && q->run[i - 1].kind == kind) return;
    if (i == CLOSED_RUNS) { q->full = 1; return; }
    vkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, q->pool, i);
    q->run[i] = (struct closed_run){.kind = kind};
    q->runs++;
}

#define CLOSED_WORK(c, kind, call) do { \
    if (__builtin_expect((c)->closed != NULL, 0)) closed_run((c), (kind)); \
    call; \
} while (0)

static unsigned closed_pass_begin(struct nvn_gpu_cmd_s *c, const nvn_gpu_pass_desc *d,
        const VkAttachmentDescription *att, VkRect2D area) {
    struct closed_cmd *q = c->closed;
    if (q->wsi || q->full) return 0;
    if (q->in_pass || q->passes == CLOSED_PASSES) { q->full = 1; return 0; }
    closed_run(c, CLOSED_RENDER);
    if (q->full) return 0;
    q->in_pass = 1;
    struct closed_pass *p = &q->pass[q->passes++];
    q->run[q->runs - 1].pass = (uint16_t)q->passes;
    *p = (struct closed_pass){.area = area, .w = d->w, .h = d->h, .layers = d->layers ? d->layers : 1};
    for (uint32_t slot = 0; slot < d->ncolor && slot < 8; slot++) {
        if (!d->color[slot].view) continue;
        p->attachments[p->count++] = (struct closed_attachment){.slot = (uint8_t)slot, .format = att->format,
            .samples = att->samples, .aspects = VK_IMAGE_ASPECT_COLOR_BIT, .load = att->loadOp, .store = att->storeOp,
            .stencil_load = att->stencilLoadOp, .stencil_store = att->stencilStoreOp};
        att++;
    }
    nvn_gpu_view view = d->depth.view ? d->depth.view : d->stencil.view;
    if (view) {
        p->ds_aspects = view->tex->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        p->attachments[p->count++] = (struct closed_attachment){.slot = 8, .format = att->format,
            .samples = att->samples, .aspects = p->ds_aspects, .load = att->loadOp, .store = att->storeOp,
            .stencil_load = att->stencilLoadOp, .stencil_store = att->stencilStoreOp};
        if (att->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) p->ds_used |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (att->stencilLoadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) p->ds_used |= VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    return q->passes;
}

static void closed_draw(struct nvn_gpu_cmd_s *c, uint32_t draws, int indirect_count, uint32_t ds) {
    struct closed_cmd *q = c->closed;
    if (!q->in_pass || q->full) return;
    struct closed_pass *p = &q->pass[q->passes - 1];
    p->draws += draws;
    p->draws_indirect_count += indirect_count;
    p->ds_used |= ds & p->ds_aspects;
}

// 逐调用点与实际同步范围计数。连续 copy/compute 内的依赖并在所在批，
// 仅在图形间或段收口处切开边界，避免为每个写串里的屏障插戳。
static void closed_barrier_note(struct nvn_gpu_cmd_s *c, VkCommandBuffer cb, const char *caller, unsigned line,
        uint64_t ss, uint64_t sa, uint64_t ds, uint64_t da, unsigned regions) {
    struct closed_cmd *q = c->closed;
    if (q->full || q->in_pass) return;
    const enum closed_lane lane = cb == c->init_cb ? CLOSED_PREFIX : q->wsi ? CLOSED_WSI : CLOSED_ORDINARY;
    if (lane == CLOSED_ORDINARY && q->run[q->runs - 1].kind == CLOSED_RENDER) closed_run(c, CLOSED_GAP);
    if (q->full) return;
    const unsigned kind = lane == CLOSED_ORDINARY ? q->run[q->runs - 1].kind : CLOSED_GAP;
    if (lane == CLOSED_ORDINARY && kind == CLOSED_GAP) q->run[q->runs - 1].has_barrier = 1;
    struct closed_barrier key = {caller, ss, sa, ds, da, line, lane, kind, 1, regions};
    unsigned i = 0;
    for (; i < q->barriers; i++) {
        struct closed_barrier *b = &q->barrier[i];
        if (b->caller == caller && b->line == line && b->lane == lane && b->kind == kind &&
            b->src_stage == ss && b->src_access == sa && b->dst_stage == ds && b->dst_access == da) {
            b->count++;
            b->regions += regions;
            return;
        }
    }
    if (i == CLOSED_BARRIERS) { q->full = 1; return; }
    q->barrier[q->barriers++] = key;
}

static void closed_barrier1(struct nvn_gpu_cmd_s *c, VkCommandBuffer cb, const char *caller, unsigned line,
        VkPipelineStageFlags ss, VkPipelineStageFlags ds,
        uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b,
        uint32_t ni, const VkImageMemoryBarrier *im) {
    VkAccessFlags sa = 0, da = 0;
    for (uint32_t i = 0; i < nm; i++) { sa |= m[i].srcAccessMask; da |= m[i].dstAccessMask; }
    for (uint32_t i = 0; i < nb; i++) { sa |= b[i].srcAccessMask; da |= b[i].dstAccessMask; }
    for (uint32_t i = 0; i < ni; i++) { sa |= im[i].srcAccessMask; da |= im[i].dstAccessMask; }
    closed_barrier_note(c, cb, caller, line, ss, sa, ds, da, nm + nb + ni);
}

static void closed_barrier2(struct nvn_gpu_cmd_s *c, VkCommandBuffer cb, const char *caller, unsigned line,
        const VkDependencyInfo *di) {
    uint64_t ss = 0, sa = 0, ds = 0, da = 0;
    for (uint32_t i = 0; i < di->memoryBarrierCount; i++) {
        const VkMemoryBarrier2 *b = &di->pMemoryBarriers[i];
        ss |= b->srcStageMask; sa |= b->srcAccessMask; ds |= b->dstStageMask; da |= b->dstAccessMask;
    }
    for (uint32_t i = 0; i < di->bufferMemoryBarrierCount; i++) {
        const VkBufferMemoryBarrier2 *b = &di->pBufferMemoryBarriers[i];
        ss |= b->srcStageMask; sa |= b->srcAccessMask; ds |= b->dstStageMask; da |= b->dstAccessMask;
    }
    for (uint32_t i = 0; i < di->imageMemoryBarrierCount; i++) {
        const VkImageMemoryBarrier2 *b = &di->pImageMemoryBarriers[i];
        ss |= b->srcStageMask; sa |= b->srcAccessMask; ds |= b->dstStageMask; da |= b->dstAccessMask;
    }
    closed_barrier_note(c, cb, caller, line, ss, sa, ds, da,
        di->memoryBarrierCount + di->bufferMemoryBarrierCount + di->imageMemoryBarrierCount);
}

#define CLOSED_BARRIER1(c, cb, ss, ds, flags, ...) do { \
    if (__builtin_expect((c)->closed != NULL, 0)) \
        closed_barrier1((c), (cb), __func__, __LINE__, (ss), (ds), __VA_ARGS__); \
    vkCmdPipelineBarrier((cb), (ss), (ds), (flags), __VA_ARGS__); \
} while (0)
#define CLOSED_BARRIER2(c, cb, di) do { \
    if (__builtin_expect((c)->closed != NULL, 0)) closed_barrier2((c), (cb), __func__, __LINE__, (di)); \
    vkCmdPipelineBarrier2KHR((cb), (di)); \
} while (0)

static void closed_init_begin(const struct nvn_gpu_cmd_s *c) {
    struct closed_cmd *q = c->closed;
    q->init = 1;
    vkCmdResetQueryPool(c->init_cb, q->pool, CLOSED_INIT, 2);
    vkCmdWriteTimestamp(c->init_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, q->pool, CLOSED_INIT);
}
static void closed_init_end(const struct nvn_gpu_cmd_s *c) {
    vkCmdWriteTimestamp(c->init_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, c->closed->pool, CLOSED_INIT + 1);
}
static void closed_last(const struct nvn_gpu_cmd_s *c) {
    const struct closed_cmd *q = c->closed;
    vkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, q->pool, q->runs);
}

// 录制归属与实际提交归属由同一个 WSI 序号串起来。跨边界提交显式作废，
// 不把前一帧的样本搬进这一帧。持 g_submit_mu 调用，先标记后进完成队列。
// 这里以实际入队的 WSI 段断帧，含 vkQueuePresentKHR 返回值；不借用客体帧计数。
static void closed_enqueue(struct vk_segment *s) {
    struct closed_session *p = g.gpu_closed;
    uint64_t frame = atomic_load_explicit(&p->recording_frame, memory_order_relaxed);
    s->closed_frame = frame;
    if (s->internal) atomic_store_explicit(&p->recording_frame, frame + 1, memory_order_relaxed);
}

static void closed_rank(struct closed_window *w, const struct closed_pass *p, uint64_t ticks,
        uint64_t frame, uint64_t segment) {
    unsigned i = 0;
    for (; i < w->sizes; i++)
        if (w->size[i].w == p->w && w->size[i].h == p->h) break;
    if (i == CLOSED_SIZES) { w->capped++; return; }
    if (i == w->sizes) {
        w->size[i] = (struct closed_size){.w = p->w, .h = p->h};
        w->sizes++;
    }
    w->size[i].ticks += ticks;
    unsigned j = w->details;
    while (j && ticks > w->detail[j - 1].ticks) j--;
    if (j == CLOSED_TOP) return;
    if (w->details < CLOSED_TOP) w->details++;
    memmove(&w->detail[j + 1], &w->detail[j], (w->details - j - 1) * sizeof w->detail[0]);
    w->detail[j] = (struct closed_detail){.pass = *p, .ticks = ticks, .frame = frame, .segment = segment};
}

static void closed_merge_barriers(struct closed_window *w, const struct closed_cmd *q) {
    for (unsigned i = 0; i < q->barriers; i++) {
        const struct closed_barrier *src = &q->barrier[i];
        unsigned j = 0;
        for (; j < w->barriers; j++) {
            struct closed_barrier *b = &w->barrier[j];
            if (b->caller == src->caller && b->line == src->line && b->lane == src->lane && b->kind == src->kind &&
                b->src_stage == src->src_stage && b->src_access == src->src_access &&
                b->dst_stage == src->dst_stage && b->dst_access == src->dst_access) {
                b->count += src->count;
                b->regions += src->regions;
                break;
            }
        }
        if (j == w->barriers) {
            if (j == CLOSED_BARRIERS) { w->capped++; return; }
            w->barrier[w->barriers++] = *src;
        }
    }
}

static int closed_decode(const struct closed_session *p, const struct closed_cmd *q, const uint64_t *raw,
        uint64_t *ticks, uint64_t *total) {
    const int64_t span = s2a_ts_wrap_diff(raw[q->runs], raw[0], p->bits);
    if (span < 0) return 0;
    uint64_t sum = 0;
    for (unsigned i = 0; i < q->runs; i++) {
        int64_t d = s2a_ts_wrap_diff(raw[i + 1], raw[i], p->bits);
        if (d < 0 || (uint64_t)d > (uint64_t)span - sum) return 0;
        ticks[i] = (uint64_t)d;
        sum += ticks[i];
    }
    *total = sum;
    return sum == (uint64_t)span;
}

static void closed_collect(struct closed_session *p, const struct vk_segment *s, int failed) {
    struct closed_window *w = &p->window;
    const struct closed_cmd *q = s->cmd->closed;
    w->segments++;
    if (failed || s->closed_wsi_rejected || !q || q->frame != s->closed_frame || !!q->wsi != !!s->internal) {
        w->missing++;
        return;
    }
    w->stamps[(s->closed_frame - 1) % CLOSED_PERIOD] += q->runs + 1 + 2 * q->init;
    if (q->full || q->in_pass) { w->capped++; return; }
    const uint64_t completed_ns = now_ns();
    // 上界短于半回绕周期，整数模差的正负才唯一（沿用逐遍探针判据）。
    const double half_cycle_ns = (double)(UINT64_C(1) << (p->bits - 1)) * p->period;
    if (!q->submit_ns || completed_ns < q->submit_ns || (double)(completed_ns - q->submit_ns) >= half_cycle_ns) {
        w->order++;
        return;
    }
    uint64_t raw[CLOSED_RUNS + 1], ticks[CLOSED_RUNS], prefix[2], total;
    const unsigned n = q->runs + 1;
    if (vkGetQueryPoolResults(g.d, q->pool, 0, n, n * sizeof raw[0], raw, sizeof raw[0],
                              VK_QUERY_RESULT_64_BIT) != VK_SUCCESS ||
        (q->init && vkGetQueryPoolResults(g.d, q->pool, CLOSED_INIT, 2, sizeof prefix, prefix, sizeof prefix[0],
                              VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)) {
        w->missing++;
        return;
    }
    if (!closed_decode(p, q, raw, ticks, &total)) { w->order++; return; }
    if (q->init) {
        int64_t d = s2a_ts_wrap_diff(prefix[1], prefix[0], p->bits);
        if (d < 0) { w->order++; return; }
        w->init += (uint64_t)d;
    }
    closed_merge_barriers(w, q);
    if (s->internal) { w->wsi += total; w->easu_frames += q->easu; return; }
    w->ordinary += total;
    w->land_staged_bytes += s->cmd->land_bytes;
    for (unsigned i = 0; i < q->runs; i++) {
        const struct closed_run r = q->run[i];
        w->ticks[r.kind] += ticks[i];
        if (r.kind == CLOSED_RENDER) closed_rank(w, &q->pass[r.pass - 1], ticks[i], s->closed_frame, s->signal);
        w->runs[r.kind]++;
        if (r.kind == CLOSED_GAP && r.has_barrier) { w->barrier_runs++; w->barrier_ticks += ticks[i]; }
    }
}

static void closed_report(struct closed_session *p, uint64_t frame, int partial) {
    struct closed_window *w = &p->window;
    if (!w->segments) return;
    uint64_t top = 0;
    for (unsigned i = 0; i < w->sizes && i < 6; i++) {
        unsigned best = i;
        for (unsigned j = i + 1; j < w->sizes; j++)
            if (w->size[j].ticks > w->size[best].ticks) best = j;
        struct closed_size tmp = w->size[i];
        w->size[i] = w->size[best];
        w->size[best] = tmp;
        top += w->size[i].ticks;
    }
    const uint64_t sum = w->ticks[CLOSED_RENDER] + w->ticks[CLOSED_COMPUTE] + w->ticks[CLOSED_COPY] + w->ticks[CLOSED_GAP];
    const int valid = !partial && !w->missing && !w->capped && !w->order && sum == w->ordinary;
    char line[896];
    snprintf(line, sizeof line, "nvk-gputime-closed window end_frame=%llu valid=%d partial=%d frames=%u segments=%u"
        " missing=%u cap=%u order=%u period_ns=%.8g bits=%u stamps=%u,%u,%u",
        (unsigned long long)frame, valid, partial, w->frames, w->segments, w->missing, w->capped, w->order,
        p->period, p->bits, w->stamps[0], w->stamps[1], w->stamps[2]);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", line);
    if (!valid) goto done;
    snprintf(line, sizeof line, "nvk-gputime-closed ticks end_frame=%llu ordinary=%llu top6=%llu non_top6=%llu"
        " compute=%llu copy_blit=%llu gap=%llu barrier_gap_ticks=%llu barrier_gap_runs=%llu"
        " render_runs=%llu compute_runs=%llu copy_runs=%llu gap_runs=%llu"
        " init=%llu wsi_easu=%llu easu_frames=%u land_staged_bytes=%llu",
        (unsigned long long)frame, (unsigned long long)w->ordinary, (unsigned long long)top,
        (unsigned long long)(w->ticks[CLOSED_RENDER] - top), (unsigned long long)w->ticks[CLOSED_COMPUTE],
        (unsigned long long)w->ticks[CLOSED_COPY], (unsigned long long)w->ticks[CLOSED_GAP],
        (unsigned long long)w->barrier_ticks, (unsigned long long)w->barrier_runs,
        (unsigned long long)w->runs[CLOSED_RENDER], (unsigned long long)w->runs[CLOSED_COMPUTE],
        (unsigned long long)w->runs[CLOSED_COPY], (unsigned long long)w->runs[CLOSED_GAP],
        (unsigned long long)w->init, (unsigned long long)w->wsi, w->easu_frames, (unsigned long long)w->land_staged_bytes);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", line);
    for (unsigned i = 0; i < w->sizes && i < 6; i++) {
        const struct closed_size *s = &w->size[i];
        snprintf(line, sizeof line, "nvk-gputime-closed size rank=%u size=%ux%u ticks=%llu",
                 i + 1, s->w, s->h, (unsigned long long)s->ticks);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", line);
    }
    for (unsigned i = 0; i < w->details; i++) {
        const struct closed_detail *d = &w->detail[i];
        const struct closed_pass *v = &d->pass;
        size_t n = (size_t)snprintf(line, sizeof line, "nvk-gputime-closed pass rank=%u frame=%llu segment=%llu ticks=%llu"
            " size=%ux%u area=%d,%d,%u,%u layers=%u draws=%u indirect_count_calls=%u ds_unused_raster=0x%x"
            " att(slot:fmt:samples:aspects:load:store:stencil_load:stencil_store)=",
            i + 1, (unsigned long long)d->frame, (unsigned long long)d->segment, (unsigned long long)d->ticks,
            v->w, v->h, v->area.offset.x, v->area.offset.y, v->area.extent.width, v->area.extent.height,
            v->layers, v->draws, v->draws_indirect_count, v->ds_aspects & ~v->ds_used);
        for (unsigned j = 0; j < v->count && n < sizeof line; j++) {
            const struct closed_attachment *a = &v->attachments[j];
            n += (size_t)snprintf(line + n, sizeof line - n, "%s%u:%u:%u:0x%x:%u:%u:%u:%u", j ? "," : "",
                a->slot, a->format, a->samples, a->aspects, a->load, a->store, a->stencil_load, a->stencil_store);
        }
        nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", line);
    }
    for (unsigned i = 0; i < w->barriers; i++) {
        const struct closed_barrier *b = &w->barrier[i];
        static const char *const kinds[] = {"gap", "render", "compute", "copy"};
        static const char *const lanes[] = {"ordinary", "wsi", "init"};
        snprintf(line, sizeof line, "nvk-gputime-closed barrier lane=%s bucket=%s call=%s:%u"
            " src_stage=0x%llx src_access=0x%llx dst_stage=0x%llx dst_access=0x%llx calls=%u regions=%u",
            lanes[b->lane], kinds[b->kind], b->caller, b->line,
            (unsigned long long)b->src_stage, (unsigned long long)b->src_access,
            (unsigned long long)b->dst_stage, (unsigned long long)b->dst_access, b->count, b->regions);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", line);
    }
done:
    memset(w, 0, sizeof *w);
}

static void closed_complete(struct vk_segment *s, int failed) {
    struct closed_session *p = g.gpu_closed;
    if (!closed_samples(s->closed_frame)) return;
    closed_collect(p, s, failed);
    if (s->internal && ++p->window.frames == CLOSED_FRAMES) closed_report(p, s->closed_frame, 0);
}

static void closed_close(void) {
    struct closed_session *p = g.gpu_closed;
    if (!p) return;
    closed_report(p, atomic_load_explicit(&p->recording_frame, memory_order_relaxed), 1);
    for (struct closed_cmd *q = p->free, *next; q; q = next) {
        next = q->next;
        vkDestroyQueryPool(g.d, q->pool, NULL);
        free(q);
    }
    free(p);
    g.gpu_closed = NULL;
}
