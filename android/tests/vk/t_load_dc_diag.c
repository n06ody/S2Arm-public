// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#include "t_backend_vk.c"
#undef nvn_plat_flag
#undef main

enum { W = 16, H = 12, BYTES = W * H * 4, AX = 4, AY = 4, AW = 8, AH = 4 };
enum shape { TRIANGLE, CONSTANT, SCISSOR, DISCARD, MASK, BLEND, DEPTH, CLEAR_FIRST, EMPTY, TWICE,
             MRT, PARTIAL, PADDED, REOPEN_XFER, REOPEN_AREA, REOPEN_FEEDBACK, PARTIAL_TWICE,
             PARTIAL_QUAD, PARTIAL_VS, PARTIAL_BIND };
static int check_partial_area;
static int diag, watching;
static unsigned flag_reads, physical_count, begin_count, draw_count;
static uint64_t physical_bytes;
static uint64_t submitted_fence;
static struct { VkRenderPass pass; unsigned loads, colors; } render_passes[128];
static unsigned render_pass_count;

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_load_dc_diag")) {
        CHECK(dflt == 0, "load diagnostic default must be off");
        flag_reads++;
        return diag;
    }
    return backend_fixture_flag(name, dflt);
}

extern __typeof__(vkCreateRenderPass) __real_vkCreateRenderPass;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo *ci,
        const VkAllocationCallbacks *alloc, VkRenderPass *out) {
    VkResult r = __real_vkCreateRenderPass(device, ci, alloc, out);
    if (r != VK_SUCCESS) return r;
    CHECK(render_pass_count < sizeof render_passes / sizeof render_passes[0], "fixture render-pass table full");
    if (render_pass_count >= sizeof render_passes / sizeof render_passes[0]) return r;
    unsigned idx = render_pass_count++;
    render_passes[idx].pass = *out;
    for (uint32_t i = 0; i < ci->attachmentCount; i++) {
        const VkAttachmentDescription *a = &ci->pAttachments[i];
        if (a->format == VK_FORMAT_R8G8B8A8_UNORM) {
            render_passes[idx].colors++;
            render_passes[idx].loads += a->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD;
        }
    }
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
    if (watching) {
        unsigned k = render_pass_count;
        while (k && render_passes[k - 1].pass != bi->renderPass) k--;
        CHECK(k != 0, "physical BeginRenderPass must resolve to a captured VkRenderPass");
        if (k) {
            const unsigned loads = render_passes[k - 1].loads;
            const VkExtent2D area = bi->renderArea.extent;
            begin_count++;
            if (check_partial_area)
                CHECK(bi->renderArea.offset.x == AX && bi->renderArea.offset.y == AY &&
                      area.width == AW && area.height == AH, "physical partial area must include granularity padding");
            CHECK(loads == render_passes[k - 1].colors, "diagnostic must keep all physical color load ops");
            physical_count += loads;
            physical_bytes += (uint64_t)loads * area.width * area.height * 4;
        }
    }
    __real_vkCmdBeginRenderPass(cb, bi, contents);
}

extern __typeof__(vkCmdDraw) __real_vkCmdDraw;
VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdDraw(VkCommandBuffer cb, uint32_t vertices, uint32_t instances,
        uint32_t first, uint32_t base_instance) {
    if (watching) draw_count++;
    __real_vkCmdDraw(cb, vertices, instances, first, base_instance);
}

extern __typeof__(vkGetDeviceProcAddr) __real_vkGetDeviceProcAddr;
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice device, const char *name) {
    if (!strcmp(name, "vkCmdBeginRenderPass")) return (PFN_vkVoidFunction)__wrap_vkCmdBeginRenderPass;
    if (!strcmp(name, "vkCmdDraw")) return (PFN_vkVoidFunction)__wrap_vkCmdDraw;
    return __real_vkGetDeviceProcAddr(device, name);
}

static void submit(nvn_gpu_cmd c) {
    nvn_gpu_err err = {0};
    submitted_fence++;
    CHECK(OK(nvn_gpu_cmd_commit(c, submitted_fence, on_done, NULL, &err)), "commit: %s", err.why);
    CHECK(OK(nvn_gpu_fence_wait(submitted_fence, 5000000000ull, &err)), "retire: %s", err.why);
}

