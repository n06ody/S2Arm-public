// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#include "t_backend_vk.c"
#undef nvn_plat_flag
#undef main

enum { W = 16, H = 12, BYTES = W * H * 4, AX = 4, AY = 4, AW = 8, AH = 4 };
enum upload_case { UPLOAD_NONE, UPLOAD_MAIN, UPLOAD_PRE, UPLOAD_UNORDERED, UPLOAD_ACCEPTED, UPLOAD_ABORTED,
                   UPLOAD_PARTIAL, UPLOAD_TWICE, UPLOAD_AFTER_MAIN };
enum shape { TRIANGLE, CONSTANT, SCISSOR, DISCARD, MASK, BLEND, DEPTH, CLEAR_FIRST, EMPTY, TWICE,
             MRT, PARTIAL, PADDED, REOPEN_XFER, REOPEN_AREA, REOPEN_FEEDBACK, PARTIAL_TWICE,
             PARTIAL_QUAD, PARTIAL_VS, PARTIAL_BIND, QUAD_FAN, QUAD_WRONG, QUAD_PAD,
             QUAD_READONLY, QUAD_VB, QUAD_UBO, QUAD_PARAMS, QUAD_VARYING, OTHER_SIX,
             OTHER_INDEX4, OTHER_INDEX6, OTHER_INDIRECT, OTHER_SMALL };
struct raster_case {
    const char *name;
    unsigned cull, front;
    int fan, reverse, neg_height, scissor_short, viewport_short, padding, span_short;
    int discard, line, late_write, painted;
    unsigned repeats;
    enum upload_case prior_write;
    int old_vertices, wide_scissor, alias_layers, green_only, clear_first, write_padding;
    int sample_previous_rt, sample_self, intervening_write;
    uint32_t format, color_mask, inside_pixel;
    const char *fragment, *vertex;
};

static const struct raster_case raster_cases[] = {
    {.name = "back-pos", .cull = NVN_FACE_BACK, .front = NVN_FRONT_FACE_CCW, .painted = 1},
    {.name = "front-pos", .cull = NVN_FACE_FRONT, .front = NVN_FRONT_FACE_CW, .painted = 1},
    {.name = "back-neg", .cull = NVN_FACE_BACK, .front = NVN_FRONT_FACE_CW, .neg_height = 1, .painted = 1},
    {.name = "front-neg", .cull = NVN_FACE_FRONT, .front = NVN_FRONT_FACE_CCW, .neg_height = 1, .painted = 1},
    {.name = "fan-pos", .cull = NVN_FACE_BACK, .front = NVN_FRONT_FACE_CCW, .fan = 1, .painted = 1},
    {.name = "fan-neg", .cull = NVN_FACE_BACK, .front = NVN_FRONT_FACE_CW, .fan = 1, .neg_height = 1, .painted = 1},
    {.name = "reverse-strip", .cull = NVN_FACE_BACK, .front = NVN_FRONT_FACE_CCW, .reverse = 1},
    {.name = "reverse-fan", .cull = NVN_FACE_BACK, .front = NVN_FRONT_FACE_CW, .fan = 1, .neg_height = 1, .reverse = 1},
    {.name = "both", .cull = NVN_FACE_FRONT_AND_BACK},
    {.name = "discard", .discard = 1},
    {.name = "line", .line = 1, .cull = NVN_FACE_FRONT_AND_BACK},
    {.name = "scissor", .scissor_short = 1, .painted = 1},
    {.name = "padding", .padding = 1, .painted = 1},
    {.name = "viewport", .viewport_short = 1, .painted = 1},
    {.name = "span", .span_short = 1, .painted = 1},
    {.name = "late-write", .cull = NVN_FACE_BACK, .front = NVN_FRONT_FACE_CCW, .late_write = 1, .painted = 1},
};

static const struct raster_case v6r_cases[] = {
    {.name = "requested", .padding = 1, .painted = 1},
    {.name = "requested-late", .padding = 1, .late_write = 1, .painted = 1},
    {.name = "requested-wide", .padding = 2, .wide_scissor = 1, .painted = 1},
    {.name = "requested-vp", .padding = 1, .viewport_short = 2, .painted = 1},
    {.name = "pending-transfer", .prior_write = UPLOAD_MAIN, .painted = 1},
    {.name = "pre-upload", .prior_write = UPLOAD_PRE, .painted = 1},
    {.name = "late-disjoint", .late_write = 2, .painted = 1},
    {.name = "queue-full", .repeats = 513, .painted = 1},
    {.name = "fs-r", .format = NVN_FORMAT_R32F, .fragment = "load_dc_fs_r.frag", .color_mask = 1,
        .inside_pixel = 0x3f800000},
    {.name = "fs-rg", .format = NVN_FORMAT_RG16F, .fragment = "load_dc_fs_rg.frag", .color_mask = 3,
        .inside_pixel = 0x3c003c00},
    {.name = "fs-rgb", .format = NVN_FORMAT_R11G11B10F, .fragment = "load_dc_fs_rgb.frag", .color_mask = 7,
        .inside_pixel = 0x781e03c0},
    {.name = "fs-rgba", .format = NVN_FORMAT_RGBA8, .fragment = "load_dc_fs_rgba.frag", .color_mask = 15,
        .inside_pixel = 0xffffffff},
    {.name = "fs-mask", .format = NVN_FORMAT_RGBA8, .fragment = "load_dc_fs_rgb.frag", .color_mask = 7,
        .inside_pixel = 0x00ffffff},
    {.name = "fs-rgbx", .format = NVN_FORMAT_RGBX8, .fragment = "load_dc_fs_rgb.frag", .color_mask = 7,
        .inside_pixel = 0x00ffffff},
    {.name = "fs-missing", .format = NVN_FORMAT_R11G11B10F, .fragment = "load_dc_fs_rg.frag", .color_mask = 7,
        .inside_pixel = 0x001e03c0},
    {.name = "fs-blocks", .format = NVN_FORMAT_RGBA8, .fragment = "load_dc_fs_blocks.frag", .color_mask = 15,
        .inside_pixel = 0xffffffff},
    {.name = "fs-dynamic", .format = NVN_FORMAT_RGBA8, .fragment = "load_dc_fs_dynamic.frag", .color_mask = 15,
        .inside_pixel = 0xffffffff},
};
static const struct raster_case v6s_cases[] = {
    {.name = "staging-main", .prior_write = UPLOAD_MAIN, .old_vertices = 1, .painted = 1},
    {.name = "staging-pre", .prior_write = UPLOAD_PRE, .old_vertices = 1, .painted = 1},
    {.name = "staging-requested", .prior_write = UPLOAD_PRE, .padding = 1, .old_vertices = 1, .painted = 1},
    {.name = "staging-unordered", .prior_write = UPLOAD_UNORDERED, .old_vertices = 1, .painted = 1},
    {.name = "staging-overwritten", .prior_write = UPLOAD_MAIN, .late_write = 1, .old_vertices = 1, .painted = 1},
    {.name = "staging-disjoint", .prior_write = UPLOAD_MAIN, .late_write = 2, .old_vertices = 1, .painted = 1},
    {.name = "staging-accepted", .prior_write = UPLOAD_ACCEPTED, .old_vertices = 1, .painted = 1},
    {.name = "staging-aborted", .prior_write = UPLOAD_ABORTED, .painted = 1},
    {.name = "staging-partial", .prior_write = UPLOAD_PARTIAL, .painted = 1},
    {.name = "fs-join", .format = NVN_FORMAT_RGBA8, .fragment = "load_dc_fs_join.frag", .color_mask = 15,
        .inside_pixel = 0xffffffff},
    {.name = "fs-helper", .format = NVN_FORMAT_RGBA8, .fragment = "load_dc_fs_helper.frag", .color_mask = 15,
        .inside_pixel = 0xffffffff},
    {.name = "fs-skip", .format = NVN_FORMAT_RGBA8, .fragment = "load_dc_fs_skip.frag", .color_mask = 15,
        .inside_pixel = 0xffffffff},
    {.name = "fs-kill", .format = NVN_FORMAT_RGBA8, .fragment = "load_dc_fs_kill.frag", .color_mask = 15,
        .inside_pixel = 0xffffffff},
};
static int check_partial_area;
static int diag, watching;
static int real_suite, real_switch, expect_dc;
static unsigned expected_width, expected_colors, observed_case_begins;
static int expect_reopen;
static const char *real_case_name;
static FILE *pixel_dump;
static unsigned flag_reads, physical_count, begin_count, draw_count;
static uint64_t physical_bytes;
static uint64_t submitted_fence;
static struct { VkRenderPass pass; unsigned loads, colors, dont_cares; } render_passes[128];
static unsigned render_pass_count;
static pthread_mutex_t captured_pass_mu = PTHREAD_MUTEX_INITIALIZER;

