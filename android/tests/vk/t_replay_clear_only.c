// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define nvn_plat_flag backend_fixture_flag
#define main backend_fixture_main
#include "t_backend_vk.c"
#undef main
#undef nvn_plat_flag
#include "rp_exec.h"
#include "rp_res.h"
#include "rp_state.h"
#include "nvn_tex.h"

int rp_tm_on;
static nvn_gpu_cmd active;
static int enabled, watching;
static nvn_gpu_pass_desc observed[3];
static unsigned passes, transfer_clears, transfers_at_first_pass;
static int fold_mode, hide_fold_cap, clear_delay_off, keep_mode;
static unsigned native_clears;
static PFN_vkCmdClearAttachments driver_clear_attachments;

static VKAPI_ATTR void VKAPI_CALL trace_clear_attachments(VkCommandBuffer cmd, uint32_t count,
        const VkClearAttachment *attachments, uint32_t rect_count, const VkClearRect *rects) {
    __atomic_fetch_add(&native_clears, count, __ATOMIC_RELAXED);
    driver_clear_attachments(cmd, count, attachments, rect_count, rects);
}

extern __typeof__(vkGetDeviceProcAddr) __real_vkGetDeviceProcAddr;
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice device, const char *name) {
    PFN_vkVoidFunction fn = __real_vkGetDeviceProcAddr(device, name);
    if (keep_mode && fn && !strcmp(name, "vkCmdClearAttachments")) {
        driver_clear_attachments = (PFN_vkCmdClearAttachments)fn;
        return (PFN_vkVoidFunction)trace_clear_attachments;
    }
    return fn;
}


extern uint32_t __real_nvn_gpu_format_caps(uint32_t fmt);
uint32_t __wrap_nvn_gpu_format_caps(uint32_t fmt) {
    const uint32_t caps = __real_nvn_gpu_format_caps(fmt);
    return hide_fold_cap ? caps & ~NVN_GPU_FMT_CLEAR_FOLD : caps;
}

int nvn_plat_flag(const char *name, int dflt) {
    if (fold_mode && !strcmp(name, "nvk_pass_area")) return 1;
    if (clear_delay_off && !strcmp(name, "nvk_clear_tex_delay")) return 0;
    if (!strcmp(name, "nvk_clear_only_attachments")) return enabled < 0 ? dflt : enabled;
    return backend_fixture_flag(name, dflt);
}
void rp_perf_add(int index, uint64_t value) { (void)index; (void)value; }
uint64_t rp_frame(void) { return 0; }
uint64_t rp_seg_serial(void) { return 1; }
uint64_t rp_sub_serial(void) { return 1; }
int rp_occl_want(void) { return 0; }
void rp_occl_pass_opened(int declared) { CHECK(!declared, "unexpected occlusion"); }
void rp_occl_pass_closed(void) {}
void rp_occl_pause(nvn_gpu_cmd c) { (void)c; }
int rp_buf_gpu_pending(uint64_t addr, uint64_t size) { (void)addr; (void)size; return 0; }
// This fixture does not establish the guest mapping and page provenance needed to skip reading bytes.
int rp_buf_guest_zero(const void *src, size_t size, const void *pool) {
    (void)src; (void)size; (void)pool;
    return 0;
}
nvn_gpu_cmd rp_xfer_cmd(uint64_t *last_sub) {
    *last_sub = rp_sub_serial();
    return active;
}

extern __typeof__(nvn_gpu_pass_begin) __real_nvn_gpu_pass_begin;
void __wrap_nvn_gpu_pass_begin(nvn_gpu_cmd c, const nvn_gpu_pass_desc *d) {
    if (watching) {
        if (!passes) transfers_at_first_pass = transfer_clears;
        if (passes < sizeof observed / sizeof observed[0]) observed[passes] = *d;
        passes++;
    }
    __real_nvn_gpu_pass_begin(c, d);
}

extern __typeof__(nvn_gpu_clear_view) __real_nvn_gpu_clear_view, __wrap_nvn_gpu_clear_view;
extern __typeof__(nvn_gpu_clear_kept_view) __real_nvn_gpu_clear_kept_view, __wrap_nvn_gpu_clear_kept_view;
void __wrap_nvn_gpu_clear_view(nvn_gpu_cmd c, nvn_gpu_view v, const float *f, const uint32_t *u, int is_int) {
    if (watching) transfer_clears++;
    __real_nvn_gpu_clear_view(c, v, f, u, is_int);
}
void __wrap_nvn_gpu_clear_kept_view(nvn_gpu_cmd c, nvn_gpu_view v, const float *f, const uint32_t *u, int is_int) {
    if (watching) transfer_clears++;
    __real_nvn_gpu_clear_kept_view(c, v, f, u, is_int);
}

enum { W = 64, H = 64, DS = NVN_FORMAT_DEPTH32F_STENCIL8 };
enum shape { TRIM, MIXED, ALIAS, ZERO, DEPTH, STENCIL };
static uint8_t storage[262144];
static pool_t pool;

static tex_t guest_texture_extent(uint64_t serial, unsigned offset, unsigned w, unsigned h, uint32_t format) {
    tex_t t = {.d = {.target = NVN_TEXTURE_TARGET_2D, .format = format,
                    .width = w, .height = h, .depth = 1, .levels = 1},
               .serial = serial, .pool = &pool, .off = offset, .mem = pool.mem + offset};
    nvn_tex_layout(&t.d, &t.L);
    CHECK(t.L.size && offset + t.L.size <= pool.size, "guest storage bounds");
    return t;
}

