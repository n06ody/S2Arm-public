// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// Count the attachment operations actually recorded by vkCmdBeginRenderPass.
// Bytes are logical texel payload (pixels × layers × samples × component
// bytes), independent of tile residency, compression, padding and traffic.
enum pass_io_reason {
    PASS_IO_DRAW, PASS_IO_CLEAR, PASS_IO_XFER, PASS_IO_AREA_REOPEN,
    PASS_IO_LAYOUT_REOPEN, PASS_IO_FEEDBACK_COPY, PASS_IO_FEEDBACK_READ, PASS_IO_IDLE_DS,
    PASS_IO_EASU, PASS_IO_CLEAR_RECT, PASS_IO_DEPTH_BLIT, PASS_IO_TERMINAL, PASS_IO_REASON_N
};
enum pass_io_aspect { PASS_IO_COLOR, PASS_IO_DEPTH, PASS_IO_STENCIL, PASS_IO_ASPECT_N };
enum pass_io_op { PASS_IO_LOAD, PASS_IO_CLEAR_LOAD, PASS_IO_DISCARD_LOAD, PASS_IO_NONE_LOAD,
                  PASS_IO_STORE, PASS_IO_DISCARD_STORE, PASS_IO_NONE_STORE, PASS_IO_OP_N };

enum load_dc_refusal {
    LDR_PRE_DRAW, LDR_SCISSOR, LDR_PIPELINE, LDR_COLOR_FORMAT, LDR_LMAP,
    LDR_SWIZZLE, LDR_DEPTH_STENCIL, LDR_BLEND, LDR_POOL, LDR_FEEDBACK,
    LDR_WB_BATCH, LDR_TB_BATCH, LDR_INDIRECT, LDR_INDEXED, LDR_FIRST_INSTANCE,
    LDR_VERTEX_COUNT, LDR_TOPOLOGY, LDR_DRAW_MODE, LDR_SHADER, LDR_BIND_COUNT,
    LDR_DISJOINT, LDR_SAMPLE_LAYOUT, LDR_STICKY, LDR_SHAPE, LDR_QUAD,
    LDR_VB, LDR_FS, LDR_ALIAS, LDR_PROOF, LDR_ORDER,
    LDR_LATE_ALLOC, LDR_LATE_BEGIN, LDR_LATE_FORCED, LDR_LATE_SUBMIT, LDR_COUNT
};

enum load_dc_disjoint_reason {
    LDD_OK, LDD_PASS, LDD_RESOURCE, LDD_BINDING, LDD_BINDING_CLASS,
    LDD_NO_SCAN, LDD_UNSUPPORTED, LDD_DISCARD, LDD_VS_SHAPE, LDD_FS_WRITE, LDD_LAYOUT,
    LDD_SAME_IMAGE, LDD_SAME_MEMORY, LDD_COUNT
};

static struct {
    unsigned disjoint_reason[LDD_COUNT];
    unsigned refused[LDR_COUNT];
    unsigned passes, deferred_first, physical_dc;
    uint64_t physical_dc_bytes;
    struct { uint64_t count[PASS_IO_OP_N], bytes[PASS_IO_OP_N], unknown_formats; } cell[PASS_IO_REASON_N][PASS_IO_ASPECT_N];
} pass_io;
static pthread_mutex_t pass_io_mu = PTHREAD_MUTEX_INITIALIZER;

#include "backend_vulkan_load_dc.inc"