#include "load_dc_fallback_trace.inc"

int nvn_plat_flag(const char *name, int dflt) {
    if (real_suite && !strcmp(name, "nvk_imageless_fb")) return 1;
    if (real_suite && !strcmp(name, "nvk_opt_layout")) return 1;
    if (!strcmp(name, "nvk_gputime_closed")) return getenv("S2A_LDC_GPU_CLOSED") != NULL;
    if (!strcmp(name, "nvk_load_dc_real")) {
        CHECK(dflt == 0, "physical load switch must default off");
        return real_switch;
    }
    if (!strcmp(name, "nvk_load_dc_diag")) {
        CHECK(dflt == 0, "load diagnostic default must be off");
        flag_reads++;
        return diag;
    }
    if (!strcmp(name, "nvk_load_dc_extended_proof")) {
        const char *raster = getenv("S2A_LDC_RASTER");
        return raster && !strcmp(raster, "v6s");
    }
    if (!strcmp(name, "nvk_xfer_batch") && getenv("S2A_LDC_BATCH")) return 1;
    return backend_fixture_flag(name, dflt);
}

extern __typeof__(vkCreateRenderPass) __real_vkCreateRenderPass;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo *ci,
        const VkAllocationCallbacks *alloc, VkRenderPass *out) {
    VkResult r = __real_vkCreateRenderPass(device, ci, alloc, out);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&captured_pass_mu);
    CHECK(render_pass_count < sizeof render_passes / sizeof render_passes[0], "fixture render-pass table full");
    if (render_pass_count >= sizeof render_passes / sizeof render_passes[0]) {
        pthread_mutex_unlock(&captured_pass_mu);
        return r;
    }
    unsigned idx = render_pass_count++;
    render_passes[idx].pass = *out;
    for (uint32_t i = 0; i < ci->attachmentCount; i++) {
        const VkAttachmentDescription *a = &ci->pAttachments[i];
        if (a->format == VK_FORMAT_R8G8B8A8_UNORM || a->format == VK_FORMAT_R32_SFLOAT ||
            a->format == VK_FORMAT_R16G16_SFLOAT || a->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
            render_passes[idx].colors++;
            render_passes[idx].dont_cares += a->loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            render_passes[idx].loads += a->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD;
        }
    }
    pthread_mutex_unlock(&captured_pass_mu);
    return r;
}

extern __typeof__(vkGetRenderAreaGranularity) __real_vkGetRenderAreaGranularity;
VKAPI_ATTR void VKAPI_CALL __wrap_vkGetRenderAreaGranularity(VkDevice dev, VkRenderPass pass, VkExtent2D *out) {
    __real_vkGetRenderAreaGranularity(dev, pass, out);
    CHECK(out->width && 4 % out->width == 0 && out->height && 4 % out->height == 0, "fixture granularity divisor");
    *out = (VkExtent2D){4, 4};
}

extern __typeof__(vkCmdBeginRenderPass) __real_vkCmdBeginRenderPass;
VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi,
        VkSubpassContents contents) {
    int discard = 0;
    if (watching) {
        pthread_mutex_lock(&captured_pass_mu);
        unsigned k = render_pass_count;
        while (k && render_passes[k - 1].pass != bi->renderPass) k--;
        CHECK(k != 0, "physical BeginRenderPass must resolve to a captured VkRenderPass");
        if (k) {
            const unsigned loads = render_passes[k - 1].loads;
            const VkExtent2D area = bi->renderArea.extent;
            begin_count++;
            const int reopened = real_suite && expect_reopen && observed_case_begins > 0;
            observed_case_begins++;
            const unsigned wanted_dc = expect_dc && !reopened;
            if (check_partial_area) {
                // Two attachment views backed by the same image use the original full framebuffer.
                const int full = reopened || (real_suite && expected_colors == 2);
                const unsigned width = full ? W : real_suite && wanted_dc ? expected_width : AW;
                CHECK(bi->renderArea.offset.x == (full ? 0 : AX) && bi->renderArea.offset.y == (full ? 0 : AY) &&
                      area.width == width && area.height == (full ? H : AH),
                      "%s renderArea got (%d,%d %ux%u), expected (%d,%d %ux%u)",
                      real_suite ? real_case_name : "diagnostic", bi->renderArea.offset.x, bi->renderArea.offset.y,
                      area.width, area.height, full ? 0 : AX, full ? 0 : AY, width, full ? H : AH);
            }
            if (real_suite) {
                unsigned dc = render_passes[k - 1].dont_cares;
                discard = dc != 0;
                CHECK(render_passes[k - 1].colors == expected_colors && dc == wanted_dc && loads == expected_colors - dc,
                      "%s physical loadOp: expected DC=%d, got DC=%u LOAD=%u", real_case_name, wanted_dc, dc, loads);
            } else CHECK(loads == render_passes[k - 1].colors, "diagnostic must keep all physical color load ops");
            physical_count += loads;
            physical_bytes += (uint64_t)loads * area.width * area.height * 4;
        }
        pthread_mutex_unlock(&captured_pass_mu);
    }
    TRACE("begin cb=%p pass=%p fb=%p area=%d,%d,%u,%u dc=%d", HANDLE(cb), HANDLE(bi->renderPass), HANDLE(bi->framebuffer), bi->renderArea.offset.x, bi->renderArea.offset.y, bi->renderArea.extent.width, bi->renderArea.extent.height, discard);
    __real_vkCmdBeginRenderPass(cb, bi, contents);
    if (discard) {
        // An implementation may preserve DONT_CARE. Make missing first-draw writes visible on every driver.
        VkClearAttachment poison = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                    .clearValue.color.float32 = {1, 0, 1, 0}};
        VkClearRect rect = {.rect = bi->renderArea, .layerCount = 1};
        vkCmdClearAttachments(cb, 1, &poison, 1, &rect);
    }
}