static tex_t guest_texture(uint64_t serial, unsigned offset, unsigned w, uint32_t format) {
    return guest_texture_extent(serial, offset, w, H, format);
}

static void fill_rgba(const tex_t *t, const uint8_t color[4]) {
    for (uint64_t i = 0; i < t->L.size; i += 4) memcpy(t->mem + i, color, 4);
}

static void check_rgba(nvn_gpu_buf buf, unsigned pixels, const uint8_t color[4], const char *label) {
    const uint8_t *data = buf_cpu(buf);
    unsigned good = 0;
    if (data) for (unsigned i = 0; i < pixels; i++) good += !memcmp(data + i * 4, color, 4);
    CHECK(good == pixels, "%s pixels=%u/%u", label, good, pixels);
}

static nvn_gpu_buf check_ds_pixels(nvn_gpu_view ds, const char *dir, enum shape shape,
                                  nvn_gpu_tex render, nvn_gpu_view view) {
    nvn_gpu_shader vs = NULL, fs = NULL;
    void *vsm = NULL, *fsm = NULL;
    if (!load_shader_pair(dir, "tri3.vert", "solid_green.frag", NULL, NULL, &vs, &fs, &vsm, &fsm)) {
        CHECK(0, "depth/stencil validation shaders");
        return NULL;
    }
    nvn_gpu_pipe_desc pd;
    fill_gpipe_desc(&pd, vs, fs, DS);
    pd.sfmt = DS;
    pd.ds.dt = pd.ds.st = 1;
    pd.ds.df = NVN_DEPTH_FUNC_EQUAL;
    pd.ds.sf_f = pd.ds.sf_b = NVN_STENCIL_FUNC_EQUAL;
    pd.ds.fail_f = pd.ds.zfail_f = pd.ds.zpass_f = 1; // KEEP
    pd.ds.fail_b = pd.ds.zfail_b = pd.ds.zpass_b = 1;
    nvn_gpu_err err = {0};
    nvn_gpu_pipe pipe = NULL;
    CHECK(OK(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err)), "DS validation pipe: %s", err.why);
    const float z = shape == DEPTH ? 0.25f : 0.75f;
    const float verts[3][4] = {{-1, -1, z, 1}, {3, -1, z, 1}, {-1, 3, z, 1}};
    nvn_gpu_buf vb = make_buf(sizeof verts, NVN_GPU_MEM_SHARED, verts);
    nvn_gpu_buf rb = make_buf(W * H * 4, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
    pass.color[0].view = view;
    pass.color[0].load = NVN_GPU_LOAD_CLEAR;
    pass.color[0].store = NVN_GPU_STORE_STORE;
    pass.color[0].clear.f[3] = 1;
    pass.depth.view = pass.stencil.view = ds;
    pass.depth.load = pass.stencil.load = NVN_GPU_LOAD_LOAD;
    pass.depth.store = pass.stencil.store = NVN_GPU_STORE_STORE;
    nvn_gpu_pass_begin(active, &pass);
    nvn_gpu_set_pipe(active, pipe);
    nvn_gpu_dyn dyn;
    full_dyn(&dyn);
    dyn.st_vmask[0] = dyn.st_vmask[1] = 0xff;
    dyn.st_ref[0] = dyn.st_ref[1] = shape == DEPTH ? 17 : 7;
    nvn_gpu_set_dyn(active, &dyn);
    nvn_gpu_set_vbuf(active, 0, vb, 0);
    const nvn_gpu_draw_args draw = {.prim = 4, .count = 3, .instances = 1};
    nvn_gpu_draw(active, &draw);
    nvn_gpu_pass_end(active);
    nvn_gpu_copy_tex_buf(active, render, 0, 0, NULL, rb, 0, W * 4, W * H * 4);
    nvn_gpu_buf_release(vb, NULL, NULL);
    nvn_gpu_shader_release(vs);
    nvn_gpu_shader_release(fs);
    free(vsm);
    free(fsm);
    return rb;
}

