// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 镜像同步的物理开闭只在宿主真正发出 Vulkan 命令之后记账。

struct replay_xfer_attachment {
    uint64_t image, memory, view;
    uint32_t mip, layer, aspects, slot, nvn_format;
    VkAttachmentDescription desc;
};
struct replay_xfer_pass {
    VkRect2D area;
    uint32_t layers, count;
    int observed, occlusion;
    struct replay_xfer_attachment att[9];
};
struct replay_xfer_trace {
    uint64_t cut, resume, prior_id;
    struct replay_xfer_pass current, prior;
};

static struct replay_xfer_trace *replay_xfer_trace_get(struct nvn_gpu_cmd_s *c) {
    if (!c->replay_xfer) c->replay_xfer = calloc(1, sizeof *c->replay_xfer);
    return c->replay_xfer;
}

static void replay_xfer_missing(uint64_t id, const char *event) {
    char line[120];
    snprintf(line, sizeof line, "xfer-boundary id=%llu event=%s", (unsigned long long)id, event);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "vk-xfer", line);
}

static void replay_xfer_dispose(struct nvn_gpu_cmd_s *c) {
    struct replay_xfer_trace *trace = c->replay_xfer;
    if (!trace) return;
    if (trace->cut) replay_xfer_missing(trace->cut, "end-unobserved");
    if (trace->resume) replay_xfer_missing(trace->resume, "begin-unobserved");
    free(trace);
    c->replay_xfer = NULL;
}

void nvn_vk_replay_xfer_tag(nvn_gpu_cmd c, uint64_t id, int resume) {
    if (!g.replay_xfer_on || !c || !id) return;
    struct replay_xfer_trace *trace = replay_xfer_trace_get(c);
    if (!trace) { replay_xfer_missing(id, resume ? "begin-unobserved-oom" : "end-unobserved-oom"); return; }
    if (resume) trace->resume = id;
    else trace->cut = id;
}

static void replay_xfer_log(uint64_t id, const char *event, const struct replay_xfer_pass *p) {
    char line[2304];
    int n = snprintf(line, sizeof line, "xfer-boundary id=%llu event=%s area=%d,%d,%u,%u layers=%u attachments=%u",
                     (unsigned long long)id, event, p->area.offset.x, p->area.offset.y,
                     p->area.extent.width, p->area.extent.height, p->layers, p->count);
    for (uint32_t i = 0; i < p->count && n >= 0 && (size_t)n < sizeof line; i++) {
        const struct replay_xfer_attachment *a = &p->att[i];
        int written = snprintf(line + n, sizeof line - (size_t)n,
            " a%u=%llx/%llx/%llx/%u/%u/%x/%u/%u/%u/%u/%u/%u", a->slot,
            (unsigned long long)a->image, (unsigned long long)a->memory,
            (unsigned long long)a->view, a->mip, a->layer,
            a->aspects, (unsigned)a->desc.format, (unsigned)a->desc.samples,
            (unsigned)a->desc.loadOp, (unsigned)a->desc.storeOp,
            (unsigned)a->desc.stencilLoadOp, (unsigned)a->desc.stencilStoreOp);
        if (written < 0) break;
        n += written;
    }
    if (n >= 0 && (size_t)n < sizeof line)
        snprintf(line + n, sizeof line - (size_t)n, " occlusion=%d", p->occlusion);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "vk-xfer", line);
}