extern __typeof__(vkCmdDraw) __real_vkCmdDraw;
VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdDraw(VkCommandBuffer cb, uint32_t vertices, uint32_t instances,
        uint32_t first, uint32_t base_instance) {
    if (watching) draw_count++;
    TRACE("draw cb=%p vertices=%u instances=%u first=%u base=%u", HANDLE(cb), vertices, instances, first, base_instance);
    __real_vkCmdDraw(cb, vertices, instances, first, base_instance);
}

extern __typeof__(vkCmdDrawIndexed) __real_vkCmdDrawIndexed;
VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdDrawIndexed(VkCommandBuffer cb, uint32_t count, uint32_t instances,
        uint32_t first, int32_t vertex_offset, uint32_t base_instance) {
    if (watching) draw_count++;
    __real_vkCmdDrawIndexed(cb, count, instances, first, vertex_offset, base_instance);
}

extern __typeof__(vkCmdDrawIndirect) __real_vkCmdDrawIndirect;
VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdDrawIndirect(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off,
        uint32_t count, uint32_t stride) {
    if (watching) draw_count++;
    __real_vkCmdDrawIndirect(cb, buf, off, count, stride);
}

extern __typeof__(vkGetDeviceProcAddr) __real_vkGetDeviceProcAddr;
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice device, const char *name) {
    if (!strcmp(name, "vkCmdBeginRenderPass")) return (PFN_vkVoidFunction)__wrap_vkCmdBeginRenderPass;
    if (!strcmp(name, "vkCmdDraw")) return (PFN_vkVoidFunction)__wrap_vkCmdDraw;
    if (!strcmp(name, "vkCmdDrawIndexed")) return (PFN_vkVoidFunction)__wrap_vkCmdDrawIndexed;
    if (!strcmp(name, "vkCmdDrawIndirect")) return (PFN_vkVoidFunction)__wrap_vkCmdDrawIndirect;
    if (!strcmp(name, "vkCmdEndRenderPass")) return (PFN_vkVoidFunction)__wrap_vkCmdEndRenderPass;
    if (!strcmp(name, "vkCmdBindDescriptorSets")) return (PFN_vkVoidFunction)__wrap_vkCmdBindDescriptorSets;
    if (!strcmp(name, "vkCmdPipelineBarrier")) return (PFN_vkVoidFunction)__wrap_vkCmdPipelineBarrier;
    return __real_vkGetDeviceProcAddr(device, name);
}

void nvn_vk_load_dc_vbuf_range(nvn_gpu_cmd c, uint32_t stream, uint64_t bytes);
void nvn_vk_cold_mirror_host_write(nvn_gpu_buf buf, uint64_t off, uint64_t bytes);
void nvn_gpu_vk_test_delay_segment(uint64_t signal, uint32_t ms);
void nvn_vk_load_dc_cmd_scope(nvn_gpu_cmd cmd, uint64_t replay, uint64_t segment, int pre);

static void submit(nvn_gpu_cmd c) {
    nvn_gpu_err err = {0};
    submitted_fence++;
    CHECK(OK(nvn_gpu_cmd_commit(c, submitted_fence, on_done, NULL, &err)), "commit: %s", err.why);
    CHECK(OK(nvn_gpu_fence_wait(submitted_fence, 5000000000ull, &err)), "retire: %s", err.why);
}

static uint32_t fixture_prim(enum shape shape) {
    if (shape == QUAD_FAN) return NVN_DRAW_PRIMITIVE_TRIANGLE_FAN;
    if (shape == PARTIAL_QUAD || (shape >= QUAD_WRONG && shape <= QUAD_VARYING) ||
        shape == OTHER_INDEX4 || shape == OTHER_INDIRECT) return NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP;
    return NVN_DRAW_PRIMITIVE_TRIANGLES;
}

static const char *fixture_vertex(enum shape shape) {
    const char *vb = getenv("S2A_LDC_V6P");
    if (vb && shape == QUAD_VB)
        return !strcmp(vb, "depends") ? "load_dc_quad_ryu_vb_depends.vert" : "load_dc_quad_ryu_vb_v6p.vert";
    const char *ryu = getenv("S2A_LDC_RYU");
    if (ryu && shape == PARTIAL_QUAD) {
        if (!strcmp(ryu, "early")) return "load_dc_quad_ryu_early.vert";
        if (!strcmp(ryu, "blocks")) return "load_dc_quad_ryu_blocks.vert";
        if (!strcmp(ryu, "opcode")) return "load_dc_quad_ryu_opcode.vert";
        return "load_dc_quad_ryu.vert";
    }
    const int ryu_io = ryu && !strcmp(ryu, "1");
    switch (shape) {
    case CONSTANT: return "load_dc_constant.vert";
    case PARTIAL_VS: return "load_dc_vs_unknown.vert";
    case QUAD_FAN: case QUAD_WRONG: return "load_dc_quad_fan.vert";
    case QUAD_VB: return ryu_io ? "load_dc_quad_ryu_vb.vert" : "load_dc_quad_vb.vert";
    case QUAD_UBO: return ryu_io ? "load_dc_quad_ryu_ubo.vert" : "load_dc_quad_ubo.vert";
    case QUAD_VARYING: return "load_dc_quad_varying.vert";
    case OTHER_SIX: return "load_dc_quad_six.vert";
    default: return fixture_prim(shape) != NVN_DRAW_PRIMITIVE_TRIANGLES || shape == OTHER_INDEX6 ?
        "load_dc_quad_strip.vert" : "fullscreen.vert";
    }
}

