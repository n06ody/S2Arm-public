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

struct load_dc_tally { uint64_t n, bytes; };
static struct {
    struct load_dc_tally physical, bucket[3][LDC_REASON_COUNT], area_proved;
    uint64_t unknown;
} load_dc_window;

// pass_io_record 已持锁。段尾也只在有未归桶的物理遍时取一次这把锁。
// 跨窗口仍在录制的通道连同其物理 LOAD 分母一起计入完成归桶的窗口。
static void load_dc_merge_locked(struct nvn_gpu_cmd_s *c) {
    const struct load_dc_pass *p = &c->load_dc;
    for (uint32_t slots = p->slots; slots; slots &= slots - 1) {
        const unsigned i = (unsigned)__builtin_ctz(slots);
        const unsigned reason = p->reason[i];
        const uint64_t bytes = p->bytes[i];
        struct load_dc_tally *b = &load_dc_window.bucket[p->draws][reason];
        b->n++;
        b->bytes += bytes;
        if (p->area_proved >> i & 1u) {
            load_dc_window.area_proved.n++;
            load_dc_window.area_proved.bytes += bytes;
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
    // 单独记 pass_shape_whole 的子集；不重复加进物理 LOAD 或主桶。
    if (load_dc_window.bucket[1][LDC_SHAPE_WHOLE].n || load_dc_window.bucket[2][LDC_SHAPE_WHOLE].n) {
        snprintf(line, sizeof line, "vk-load-dc area_proved count=%llu bytes=%llu",
                 (unsigned long long)load_dc_window.area_proved.n, (unsigned long long)load_dc_window.area_proved.bytes);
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
static int load_dc_area_covered(VkRect2D area, VkRect2D sc, VkViewport vp) {
    const int64_t x1 = (int64_t)area.offset.x + area.extent.width;
    const int64_t y1 = (int64_t)area.offset.y + area.extent.height;
    if (!area.extent.width || !area.extent.height || sc.offset.x > area.offset.x || sc.offset.y > area.offset.y ||
        (int64_t)sc.offset.x + sc.extent.width < x1 || (int64_t)sc.offset.y + sc.extent.height < y1)
        return 0;
    if (!isfinite(vp.x) || !isfinite(vp.y) || !isfinite(vp.width) || !isfinite(vp.height) || vp.width <= 0.0f)
        return 0;
    const double other_y = (double)vp.y + vp.height;
    const double top = vp.height < 0.0f ? other_y : vp.y;
    const double bottom = vp.height < 0.0f ? vp.y : other_y;
    return vp.x <= area.offset.x && (double)vp.x + vp.width >= x1 && top <= area.offset.y && bottom >= y1;
}

static enum load_dc_reason load_dc_draw_reason(const struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p,
        const nvn_gpu_draw_args *a, VkRect2D sc, VkViewport vp, int draw_mode, int partial) {
    const nvn_gpu_pipe_desc *k = &p->key;
    const struct load_dc_shader *vs = k->st[NVN_GPU_SH_VS].sh ? &k->st[NVN_GPU_SH_VS].sh->load_dc : NULL;
    if (a->ind || a->cnt || a->ibuf || a->first || a->count != 3 || a->instances > 1 || a->base_instance ||
        a->prim != NVN_DRAW_PRIMITIVE_TRIANGLES || !vs || !vs->triangle ||
        k->st[NVN_GPU_SH_GS].sh || k->st[NVN_GPU_SH_TES].sh || k->st[NVN_GPU_SH_TCS].sh ||
        k->st[NVN_GPU_SH_VS].nspec || k->vp_swizzle)
        return LDC_POSITION;
    if (draw_mode || k->rast_discard || k->poly.mode != NVN_POLYGON_MODE_FILL || k->poly.cull != NVN_FACE_NONE)
        return LDC_RASTER_AREA;
    if (partial) {
        if (!load_dc_area_covered(c->load_dc.area, sc, vp)) return LDC_RASTER_AREA;
    } else if (sc.offset.x || sc.offset.y || sc.extent.width != c->pass_w || sc.extent.height != c->pass_h ||
               vp.x != 0.0f || vp.width != (float)c->pass_w ||
               !((vp.y == 0.0f && vp.height == (float)c->pass_h) ||
                 (vp.y == (float)c->pass_h && vp.height == -(float)c->pass_h))) return LDC_RASTER_AREA;
    if ((k->dfmt && (k->ds.dt || k->depth_bounds_enable)) || (k->sfmt && k->ds.st) ||
        k->ms.a2c || k->disabled_samples) return LDC_TESTS;
    return LDC_PROVED;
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
        load_dc_draw_reason(c, p, a, sc, vp, draw_mode, partial) : shape;
    const nvn_gpu_pipe_desc *k = &p->key;
    const struct load_dc_shader *fs = k->st[NVN_GPU_SH_FS].sh ? &k->st[NVN_GPU_SH_FS].sh->load_dc : NULL;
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
            if (r == LDC_PROVED) d->area_proved |= (uint8_t)(1u << i);
            r = LDC_SHAPE_WHOLE;
        }
        d->reason[i] = (uint8_t)r;
    }
}