static void pass_io_report_locked(void) {
    static const char *const reasons[] = {
        "draw", "clear-only", "replay-xfer", "area-reopen", "layout-reopen",
        "feedback-copy", "feedback-read", "idle-ds", "easu", "clear-rect", "depth-blit", "terminal-discard"
    };
    static const char *const aspects[] = {"color", "depth", "stencil"};
    if (!pass_io.passes) return;
    for (unsigned r = 0; r < PASS_IO_REASON_N; r++) for (unsigned a = 0; a < PASS_IO_ASPECT_N; a++) {
        const uint64_t *n = pass_io.cell[r][a].count, *b = pass_io.cell[r][a].bytes;
        if (!(n[PASS_IO_LOAD] || n[PASS_IO_CLEAR_LOAD] || n[PASS_IO_DISCARD_LOAD] || n[PASS_IO_NONE_LOAD])) continue;
        char line[520];
        snprintf(line, sizeof line, "vk-pass-io passes=%u reason=%s aspect=%s unit=count/logical_bytes"
                 " load=%llu/%llu clear=%llu/%llu load_discard=%llu/%llu load_none=%llu/%llu"
                 " store=%llu/%llu store_discard=%llu/%llu store_none=%llu/%llu unknown_formats=%llu",
                 pass_io.passes, reasons[r], aspects[a],
                 (unsigned long long)n[PASS_IO_LOAD], (unsigned long long)b[PASS_IO_LOAD],
                 (unsigned long long)n[PASS_IO_CLEAR_LOAD], (unsigned long long)b[PASS_IO_CLEAR_LOAD],
                 (unsigned long long)n[PASS_IO_DISCARD_LOAD], (unsigned long long)b[PASS_IO_DISCARD_LOAD],
                 (unsigned long long)n[PASS_IO_NONE_LOAD], (unsigned long long)b[PASS_IO_NONE_LOAD],
                 (unsigned long long)n[PASS_IO_STORE], (unsigned long long)b[PASS_IO_STORE],
                 (unsigned long long)n[PASS_IO_DISCARD_STORE], (unsigned long long)b[PASS_IO_DISCARD_STORE],
                 (unsigned long long)n[PASS_IO_NONE_STORE], (unsigned long long)b[PASS_IO_NONE_STORE],
                 (unsigned long long)pass_io.cell[r][a].unknown_formats);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    }
    if (g.load_dc_real && pass_io.passes) {
        static const char *const names[LDR_COUNT] = {
            [LDR_PRE_DRAW] = "pre_draw", [LDR_SCISSOR] = "scissor", [LDR_PIPELINE] = "pipeline",
            [LDR_COLOR_FORMAT] = "color_format", [LDR_LMAP] = "lmap", [LDR_SWIZZLE] = "swizzle",
            [LDR_DEPTH_STENCIL] = "depth_stencil", [LDR_BLEND] = "blend", [LDR_POOL] = "pool",
            [LDR_FEEDBACK] = "feedback", [LDR_WB_BATCH] = "wb_batch", [LDR_TB_BATCH] = "tb_batch",
            [LDR_INDIRECT] = "indirect", [LDR_INDEXED] = "indexed", [LDR_FIRST_INSTANCE] = "first_instance",
            [LDR_VERTEX_COUNT] = "vertex_count", [LDR_TOPOLOGY] = "topology", [LDR_DRAW_MODE] = "draw_mode",
            [LDR_SHADER] = "shader", [LDR_BIND_COUNT] = "bind_count", [LDR_DISJOINT] = "disjoint",
            [LDR_SAMPLE_LAYOUT] = "sample_layout", [LDR_STICKY] = "sticky", [LDR_SHAPE] = "shape",
            [LDR_QUAD] = "quad", [LDR_VB] = "vb", [LDR_FS] = "fs",
            [LDR_ALIAS] = "alias", [LDR_PROOF] = "proof", [LDR_ORDER] = "order",
            [LDR_LATE_ALLOC] = "late_alloc", [LDR_LATE_BEGIN] = "late_begin", [LDR_LATE_FORCED] = "late_forced",
            [LDR_LATE_SUBMIT] = "late_submit",
        };
        // Each actually recorded deferred LOAD contributes one first refusal, under the same window lock.
        char line[1536];
        snprintf(line, sizeof line, "vk-load-dc-real passes=%u deferred=%u recorded_dc=%u logical_bytes=%llu",
                 pass_io.passes, pass_io.deferred_first, pass_io.physical_dc,
                 (unsigned long long)pass_io.physical_dc_bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        size_t used = (size_t)snprintf(line, sizeof line, "vk-load-dc-real-reject deferred=%u recorded_dc=%u",
                                      pass_io.deferred_first, pass_io.physical_dc);
        for (unsigned i = 0; i < LDR_COUNT && used < sizeof line; i++)
            used += (size_t)snprintf(line + used, sizeof line - used, " no_%s=%u", names[i], pass_io.refused[i]);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        if (pass_io.refused[LDR_DISJOINT]) {
            static const char *const detail[LDD_COUNT] = {
                [LDD_PASS] = "pass", [LDD_RESOURCE] = "resource_unknown", [LDD_BINDING] = "binding",
                [LDD_BINDING_CLASS] = "binding_class", [LDD_NO_SCAN] = "no_scan",
                [LDD_UNSUPPORTED] = "unsupported", [LDD_DISCARD] = "discard",
                [LDD_VS_SHAPE] = "vs_shape", [LDD_FS_WRITE] = "fs_write", [LDD_LAYOUT] = "layout",
                [LDD_SAME_IMAGE] = "same_image", [LDD_SAME_MEMORY] = "same_memory"
            };
            used = (size_t)snprintf(line, sizeof line, "vk-load-dc-disjoint-detail");
            for (unsigned i = 1; i < LDD_COUNT && used < sizeof line; i++)
                used += (size_t)snprintf(line + used, sizeof line - used, " %s=%u", detail[i], pass_io.disjoint_reason[i]);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        }
    }
    memset(&pass_io, 0, sizeof pass_io);
}

static uint32_t pass_io_texel_bytes(VkFormat format, uint32_t nvn, enum pass_io_aspect aspect) {
    if (aspect == PASS_IO_DEPTH) {
        switch (format) {
        case VK_FORMAT_D16_UNORM: case VK_FORMAT_D16_UNORM_S8_UINT: return 2;
        case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D24_UNORM_S8_UINT: return 3;
        case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return 4;
        default: return 0;
        }
    }
    nvn_fmt_info info;
    if (nvn_vk_format(nvn) == format && nvn_fmt_info_of(nvn, &info) && info.bw == 1 && info.bh == 1)
        return info.bytes;
    uint32_t expanded;
    int expand_bytes;
    if (nvn_fmt_expand_target(nvn, &expanded, &expand_bytes) && nvn_vk_format(expanded) == format)
        return (uint32_t)expand_bytes;
    uint32_t bytes;
    int cls;
    if (nvn_vk_format_override_class(format, &bytes, &cls)) return bytes;
    if (format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) return 4;
    return 0;
}

static void pass_io_add(enum pass_io_reason reason, enum pass_io_aspect aspect, uint64_t samples,
                        uint32_t bytes, VkAttachmentLoadOp load, VkAttachmentStoreOp store) {
    const enum pass_io_op l = load == VK_ATTACHMENT_LOAD_OP_LOAD ? PASS_IO_LOAD :
        load == VK_ATTACHMENT_LOAD_OP_CLEAR ? PASS_IO_CLEAR_LOAD :
        load == VK_ATTACHMENT_LOAD_OP_NONE_EXT ? PASS_IO_NONE_LOAD : PASS_IO_DISCARD_LOAD;
    const enum pass_io_op s = store == VK_ATTACHMENT_STORE_OP_STORE ? PASS_IO_STORE :
        store == VK_ATTACHMENT_STORE_OP_NONE_EXT ? PASS_IO_NONE_STORE : PASS_IO_DISCARD_STORE;
    pass_io.cell[reason][aspect].count[l]++;
    pass_io.cell[reason][aspect].count[s]++;
    pass_io.cell[reason][aspect].bytes[l] += samples * bytes;
    pass_io.cell[reason][aspect].bytes[s] += samples * bytes;
    if (!bytes) pass_io.cell[reason][aspect].unknown_formats++;
}

static void pass_io_record(enum pass_io_reason reason, VkRect2D area, uint32_t layers,
                           const VkAttachmentDescription *att, struct nvn_gpu_tex_s *const *textures,
                           uint32_t count, int has_ds, struct nvn_gpu_cmd_s *c, const VkAttachmentReference *col) {
    if (!g.pass_io_on) return;
    const uint64_t pixels = (uint64_t)area.extent.width * area.extent.height * (layers ? layers : 1);
    pthread_mutex_lock(&pass_io_mu);
    if (g.load_dc_diag_on && c) {
        load_dc_merge_locked(c);
        c->load_dc = (struct load_dc_pass){.area = area,
            .requested_area = pass_area_aligned(&c->pass_desc, (VkExtent2D){1, 1})};
    }
    if (g.load_dc_real && c && c->pass_deferred == PASS_DEFER_FIRST_DRAW) {
        pass_io.deferred_first++;
        if (count == 1 && !has_ds && att[0].loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE) {
            pass_io.physical_dc++;
            pass_io.physical_dc_bytes += pixels * pass_io_texel_bytes(att[0].format, textures[0]->nvn_format, PASS_IO_COLOR);
        } else {
            pass_io.refused[c->pass_dc_refusal]++;
            if (c->pass_dc_refusal == LDR_DISJOINT) pass_io.disjoint_reason[c->pass_dc_disjoint_reason]++;
        }
    }
    unsigned slot = 0;
    for (uint32_t i = 0; i < count; i++) {
        const VkAttachmentDescription *a = &att[i];
        const uint64_t samples = pixels * a->samples;
        if (has_ds && i == count - 1) {
            if (nvn_vk_format_has_depth(a->format)) pass_io_add(reason, PASS_IO_DEPTH, samples,
                pass_io_texel_bytes(a->format, 0, PASS_IO_DEPTH), a->loadOp, a->storeOp);
            if (nvn_vk_format_has_stencil(a->format)) pass_io_add(reason, PASS_IO_STENCIL, samples,
                1, a->stencilLoadOp, a->stencilStoreOp);
        } else {
            const uint32_t nvn = textures ? textures[i]->nvn_format : 0;
            const uint32_t bytes = pass_io_texel_bytes(a->format, nvn, PASS_IO_COLOR);
            pass_io_add(reason, PASS_IO_COLOR, samples, bytes, a->loadOp, a->storeOp);
            if (g.load_dc_diag_on && a->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
                const uint64_t payload = samples * bytes;
                if (c) {
                    while (slot < c->pass_ncolor && col[slot].attachment != i) slot++;
                    // make_pass 的颜色附件按槽序压紧；槽位从实际 subpass 引用取。
                    if (slot < c->pass_ncolor) {
                        c->load_dc.slots |= (uint8_t)(1u << slot);
                        c->load_dc.bytes[slot] = payload;
                        c->load_dc.format[slot] = a->format;
                        c->load_dc.physical_n++;
                        c->load_dc.physical_bytes += payload;
                        c->load_dc.unknown += !bytes;
                        c->load_dc.reason[slot] = load_dc_origin(reason);
                        for (uint32_t j = 0; j < count; j++)
                            if (j != i && textures[i]->image == textures[j]->image)
                                c->load_dc.aliases |= (uint8_t)(1u << slot);
                        if (textures[i]->create_flags & (VK_IMAGE_CREATE_ALIAS_BIT | VK_IMAGE_CREATE_SPARSE_BINDING_BIT))
                            c->load_dc.aliases |= (uint8_t)(1u << slot);
                        continue;
                    }
                }
                struct load_dc_tally *b = &load_dc_window.bucket[0][LDC_NON_DRAW];
                b->n++; b->bytes += payload;
                load_dc_window.physical.n++; load_dc_window.physical.bytes += payload;
                load_dc_window.unknown += !bytes;
            }
        }
    }
    if (++pass_io.passes >= 8192 && !g.pass_discard_on && !g.load_dc_diag_on) pass_io_report_locked();
    pthread_mutex_unlock(&pass_io_mu);
}

static void pass_io_finish(void) {
    if (!g.pass_io_on) return;
    pthread_mutex_lock(&pass_io_mu);
    pass_io_report_locked();
    if (g.load_dc_diag_on) load_dc_report_locked();
    pthread_mutex_unlock(&pass_io_mu);
}

void nvn_gpu_pass_discard_window(void) {
    if (g.pass_discard_on || g.load_dc_track) pass_io_finish();
}

static enum pass_io_reason pass_io_origin(const nvn_gpu_pass_desc *d) {
    if (d->terminal_discard) return PASS_IO_TERMINAL;
    switch (d->trace_origin) {
    case NVN_GPU_PASS_TRACE_CLEAR: return PASS_IO_CLEAR;
    case NVN_GPU_PASS_TRACE_XFER: return PASS_IO_XFER;
    case NVN_GPU_PASS_TRACE_IDLE_DS: return PASS_IO_IDLE_DS;
    case NVN_GPU_PASS_TRACE_FEEDBACK_COPY: return PASS_IO_FEEDBACK_COPY;
    case NVN_GPU_PASS_TRACE_FEEDBACK_READ: return PASS_IO_FEEDBACK_READ;
    case NVN_GPU_PASS_TRACE_CLEAR_RECT: return PASS_IO_CLEAR_RECT;
    case NVN_GPU_PASS_TRACE_AREA_REOPEN: return PASS_IO_AREA_REOPEN;
    case NVN_GPU_PASS_TRACE_DEPTH_BLIT: return PASS_IO_DEPTH_BLIT;
    default: return PASS_IO_DRAW;
    }
}