static nvn_gpu_pipe make_pipe(const char *dir, const char *vertex, const char *fragment, enum shape shape,
                              const struct raster_case *raster) {
    nvn_gpu_shader vs = NULL, fs = NULL;
    void *vs_mem = NULL, *fs_mem = NULL;
    const nvn_gpu_layout_ent fs_entries[] = {
        {.binding = 0, .cls = NVN_GPU_RES_TEX, .count = 1, .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_FS},
        {.binding = 1, .cls = NVN_GPU_RES_UBO, .count = 1, .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_FS},
        {.binding = 2, .cls = NVN_GPU_RES_SAMP, .count = 1, .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_FS},
    };
    const nvn_gpu_layout fs_layout = {.ent = fs_entries, .nent = sizeof fs_entries / sizeof fs_entries[0]};
    const nvn_gpu_layout_ent vs_ubo = {.cls = NVN_GPU_RES_UBO, .count = 1, .access = NVN_GPU_ACC_R,
                                       .stages = 1u << NVN_GPU_SH_VS};
    const nvn_gpu_layout vs_layout = {.ent = &vs_ubo, .nent = 1};
    const int readonly = shape == PARTIAL_BIND || shape == QUAD_READONLY ||
                         (raster && (raster->sample_previous_rt || raster->sample_self));
    if (!load_shader_pair(dir, vertex, fragment, shape == QUAD_UBO ? &vs_layout : NULL, readonly ? &fs_layout : NULL,
                          &vs, &fs, &vs_mem, &fs_mem)) { CHECK(0, "fixture shader %s / %s", vertex, fragment); return NULL; }
    nvn_gpu_pipe_desc pd;
    fill_gpipe_desc(&pd, vs, fs, shape == DEPTH ? NVN_FORMAT_DEPTH32F : 0);
    memset(pd.attr, 0, sizeof pd.attr);
    memset(pd.stream, 0, sizeof pd.stream);
    pd.prim = raster && raster->fan ? NVN_DRAW_PRIMITIVE_TRIANGLE_FAN : fixture_prim(shape);
    if (raster) {
        pd.poly.cull = raster->cull;
        pd.poly.front = raster->front;
        pd.rast_discard = raster->discard;
        if (raster->green_only) pd.chmask.mask = 2;
        if (raster->alias_layers) {
            pd.cfmt[1] = NVN_FORMAT_RGBA8;
            pd.lmap[1] = 1;
        }
        if (raster->line) pd.poly.mode = NVN_POLYGON_MODE_LINE;
        if (raster->format) {
            pd.cfmt[0] = raster->format;
            pd.chmask.mask = raster->color_mask;
        }
    }
    if (shape == QUAD_FAN) pd.origin_ll = 0;
    if (shape == QUAD_VB || shape == QUAD_VARYING) {
        pd.attr[0].fmt = NVN_FORMAT_RGBA32F;
        pd.stream[0].stride = 16;
    }
    if (shape == MASK) pd.chmask.mask = 0x2;
    if (shape == MRT) {
        pd.cfmt[2] = NVN_FORMAT_RGBA8;
        pd.lmap[2] = 2;
        pd.chmask.mask |= 0x2u << 8;
    }
    if (shape == BLEND) {
        pd.color.blend_en = 1;
        pd.blend[0] = (blend_st){.src_rgb = NVN_BLEND_FUNC_ZERO, .dst_rgb = NVN_BLEND_FUNC_ONE,
                                .src_a = NVN_BLEND_FUNC_ZERO, .dst_a = NVN_BLEND_FUNC_ONE,
                                .eq_rgb = NVN_BLEND_EQUATION_ADD, .eq_a = NVN_BLEND_EQUATION_ADD};
    }
    if (shape == DEPTH) {
        pd.ds.dt = 1;
        pd.ds.df = NVN_DEPTH_FUNC_NEVER;
    }
    nvn_gpu_pipe pipe = NULL;
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err)), "pipeline: %s", err.why);
    nvn_gpu_shader_release(vs);
    nvn_gpu_shader_release(fs);
    free(vs_mem);
    free(fs_mem);
    return pipe;
}

