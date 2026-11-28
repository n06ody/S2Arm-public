// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// 只计实际录制的颜色 LOAD。分桶在首笔实际绘制或其他工作后完成，
// 沿用 pass_io 的物理面积和字节口径，不修改渲染通道或录制顺序。
#include <math.h>

enum load_dc_reason {
    LDC_EMPTY, LDC_NON_DRAW, LDC_REOPEN_XFER, LDC_REOPEN_AREA, LDC_REOPEN_LAYOUT, LDC_REOPEN_FEEDBACK,
    LDC_SHAPE_WHOLE, LDC_SHAPE_LAYERS, LDC_SHAPE_SAMPLES, LDC_POSITION, LDC_RASTER_AREA,
    LDC_TESTS, LDC_BLEND, LDC_WRITE_MASK, LDC_DISCARD, LDC_FRAGMENT, LDC_ALIAS,
    LDC_PROVED, LDC_REASON_COUNT
};

enum { LDC_AREA_COUNT = LDC_PROVED - LDC_POSITION + 1 };
enum load_dc_detail {
    LDC_DETAIL_NONE, LDC_POSITION_QUAD, LDC_POSITION_VS, LDC_POSITION_OTHER,
    LDC_RASTER_PADDING, LDC_RASTER_OTHER, LDC_DETAIL_COUNT
};
struct load_dc_tally { uint64_t n, bytes; };
static struct {
    struct load_dc_tally physical, bucket[3][LDC_REASON_COUNT];
    struct load_dc_tally area[3][LDC_AREA_COUNT], detail[3][LDC_DETAIL_COUNT], disjoint[3];
    uint64_t unknown;
} load_dc_window;

static void load_dc_count(struct load_dc_tally *t, uint64_t bytes) {
    t->n++;
    t->bytes += bytes;
}

// pass_io_record 已持锁。段尾也只在有未归桶的物理遍时取一次这把锁。
// 跨窗口仍在录制的通道连同其物理 LOAD 分母一起计入完成归桶的窗口。
static void load_dc_merge_locked(struct nvn_gpu_cmd_s *c) {
    const struct load_dc_pass *p = &c->load_dc;
    for (uint32_t slots = p->slots; slots; slots &= slots - 1) {
        const unsigned i = (unsigned)__builtin_ctz(slots);
        const unsigned reason = p->reason[i];
        const uint64_t bytes = p->bytes[i];
        load_dc_count(&load_dc_window.bucket[p->draws][reason], bytes);
        if (reason == LDC_SHAPE_WHOLE) {
            load_dc_count(&load_dc_window.area[p->draws][p->area_reason[i] - LDC_POSITION], bytes);
            if (p->area_detail) load_dc_count(&load_dc_window.detail[p->draws][p->area_detail], bytes);
            if (p->area_disjoint >> i & 1u) load_dc_count(&load_dc_window.disjoint[p->draws], bytes);
        }
    }
    load_dc_window.physical.n += p->physical_n;
    load_dc_window.physical.bytes += p->physical_bytes;
    load_dc_window.unknown += p->unknown;
    c->load_dc.slots = c->load_dc.physical_n = c->load_dc.unknown = 0;
    c->load_dc.physical_bytes = 0;
}

static void load_dc_flush(struct nvn_gpu_cmd_s *c) {
    if (!c->load_dc.slots) return;
    pthread_mutex_lock(&pass_io_mu);
    load_dc_merge_locked(c);
    pthread_mutex_unlock(&pass_io_mu);
}