static void run_clear(const char *dir, enum shape shape, int expect_trim) {
    const uint8_t blue[4] = {0, 0, 255, 255}, red[4] = {255, 0, 0, 255};
    const uint8_t green[4] = {0, 255, 0, 255}, zero[4] = {0};
    const int partial_ds = shape == DEPTH || shape == STENCIL;
    const unsigned bw = shape == MIXED ? 32 : W;
    memset(storage, 0, sizeof storage);
    pool = (pool_t){.mem = storage, .size = sizeof storage, .flags = NVN_MEMORY_POOL_FLAGS_CPU_CACHED};
    tex_t a = guest_texture(1, 0, W, NVN_FORMAT_RGBA8);
    tex_t b = guest_texture(2, shape == ALIAS ? 4096 : 65536, bw, NVN_FORMAT_RGBA8);
    tex_t ds = guest_texture(3, 131072, W, DS);
    if (partial_ds) fill_rgba(&a, blue);
    if (shape != ZERO) fill_rgba(&b, blue);
    if (shape == ALIAS) CHECK((uintptr_t)b.mem - (uintptr_t)a.mem < a.L.size, "guest ranges must overlap");

    active = begin_cmd();
    nvn_gpu_view dv = NULL;
    if (partial_ds) {
        dv = rp_view_for(&ds, NULL, active);
        CHECK(dv, "depth/stencil view");
        nvn_gpu_pass_desc init = {.w = W, .h = H, .layers = 1, .clear_depth = 0.75f, .clear_stencil = 17};
        init.depth.view = init.stencil.view = dv;
        init.depth.load = init.stencil.load = NVN_GPU_LOAD_CLEAR;
        init.depth.store = init.stencil.store = NVN_GPU_STORE_STORE;
        nvn_gpu_pass_begin(active, &init);
        nvn_gpu_pass_end(active);
        rp_tex_mark_gpu_written(&ds);
    }
    const p_set_rt rt = {.n = 2, .color = {&a, &b}, .depth = partial_ds ? &ds : NULL};
    rp_pass_set_rt(active, &rt);
    if (partial_ds) {
        const p_clear_ds clear = {.depth = 0.25f, .depth_mask = shape == DEPTH,
                                  .stencil = 7, .stencil_mask = shape == STENCIL ? 0xff : 0};
        rp_pass_clear_ds(active, &clear, NULL);
    } else {
        const p_clear_color clear = {.index = 0, .mask = 0xf, .rgba = {1, 0, 0, 1}};
        rp_pass_clear_color(active, &clear, NULL);
    }
    watching = 1;
    passes = 0;
    rp_pass_flush(active);
    watching = 0;
    const int trimmed = expect_trim && (shape == TRIM || partial_ds);
    CHECK(passes == (shape == MIXED ? 2u : 1u), "shape %d passes=%u", shape, passes);
    const nvn_gpu_pass_desc *clear_pass = &observed[shape == MIXED];
    unsigned loads = 0, stores = 0;
    for (unsigned i = 0; i < clear_pass->ncolor; i++) {
        if (!clear_pass->color[i].view) continue;
        loads += clear_pass->color[i].load == NVN_GPU_LOAD_LOAD;
        stores += clear_pass->color[i].store == NVN_GPU_STORE_STORE;
    }
    int routes_ok = (clear_pass->color[1].view == NULL) == trimmed;
    if (shape == TRIM || partial_ds) {
        unsigned preserve = trimmed ? 0u : partial_ds ? 2u : 1u;
        routes_ok = routes_ok && loads == preserve && stores == preserve + !partial_ds;
        printf("clear-only shape=%d color_load=%u color_store=%u\n", shape, loads, stores);
    }
    CHECK(routes_ok, "clear-only attachment behavior shape=%d expected_trim=%d loads=%u stores=%u",
          shape, trimmed, loads, stores);

    if (shape == TRIM) {
        // The following draw uses the original MRT set without another SetRenderTargets.
        watching = 1;
        rp_pass_prepare_draw(active, 0xff);
        int began = rp_pass_begin(active);
        CHECK(began && passes == 2 && observed[1].color[0].view && observed[1].color[1].view &&
              observed[1].color[0].load == NVN_GPU_LOAD_LOAD && observed[1].color[1].load == NVN_GPU_LOAD_LOAD,
              "restored pass reloads both attachments");
        if (began) rp_pass_end(active);
        watching = 0;
    }

    nvn_gpu_tex at = rp_tex_resolve(&a, active), bt = rp_tex_resolve(&b, active);
    nvn_gpu_buf ra = make_buf(W * H * 4, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rb = make_buf(bw * H * 4, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_copy_tex_buf(active, at, 0, 0, NULL, ra, 0, W * 4, W * H * 4);
    nvn_gpu_copy_tex_buf(active, bt, 0, 0, NULL, rb, 0, bw * 4, bw * H * 4);
    nvn_gpu_tex probe = NULL;
    nvn_gpu_view pv = NULL;
    nvn_gpu_buf rd = NULL;
    if (partial_ds) {
        probe = make_tex(W, H, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER);
        pv = make_view(probe);
        rd = check_ds_pixels(dv, dir, shape, probe, pv);
    }
    static uint64_t signal;
    nvn_gpu_err err = {0};
    ++signal;
    const nvn_gpu_rc committed = nvn_gpu_cmd_commit(active, signal, on_done, NULL, &err);
    CHECK(OK(committed), "submit shape %d: %s", shape, err.why);
    const nvn_gpu_rc retired = OK(committed) ? nvn_gpu_fence_wait(signal, 5000000000ull, &err) : committed;
    CHECK(OK(retired), "retire shape %d: %s", shape, err.why);
    active = NULL;
    if (OK(retired)) {
        check_rgba(ra, W * H, partial_ds ? blue : red, "attachment A");
        check_rgba(rb, bw * H, shape == ZERO ? zero : blue, "attachment B");
        if (rd) check_rgba(rd, W * H, green, "clear and preserved DS aspect");
    }
    printf("clear-only Vulkan shape=%d expected_trim=%d passes=%u pixels_checked=%d\n",
           shape, trimmed, passes, OK(retired));
    nvn_gpu_buf_release(ra, NULL, NULL);
    nvn_gpu_buf_release(rb, NULL, NULL);
    if (rd) nvn_gpu_buf_release(rd, NULL, NULL);
    if (pv) nvn_gpu_view_release(pv);
    if (probe) nvn_gpu_tex_release(probe);
    rp_pass_reset();
    rp_res_reset();
}

enum fold_case { MRT, FOLD_ALIAS, RECT, SMALL_FB, ATTACH_FMT, FOLD_LOCAL, SOURCE_SWIZZLE, SOURCE_TARGET, ATTACH_IDENTITY, ATTACH_SWIZZLE, FOLD_CASES };

static void run_fold(const char *dir, enum fold_case scenario, int expect_fold) {
    static const uint8_t blue[4] = {0, 0, 255, 255};
    static const uint8_t colors[4][4] = {
        {64, 0, 0, 255}, {0, 255, 0, 255}, {255, 255, 0, 255}, {255, 255, 255, 255},
    };

    const int local = scenario == FOLD_LOCAL;
    const unsigned w = local ? 1600 : W, h = local ? 900 : H;
    const unsigned stride = local ? 8u << 20 : 65536;
    uint8_t *backing = calloc(4, stride);
    CHECK(backing, "allocate guest images");
    if (!backing) return;
    pool = (pool_t){.mem = backing, .size = 4u * stride, .flags = NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS};
    tex_t tex[4];
    nvn_gpu_tex image[4];
    nvn_gpu_buf readback[4];
    active = begin_cmd();
    for (unsigned i = 0; i < 4; i++) {
        const unsigned width = scenario == SMALL_FB && i == 3 ? w / 2 : w;
        tex[i] = guest_texture_extent(i + 1, i * stride, width, h, NVN_FORMAT_RGBA8);
        fill_rgba(&tex[i], blue);
        image[i] = rp_tex_resolve(&tex[i], active);
        CHECK(image[i], "preload fold texture %u", i);
        readback[i] = make_buf(width * h * 4, NVN_GPU_MEM_SHARED, NULL);
    }
    p_set_rt rt = {.n = 4, .color = {&tex[0], &tex[1], &tex[2], &tex[3]}};
    tex_t alias = tex[0];
    if (scenario == FOLD_ALIAS) {
        alias.serial = 5;
        CHECK(rp_tex_resolve(&alias, active) == image[0], "alias must use the same real GPU image");
        rt.color[0] = &alias;
    }
    if (scenario == ATTACH_FMT) {
        rt.has_cview[0] = 1;
        rt.cview[0] = (view_t){.set_format=1, .format=NVN_FORMAT_RGBA8_SRGB};
    }

    if (scenario == ATTACH_IDENTITY || scenario == ATTACH_SWIZZLE) {
        rt.has_cview[0] = 1;
        rt.cview[0] = (view_t){.set_swizzle = 1, .swz = {
            NVN_TEXTURE_SWIZZLE_R, NVN_TEXTURE_SWIZZLE_G, NVN_TEXTURE_SWIZZLE_B, NVN_TEXTURE_SWIZZLE_A,
        }};
        if (scenario == ATTACH_SWIZZLE) {
            rt.cview[0].swz[0] = NVN_TEXTURE_SWIZZLE_B;
            rt.cview[0].swz[2] = NVN_TEXTURE_SWIZZLE_R;
        }
    }
    if (local) {
        const float blue_value[4] = {0, 0, 1, 1};
        nvn_gpu_clear_view(active, rp_view_for(&tex[3], NULL, active), blue_value, NULL, 0);
        rp_tex_mark_gpu_written(&tex[3]);
    }
    watching = 1;
    passes = transfer_clears = transfers_at_first_pass = 0;
    memset(observed, 0, sizeof observed);
    for (unsigned i = 0; i < 4; i++) {
        if (local && i == 3) continue;
        const unsigned width = scenario == RECT && i == 0 ? W / 2 : tex[i].d.width;
        p_clear_tex clear = {
            .tex=&tex[i], .r={0, 0, 0, width, h, 1}, .mask=15, .value_type=CLEAR_TEX_FLOAT,
        };
        // 显式默认级、层、格式和 2D 目标本来就能通过。分别触发旧 view_policy 的两个分支。
        if (local || (i == 0 && (scenario == SOURCE_SWIZZLE || scenario == SOURCE_TARGET))) {
            clear.has_view = 1;
            clear.view = (view_t){.set_levels = 1, .nlevels = 1, .set_layers = 1, .nlayers = 1,
                .set_format = 1, .format = NVN_FORMAT_RGBA8, .set_target = 1, .target = NVN_TEXTURE_TARGET_2D};
            if (scenario == SOURCE_TARGET) {
                clear.view.target = NVN_TEXTURE_TARGET_2D_ARRAY;
            } else {
                clear.view.set_swizzle = 1;
                clear.view.swz[0] = local ? NVN_TEXTURE_SWIZZLE_R : NVN_TEXTURE_SWIZZLE_B;
                clear.view.swz[1] = NVN_TEXTURE_SWIZZLE_G;
                clear.view.swz[2] = local ? NVN_TEXTURE_SWIZZLE_B : NVN_TEXTURE_SWIZZLE_R;
                clear.view.swz[3] = NVN_TEXTURE_SWIZZLE_A;
            }
        }
        for (unsigned j = 0; j < 4; j++) clear.c.f[j] = (float)colors[i][j] / 255.0f;
        rp_op_clear_tex(active, &clear, NULL);
    }
    rp_pass_set_rt(active, &rt);
    rp_R.has_sc = 1;
    rp_R.sc = local ? (p_scissor){0, 0, 800, 480} : (p_scissor){0, 0, w, h};
    rp_pass_prepare_draw(active, 0xffffu);
    const int began = rp_pass_begin(active);
    CHECK(began, "open real MRT pass");
    if (began && local) {
        nvn_gpu_shader vs = NULL, fs = NULL;
        void *vsm = NULL, *fsm = NULL;
        const int loaded = load_shader_pair(dir, "tri3.vert", "solid_green.frag", NULL, NULL,
                                            &vs, &fs, &vsm, &fsm);
        CHECK(loaded, "local draw shader pair");
        if (loaded) {
            nvn_gpu_pipe_desc pd;
            fill_gpipe_desc(&pd, vs, fs, 0);
            for (unsigned i = 1; i < 4; i++) pd.cfmt[i] = NVN_FORMAT_RGBA8;
            nvn_gpu_pipe pipe = NULL;
            nvn_gpu_err err = {0};
            CHECK(OK(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err)), "local MRT pipeline: %s", err.why);
            nvn_gpu_dyn dyn;
            full_dyn(&dyn);
            dyn.vp[0][2] = w; dyn.vp[0][3] = h;
            dyn.sc[2] = 800; dyn.sc[3] = 480;
            nvn_gpu_buf vb = full_vb();
            nvn_gpu_set_pipe(active, pipe);
            nvn_gpu_set_dyn(active, &dyn);
            nvn_gpu_set_vbuf(active, 0, vb, 0);
            nvn_gpu_draw(active, &(nvn_gpu_draw_args){.prim = 4, .count = 3, .instances = 1});
            nvn_gpu_buf_release(vb, NULL, NULL);
            nvn_gpu_shader_release(vs); nvn_gpu_shader_release(fs);
            free(vsm); free(fsm);
        }
    }
    rp_pass_flush(active);
    watching = 0;

    const unsigned total_passes = scenario == RECT ? 2 : 1;
    const nvn_gpu_pass_desc *desc = &observed[total_passes - 1];
    unsigned attached = 0;
    unsigned mask = 0;
    for (unsigned i = 0; i < 4; i++) {
        if (!desc->color[i].view) continue;
        attached |= 1u << i;
        if (desc->color[i].load == NVN_GPU_LOAD_CLEAR) mask |= 1u << i;
    }
    CHECK(attached == 0xf, "fold MRT attachment mask case=%d attached=%#x", scenario, attached);
    const int all_slots_fold = scenario == MRT || scenario == SOURCE_SWIZZLE ||
                               scenario == SOURCE_TARGET || scenario == ATTACH_IDENTITY;
    const unsigned expected_mask = !expect_fold || local ? 0 :
        all_slots_fold ? 0xf : scenario == SMALL_FB ? 0x8 : 0xe;
    const unsigned expected_transfers = !expect_fold || local ? (scenario == RECT || local ? 3 : 4) :
        all_slots_fold || scenario == RECT ? 0 : scenario == SMALL_FB ? 3 : 1;
    CHECK(passes == total_passes && desc->ncolor == 4 &&
          mask == expected_mask && transfer_clears == expected_transfers,
          "fold routes case=%d passes=%u load_clear=%#x transfer=%u", scenario, passes, mask, transfer_clears);
    if (local) {
        CHECK(desc->area_x == 0 && desc->area_y == 0 && desc->area_w == 800 &&
              desc->area_h == 480, "local renderArea=%ux%u", desc->area_w, desc->area_h);
        CHECK(transfers_at_first_pass == 3, "local transfers before first pass=%u", transfers_at_first_pass);
    } else if (mask) {
        CHECK(!desc->area_w && !desc->area_h, "fold must cover the whole framebuffer");
    }

    for (unsigned i = 0; i < 4; i++) {
        const uint32_t row_bytes = tex[i].d.width * 4;
        nvn_gpu_copy_tex_buf(active, image[i], 0, 0, NULL, readback[i], 0, row_bytes, row_bytes * h);
    }
    nvn_gpu_err err = {0};
    static uint64_t case_signal;
    ++case_signal;
    const nvn_gpu_rc committed = nvn_gpu_cmd_commit(active, case_signal, on_done, NULL, &err);
    CHECK(OK(committed), "submit fold case=%d: %s", scenario, err.why);
    const nvn_gpu_rc retired = OK(committed) ? nvn_gpu_fence_wait(case_signal, 5000000000ull, &err) : committed;
    CHECK(OK(retired), "retire fold case=%d: %s", scenario, err.why);
    active = NULL;
    if (OK(retired)) for (unsigned i = 0; i < 4; i++) {
        const uint8_t *pixels = buf_cpu(readback[i]);
        const unsigned width = tex[i].d.width;
        unsigned good = 0;
        if (pixels) for (unsigned j = 0; j < width * h; j++) {
            const unsigned x = j % width, y = j / width;
            const int keep_blue = (scenario == RECT && i == 0 && x >= w / 2) || (local && i == 3);
            const int drawn = local && i == 0 && x < 800 && y < 480;
            const uint8_t *need = drawn ? colors[1] : keep_blue ? blue : colors[i];
            good += !memcmp(pixels + j * 4, need, 4);
        }
        CHECK(good == width * h, "fold pixels case=%d slot=%u good=%u/%u", scenario, i, good, width * h);
    }
    printf("clear-fold Vulkan case=%d passes=%u load_clear=%#x transfer=%u area=%ux%u before_first=%u\n",
           scenario, passes, mask, transfer_clears, desc->area_w, desc->area_h, transfers_at_first_pass);
    for (unsigned i = 0; i < 4; i++) nvn_gpu_buf_release(readback[i], NULL, NULL);
    rp_pass_reset();
    rp_res_reset();
    rp_R.has_sc = 0;
    free(backing);
}

static void draw_clear_chain(const char *dir, unsigned colors, uint32_t depth, nvn_gpu_view sampled) {
    const nvn_gpu_layout_ent ent = {
        .cls = NVN_GPU_RES_TEX_SAMP, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_FS,
    };
    const nvn_gpu_layout layout = {.ent = &ent, .nent = 1};
    nvn_gpu_shader vs = NULL, fs = NULL;
    void *vsm = NULL, *fsm = NULL;
    const char *frag = sampled ? "clear_chain_sample.frag" : "solid_green.frag";
    if (!load_shader_pair(dir, "tri3.vert", frag, NULL, sampled ? &layout : NULL, &vs, &fs, &vsm, &fsm)) {
        CHECK(0, "clear chain shaders: %s", frag);
        return;
    }
    nvn_gpu_pipe_desc pd;
    fill_gpipe_desc(&pd, vs, fs, depth);
    for (unsigned i = 1; i < colors; i++) pd.cfmt[i] = NVN_FORMAT_RGBA8;
    if (depth) {
        pd.ds.dt = 1;
        pd.ds.df = NVN_DEPTH_FUNC_EQUAL;
    }
    nvn_gpu_pipe pipe = NULL;
    nvn_gpu_err err = {0};
    if (OK(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err))) {
        nvn_gpu_dyn dyn;
        full_dyn(&dyn);
        if (sampled) {
            dyn.sc[0] = W / 2;
            dyn.sc[2] = W / 2;
        }
        nvn_gpu_buf vb = full_vb();
        nvn_gpu_set_pipe(active, pipe);
        nvn_gpu_set_dyn(active, &dyn);
        nvn_gpu_set_vbuf(active, 0, vb, 0);
        nvn_gpu_samp sampler = NULL;
        if (sampled) {
            CHECK(OK(nvn_gpu_samp_create(&(samp_par){0}, &sampler, &err)), "clear chain sampler: %s", err.why);
            const nvn_gpu_binding bind = {.cls = NVN_GPU_RES_TEX_SAMP, .u.ts = {sampled, sampler}};
            nvn_gpu_bind(active, NVN_GPU_SH_FS, &bind, 1);
        }
        nvn_gpu_draw(active, &(nvn_gpu_draw_args){.prim = 4, .count = 3, .instances = 1});
        rp_pass_note_draw(depth ? RP_NOTE_DS : 0);
        if (sampler) nvn_gpu_samp_release(sampler);
        nvn_gpu_buf_release(vb, NULL, NULL);
    } else {
        CHECK(0, "clear chain pipeline: %s", err.why);
    }
    nvn_gpu_shader_release(vs); nvn_gpu_shader_release(fs);
    free(vsm); free(fsm);
}