static void replay_xfer_pair(uint64_t id, const struct replay_xfer_pass *before,
                             const struct replay_xfer_pass *after) {
    const VkRect2D a = before->area, b = after->area;
    int same = before->count == after->count && before->layers == after->layers &&
        a.offset.x == b.offset.x && a.offset.y == b.offset.y &&
        a.extent.width == b.extent.width && a.extent.height == b.extent.height;
    for (uint32_t i = 0; same && i < before->count; i++) {
        const struct replay_xfer_attachment *x = &before->att[i], *y = &after->att[i];
        same = x->image == y->image && x->memory == y->memory && x->view == y->view && x->mip == y->mip &&
            x->layer == y->layer && x->slot == y->slot && x->aspects == y->aspects &&
            x->desc.format == y->desc.format && x->desc.samples == y->desc.samples;
    }
    if (!same) { replay_xfer_missing(id, "physical-target-changed"); return; }
    uint64_t color = 0, ds = 0;
    unsigned paired = 0, unknown = 0;
    const uint64_t pixels = (uint64_t)a.extent.width * a.extent.height * before->layers;
    for (uint32_t i = 0; i < before->count; i++) {
        const struct replay_xfer_attachment *x = &before->att[i], *y = &after->att[i];
        const VkAttachmentDescription *old = &x->desc, *next = &y->desc;
        for (enum pass_io_aspect aspect = PASS_IO_COLOR; aspect < PASS_IO_ASPECT_N; aspect++) {
            if (!(x->aspects & (VK_IMAGE_ASPECT_COLOR_BIT << aspect))) continue;
            const VkAttachmentStoreOp store = aspect == PASS_IO_STENCIL ? old->stencilStoreOp : old->storeOp;
            const VkAttachmentLoadOp load = aspect == PASS_IO_STENCIL ? next->stencilLoadOp : next->loadOp;
            if (store != VK_ATTACHMENT_STORE_OP_STORE || load != VK_ATTACHMENT_LOAD_OP_LOAD) continue;
            const uint32_t bytes = aspect == PASS_IO_STENCIL ? 1 :
                pass_io_texel_bytes(old->format, x->nvn_format, aspect);
            if (!bytes) { unknown++; continue; }
            uint64_t *total = aspect == PASS_IO_COLOR ? &color : &ds;
            *total += pixels * old->samples * bytes;
            paired++;
        }
    }
    char line[235];
    snprintf(line, sizeof line, "xfer-boundary id=%llu event=matched store_load_pairs=%u color_bytes_each=%llu ds_bytes_each=%llu unknown_formats=%u",
             (unsigned long long)id, paired, (unsigned long long)color, (unsigned long long)ds, unknown);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "vk-xfer", line);
}

static void replay_xfer_physical_begin(struct nvn_gpu_cmd_s *c, const nvn_gpu_pass_desc *d,
        VkRect2D area, const VkImageView *views, const VkAttachmentDescription *att) {
    struct replay_xfer_trace *trace = replay_xfer_trace_get(c);
    if (!trace) return;
    struct replay_xfer_pass *pass = &trace->current;
    *pass = (struct replay_xfer_pass){.area = area, .layers = d->layers ? d->layers : 1,
                                     .observed = 1, .occlusion = d->occlusion};
    for (uint32_t slot = 0; slot <= 8; slot++) {
        const struct nvn_gpu_view_s *v = slot < 8 ?
            (slot < d->ncolor ? d->color[slot].view : NULL) :
            (d->depth.view ? d->depth.view : d->stencil.view);
        if (!v) continue;
        const unsigned at = pass->count++;
        pass->att[at] = (struct replay_xfer_attachment){
            .image = (uint64_t)(uintptr_t)v->tex->image, .memory = (uint64_t)(uintptr_t)v->tex->memory,
            .view = (uint64_t)(uintptr_t)views[at],
            .mip = v->base_level, .layer = v->att_layer, .aspects = v->tex->aspect, .slot = slot,
            .nvn_format = v->nvn_format, .desc = att[at],
        };
    }
    if (trace->resume) {
        const uint64_t id = trace->resume;
        replay_xfer_log(id, "begin", pass);
        if (trace->prior_id == id) replay_xfer_pair(id, &trace->prior, pass);
        else replay_xfer_missing(id, "pair-unobserved");
        trace->resume = 0;
        trace->prior_id = 0;
    }
}

static void replay_xfer_physical_end(struct nvn_gpu_cmd_s *c, int observed) {
    struct replay_xfer_trace *trace = c->replay_xfer;
    if (!trace) return;
    if (trace->cut) {
        if (observed && trace->current.observed) {
            replay_xfer_log(trace->cut, "end", &trace->current);
            trace->prior = trace->current;
            trace->prior_id = trace->cut;
        } else replay_xfer_missing(trace->cut, "end-unobserved");
        trace->cut = 0;
    }
    if (trace->resume) {
        replay_xfer_missing(trace->resume, "begin-unobserved");
        trace->resume = 0;
    }
    trace->current.observed = 0;
}