static void load_dc_report_locked(void) {
    static const char *const names[LDC_REASON_COUNT] = {
        "empty", "non_draw", "reopen_xfer", "reopen_area", "reopen_layout", "reopen_feedback",
        "pass_shape_whole", "pass_shape_layers", "pass_shape_samples", "position", "raster_area", "tests",
        "blend", "write_mask", "discard", "fragment", "alias", "proved",
    };
    if (!load_dc_window.physical.n) return;
    char line[256];
    uint64_t n = 0, bytes = 0;
    for (unsigned d = 0; d < 3; d++) for (unsigned r = 0; r < LDC_REASON_COUNT; r++) {
        const struct load_dc_tally b = load_dc_window.bucket[d][r];
        if (!b.n) continue;
        snprintf(line, sizeof line, "vk-load-dc draws=%s reason=%s count=%llu bytes=%llu",
                 d == 2 ? "2+" : d ? "1" : "0", names[r], (unsigned long long)b.n, (unsigned long long)b.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        n += b.n;
        bytes += b.bytes;
    }
    // 子桶按最终笔数从同一槽位归桶，单独对账，不重复计入物理 LOAD。
    static const char *const details[LDC_DETAIL_COUNT] = {
        [LDC_POSITION_QUAD] = "position_quad", [LDC_POSITION_VS] = "position_vs",
        [LDC_POSITION_OTHER] = "position_other", [LDC_RASTER_PADDING] = "raster_scissor_padding",
        [LDC_RASTER_OTHER] = "raster_other",
    };
    struct load_dc_tally proved = {0};
    int any_whole = 0;
    for (unsigned d = 1; d <= 2; d++) {
        const struct load_dc_tally whole = load_dc_window.bucket[d][LDC_SHAPE_WHOLE];
        if (!whole.n) continue;
        any_whole = 1;
        const char *draws = d == 1 ? "1" : "2+";
        struct load_dc_tally total = {0};
        for (unsigned r = LDC_POSITION; r <= LDC_PROVED; r++) {
            const struct load_dc_tally t = load_dc_window.area[d][r - LDC_POSITION];
            if (!t.n) continue;
            snprintf(line, sizeof line, "vk-load-dc-area draws=%s reason=area_%s count=%llu bytes=%llu",
                     draws, names[r], (unsigned long long)t.n, (unsigned long long)t.bytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
            total.n += t.n;
            total.bytes += t.bytes;
            if (r == LDC_PROVED) { proved.n += t.n; proved.bytes += t.bytes; }
        }
        for (unsigned r = 1; r < LDC_DETAIL_COUNT; r++) {
            const struct load_dc_tally t = load_dc_window.detail[d][r];
            if (!t.n) continue;
            snprintf(line, sizeof line, "vk-load-dc-area draws=%s detail=%s count=%llu bytes=%llu",
                     draws, details[r], (unsigned long long)t.n, (unsigned long long)t.bytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        }
        const struct load_dc_tally disjoint = load_dc_window.disjoint[d];
        snprintf(line, sizeof line, "vk-load-dc-area draws=%s whole=%llu/%llu bucketed=%llu/%llu alias_disjoint=%llu/%llu",
                 draws, (unsigned long long)whole.n, (unsigned long long)whole.bytes,
                 (unsigned long long)total.n, (unsigned long long)total.bytes,
                 (unsigned long long)disjoint.n, (unsigned long long)disjoint.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    }
    if (any_whole) {
        snprintf(line, sizeof line, "vk-load-dc area_proved count=%llu bytes=%llu",
                 (unsigned long long)proved.n, (unsigned long long)proved.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    }
    snprintf(line, sizeof line,
             "vk-load-dc physical=%llu/%llu bucketed=%llu/%llu unknown_formats=%llu",
             (unsigned long long)load_dc_window.physical.n, (unsigned long long)load_dc_window.physical.bytes,
             (unsigned long long)n, (unsigned long long)bytes, (unsigned long long)load_dc_window.unknown);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    memset(&load_dc_window, 0, sizeof load_dc_window);
}

static enum load_dc_reason load_dc_origin(enum pass_io_reason reason) {
    switch (reason) {
    case PASS_IO_DRAW: return LDC_EMPTY;
    case PASS_IO_XFER: return LDC_REOPEN_XFER;
    case PASS_IO_AREA_REOPEN: return LDC_REOPEN_AREA;
    case PASS_IO_LAYOUT_REOPEN: return LDC_REOPEN_LAYOUT;
    case PASS_IO_FEEDBACK_COPY:
    case PASS_IO_FEEDBACK_READ: return LDC_REOPEN_FEEDBACK;
    default: return LDC_NON_DRAW;
    }
}

static void load_dc_other(struct nvn_gpu_cmd_s *c) {
    if (c->load_dc.draws) return;
    for (unsigned slots = c->load_dc.slots; slots; slots &= slots - 1) {
        unsigned i = (unsigned)__builtin_ctz(slots);
        if (c->load_dc.reason[i] == LDC_EMPTY) c->load_dc.reason[i] = LDC_NON_DRAW;
    }
}

static void load_dc_unknown_draw(struct nvn_gpu_cmd_s *c) {
    if (c->load_dc.draws) {
        c->load_dc.draws = 2;
        return;
    }
    c->load_dc.draws = 1;
    for (unsigned slots = c->load_dc.slots; slots; slots &= slots - 1) {
        unsigned i = (unsigned)__builtin_ctz(slots);
        if (c->load_dc.reason[i] == LDC_EMPTY) c->load_dc.reason[i] = LDC_POSITION;
    }
}

static enum load_dc_reason load_dc_shape(const struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p) {
    const VkRect2D area = c->load_dc.area;
    // 先分层与采样，再分缩区。缩区候选只复核单层单采样遍。
    if (c->pass_layers != 1) return LDC_SHAPE_LAYERS;
    if (c->pass_samples != 1 || p->actual_samples != 1) return LDC_SHAPE_SAMPLES;
    if (area.offset.x || area.offset.y || area.extent.width != c->pass_w || area.extent.height != c->pass_h)
        return LDC_SHAPE_WHOLE;
    return LDC_PROVED;   // 形状通过；首笔覆盖和附件写入仍要独立证明
}

// 首笔必须覆盖实际 renderArea。向外对齐出的边缘也属于 loadOp 的作用范围。
static int load_dc_scissor_covers(VkRect2D area, VkRect2D sc) {
    return area.extent.width && area.extent.height && sc.offset.x <= area.offset.x && sc.offset.y <= area.offset.y &&
        (int64_t)sc.offset.x + sc.extent.width >= (int64_t)area.offset.x + area.extent.width &&
        (int64_t)sc.offset.y + sc.extent.height >= (int64_t)area.offset.y + area.extent.height;
}

static int load_dc_viewport_covers(VkRect2D area, VkViewport vp) {
    if (!isfinite(vp.x) || !isfinite(vp.y) || !isfinite(vp.width) || !isfinite(vp.height) || vp.width <= 0.0f)
        return 0;
    const double other_y = (double)vp.y + vp.height;
    const double top = vp.height < 0.0f ? other_y : vp.y;
    const double bottom = vp.height < 0.0f ? vp.y : other_y;
    return vp.x <= area.offset.x && (double)vp.x + vp.width >= (int64_t)area.offset.x + area.extent.width &&
        top <= area.offset.y && bottom >= (int64_t)area.offset.y + area.extent.height;
}

static enum load_dc_reason load_dc_draw_reason(const struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p,
        const nvn_gpu_draw_args *a, VkRect2D sc, VkViewport vp, int draw_mode, int partial, uint8_t *detail) {
    const nvn_gpu_pipe_desc *k = &p->key;
    const struct load_dc_shader *vs = k->st[NVN_GPU_SH_VS].sh ? &k->st[NVN_GPU_SH_VS].sh->load_dc : NULL;
    if (a->ind || a->cnt || a->ibuf || a->first || a->count != 3 || a->instances > 1 || a->base_instance ||
        a->prim != NVN_DRAW_PRIMITIVE_TRIANGLES) {
        *detail = !a->ind && !a->cnt && !a->ibuf && a->count == 4 &&
            (a->prim == NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP || a->prim == NVN_DRAW_PRIMITIVE_TRIANGLE_FAN) ?
            LDC_POSITION_QUAD : LDC_POSITION_OTHER;
        return LDC_POSITION;
    }
    if (!vs || !vs->triangle || k->st[NVN_GPU_SH_GS].sh || k->st[NVN_GPU_SH_TES].sh ||
        k->st[NVN_GPU_SH_TCS].sh || k->st[NVN_GPU_SH_VS].nspec || k->vp_swizzle) {
        *detail = LDC_POSITION_VS;
        return LDC_POSITION;
    }
    if (draw_mode || k->rast_discard || k->poly.mode != NVN_POLYGON_MODE_FILL || k->poly.cull != NVN_FACE_NONE) {
        *detail = LDC_RASTER_OTHER;
        return LDC_RASTER_AREA;
    }
    if (partial) {
        if (!load_dc_scissor_covers(c->load_dc.area, sc)) {
            *detail = load_dc_scissor_covers(c->load_dc.requested_area, sc) ? LDC_RASTER_PADDING : LDC_RASTER_OTHER;
            return LDC_RASTER_AREA;
        }
        if (!load_dc_viewport_covers(c->load_dc.area, vp)) {
            *detail = LDC_RASTER_OTHER;
            return LDC_RASTER_AREA;
        }
    } else if (sc.offset.x || sc.offset.y || sc.extent.width != c->pass_w || sc.extent.height != c->pass_h ||
               vp.x != 0.0f || vp.width != (float)c->pass_w ||
               !((vp.y == 0.0f && vp.height == (float)c->pass_h) ||
                 (vp.y == (float)c->pass_h && vp.height == -(float)c->pass_h))) return LDC_RASTER_AREA;
    if ((k->dfmt && (k->ds.dt || k->depth_bounds_enable)) || (k->sfmt && k->ds.st) ||
        k->ms.a2c || k->disabled_samples) return LDC_TESTS;
    return LDC_PROVED;
}

static int load_dc_dense_tex(const struct nvn_gpu_tex_s *t) {
    return t && t->image && t->memory && t->mem_size && !t->sparse_address_bytes && !t->nwrite_regions &&
        !(t->create_flags & (VK_IMAGE_CREATE_ALIAS_BIT | VK_IMAGE_CREATE_SPARSE_BINDING_BIT));
}

static int load_dc_memory_disjoint(const struct nvn_gpu_cmd_s *c, VkImage image, VkDeviceMemory memory) {
    if (!memory) return 0;
    for (uint32_t i = 0; i < c->pass_natt; i++) {
        const struct nvn_gpu_tex_s *t = c->pass_tex[i];
        if (image == t->image || memory == t->memory) return 0;
    }
    return 1;
}

static int load_dc_binding_disjoint(const struct nvn_gpu_cmd_s *c, const nvn_gpu_binding *b) {
    if (b->cls == NVN_GPU_RES_SAMP) return b->u.samp != NULL;
    if (b->cls == NVN_GPU_RES_UBO) {
        const struct nvn_gpu_buf_s *buf = b->u.b.buf;
        return buf && buf->buffer && buf->allocation_bytes && b->u.b.off <= buf->bytes &&
            b->u.b.len && b->u.b.len <= buf->bytes - b->u.b.off &&
            load_dc_memory_disjoint(c, VK_NULL_HANDLE, buf->memory);
    }
    if (b->cls != NVN_GPU_RES_TEX && b->cls != NVN_GPU_RES_TEX_SAMP) return 0;
    if (b->cls == NVN_GPU_RES_TEX_SAMP && !b->u.ts.samp) return 0;
    const struct nvn_gpu_tex_s *t = bind_tex_of(b);
    return load_dc_dense_tex(t) && load_dc_memory_disjoint(c, t->image, t->memory);
}

// 只读反事实：布局证书与已经发出的显式绑定都必须完整。整池和数组留待独立证明。
static int load_dc_disjoint(const struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p) {
    if (!c->pass_natt || c->pool_active || c->load_dc.aliases || c->feedback ||
        c->feedback_read_mask || c->feedback_loop_mask || c->feedback_loop_sampled || c->pass_desc.fb_fetch)
        return 0;
    for (uint32_t i = 0; i < c->pass_natt; i++) {
        const struct nvn_gpu_tex_s *t = c->pass_tex[i];
        if (!load_dc_dense_tex(t)) return 0;
        for (uint32_t j = 0; j < i; j++)
            if (t->image == c->pass_tex[j]->image || t->memory == c->pass_tex[j]->memory) return 0;
    }
    for (unsigned st = NVN_GPU_SH_VS; st <= NVN_GPU_SH_FS; st++) {
        if (!p->stage_nent[st]) continue;
        const struct nvn_gpu_shader_s *shader = p->key.st[st].sh;
        if (!shader || !shader->load_dc.readonly_layout) return 0;
        for (uint32_t i = 0; i < p->stage_nent[st]; i++) {
            const nvn_gpu_layout_ent *e = &p->stage_ents[st][i];
            const nvn_gpu_binding *bound = NULL;
            for (uint32_t j = 0; j < c->nbinds[st]; j++) {
                const nvn_gpu_binding *b = &c->binds[st][j].b;
                if (b->ent != i) continue;
                if (bound || b->elem || b->cls != e->cls) return 0;
                bound = b;
            }
            if (!bound || !load_dc_binding_disjoint(c, bound)) return 0;
        }
    }
    return 1;
}

static void load_dc_draw(struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p, const nvn_gpu_draw_args *a,
                         VkRect2D sc, VkViewport vp, int draw_mode, int multiple_commands) {
    struct load_dc_pass *d = &c->load_dc;
    if (!d->slots) return;
    if (d->draws) {
        d->draws = 2;
        return;
    }
    d->draws = multiple_commands ? 2 : 1;
    const enum load_dc_reason shape = load_dc_shape(c, p);
    const int partial = shape == LDC_SHAPE_WHOLE;
    const enum load_dc_reason common = partial || shape == LDC_PROVED ?
        load_dc_draw_reason(c, p, a, sc, vp, draw_mode, partial, &d->area_detail) : shape;
    const nvn_gpu_pipe_desc *k = &p->key;
    const struct load_dc_shader *fs = k->st[NVN_GPU_SH_FS].sh ? &k->st[NVN_GPU_SH_FS].sh->load_dc : NULL;
    int disjoint = -1;
    for (unsigned slots = d->slots; slots; slots &= slots - 1) {
        const unsigned i = (unsigned)__builtin_ctz(slots);
        if (d->reason[i] != LDC_EMPTY) continue;
        enum load_dc_reason r = common;
        if (r == LDC_PROVED) {
            if ((k->color.blend_en >> i & 1u) || k->color.logic_op != NVN_LOGIC_OP_COPY) r = LDC_BLEND;
            else if ((k->chmask.mask >> (4 * i) & 15u) != 15u) r = LDC_WRITE_MASK;
            else if (fs && fs->discard) r = LDC_DISCARD;
            else if (!fs || !(fs->writes_rgba >> i & 1u) || k->st[NVN_GPU_SH_FS].nspec ||
                     (g.float_blend_nan_guard && k->color.blend_en)) r = LDC_FRAGMENT;
            // 未有精确绑定范围证据时不能用「暂未触发反馈回退」证明别名安全。
            else if (fs->external || p->stage_nent[NVN_GPU_SH_FS] || p->stage_nent[NVN_GPU_SH_VS] ||
                     (d->aliases >> i & 1u) || c->feedback || c->feedback_read_mask ||
                     c->feedback_loop_mask || c->pass_desc.fb_fetch) r = LDC_ALIAS;
        }
        if (partial) {
            d->area_reason[i] = (uint8_t)r;
            if (r == LDC_ALIAS && fs->readonly_layout) {
                if (disjoint < 0) disjoint = load_dc_disjoint(c, p);
                if (disjoint) d->area_disjoint |= (uint8_t)(1u << i);
            }
            r = LDC_SHAPE_WHOLE;
        }
        d->reason[i] = (uint8_t)r;
    }
}