static void run_clear_chain(const char *dir, int expect_fold) {
    enum { WIDTH = 1600, HEIGHT = 900, STRIDE = 8 << 20, COLORS = 6 };
    const uint8_t clear_colors[COLORS][4] = {
        {255, 0, 0, 255}, {255, 255, 0, 255}, {0, 255, 255, 255},
        {255, 0, 255, 255}, {255, 255, 255, 255}, {64, 128, 192, 255},
    };
    const uint8_t blue[] = {0, 0, 255, 255}, green[] = {0, 255, 0, 255};
    uint8_t *backing = calloc(COLORS + 1, STRIDE);
    CHECK(backing, "clear chain storage");
    if (!backing) return;
    pool = (pool_t){.mem = backing, .size = (COLORS + 1) * STRIDE, .flags = NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS};
    tex_t tex[COLORS];
    nvn_gpu_tex image[COLORS];
    nvn_gpu_buf pixels[COLORS];
    active = begin_cmd();
    for (unsigned i = 0; i < COLORS; i++) {
        tex[i] = guest_texture_extent(i + 1, i * STRIDE, WIDTH, HEIGHT, NVN_FORMAT_RGBA8);
        fill_rgba(&tex[i], blue);
        image[i] = rp_tex_resolve(&tex[i], active);
        CHECK(image[i], "clear chain preload %u", i);
        pixels[i] = make_buf(WIDTH * HEIGHT * 4, NVN_GPU_MEM_SHARED, NULL);
    }
    tex_t depth = guest_texture_extent(COLORS + 1, COLORS * STRIDE, WIDTH, HEIGHT, NVN_FORMAT_DEPTH32F);
    p_set_rt rt = {.n = 1, .color = {&tex[0]}};
    rp_pass_set_rt(active, &rt);
    rp_pass_prepare_draw(active, 0xf);
    const int lead = rp_pass_begin(active);
    CHECK(lead, "clear chain preceding pass");
    if (lead) draw_clear_chain(dir, 1, 0, NULL);
    rp_pass_end(active);
    rp_pass_barrier(NVN_BARRIER_ORDER_FRAGMENTS_BIT);

    watching = 1;
    passes = transfer_clears = transfers_at_first_pass = 0;
    memset(observed, 0, sizeof observed);
    for (unsigned i = 0; i < COLORS; i++) {
        p_clear_tex clear = {.tex = &tex[i], .r = {0, 0, 0, WIDTH, HEIGHT, 1}, .mask = 15, .value_type = CLEAR_TEX_FLOAT};
        for (unsigned k = 0; k < 4; k++) clear.c.f[k] = clear_colors[i][k] / 255.0f;
        rp_op_clear_tex(active, &clear, NULL);
    }
    rp_pass_barrier(NVN_BARRIER_ORDER_FRAGMENTS_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
    rt.depth = &depth;
    rp_pass_set_rt(active, &rt);
    rp_pass_clear_ds(active, &(p_clear_ds){.depth_mask = 1, .depth = 0}, NULL);
    rp_pass_prepare_draw(active, 0xf);
    const int first = rp_pass_begin(active);
    CHECK(first, "clear chain depth pass");
    if (first) draw_clear_chain(dir, 1, depth.d.format, NULL);
    rt = (p_set_rt){.n = 4, .color = {&tex[1], &tex[2], &tex[3], &tex[4]}};
    rp_pass_set_rt(active, &rt);
    rp_pass_prepare_draw(active, 0xffff);
    const int second = rp_pass_begin(active);
    CHECK(second, "clear chain MRT pass");
    if (second) draw_clear_chain(dir, 4, 0, NULL);

    nvn_gpu_view sampled = rp_view_for(&tex[5], NULL, active);
    CHECK(sampled && rp_pass_is_open(), "clear chain changes sampling inside the open MRT pass");
    rp_pass_land_reads(active, &(rp_pass_read){.tex = image[5]}, 1);
    CHECK(rp_pass_is_open(), "sampling the cleared image keeps the current MRT pass open");
    rp_pass_prepare_draw(active, 0xffff);
    const int resumed = rp_pass_begin(active);
    CHECK(resumed, "clear chain resumes MRT pass");
    if (resumed && sampled) draw_clear_chain(dir, 4, 0, sampled);
    rp_pass_flush(active);
    watching = 0;

    struct rp_tex_fold_stats stats = {0};
    const uint64_t *counts = stats.counts;
    rp_tex_fold_stats_take(&stats);
    unsigned folded = 0;
    for (unsigned p = 0; p < 2; p++)
        for (unsigned i = 0; i < observed[p].ncolor; i++)
            folded += observed[p].color[i].view && observed[p].color[i].load == NVN_GPU_LOAD_CLEAR;
    // 跨遍挂起在屏障处兑现。关闭跨遍挂起时保留原先首目标折清的路径。
    const int fold_first = expect_fold && clear_delay_off;
    const int land_at_barrier = expect_fold && !clear_delay_off;
    printf("clear chain fold=%u hit=%llu park_order=%llu target=%llu barrier=%llu read=%llu open_pass_cuts=%llu read_pass_cuts=%llu transfers=%u passes=%u\n",
           folded, (unsigned long long)counts[RP_TF_HIT], (unsigned long long)counts[RP_TF_PARK_ORDER],
           (unsigned long long)counts[RP_TF_FALL_TARGET], (unsigned long long)counts[RP_TF_FALL_BARRIER],
           (unsigned long long)counts[RP_TF_FALL_READ],
           (unsigned long long)(stats.read_cuts + stats.other_cuts), (unsigned long long)stats.read_cuts, transfer_clears, passes);
    CHECK(folded == (fold_first ? 1u : 0u) &&
          counts[RP_TF_FORMAT_VALUE] == (expect_fold ? 0u : 6u) &&
          counts[RP_TF_HIT] == (fold_first ? 1u : 0u) && !counts[RP_TF_FALL_READ] &&
          !counts[RP_TF_PARK_ORDER] && counts[RP_TF_FALL_TARGET] == (fold_first ? 5u : 0u) &&
          counts[RP_TF_FALL_BARRIER] == (land_at_barrier ? 6u : 0u) &&
          !stats.read_cuts && !stats.other_cuts &&
          transfer_clears == (fold_first ? 5u : 6u) &&
          transfers_at_first_pass == transfer_clears && passes == 2,
          "clear chain route");
    CHECK(observed[0].depth.load == NVN_GPU_LOAD_CLEAR, "clear chain depth load");
    for (unsigned i = 0; i < COLORS; i++)
        nvn_gpu_copy_tex_buf(active, image[i], 0, 0, NULL, pixels[i], 0, WIDTH * 4, WIDTH * HEIGHT * 4);
    nvn_gpu_err err = {0};
    const nvn_gpu_rc submitted = nvn_gpu_cmd_commit(active, 1, on_done, NULL, &err);
    const nvn_gpu_rc retired = OK(submitted) ? nvn_gpu_fence_wait(1, 5000000000ull, &err) : submitted;
    CHECK(OK(retired), "clear chain submit and retire: %s", err.why);
    if (OK(retired)) for (unsigned i = 0; i < COLORS; i++) {
        const uint8_t *data = buf_cpu(pixels[i]);
        unsigned good = 0;
        if (data) for (unsigned j = 0; j < WIDTH * HEIGHT; j++) {
            const int drawn = j % WIDTH < W && j / WIDTH < H;
            const uint8_t *want = clear_colors[i];
            if (drawn && i == 0) want = green;
            if (drawn && i == 1) want = j % WIDTH < W / 2 ? green : clear_colors[5];
            good += !memcmp(data + j * 4, want, 4);
        }
        CHECK(good == WIDTH * HEIGHT, "clear chain pixel match target=%u count=%u/%u", i, good, WIDTH * HEIGHT);
    }
    for (unsigned i = 0; i < COLORS; i++) nvn_gpu_buf_release(pixels[i], NULL, NULL);
    active = NULL;
    rp_pass_reset();
    rp_res_reset();
    free(backing);
}

static void run_clear_keep(const char *dir) {
    const uint8_t green[4] = {0, 255, 0, 255}, blue[4] = {0, 0, 255, 255}, magenta[4] = {255, 0, 255, 255};
    memset(storage, 0, sizeof storage);
    pool = (pool_t){.mem = storage, .size = sizeof storage, .flags = NVN_MEMORY_POOL_FLAGS_CPU_CACHED};
    tex_t color = guest_texture(1, 0, W, NVN_FORMAT_RGBA8);
    tex_t ds = guest_texture(2, 65536, W, DS);
    active = begin_cmd();
    p_set_rt target = {.n = 1, .color = {&color}, .depth = &ds};
    rp_pass_set_rt(active, &target);
    rp_pass_clear_color(active, &(p_clear_color){.index=0, .mask=15, .rgba={1,0,0,1}}, NULL);
    rp_pass_clear_ds(active, &(p_clear_ds){.depth_mask=1, .depth=0.75f, .stencil_mask=255, .stencil=17}, NULL);
    watching = 1;
    passes = 0;
    __atomic_store_n(&native_clears, 0, __ATOMIC_RELAXED);
    CHECK(rp_pass_begin(active), "initial color + DS pass");
    rp_pass_clear_color(active, &(p_clear_color){.index=0, .mask=15, .rgba={0,1,0,1}}, NULL);
    CHECK(rp_pass_begin(active), "full color clear");
    rp_R.has_sc = 1;
    rp_R.sc = (p_scissor){.x=0, .y=0, .w=W/2, .h=H};
    rp_pass_clear_color(active, &(p_clear_color){.index=0, .mask=15, .rgba={0,0,1,1}}, NULL);
    rp_R.sc.w = W/4;
    rp_pass_clear_color(active, &(p_clear_color){.index=0, .mask=1, .rgba={1,1,0,0}}, NULL);
    rp_R.has_sc = 0;
    rp_pass_clear_ds(active, &(p_clear_ds){.depth_mask=1, .depth=0.25f}, NULL);
    rp_pass_flush(active);
    watching = 0;

    nvn_gpu_tex ct = rp_tex_resolve(&color, active);
    nvn_gpu_buf rb = make_buf(W * H * 4, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_copy_tex_buf(active, ct, 0, 0, NULL, rb, 0, W * 4, W * H * 4);
    nvn_gpu_tex probe = make_tex(W, H, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER);
    nvn_gpu_view view = make_view(probe), ds_view = rp_view_for(&ds, NULL, active);
    nvn_gpu_buf rd = check_ds_pixels(ds_view, dir, DEPTH, probe, view);
    nvn_gpu_err err = {0};
    nvn_gpu_rc status = nvn_gpu_cmd_commit(active, 1, on_done, NULL, &err);
    if (OK(status)) status = nvn_gpu_fence_wait(1, 5000000000ull, &err);
    CHECK(OK(status), "clear keep submit/retire: %s", err.why);
    active = NULL;
    unsigned good = 0;
    if (OK(status)) {
        const uint8_t *data = buf_cpu(rb);
        for (unsigned i = 0; data && i < W * H; i++) {
            const unsigned x = i % W;
            const uint8_t *want = x < W/4 ? magenta : x < W/2 ? blue : green;
            good += !memcmp(data + i * 4, want, 4);
        }
        CHECK(good == W * H, "color scissor/mask %u/%u", good, W * H);
        if (rd) check_rgba(rd, W * H, green, "depth clear and preserved stencil");
    }
    const unsigned native = __atomic_load_n(&native_clears, __ATOMIC_RELAXED);
    CHECK(passes == 1 && native == 3, "clear keep: passes=%u expected=1 native=%u expected=3", passes, native);
    printf("clear-keep passes=%u native=%u color=%u/%u depth-stencil=%u failures=%d\n",
           passes, native, good, W * H, rd && OK(status) ? W * H : 0, g_fail);
    if (rd) nvn_gpu_buf_release(rd, NULL, NULL);
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_view_release(view);
    nvn_gpu_tex_release(probe);
    rp_pass_reset();
    rp_res_reset();
}

int main(int argc, char **argv) {
    keep_mode = argc == 5 && !strcmp(argv[4], "keep");
    const int chain = argc == 5 && !strcmp(argv[4], "chain");
    fold_mode = chain || (argc == 5 && !strcmp(argv[4], "fold"));
    if (argc != 4 && !fold_mode && !keep_mode) return 2;
    enabled = fold_mode ? 1 : !strcmp(argv[2], "default") ? -1 : atoi(argv[2]);
    hide_fold_cap = fold_mode && !strcmp(argv[2], "no-cap");
    clear_delay_off = chain && !strcmp(argv[2], "no-delay");
    const int expect_trim = atoi(argv[3]);
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) { fprintf(stderr, "device: %s\n", why); return 2; }
    g_desc = (nvn_gpu_open_desc){.host_device = &g_dev, .app_label = "replay-clear-only"};
    if (!open_backend()) return 2;
    if (keep_mode) run_clear_keep(argv[1]);
    else if (chain) run_clear_chain(argv[1], expect_trim);
    else if (fold_mode) {
        for (enum fold_case s = MRT; s < FOLD_CASES; s++) run_fold(argv[1], s, expect_trim);
    } else {
        for (enum shape s = TRIM; s <= STENCIL; s++) run_clear(argv[1], s, expect_trim);
    }
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close: %s", err.why);
    if (fold_mode && !chain) {
        if (!open_backend()) return 2;
        t21b_clear_load_bits();
        CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close typed clears: %s", err.why);
    }
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy device");
    printf("%s Vulkan cases=%d failures=%d\n", chain ? "clear-chain" : fold_mode ? "clear-fold" : "clear-only",
           chain ? 1 : fold_mode ? FOLD_CASES : 6, g_fail);
    return g_fail ? 1 : 0;
}