static void run_case(const char *dir, enum shape shape, const struct raster_case *raster) {
    nvn_gpu_err err = {0};
    const uint32_t format = raster && raster->format ? raster->format : NVN_FORMAT_RGBA8;
    const int alias_layers = raster && raster->alias_layers;
    nvn_gpu_tex tex = NULL;
    nvn_gpu_view color = NULL, sibling = NULL;
    if (alias_layers) {
        nvn_gpu_tex_desc td = {.d = {.target = NVN_TEXTURE_TARGET_2D_ARRAY, .format = format,
            .width = W, .height = H, .depth = 2, .levels = 1}, .usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_CPU_UPLOAD};
        CHECK(OK(nvn_gpu_tex_create(&td, &tex, &err)), "two-layer backing: %s", err.why);
        view_t vd = {.set_layers = 1, .min_layer = 0, .nlayers = 1};
        CHECK(OK(nvn_gpu_view_create(tex, &vd, &color, &err)), "layer zero: %s", err.why);
        vd.min_layer = 1;
        CHECK(OK(nvn_gpu_view_create(tex, &vd, &sibling, &err)), "layer one: %s", err.why);
    } else {
        tex = make_tex(W, H, format, NVN_GPU_TEX_RENDER | NVN_GPU_TEX_CPU_UPLOAD |
                       (raster && raster->sample_self ? NVN_GPU_TEX_SAMPLED : 0));
        CHECK(OK(nvn_gpu_view_create(tex, NULL, &color, &err)), "color view: %s", err.why);
    }
    nvn_gpu_tex depth_tex = NULL, other_tex = NULL;
    nvn_gpu_view depth = NULL, other = NULL;
    if (shape == DEPTH) {
        depth_tex = make_tex(W, H, NVN_FORMAT_DEPTH32F, NVN_GPU_TEX_RENDER);
        CHECK(OK(nvn_gpu_view_create(depth_tex, NULL, &depth, &err)), "depth view: %s", err.why);
    }
    if (shape == MRT) {
        other_tex = make_tex(W, H, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER | NVN_GPU_TEX_CPU_UPLOAD);
        CHECK(OK(nvn_gpu_view_create(other_tex, NULL, &other, &err)), "sparse MRT slot view: %s", err.why);
    }
    const int readonly = shape == PARTIAL_BIND || shape == QUAD_READONLY ||
                         (raster && (raster->sample_previous_rt || raster->sample_self));
    nvn_gpu_pipe pipe = shape == EMPTY ? NULL : make_pipe(dir, raster && raster->vertex ? raster->vertex : fixture_vertex(shape),
                         shape == DISCARD ? "load_dc_discard.frag" : shape == MRT ? "load_dc_mrt.frag" :
                         raster && raster->fragment ? raster->fragment : readonly ? "load_dc_readonly.frag" :
                         shape == QUAD_VARYING ? "gs_tstrip.frag" : "solid_green.frag", shape, raster);
    if (shape != EMPTY && !pipe) return;
    nvn_gpu_buf readback = make_buf(2 * BYTES, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_cmd cmd = NULL, pre = NULL;
    CHECK(OK(nvn_gpu_cmd_begin(NULL, &cmd, &err)), "command: %s", err.why);
    uint8_t initial[BYTES];
    const uint8_t blue[4] = {0,0,255,255}, green[4] = {0,255,0,255}, cyan[4] = {0,255,255,255};
    for (unsigned i = 0; i < BYTES; i += 4) memcpy(initial + i, blue, 4);
    if (raster && raster->format) memset(initial, 0, sizeof initial);
    nvn_gpu_tex_upload(cmd, tex, 0, 0, NULL, initial, W * 4, BYTES);
    if (other_tex) nvn_gpu_tex_upload(cmd, other_tex, 0, 0, NULL, initial, W * 4, BYTES);

    nvn_gpu_pass_desc pass = {.ncolor = other ? 3 : 1, .w = W, .h = H, .layers = 1, .clear_depth = 1.0f};
    pass.color[0] = (nvn_gpu_att){.view = color, .load = NVN_GPU_LOAD_LOAD, .store = NVN_GPU_STORE_STORE};
    if (alias_layers) {
        pass.ncolor = 2;
        pass.color[1] = pass.color[0];
        pass.color[1].view = sibling;
    }
    nvn_gpu_tex sampled_tex = NULL;
    nvn_gpu_view sampled = NULL;
    const uint8_t source_color[4] = {51, 153, 204, 255}, black[4] = {0, 0, 0, 255};
    if (real_suite) {
        expected_colors = pass.ncolor;
        nvn_gpu_pass_desc poison = pass;
        poison.color[0].load = NVN_GPU_LOAD_CLEAR;
        poison.color[0].clear.f[2] = 1.0f;
        poison.color[0].clear.f[3] = 1.0f;
        if (alias_layers) {
            poison.color[1].load = NVN_GPU_LOAD_CLEAR;
            poison.color[1].clear = poison.color[0].clear;
        }
        nvn_gpu_pass_begin(cmd, &poison);
        nvn_gpu_pass_end(cmd);
        // The recording worker must finish the setup clear before we start observing the tested pass.
        submit(cmd);
        cmd = NULL;
        CHECK(OK(nvn_gpu_cmd_begin(NULL, &cmd, &err)), "observed command: %s", err.why);
        if (!cmd) return;
    }
    if (raster && raster->sample_previous_rt) {
        sampled_tex = make_tex(2, 2, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED);
        sampled = make_view(sampled_tex);
        nvn_gpu_pass_desc previous = {.ncolor = 1, .w = 2, .h = 2, .layers = 1};
        previous.color[0] = (nvn_gpu_att){.view = sampled, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        for (unsigned i = 0; i < 4; i++) previous.color[0].clear.f[i] = source_color[i] / 255.0f;
        nvn_gpu_pass_begin(cmd, &previous);
        nvn_gpu_pass_end(cmd);
    }
    if (other) pass.color[2] = (nvn_gpu_att){.view = other, .load = NVN_GPU_LOAD_LOAD, .store = NVN_GPU_STORE_STORE};
    if (depth) pass.depth = (nvn_gpu_att){.view = depth, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
    nvn_gpu_samp sampler = NULL;
    nvn_gpu_buf uniform = NULL;
    if (readonly) {
        if (!sampled && !(raster && raster->sample_self)) {
            sampled_tex = make_tex(1, 1, NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD);
            sampled = make_view(sampled_tex);
            nvn_gpu_tex_upload(cmd, sampled_tex, 0, 0, NULL, cyan, sizeof cyan, sizeof cyan);
        }
        const samp_par params = {0};
        CHECK(OK(nvn_gpu_samp_create(&params, &sampler, &err)), "sampled input sampler: %s", err.why);
        const int untinted = raster && raster->sample_previous_rt;
        const float tint[4] = {untinted, 1, untinted, 1};
        uniform = make_buf(sizeof tint, NVN_GPU_MEM_SHARED, tint);
    }
    nvn_gpu_buf vertices = NULL, indices = NULL, indirect = NULL;
    const char *vb_arm = shape == QUAD_VB ? getenv("S2A_LDC_V6P") : NULL;
    float clip[4][4] = {{-1,-1,0,1}, {1,-1,0,1}, {-1,1,0,1}, {1,1,0,1}};
    if (raster) for (unsigned i = 0; i < 4; i++) {
        const unsigned corner = raster->fan && i >= 2 ? 5 - i : i;
        const float scale = raster->span_short ? 0.5f : 1.0f;
        clip[i][0] = ((corner & 1) != (unsigned)raster->reverse) ? scale : -scale;
        clip[i][1] = (corner & 2) ? scale : -scale;
    }
    if (shape == QUAD_VB) {
        float initial[8][4];
        memcpy(initial, clip, sizeof clip);
        memcpy(initial + 4, clip, sizeof clip);
        if (raster && raster->old_vertices)
            for (unsigned i = 0; i < 4; i++) initial[i][0] = 0; // Mapped destination is degenerate before the copy.
        const size_t bytes = raster && raster->late_write == 2 ? sizeof initial : sizeof clip;
        vertices = make_buf(bytes, NVN_GPU_MEM_SHARED, initial);
        const enum upload_case upload = raster ? raster->prior_write : UPLOAD_NONE;
        if (upload == UPLOAD_PRE || upload == UPLOAD_UNORDERED || upload == UPLOAD_ACCEPTED ||
            upload == UPLOAD_ABORTED || upload == UPLOAD_AFTER_MAIN) {
            CHECK(OK(nvn_gpu_cmd_begin(NULL, &pre, &err)), "pre command: %s", err.why);
            const int matching = upload == UPLOAD_PRE || upload == UPLOAD_ABORTED || upload == UPLOAD_AFTER_MAIN;
            nvn_vk_load_dc_cmd_scope(pre, 17, matching ? 99 : 98, 1);
            nvn_vk_load_dc_cmd_scope(cmd, 17, 99, 0);
            nvn_gpu_buf_write(pre, vertices, 0, clip, sizeof clip);
        } else if (upload != UPLOAD_NONE) {
            nvn_gpu_buf_write(cmd, vertices, 0, clip, upload == UPLOAD_PARTIAL ? sizeof clip / 2 : sizeof clip);
            nvn_gpu_barrier(cmd, NVN_BARRIER_ORDER_PRIMITIVES_BIT);
            if (upload == UPLOAD_TWICE) {
                nvn_gpu_buf_write(cmd, vertices, 0, clip, sizeof clip);
                nvn_gpu_barrier(cmd, NVN_BARRIER_ORDER_PRIMITIVES_BIT);
            }
        }
        if (vb_arm && (!strcmp(vb_arm, "pending") || !strcmp(vb_arm, "pending-publish"))) {
            nvn_gpu_buf_write(cmd, vertices, 0, clip, sizeof clip);
            if (!strcmp(vb_arm, "pending-publish")) nvn_vk_cold_mirror_host_write(vertices, 0, sizeof clip);
        }
    }
    if (shape == QUAD_VARYING) {
        const float input[4][4] = {{0,1,0,1}, {0,1,0,1}, {0,1,0,1}, {0,1,0,1}};
        vertices = make_buf(sizeof input, NVN_GPU_MEM_SHARED, input);
    }
    if (shape == QUAD_UBO) {
        const float zero[4] = {0};
        uniform = make_buf(sizeof zero, NVN_GPU_MEM_SHARED, zero);
    }
    if (shape == OTHER_INDEX4 || shape == OTHER_INDEX6) {
        const uint16_t i4[] = {0,1,2,3}, i6[] = {0,1,2,1,3,2};
        indices = shape == OTHER_INDEX4 ? make_buf(sizeof i4, NVN_GPU_MEM_SHARED, i4) :
            make_buf(sizeof i6, NVN_GPU_MEM_SHARED, i6);
    }
    if (shape == OTHER_INDIRECT) {
        const VkDrawIndirectCommand arguments = {.vertexCount = 4, .instanceCount = 1};
        indirect = make_buf(sizeof arguments, NVN_GPU_MEM_SHARED, &arguments);
    }
    const int partial = shape == PARTIAL || shape == PADDED || shape >= PARTIAL_TWICE;
    const unsigned area_w = AW - (raster ? raster->padding : (shape == PADDED || shape == QUAD_PAD));
    expected_width = area_w;
    const unsigned sc_w = raster ? area_w + raster->wide_scissor - raster->scissor_short : area_w;
    if (partial) {
        pass.area_x = AX; pass.area_y = AY; pass.area_w = area_w; pass.area_h = AH;
    }
    if (shape == REOPEN_XFER) pass.trace_origin = NVN_GPU_PASS_TRACE_XFER;
    if (shape == REOPEN_AREA) pass.trace_origin = NVN_GPU_PASS_TRACE_AREA_REOPEN;
    if (shape == REOPEN_FEEDBACK) pass.trace_origin = NVN_GPU_PASS_TRACE_FEEDBACK_COPY;
    check_partial_area = partial;
    observed_case_begins = 0;
    if (real_suite) {
        // All setup, including vertex uploads, precedes this recording boundary.
        // Beginning a spare command drains DQ without submitting the tested command.
        nvn_gpu_cmd drain = NULL;
        CHECK(OK(nvn_gpu_cmd_begin(NULL, &drain, &err)), "drain setup before physical observation: %s", err.why);
        if (drain) nvn_gpu_cmd_abort(drain);
    }
    watching = 1;
    const unsigned repeats = raster && raster->repeats ? raster->repeats : 1;
    for (unsigned i = 0; i < repeats; i++) {
        nvn_gpu_pass_begin(cmd, &pass);
        if (shape == CLEAR_FIRST || (raster && raster->clear_first)) {
            const nvn_gpu_clear clear = {.color = 0, .color_mask = 15, .x = partial ? AX : 0, .y = partial ? AY : 0, .w = 1, .h = 1,
                                         .value.f = {1,0,0,1}};
            nvn_gpu_clear_rect(cmd, &clear);
        }
        if (pipe) {
            nvn_gpu_dyn dyn;
            full_dyn(&dyn);
            dyn.vp[0][2] = W;
            dyn.vp[0][3] = H;
            dyn.sc[2] = shape == SCISSOR ? W - 1 : W;
            dyn.sc[3] = H;
            if (partial) {
                dyn.vp[0][0] = AX; dyn.vp[0][1] = AY;
                dyn.vp[0][2] = AW; dyn.vp[0][3] = AH;
                dyn.sc[0] = AX; dyn.sc[1] = AY; dyn.sc[2] = sc_w; dyn.sc[3] = AH;
            }
            if (raster) {
                if (raster->neg_height) {
                    dyn.vp[0][1] = AY + AH;
                    dyn.vp[0][3] = -AH;
                }
                dyn.vp[0][2] -= raster->viewport_short;
            }
            if (shape == QUAD_FAN || shape == QUAD_WRONG) {
                dyn.origin_ll = shape != QUAD_FAN;
                dyn.vp[0][0] = 0; dyn.vp[0][1] = 2;
                dyn.vp[0][2] = 16; dyn.vp[0][3] = 8;
            }
            nvn_gpu_set_pipe(cmd, pipe);
            nvn_gpu_set_dyn(cmd, &dyn);
            if (readonly) {
                nvn_gpu_binding binds[] = {
                    {.ent = 0, .cls = NVN_GPU_RES_TEX, .u.view = raster && raster->sample_self ? color : sampled},
                    {.ent = 1, .cls = NVN_GPU_RES_UBO, .u.b = {uniform, 0, 16}},
                    {.ent = 2, .cls = NVN_GPU_RES_SAMP, .u.samp = sampler},
                };
                nvn_gpu_bind(cmd, NVN_GPU_SH_FS, binds, sizeof binds / sizeof binds[0]);
            }
            if (vertices) nvn_gpu_set_vbuf(cmd, 0, vertices, 0);
            if (vb_arm && !strcmp(vb_arm, "short")) nvn_vk_load_dc_vbuf_range(cmd, 0, sizeof clip - 16);

            if (shape == QUAD_UBO) {
                const nvn_gpu_binding b = {.cls = NVN_GPU_RES_UBO, .u.b = {uniform, 0, 16}};
                nvn_gpu_bind(cmd, NVN_GPU_SH_VS, &b, 1);
            }
            const unsigned prim = raster && raster->fan ? NVN_DRAW_PRIMITIVE_TRIANGLE_FAN : fixture_prim(shape);
            unsigned count = prim == NVN_DRAW_PRIMITIVE_TRIANGLES ? 3u : 4u;
            if (shape == OTHER_SIX || shape == OTHER_INDEX6) count = 6;
            if (shape == OTHER_SMALL) count = 2;
            const nvn_gpu_draw_args draw = {
                .prim = prim, .count = count, .instances = shape == QUAD_PARAMS ? 2u : 1u,
                .ibuf = indices, .itype = 1, .ind = indirect, .max_draws = indirect ? 1u : 0u,
            };
            if (pre && raster->prior_write == UPLOAD_ACCEPTED) {
                nvn_gpu_vk_test_delay_segment(++submitted_fence, 1500);
                CHECK(OK(nvn_gpu_cmd_commit(pre, submitted_fence, on_done, NULL, &err)), "accepted pre: %s", err.why);
                pre = NULL;
            }
            nvn_gpu_draw(cmd, &draw);
            if (raster && raster->write_padding) {
                const nvn_gpu_clear red = {.color = 0, .color_mask = 15, .x = AX + AW - 1, .y = AY,
                                           .w = 1, .h = 1, .value.f = {1, 0, 0, 1}};
                nvn_gpu_clear_rect(cmd, &red);
            }
            if (shape == TWICE || shape == PARTIAL_TWICE || shape == OTHER_SIX) nvn_gpu_draw(cmd, &draw);
        }
        nvn_gpu_pass_end(cmd);
    }
    if ((vb_arm && !strcmp(vb_arm, "late")) || (raster && raster->late_write)) {
        const uint64_t off = raster && raster->late_write == 2 ? sizeof clip : 0;
        nvn_gpu_buf_write(cmd, vertices, off, clip, sizeof clip);
    }
    nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, NULL, readback, 0, W * 4, BYTES);
    if (alias_layers) nvn_gpu_copy_tex_buf(cmd, tex, 0, 1, NULL, readback, BYTES, W * 4, BYTES);
    if (other_tex) nvn_gpu_copy_tex_buf(cmd, other_tex, 0, 0, NULL, readback, BYTES, W * 4, BYTES);
    if (pre && raster->prior_write == UPLOAD_ABORTED) nvn_gpu_cmd_abort(pre);
    else if (pre && raster->prior_write != UPLOAD_AFTER_MAIN) submit(pre);
    if (raster && raster->prior_write == UPLOAD_ACCEPTED)
        CHECK(nvn_gpu_fence_done() < submitted_fence, "accepted upload retired before fixture sampled it");
    if (raster && raster->intervening_write) {
        // A newer queue submission replaces the four proved corners before the consumer runs.
        nvn_gpu_cmd replacement = NULL;
        CHECK(OK(nvn_gpu_cmd_begin(NULL, &replacement, &err)), "replacement command: %s", err.why);
        for (unsigned i = 0; i < 4; i++) clip[i][0] = 0;
        nvn_gpu_buf_write(replacement, vertices, 0, clip, sizeof clip);
        submit(replacement);
    }
    if (real_suite && raster && (!strncmp(raster->name, "uncertified-", 12) || raster->sample_self)) {
        // Drop guest ownership before submission. The recorded commands retain all resources through the fence.
        nvn_gpu_view_release(color);
        color = NULL;
        if (sampled) { nvn_gpu_view_release(sampled); sampled = NULL; }
        if (uniform) { nvn_gpu_buf_release(uniform, NULL, NULL); uniform = NULL; }
    }
    submit(cmd);
    if (raster && raster->prior_write == UPLOAD_AFTER_MAIN) submit(pre);
    if (raster && raster->prior_write == UPLOAD_ACCEPTED) nvn_gpu_vk_test_delay_segment(0, 0);
    watching = 0;

    const uint8_t *pixels = nvn_gpu_buf_cpu(readback);
    if (real_suite) CHECK(fwrite(pixels, BYTES, 1 + alias_layers, pixel_dump) == (size_t)(1 + alias_layers), "save all RGBA lanes");
    unsigned wrong = 0;
    for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) {
        const int outside = partial && (x < AX || x >= AX + sc_w || y < AY || y >= AY + AH);
        const int local_x2 = 2 * ((int)x - AX) + 1, local_y2 = 2 * ((int)y - AY) + 1;
        // Fan order submitted as strip leaves a wedge. No sample lies on either line in this 8×4 case.
        const int gap = shape == QUAD_WRONG && 2 * local_y2 > local_x2 && 2 * local_y2 < 4 * AH - local_x2;
        const uint8_t *expect = outside || gap || shape == OTHER_SMALL || shape == BLEND || shape == DEPTH || shape == EMPTY ||
            (shape == SCISSOR && x == W - 1) || (shape == DISCARD && x == 0) ? blue : shape == MASK ? cyan : green;
        if (raster) {
            const int span_miss = raster->span_short &&
                (x < AX + AW / 4 || x >= AX + 3 * AW / 4 || y < AY + AH / 4 || y >= AY + 3 * AH / 4);
            const int viewport_miss = raster->viewport_short && x >= AX + AW - (unsigned)raster->viewport_short;
            expect = outside || !raster->painted || span_miss || viewport_miss ? blue :
                     raster->sample_self ? black : raster->sample_previous_rt ? source_color : raster->green_only ? cyan : green;
        }
        const uint8_t red[4] = {255,0,0,255};
        if (raster && raster->write_padding && x == AX + AW - 1 && y == AY) expect = red;
        const unsigned offset = (y * W + x) * 4;
        if (raster && raster->format) {
            uint32_t actual;
            memcpy(&actual, pixels + offset, sizeof actual);
            // The missing B store is undefined inside the area. R/G and every
            // channel of the untouched pixels still have exact expectations.
            if (!outside && !strcmp(raster->name, "fs-missing")) actual &= 0x003fffffu;
            wrong += actual != (outside ? 0 : raster->inside_pixel);
        } else wrong += memcmp(pixels + offset, expect, 4) != 0;
        if (alias_layers) wrong += memcmp(pixels + BYTES + offset, blue, 4) != 0;
        if (other_tex) wrong += memcmp(pixels + BYTES + offset, cyan, 4) != 0;
    }
    CHECK(!wrong, "shape=%d readback mismatches=%u", shape, wrong);
    printf("load-dc pixels shape=%d expected=%u wrong=%u\n", shape, W * H * (1 + !!other), wrong);
    nvn_gpu_buf_release(readback, NULL, NULL);
    if (sibling) nvn_gpu_view_release(sibling);
    if (color) nvn_gpu_view_release(color);
    nvn_gpu_tex_release(tex);
    if (depth) nvn_gpu_view_release(depth);
    if (depth_tex) nvn_gpu_tex_release(depth_tex);
    if (other) nvn_gpu_view_release(other);
    if (other_tex) nvn_gpu_tex_release(other_tex);
    if (sampled) nvn_gpu_view_release(sampled);
    if (sampled_tex) nvn_gpu_tex_release(sampled_tex);
    if (sampler) nvn_gpu_samp_release(sampler);
    if (uniform) nvn_gpu_buf_release(uniform, NULL, NULL);
    if (vertices) nvn_gpu_buf_release(vertices, NULL, NULL);
    if (indices) nvn_gpu_buf_release(indices, NULL, NULL);
    if (indirect) nvn_gpu_buf_release(indirect, NULL, NULL);
}

extern void nvn_gpu_pass_discard_window(void);

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    diag = atoi(argv[2]);
    const char *real_arm = getenv("S2A_LDC_REAL_TEST");
    real_suite = real_arm != NULL;
    real_switch = real_arm && !strcmp(real_arm, "1");
    if (real_suite) {
        pixel_dump = fopen(getenv("S2A_LDC_PIXEL_DUMP"), "wb");
        if (!pixel_dump) return 2;
    }
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) { fprintf(stderr, "device: %s\n", why); return 2; }
    printf("device: %s (%s) %s\n", g_dev.properties.deviceName, g_dev.driver_name, g_dev.driver_info);
    uint32_t layer_count = 0;
    CHECK(vkEnumerateInstanceLayerProperties(&layer_count, NULL) == VK_SUCCESS && layer_count, "validation layer enumeration");
    VkLayerProperties *layers = calloc(layer_count, sizeof *layers);
    CHECK(layers && vkEnumerateInstanceLayerProperties(&layer_count, layers) == VK_SUCCESS, "validation layer properties");
    for (uint32_t i = 0; layers && i < layer_count; i++) {
        if (strcmp(layers[i].layerName, "VK_LAYER_KHRONOS_validation")) continue;
        const uint32_t version = layers[i].specVersion;
        printf("validation layer: %u.%u.%u\n", VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version), VK_API_VERSION_PATCH(version));
    }
    free(layers);
    const char *raster_arm = getenv("S2A_LDC_RASTER");
    if (raster_arm) {
        CHECK(g_dev.eds1_enabled && g_dev.eds2_enabled && g_dev.core_features.fillModeNonSolid,
              "raster fixture requires Mesa dynamic raster state and line mode");
        if (!strcmp(raster_arm, "static")) g_dev.eds1_enabled = g_dev.eds2_enabled = 0;
    }
    g_desc = (nvn_gpu_open_desc){.host_device = &g_dev, .app_label = "load-dc-diag"};
    if (!open_backend()) return 2;
    const int v6r = raster_arm && !strcmp(raster_arm, "v6r");
    const int v6s = raster_arm && !strcmp(raster_arm, "v6s");
    const struct raster_case *cases = v6s ? v6s_cases : v6r ? v6r_cases : raster_cases;
    const unsigned raster_count = v6s ? sizeof v6s_cases / sizeof v6s_cases[0] :
                                  v6r ? sizeof v6r_cases / sizeof v6r_cases[0] :
                                        sizeof raster_cases / sizeof raster_cases[0];
    unsigned raster_passes = 0;
    if (real_suite) {
        static const struct {
            enum shape shape;
            int eligible;
            struct raster_case raster;
        } physical_cases[] = {
            {PARTIAL_QUAD, 1, {.name="static-aligned", .painted=1}},
            {PARTIAL_QUAD, 1, {.name="static-requested", .painted=1, .padding=1}},
            {PARTIAL_QUAD, 1, {.name="requested-then-padding", .painted=1, .padding=1, .write_padding=1}},
            {PARTIAL_QUAD, 0, {.name="clear-before-draw", .painted=1, .clear_first=1}},
            {PARTIAL_QUAD, 0, {.name="short-scissor", .painted=1, .scissor_short=1}},
            {PARTIAL_QUAD, 0, {.name="attachment-alias", .painted=1, .alias_layers=1}},
            {PARTIAL_QUAD, 0, {.name="missing-channels", .painted=1, .green_only=1}},
            {PARTIAL_QUAD, 0, {.name="kill", .painted=1, .fragment="load_dc_discard.frag"}},
            {QUAD_VB, 1, {.name="ordered-copy", .painted=1, .old_vertices=1, .prior_write=UPLOAD_MAIN}},
            {PARTIAL_QUAD, 1, {.name="sample-previous-rt", .painted=1, .sample_previous_rt=1}},
            {QUAD_UBO, 0, {.name="uncertified-vs", .painted=1, .vertex="load_dc_quad_ryu_fallback_ubo.vert"}},
            {PARTIAL_QUAD, 0, {.name="uncertified-fs", .painted=1, .sample_previous_rt=1, .fragment="load_dc_fallback_fs.frag"}},
            {PARTIAL_QUAD, 0, {.name="sample-self", .painted=1, .sample_self=1}},
            {QUAD_VB, 1, {.name="segment-pre", .painted=1, .old_vertices=1, .prior_write=UPLOAD_PRE}},
            {QUAD_VB, 1, {.name="queue-accepted", .painted=1, .old_vertices=1, .prior_write=UPLOAD_ACCEPTED}},
            {QUAD_VB, 0, {.name="accepted-then-overlap", .old_vertices=1, .prior_write=UPLOAD_ACCEPTED, .intervening_write=1}},
            {QUAD_VB, 1, {.name="two-sampled-pre-passes", .painted=1, .old_vertices=1, .prior_write=UPLOAD_PRE,
                          .sample_previous_rt=1, .padding=1, .repeats=2}},
            {QUAD_VB, 0, {.name="pre-then-clear", .painted=1, .old_vertices=1, .prior_write=UPLOAD_PRE,
                          .padding=1, .write_padding=1}},
            {QUAD_VB, 0, {.name="pre-aborted", .old_vertices=1, .prior_write=UPLOAD_ABORTED}},
            {QUAD_VB, 0, {.name="pre-after-main", .old_vertices=1, .prior_write=UPLOAD_AFTER_MAIN}},
            {QUAD_VB, 0, {.name="pre-then-overlap", .old_vertices=1, .prior_write=UPLOAD_PRE, .intervening_write=1}},
            {QUAD_VB, 0, {.name="repeated-copy", .painted=1, .old_vertices=1, .prior_write=UPLOAD_TWICE}},
            {QUAD_VB, 0, {.name="unsubmitted", .painted=1, .old_vertices=1, .prior_write=UPLOAD_UNORDERED}},
            {QUAD_VB, 0, {.name="second-write", .painted=1, .old_vertices=1, .prior_write=UPLOAD_PRE, .late_write=1}},
        };
        for (unsigned i = 0; i < sizeof physical_cases / sizeof physical_cases[0]; i++) {
            real_case_name = physical_cases[i].raster.name;
            expect_dc = real_switch && physical_cases[i].eligible;
            expect_reopen = (expect_dc && physical_cases[i].raster.write_padding) || physical_cases[i].raster.sample_self;
            const unsigned before_begin = begin_count, before_draw = draw_count;
            const struct raster_case *test = &physical_cases[i].raster;
            printf("load-dc physical-case=%s\n", real_case_name);
            run_case(argv[1], physical_cases[i].shape, test);
            // clear_rect encodes its own triangle. Both the early clear and the later padding write use it.
            const unsigned repeats = test->repeats ? test->repeats : 1;
            const unsigned begins = repeats + expect_reopen;
            const unsigned draws = repeats * (1 + test->clear_first + test->write_padding);
            CHECK(begin_count - before_begin == begins && draw_count - before_draw == draws,
                  "%s physical commands: begins=%u/%u draws=%u/%u", test->name,
                  begin_count - before_begin, begins, draw_count - before_draw, draws);
            nvn_gpu_pass_discard_window();
            raster_passes++;
        }
        CHECK(!fclose(pixel_dump), "close pixel dump");
    } else if (raster_arm) {
        for (unsigned i = 0; i < raster_count; i++) {
            raster_passes += cases[i].repeats ? cases[i].repeats : 1;
            printf("load-dc raster-case=%s\n", cases[i].name);
            run_case(argv[1], QUAD_VB, &cases[i]);
            nvn_gpu_pass_discard_window();
        }
    } else {
        for (enum shape shape = TRIANGLE; shape <= OTHER_SMALL; shape++) run_case(argv[1], shape, NULL);
    }
    nvn_gpu_pass_discard_window();
    nvn_gpu_pass_discard_window();   // A drained window must emit no second set.
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close: %s", err.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy device");
    if (!real_suite && raster_arm) {
        CHECK(physical_count == raster_passes && physical_bytes == raster_passes * AW * AH * 4,
              "raster fixture changed physical color LOAD");
        CHECK(begin_count == raster_passes && draw_count == raster_passes, "raster fixture Begin/Draw count drifted");
    } else if (!real_suite) {
        CHECK(physical_count == 34 && physical_bytes == 15 * BYTES + 19 * AW * AH * 4,
              "actual physical color LOAD count or bytes drifted");
        CHECK(begin_count == 33 && draw_count == 36, "physical Begin/Draw command counts drifted");
    }
    printf("load-dc Vulkan begins=%u draws=%u loads=%u bytes=%llu flag_reads=%u failures=%d\n", begin_count, draw_count,
           physical_count, (unsigned long long)physical_bytes, flag_reads, g_fail);
    return g_fail ? 1 : 0;
}