static nvn_gpu_pipe make_pipe(const char *dir, const char *vertex, const char *fragment, enum shape shape) {
    nvn_gpu_shader vs = NULL, fs = NULL;
    void *vs_mem = NULL, *fs_mem = NULL;
    const nvn_gpu_layout_ent fs_entries[] = {
        {.binding = 0, .cls = NVN_GPU_RES_TEX, .count = 1, .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_FS},
        {.binding = 1, .cls = NVN_GPU_RES_UBO, .count = 1, .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_FS},
        {.binding = 2, .cls = NVN_GPU_RES_SAMP, .count = 1, .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_FS},
    };
    const nvn_gpu_layout fs_layout = {.ent = fs_entries, .nent = sizeof fs_entries / sizeof fs_entries[0]};
    if (!load_shader_pair(dir, vertex, fragment, NULL, shape == PARTIAL_BIND ? &fs_layout : NULL,
                          &vs, &fs, &vs_mem, &fs_mem)) return NULL;
    nvn_gpu_pipe_desc pd;
    fill_gpipe_desc(&pd, vs, fs, shape == DEPTH ? NVN_FORMAT_DEPTH32F : 0);
    memset(pd.attr, 0, sizeof pd.attr);
    memset(pd.stream, 0, sizeof pd.stream);
    if (shape == PARTIAL_QUAD) pd.prim = NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP;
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

static void run_case(const char *dir, enum shape shape) {
    nvn_gpu_err err = {0};
    nvn_gpu_tex tex = make_tex(W, H, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER | NVN_GPU_TEX_CPU_UPLOAD);
    nvn_gpu_view color = NULL;
    CHECK(OK(nvn_gpu_view_create(tex, NULL, &color, &err)), "color view: %s", err.why);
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
    nvn_gpu_pipe pipe = shape == EMPTY ? NULL : make_pipe(dir, shape == CONSTANT ? "load_dc_constant.vert" :
                         shape == PARTIAL_VS ? "load_dc_vs_unknown.vert" : "fullscreen.vert",
                         shape == DISCARD ? "load_dc_discard.frag" : shape == MRT ? "load_dc_mrt.frag" :
                         shape == PARTIAL_BIND ? "load_dc_readonly.frag" : "solid_green.frag", shape);
    if (shape != EMPTY && !pipe) return;
    nvn_gpu_buf readback = make_buf(2 * BYTES, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_cmd cmd = NULL;
    CHECK(OK(nvn_gpu_cmd_begin(NULL, &cmd, &err)), "command: %s", err.why);
    uint8_t initial[BYTES];
    const uint8_t blue[4] = {0,0,255,255}, green[4] = {0,255,0,255}, cyan[4] = {0,255,255,255};
    for (unsigned i = 0; i < BYTES; i += 4) memcpy(initial + i, blue, 4);
    nvn_gpu_tex_upload(cmd, tex, 0, 0, NULL, initial, W * 4, BYTES);
    if (other_tex) nvn_gpu_tex_upload(cmd, other_tex, 0, 0, NULL, initial, W * 4, BYTES);

    nvn_gpu_pass_desc pass = {.ncolor = other ? 3 : 1, .w = W, .h = H, .layers = 1, .clear_depth = 1.0f};
    pass.color[0] = (nvn_gpu_att){.view = color, .load = NVN_GPU_LOAD_LOAD, .store = NVN_GPU_STORE_STORE};
    if (other) pass.color[2] = (nvn_gpu_att){.view = other, .load = NVN_GPU_LOAD_LOAD, .store = NVN_GPU_STORE_STORE};
    if (depth) pass.depth = (nvn_gpu_att){.view = depth, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
    nvn_gpu_tex sampled_tex = NULL;
    nvn_gpu_view sampled = NULL;
    nvn_gpu_samp sampler = NULL;
    nvn_gpu_buf uniform = NULL;
    if (shape == PARTIAL_BIND) {
        sampled_tex = make_tex(1, 1, NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD);
        sampled = make_view(sampled_tex);
        const samp_par params = {0};
        CHECK(OK(nvn_gpu_samp_create(&params, &sampler, &err)), "sampled input sampler: %s", err.why);
        nvn_gpu_tex_upload(cmd, sampled_tex, 0, 0, NULL, cyan, sizeof cyan, sizeof cyan);
        const float tint[4] = {0, 1, 0, 1};
        uniform = make_buf(sizeof tint, NVN_GPU_MEM_SHARED, tint);
    }
    const int partial = shape == PARTIAL || shape == PADDED || shape >= PARTIAL_TWICE;
    const unsigned sc_w = AW - (shape == PADDED);
    if (partial) {
        pass.area_x = AX; pass.area_y = AY; pass.area_w = sc_w; pass.area_h = AH;
    }
    if (shape == REOPEN_XFER) pass.trace_origin = NVN_GPU_PASS_TRACE_XFER;
    if (shape == REOPEN_AREA) pass.trace_origin = NVN_GPU_PASS_TRACE_AREA_REOPEN;
    if (shape == REOPEN_FEEDBACK) pass.trace_origin = NVN_GPU_PASS_TRACE_FEEDBACK_COPY;
    check_partial_area = partial;
    watching = 1;
    nvn_gpu_pass_begin(cmd, &pass);
    if (shape == CLEAR_FIRST) {
        const nvn_gpu_clear clear = {.color = 0, .color_mask = 15, .x = 0, .y = 0, .w = 1, .h = 1,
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
        nvn_gpu_set_pipe(cmd, pipe);
        nvn_gpu_set_dyn(cmd, &dyn);
        if (shape == PARTIAL_BIND) {
            nvn_gpu_binding binds[] = {
                {.ent = 0, .cls = NVN_GPU_RES_TEX, .u.view = sampled},
                {.ent = 1, .cls = NVN_GPU_RES_UBO, .u.b = {uniform, 0, 16}},
                {.ent = 2, .cls = NVN_GPU_RES_SAMP, .u.samp = sampler},
            };
            nvn_gpu_bind(cmd, NVN_GPU_SH_FS, binds, sizeof binds / sizeof binds[0]);
        }
        const nvn_gpu_draw_args draw = {
            .prim = shape == PARTIAL_QUAD ? NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP : NVN_DRAW_PRIMITIVE_TRIANGLES,
            .count = shape == PARTIAL_QUAD ? 4 : 3, .instances = 1,
        };
        nvn_gpu_draw(cmd, &draw);
        if (shape == TWICE || shape == PARTIAL_TWICE) nvn_gpu_draw(cmd, &draw);
    }
    nvn_gpu_pass_end(cmd);
    nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, NULL, readback, 0, W * 4, BYTES);
    if (other_tex) nvn_gpu_copy_tex_buf(cmd, other_tex, 0, 0, NULL, readback, BYTES, W * 4, BYTES);
    submit(cmd);
    watching = 0;

    const uint8_t *pixels = nvn_gpu_buf_cpu(readback);
    unsigned wrong = 0;
    for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) {
        const int outside = partial && (x < AX || x >= AX + sc_w || y < AY || y >= AY + AH);
        const uint8_t *expect = outside || shape == BLEND || shape == DEPTH || shape == EMPTY ||
            (shape == SCISSOR && x == W - 1) || (shape == DISCARD && x == 0) ? blue : shape == MASK ? cyan : green;
        const unsigned offset = (y * W + x) * 4;
        wrong += memcmp(pixels + offset, expect, 4) != 0;
        if (other_tex) wrong += memcmp(pixels + BYTES + offset, cyan, 4) != 0;
    }
    CHECK(!wrong, "shape=%d readback mismatches=%u", shape, wrong);
    printf("load-dc pixels shape=%d expected=%u wrong=%u\n", shape, W * H * (1 + !!other), wrong);
    nvn_gpu_buf_release(readback, NULL, NULL);
    nvn_gpu_view_release(color);
    nvn_gpu_tex_release(tex);
    if (depth) nvn_gpu_view_release(depth);
    if (depth_tex) nvn_gpu_tex_release(depth_tex);
    if (other) nvn_gpu_view_release(other);
    if (other_tex) nvn_gpu_tex_release(other_tex);
    if (sampled) nvn_gpu_view_release(sampled);
    if (sampled_tex) nvn_gpu_tex_release(sampled_tex);
    if (sampler) nvn_gpu_samp_release(sampler);
    if (uniform) nvn_gpu_buf_release(uniform, NULL, NULL);
}

extern void nvn_gpu_pass_discard_window(void);

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    diag = atoi(argv[2]);
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) { fprintf(stderr, "device: %s\n", why); return 2; }
    g_desc = (nvn_gpu_open_desc){.host_device = &g_dev, .app_label = "load-dc-diag"};
    if (!open_backend()) return 2;
    for (enum shape shape = TRIANGLE; shape <= PARTIAL_BIND; shape++) run_case(argv[1], shape);
    nvn_gpu_pass_discard_window();
    nvn_gpu_pass_discard_window();   // A drained window must emit no second set.
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close: %s", err.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy device");
    CHECK(physical_count == 21 && physical_bytes == 15 * BYTES + 6 * AW * AH * 4, "actual physical color LOAD count or bytes drifted");
    CHECK(begin_count == 20 && draw_count == 22, "physical Begin/Draw command counts drifted");
    printf("load-dc Vulkan begins=%u draws=%u loads=%u bytes=%llu flag_reads=%u failures=%d\n", begin_count, draw_count,
           physical_count, (unsigned long long)physical_bytes, flag_reads, g_fail);
    return g_fail ? 1 : 0;
}
