// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 独立录制流夹具：真实回放核心，后端替身记录清除、通道和顺序。
#define nvn_plat_flag fixture_plat_flag
#define nvn_gpu_view_create fixture_view_create
#define nvn_gpu_format_caps replay_fixture_format_caps
#define nvn_gpu_timestamp fixture_timestamp
#define nvn_gpu_copy_tex fixture_copy_tex
#define main replay_fixture_main
#include "t_nvn_replay.c"
#undef main
#undef nvn_gpu_timestamp
#undef nvn_gpu_copy_tex
#undef nvn_gpu_view_create
#undef nvn_gpu_format_caps
#undef nvn_plat_flag

static int delay_clear;
int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_clear_tex_delay")) return delay_clear < 0 ? dflt : delay_clear;
    return fixture_plat_flag(name, dflt);
}

static int hide_fold_cap, g_clear_at_report, g_clear_at_copy;

static view_t g_seen_view[16]; static int g_nseen_view;
nvn_gpu_rc nvn_gpu_view_create(nvn_gpu_tex t, const view_t *v, nvn_gpu_view *out, nvn_gpu_err *err) {
    if (v && g_nseen_view < 16) g_seen_view[g_nseen_view++] = *v;
    return fixture_view_create(t, v, out, err);
}

static struct { int n, npd, ends, is_int; float f[4]; uint32_t u[4]; } g_cv;
void nvn_gpu_clear_view(nvn_gpu_cmd c, nvn_gpu_view v, const float rgba[4], const uint32_t u4[4], int is_int) {
    (void)c; CHECK(v != NULL); g_cv.n++; g_cv.npd = g_npd; g_cv.ends = g_pass_ends; g_cv.is_int = is_int;
    if (rgba) memcpy(g_cv.f, rgba, sizeof g_cv.f);
    if (u4) memcpy(g_cv.u, u4, sizeof g_cv.u);
}
uint32_t nvn_gpu_format_caps(uint32_t format) {
    uint32_t caps = replay_fixture_format_caps(format);
    if (format == NVN_FORMAT_RGBA8 || format == NVN_FORMAT_RGBA32UI || format == NVN_FORMAT_RGBA32I) caps |= NVN_GPU_FMT_RENDER | NVN_GPU_FMT_CLEAR_FOLD;
    return hide_fold_cap ? caps & ~NVN_GPU_FMT_CLEAR_FOLD : caps;
}
int nvn_gpu_cmd_keep_clear_view(nvn_gpu_cmd c, nvn_gpu_view view) {
    return c && view;
}
void nvn_gpu_clear_kept_view(nvn_gpu_cmd c, nvn_gpu_view view, const float rgba[4], const uint32_t u4[4], int is_int) {
    nvn_gpu_clear_view(c, view, rgba, u4, is_int);
}
void nvn_gpu_timestamp(nvn_gpu_cmd c, uint32_t slot, uint32_t type) {
    g_clear_at_report = g_cv.n;
    fixture_timestamp(c, slot, type);
}
void nvn_gpu_copy_tex(nvn_gpu_cmd c, nvn_gpu_tex s, uint32_t sm, uint32_t sl, const NVNcopyRegion *sr,
                      nvn_gpu_tex d, uint32_t dm, uint32_t dl, const NVNcopyRegion *dr) {
    g_clear_at_copy = g_cv.n;
    fixture_copy_tex(c, s, sm, sl, sr, d, dm, dl, dr);
}
static p_clear_tex *clear_op(stream *s, const tex_t *t, int x, int y, int w, int h, int mask) {
    p_clear_tex *p = put(s, OP_CLEAR_TEX, sizeof *p); p->tex = t;
    p->r.xoffset = x; p->r.yoffset = y; p->r.width = w; p->r.height = h; p->r.depth = 1;
    p->mask = mask; p->value_type = CLEAR_TEX_FLOAT;
    p->c.f[0] = 0.25f; p->c.f[1] = 0.5f; p->c.f[2] = 0.75f; p->c.f[3] = 1.0f;
    return p;
}
static void clear_fresh(void) { pass_fresh(); memset(&g_cv, 0, sizeof g_cv); g_nseen_view = 0; }
static void test_whole_and_order(void) {
    clear_fresh(); tex_t t = mk_tex(201, 0, NVN_FORMAT_RGBA8, 8, 8, 1, 0);
    stream s = {0}; put_set_rt(&s, &t, NULL);
    p_clear_color *c = put(&s, OP_CLEAR_COLOR, sizeof *c); c->index = 0; c->mask = 15; c->rgba[0] = 0.125f;
    clear_op(&s, &t, 0, 0, 8, 8, 15); end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK);
    CHECK(g_cv.n == 1 && g_cv.npd == 1 && g_cv.ends == 1);
    CHECK(!g_cv.is_int && g_cv.f[0] == 0.25f && g_cv.f[2] == 0.75f && g_cv.f[3] == 1.0f);
    CHECK(g_pd[0].color[0].load == NVN_GPU_LOAD_CLEAR && g_pd[0].color[0].clear.f[0] == 0.125f);
    CHECK(nvn_unimpl_count("op", "OP_CLEAR_TEX") == 0);
}
static void test_partial(void) {
    clear_fresh(); tex_t t = mk_tex(202, 0, NVN_FORMAT_RGBA8, 8, 8, 1, 0);
    stream s = {0}; clear_op(&s, &t, 2, 1, 3, 4, 5); end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK);
    CHECK(g_cv.n == 0 && g_npd == 1 && g_pass_ends == 1 && g_ncr == 1);
    CHECK(g_pd[0].ncolor == 1 && g_pd[0].w == 8 && g_pd[0].h == 8 && g_pd[0].color[0].load == NVN_GPU_LOAD_LOAD && g_pd[0].color[0].store == NVN_GPU_STORE_STORE);
    CHECK(g_cr[0].d.x == 2 && g_cr[0].d.y == 1 && g_cr[0].d.w == 3 && g_cr[0].d.h == 4 && g_cr[0].d.color_mask == 5);
    CHECK(g_cr[0].d.value.f[0] == 0.25f && g_cr[0].d.value.f[2] == 0.75f && g_cr[0].npd == 1 && g_cr[0].ends == 0);
    CHECK(nvn_unimpl_count("op", "OP_CLEAR_TEX") == 0);
}
static void test_empty_and_bounds(void) {
    clear_fresh(); tex_t t = mk_tex(203, 0, NVN_FORMAT_RGBA8, 8, 8, 1, 0);
    stream s = {0}; clear_op(&s, &t, 0, 0, 8, 8, 0); clear_op(&s, &t, 0, 0, 0, 8, 15);
    end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK);
    CHECK(g_cv.n == 0 && g_npd == 0 && g_ncr == 0 && nvn_unimpl_kinds() == 0);
    clear_fresh(); stream b = {0}; clear_op(&b, &t, 7, 0, 2, 8, 15); end(&b); submit1(&b); fake_complete(NVN_GPU_DONE_OK);
    CHECK(g_cv.n == 0 && g_npd == 0 && g_ncr == 0 && nvn_unimpl_kinds() > 0);
    CHECK(nvn_unimpl_count("op", "OP_CLEAR_TEX") == 0);
}
static void test_levels_layers_and_types(void) {
    clear_fresh(); tex_t t = mk_tex(204, 0, NVN_FORMAT_RGBA8, 8, 8, 2, 0);
    t.d.target = NVN_TEXTURE_TARGET_2D_ARRAY; t.d.depth = 4; nvn_tex_layout(&t.d, &t.L);
    stream s = {0}; p_clear_tex *p = clear_op(&s, &t, 0, 0, 4, 4, 15);
    p->has_view = 1; p->view.set_levels = 1; p->view.base_level = 1; p->view.set_layers = 1; p->view.min_layer = 1;
    p->r.zoffset = 1; p->r.depth = 2; end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK);
    CHECK(g_cv.n == 2 && g_nseen_view == 2);
    CHECK(g_seen_view[0].base_level == 1 && g_seen_view[0].nlevels == 1 && g_seen_view[0].min_layer == 2 && g_seen_view[0].nlayers == 1);
    CHECK(g_seen_view[1].base_level == 1 && g_seen_view[1].min_layer == 3 && g_seen_view[1].nlayers == 1);
    CHECK(nvn_be_tex_gpu_owned(t.serial));
    clear_fresh(); tex_t u = mk_tex(205, 0, NVN_FORMAT_RGBA32UI, 4, 4, 1, 0);
    stream q = {0}; p = clear_op(&q, &u, 0, 0, 4, 4, 15); p->value_type = CLEAR_TEX_UINT;
    p->c.u[0] = 0xffffffffu; p->c.u[1] = 16777217u; p->c.u[2] = 3; p->c.u[3] = 4;
    end(&q); submit1(&q); fake_complete(NVN_GPU_DONE_OK);
    CHECK(g_cv.n == 1 && g_cv.is_int && g_cv.u[0] == 0xffffffffu && g_cv.u[1] == 16777217u);
    clear_fresh(); tex_t si = mk_tex(207, 0, NVN_FORMAT_RGBA32I, 4, 4, 1, 0);
    stream neg = {0}; p = clear_op(&neg, &si, 0, 0, 4, 4, 15); p->value_type = CLEAR_TEX_INT;
    p->c.i[0] = INT32_MIN; p->c.i[1] = -16777217; p->c.i[2] = INT32_MAX; p->c.i[3] = -1;
    end(&neg); submit1(&neg); fake_complete(NVN_GPU_DONE_OK);
    CHECK(g_cv.n == 1 && g_cv.is_int && g_cv.u[0] == 0x80000000u && g_cv.u[1] == (uint32_t)-16777217 && g_cv.u[2] == 0x7fffffffu && g_cv.u[3] == 0xffffffffu);
    clear_fresh(); tex_t cvt = mk_tex(208, 0, NVN_FORMAT_RGBA32UI, 4, 4, 1, 0);
    stream conv = {0}; p = clear_op(&conv, &cvt, 0, 0, 4, 4, 15); p->c.f[0] = -1; p->c.f[1] = 12.75f; p->c.f[2] = 1.0e30f;
    end(&conv); submit1(&conv); fake_complete(NVN_GPU_DONE_OK);
    CHECK(g_cv.n == 1 && g_cv.is_int && g_cv.u[0] == 0 && g_cv.u[1] == 12 && g_cv.u[2] == 0xffffffffu && g_cv.u[3] == 1);
    clear_fresh(); tex_t v = mk_tex(206, 0, NVN_FORMAT_RGBA8, 8, 8, 1, 0);
    stream bad = {0}; p = clear_op(&bad, &v, 0, 0, 8, 8, 15); p->has_view = 1; p->view.set_format = 1; p->view.format = NVN_FORMAT_R8;
    end(&bad); submit1(&bad); fake_complete(NVN_GPU_DONE_OK);
    CHECK(g_cv.n == 0 && g_npd == 0 && nvn_unimpl_count("tex", "clear_view_format") == 1 && !nvn_be_tex_gpu_owned(v.serial));
}
// A whole-image clear may become an attachment load only when the render
// area covers the cleared view. A smaller area leaves observable pixels outside.
static void test_deferred_clear_first_attachment(void) {
    const int previous_area = g_flag_pass_area;
    for (int enabled = 0; enabled <= 1; enabled++) {
        for (int local = 0; local <= 1; local++) {
            clear_fresh();
            g_resolve_rc = 0;
            hide_fold_cap = !enabled;
            g_flag_pass_area = 1;
            tex_t t = mk_tex(601, 0x20000, NVN_FORMAT_RGBA8, 16, 16, 1, 0);
            memset(t.mem, 0x44, t.L.size);
            nvn_be_sub_begin();
            CHECK(rp_tex_resolve(&t, &g_fake_cmd) != NULL);
            nvn_be_sub_commit();
            fake_complete(NVN_GPU_DONE_OK);
            stream s = {0};
            q_env(&s);
            clear_op(&s, &t, 0, 0, 16, 16, 15);
            put_set_rt(&s, &t, NULL);
            if (local) area_scissor(&s, 2, 3, 4, 5);
            else area_scissor(&s, 0, 0, 16, 16);
            q_draw(&s);
            end(&s);
            submit1(&s);
            fake_complete(NVN_GPU_DONE_OK);
            const int fold = enabled && !local;
            const nvn_gpu_pass_desc *pass = &g_pd[0];
            printf("defer-clear enabled=%d local=%d transfers=%d passes=%d load=%d area=%ux%u\n",
                   enabled, local, g_cv.n, g_npd, pass->color[0].load, pass->area_w, pass->area_h);
            CHECK(g_npd == 1 && g_pass_ends == 1);
            CHECK(g_cv.n == (fold ? 0 : 1));
            CHECK(pass->color[0].load == (fold ? NVN_GPU_LOAD_CLEAR : NVN_GPU_LOAD_LOAD));
            if (fold) CHECK(pass->color[0].clear.f[2] == 0.75f);
            if (fold) CHECK(!pass->area_w && !pass->area_h);
            if (local && !fold) CHECK(pass->area_x == 2 && pass->area_y == 3 &&
                             pass->area_w == 4 && pass->area_h == 5);
        }
    }
    hide_fold_cap = 0;
    g_flag_pass_area = previous_area;
}

static void t_clear_tex_fold(void) {
    enum {
        UNORM, UINT, SINT, SUBRESOURCE, NO_COLOR_PARK,
        BARRIER, REPORT, COPY, SAMPLED, SAMPLED_ALIAS, ALIAS, SMALL_FB, SMALL_FB_COLD, WRONG_MIP, WRONG_LAYER,
        NON_RENDERABLE, TAIL, PARTIAL, REINTERPRET, NO_CAP,
    };
    const int old_park = g_flag_clear_park, old_area = g_flag_pass_area;
    for (int kind = UNORM; kind <= NO_CAP; kind++) {
        clear_fresh();
        g_resolve_rc = 0;
        hide_fold_cap = kind == NO_CAP;

        g_flag_clear_park = kind == NO_COLOR_PARK ? 0 : old_park;
        g_flag_pass_area = 1;
        g_clear_at_report = g_clear_at_copy = 0;
        g_ts_calls = g_nct = 0;
        stream s = {0};
        q_env(&s);
        const uint32_t fmt = kind == UINT ? NVN_FORMAT_RGBA32UI : kind == SINT ? NVN_FORMAT_RGBA32I :
                             kind == NON_RENDERABLE ? NVN_FORMAT_RGBA8UI : NVN_FORMAT_RGBA8;
        const int sub = kind == SUBRESOURCE || kind == WRONG_MIP || kind == WRONG_LAYER;
        tex_t t = mk_tex(601, 0x20000, (int)fmt, 16, 16, sub ? 2 : 1, 0);
        if (sub) {
            t.d.target = NVN_TEXTURE_TARGET_2D_ARRAY; t.d.depth = 2;
            nvn_tex_layout(&t.d, &t.L);
            CHECK(t.L.size > 0);
        }
        memset(t.mem, 0x22, t.L.size);
        const int other_size = kind == SMALL_FB || kind == SMALL_FB_COLD || kind == SAMPLED_ALIAS ? 8 : 16;
        const int64_t other_off = kind == ALIAS || kind == SAMPLED_ALIAS ? t.off : 0x38000;
        tex_t other = mk_tex(602, other_off, NVN_FORMAT_RGBA8, other_size, other_size, 1, 0);
        memset(other.mem, 0x33, other.L.size);
        if (kind == SAMPLED_ALIAS || kind == SMALL_FB) {
            // 先上传另一纹理，单独核对取样别名与较小帧缓冲的兑现边界。
            nvn_be_sub_begin();
            CHECK(rp_tex_resolve(&other, &g_fake_cmd) != NULL);
            nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);
        }
        p_clear_tex *op = put(&s, OP_CLEAR_TEX, sizeof *op);
        op->tex = &t; op->mask = 15;
        const int width = kind == PARTIAL || sub ? 8 : 16;
        op->r = (NVNcopyRegion){0, 0, 0, width, sub ? 8 : 16, 1};
        if (sub) {
            op->has_view = 1;
            op->view.set_levels = op->view.set_layers = 1;
            op->view.base_level = op->view.nlevels = 1;
            op->view.min_layer = op->view.nlayers = 1;
        }
        if (kind == REINTERPRET) {
            op->has_view = 1; op->view.set_format = 1; op->view.format = NVN_FORMAT_RGBA8UI;
        }
        if (kind == UINT || kind == NON_RENDERABLE) {
            op->value_type = CLEAR_TEX_UINT;
            op->c.u[0] = UINT32_MAX; op->c.u[1] = 0x10000001u; op->c.u[2] = 0x80000001u; op->c.u[3] = 1;
        } else if (kind == SINT) {
            op->value_type = CLEAR_TEX_INT;
            op->c.i[0] = INT32_MIN; op->c.i[1] = -0x10000001; op->c.i[2] = INT32_MAX; op->c.i[3] = 1;
        } else {
            op->c.f[0] = 0.25f; op->c.f[1] = 0.75f; op->c.f[2] = 0.5f; op->c.f[3] = 1.0f;
        }
        uint64_t report[2] = {0, 0};
        if (kind == BARRIER) *(uint32_t *)put(&s, OP_BARRIER, 8) = NVN_BARRIER_ORDER_FRAGMENTS_BIT;
        if (kind == REPORT) { g_caps_extra = NVN_GPU_CAP_REPORT_TIMESTAMP; ts_report(&s, report); }
        if (kind == COPY) {
            p_copy_t2t *copy = put(&s, OP_COPY_T2T, sizeof *copy);
            copy->src = &t; copy->dst = &other; copy->sr = op->r; copy->dr = op->r;
        }
        if (kind == SAMPLED || kind == SAMPLED_ALIAS) {
            samp_par sampler = {0};
            nvn_be_reg_tex(7, kind == SAMPLED ? &t : &other, NULL); nvn_be_reg_samp(3, &sampler);
            g_fprog.nent[1] = 1;
            g_fprog.ent[1][0].cls = NVN_GPU_RES_TEX_SAMP;
            g_fprog.ent[1][0].src_kind = NVN_RB_TEX;
            g_fprog.ent[1][0].src_reg = 5;
            g_fprog.dtt[1][0] = NVN_TEXTURE_TARGET_2D + 1;
            p_bind_handles *bh = put(&s, OP_BIND_TEX, sizeof *bh);
            bh->stage = 1; bh->first = 5; bh->n = 1; bh->h[0] = 7 | 3 << 20;
        }
        if (kind != TAIL && kind != NON_RENDERABLE) {
            p_set_rt rt = {0};
            rt.n = 1; rt.color[0] = kind == ALIAS ? &other : &t;
            if (kind == SMALL_FB || kind == SMALL_FB_COLD) { rt.n = 2; rt.color[1] = &other; }
            if (sub) {
                rt.has_cview[0] = 1; rt.cview[0] = op->view;
                if (kind == WRONG_MIP) rt.cview[0].base_level = 0;
                if (kind == WRONG_LAYER) rt.cview[0].min_layer = 0;
            }
            set_rt_put(put(&s, OP_SET_RT, set_rt_size(&rt)), &rt);
            if (kind == UNORM) area_scissor(&s, 0, 0, 16, 16);
            q_draw(&s);
        }
        end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK);
        printf("CLEAR_TEX_FOLD case=%d transfers=%d passes=%d first_load=%u\n",
               kind, g_cv.n, g_npd, g_npd ? g_pd[0].color[0].load : 0);
        if (kind <= SINT || kind == NO_COLOR_PARK || kind == BARRIER) {
            CHECK(g_cv.n == 0 && g_npd == 1 && g_pd[0].color[0].load == NVN_GPU_LOAD_CLEAR);
            CHECK(!memcmp(&g_pd[0].color[0].clear, &op->c, sizeof op->c));
            CHECK(g_pd[0].area_w == 0 && g_pd[0].area_h == 0);
        } else if (kind == PARTIAL) {
            CHECK(g_cv.n == 0 && g_npd == 2 && g_ncr == 1 && g_cr[0].d.w == 8);
            CHECK(g_pd[0].color[0].load == NVN_GPU_LOAD_LOAD && g_pd[1].color[0].load == NVN_GPU_LOAD_LOAD);
        } else if (kind == REINTERPRET) {
            CHECK(nvn_unimpl_count("tex", "clear_view_format") == 1 && g_cv.n == 0);
        } else {
            const int draws = kind != TAIL && kind != NON_RENDERABLE;
            CHECK(g_cv.n == 1 && g_npd == draws);
            const void *bits = g_cv.is_int ? (const void *)g_cv.u : (const void *)g_cv.f;
            CHECK(g_cv.is_int == (kind == NON_RENDERABLE) && !memcmp(bits, &op->c, sizeof op->c));
            if (draws) CHECK(g_cv.npd == 0 && g_pd[0].color[0].load == NVN_GPU_LOAD_LOAD);
            if (kind == REPORT) CHECK(g_clear_at_report == 1 && g_ts_calls == 1 && report[0] != 0);
            if (kind == COPY) CHECK(g_clear_at_copy == 1 && g_nct == 1);
            if (kind == SMALL_FB || kind == SMALL_FB_COLD) CHECK(g_pd[0].w == 8 && g_pd[0].h == 8 && g_pd[0].color[1].view);
        }
        struct rp_tex_fold_stats stats = {0};
        const uint64_t *counts = stats.counts;
        rp_tex_fold_stats_take(&stats);
        const enum rp_tex_fold_result expected[] = {
            [UNORM] = RP_TF_HIT, [UINT] = RP_TF_HIT, [SINT] = RP_TF_HIT, [SUBRESOURCE] = RP_TF_SHAPE, [NO_COLOR_PARK] = RP_TF_HIT,
            [BARRIER] = RP_TF_HIT, [REPORT] = RP_TF_FALL_BOUNDARY, [COPY] = RP_TF_FALL_TRANSFER,
            [SAMPLED] = RP_TF_FALL_READ, [SAMPLED_ALIAS] = RP_TF_FALL_ALIAS, [ALIAS] = RP_TF_FALL_ALIAS,
            [SMALL_FB] = RP_TF_FALL_TARGET, [SMALL_FB_COLD] = RP_TF_FALL_TARGET,
            [WRONG_MIP] = RP_TF_SHAPE, [WRONG_LAYER] = RP_TF_SHAPE,
            [NON_RENDERABLE] = RP_TF_FORMAT_VALUE, [TAIL] = RP_TF_FALL_END, [PARTIAL] = RP_TF_SHAPE,
            [NO_CAP] = RP_TF_FORMAT_VALUE,
        };
        for (int i = 0; i < RP_TF_N; i++) {
            const uint64_t want = kind != REINTERPRET && i == (int)expected[kind];
            CHECK(counts[i] == want);
        }
        g_caps_extra = 0;
    }
    hide_fold_cap = 0;
    g_flag_clear_park = old_park;
    g_flag_pass_area = old_area;
    pass_fresh();
}

static void append_tex_clear(stream *list, const tex_t *tex) {
    p_clear_tex *clear = put(list, OP_CLEAR_TEX, sizeof *clear);
    *clear = (p_clear_tex){.tex = tex, .mask = 0xf, .r = {0, 0, 0, 64, 36, 1},
                           .value_type = CLEAR_TEX_FLOAT, .c.f = {1, 0, 0, 1}};
}

static void warm_tex_clear_targets(const tex_t *tex, unsigned count, const tex_t *extra) {
    nvn_be_sub_begin();
    for (unsigned i = 0; i < count; i++)
        CHECK(rp_tex_resolve(&tex[i], &g_fake_cmd));
    if (extra) CHECK(rp_tex_resolve(extra, &g_fake_cmd));
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
}

static void c_clear_barrier(void) {
    clear_fresh();
    g_gdraws = 0;
    stream list = {0};
    q_env(&list);
    q_draw(&list);
    tex_t tex[6];
    for (unsigned i = 0; i < 6; i++)
        tex[i] = mk_tex(170 + i, (1 + i) * 0x10000, NVN_FORMAT_RGBA8, 64, 36, 1, 0);
    tex_t depth = mk_tex(176, 7 * 0x10000, NVN_FORMAT_DEPTH24_STENCIL8, 64, 36, 1, 0);
    // 先备好存储，避免首遍 CPU 上传本身构成传输边界。
    warm_tex_clear_targets(tex, 6, &depth);
    const uint32_t before = NVN_BARRIER_ORDER_FRAGMENTS_BIT;
    const uint32_t after = NVN_BARRIER_INVALIDATE_TEXTURE_BIT;
    *(uint32_t *)put(&list, OP_BARRIER, 4) = before;
    for (unsigned i = 0; i < 5; i++) append_tex_clear(&list, &tex[i]);
    *(uint32_t *)put(&list, OP_BARRIER, 4) = after;
    put_set_rt(&list, &tex[0], &depth);
    *(p_clear_ds *)put(&list, OP_CLEAR_DS, sizeof(p_clear_ds)) = (p_clear_ds){.depth = 0.5f, .depth_mask = 1};
    q_draw(&list);
    append_tex_clear(&list, &tex[5]);  // 第一遍开着，前四张无关待清已在开遍前兑现。
    const tex_t *mrt[] = {&tex[1], &tex[2], &tex[3], &tex[4]};
    put_set_rt_n(&list, mrt, 4, NULL);
    q_draw(&list);
    put_set_rt(&list, &tex[5], NULL);
    q_draw(&list);
    end(&list);
    submit1(&list);
    fake_complete(NVN_GPU_DONE_OK);
    struct rp_tex_fold_stats stats = {0};
    const uint64_t *counts = stats.counts;
    rp_tex_fold_stats_take(&stats);
    printf("clear barrier replay hit=%llu park_order=%llu target=%llu open_pass_cuts=%llu transfers=%d barriers=%d\n",
           (unsigned long long)counts[RP_TF_HIT], (unsigned long long)counts[RP_TF_PARK_ORDER],
           (unsigned long long)counts[RP_TF_FALL_TARGET], (unsigned long long)(stats.read_cuts + stats.other_cuts),
           g_cv.n, g_nbar);
    CHECK(counts[RP_TF_HIT] == 1 && !counts[RP_TF_PARK_ORDER] &&
          counts[RP_TF_FALL_TARGET] == 5 && !stats.read_cuts && !stats.other_cuts);
    CHECK(g_cv.n == 5 && g_gdraws == 4 && g_npd == 4 && g_pass_ends == 4 && !nvn_unimpl_kinds());
    CHECK(g_nbar == 2 && g_bar[0].bits == before && g_bar[1].bits == after);
    CHECK(g_pd[1].color[0].load == NVN_GPU_LOAD_CLEAR && g_pd[1].depth.load == NVN_GPU_LOAD_CLEAR);
    for (unsigned i = 0; i < 4; i++) CHECK(g_pd[2].color[i].load == NVN_GPU_LOAD_LOAD);
    CHECK(g_pd[3].color[0].load == NVN_GPU_LOAD_LOAD);
}

static void c_clear_capacity(void) {
    clear_fresh();
    g_gdraws = 0;
    g_cv.n = 0;
    enum { N = 33 };
    tex_t tex[N];
    for (unsigned i = 0; i < N; i++)
        tex[i] = mk_tex(200 + i, i * 0x10000, NVN_FORMAT_RGBA8, 64, 36, 1, 0);
    warm_tex_clear_targets(tex, N, NULL);
    stream list = {0};
    for (unsigned i = 0; i < N; i++) append_tex_clear(&list, &tex[i]);
    end(&list);
    submit1(&list);
    fake_complete(NVN_GPU_DONE_OK);
    struct rp_tex_fold_stats stats = {0};
    const uint64_t *counts = stats.counts;
    rp_tex_fold_stats_take(&stats);
    CHECK(counts[RP_TF_FALL_FULL] == 1 && counts[RP_TF_FALL_END] == 32);
    CHECK(g_cv.n == N);
    printf("clear capacity clears=%d full=%llu end=%llu\n", g_cv.n,
           (unsigned long long)counts[RP_TF_FALL_FULL], (unsigned long long)counts[RP_TF_FALL_END]);
}

static void c_clear_color_order(void) {
    clear_fresh();
    g_gdraws = 0;
    g_cv.n = 0;
    stream list = {0};
    q_env(&list);
    tex_t tex[] = {
        mk_tex(270, 0x10000, NVN_FORMAT_RGBA8, 64, 36, 1, 0),
        mk_tex(271, 0x20000, NVN_FORMAT_RGBA8, 64, 36, 1, 0),
    };
    warm_tex_clear_targets(tex, 2, &g_qrt);
    append_tex_clear(&list, &tex[0]);
    append_tex_clear(&list, &tex[1]);
    const p_clear_color green = {.mask = 0xf, .rgba = {0, 1, 0, 1}};
    *(p_clear_color *)put(&list, OP_CLEAR_COLOR, sizeof green) = green;   // 无关颜色附件。
    q_draw(&list);
    put_set_rt(&list, &tex[0], NULL);
    *(p_clear_color *)put(&list, OP_CLEAR_COLOR, sizeof green) = green;   // 新清值覆盖旧清值。
    q_draw(&list);
    put_set_rt(&list, &tex[1], NULL);
    q_draw(&list);
    end(&list);
    submit1(&list);
    fake_complete(NVN_GPU_DONE_OK);
    struct rp_tex_fold_stats stats = {0};
    const uint64_t *counts = stats.counts;
    rp_tex_fold_stats_take(&stats);
    CHECK(counts[RP_TF_FALL_TARGET] == 2 && !counts[RP_TF_HIT] && !stats.read_cuts && !stats.other_cuts);
    CHECK(g_cv.n == 2 && g_cv.npd == 0 && g_gdraws == 3 && g_npd == 3);
    CHECK(g_pd[1].color[0].load == NVN_GPU_LOAD_CLEAR && g_pd[1].color[0].clear.f[1] == 1);
    CHECK(g_pd[2].color[0].load == NVN_GPU_LOAD_LOAD);
}

enum clear_xfer_case {
    CLEAR_XFER_MIRROR, CLEAR_XFER_COPY, CLEAR_XFER_COPY_OVERLAP,
    CLEAR_XFER_MIRROR_OVERLAP, CLEAR_XFER_PAGE_OVERLAP,
};

static void c_clear_xfer(enum clear_xfer_case shape) {
    clear_fresh();
    g_gdraws = 0;
    enum { TARGETS = 12 };
    tex_t tex[TARGETS + 2];
    for (unsigned i = 0; i < TARGETS + 2; i++)
        tex[i] = mk_tex(300 + i, (i + 1) * 0x10000, NVN_FORMAT_RGBA8, 64, 36, 1, 0);
    const int mirror = shape == CLEAR_XFER_MIRROR || shape >= CLEAR_XFER_MIRROR_OVERLAP;
    const int mirror_overlap = shape >= CLEAR_XFER_MIRROR_OVERLAP;
    pool_t buffer_pool = {.mem = g_pmem, .size = sizeof g_pmem, .flags = g_tp.flags};
    if (mirror_overlap) {
        tex[0].off = shape == CLEAR_XFER_PAGE_OVERLAP ? 128 : 0;
        tex[0].mem = g_pmem + tex[0].off;
        tex[0].pool = &buffer_pool;
    }
    stream list = {0};
    q_env(&list);
    warm_tex_clear_targets(tex, TARGETS + 2, &g_qrt);
    g_cv.n = 0;
    g_nbw = g_ntb = g_nct = g_nup = 0;
    memset(g_pg_gen, 0, sizeof g_pg_gen);
    g_pg_tracked = 1;
    g_dirty_now = 100;
    g_buf_cpu_auto = !mirror;
    nvn_be_pool_add(g_pmem, sizeof g_pmem);
    if (shape == CLEAR_XFER_COPY_OVERLAP) nvn_be_pool_add(g_tmem, sizeof g_tmem);
    const uint64_t addr = (uintptr_t)g_pmem;
    nvn_be_sub_begin();
    for (unsigned i = 0; i < TARGETS; i++) {
        const p_clear_tex clear = {
            .tex = &tex[i], .r = {0, 0, 0, 64, 36, 1}, .mask = 15,
            .value_type = CLEAR_TEX_FLOAT, .c.f = {1, 0, 0, 1},
        };
        rp_op_clear_tex(&g_fake_cmd, &clear, NULL);
    }
    CHECK(rp_tex_clear_active == TARGETS);
    if (mirror) {
        q_draw(&list);
        rp_pass_set_rt(&g_fake_cmd, &(p_set_rt){.n = 1, .color = {&g_qrt}});
        rp_pass_prepare_draw(&g_fake_cmd, 15);
        CHECK(rp_pass_begin(&g_fake_cmd) && rp_pass_is_open());
        CHECK(!rp_tex_clear_active && g_cv.n == TARGETS);
        CHECK(rp_buf_resolve(&g_fake_cmd, addr, 64, NULL, NULL));
        CHECK(rp_pass_is_open() == !mirror_overlap);
        g_pg_gen[0] = 101;
        g_dirty_now = 102;
        CHECK(rp_buf_resolve(&g_fake_cmd, addr, 64, NULL, NULL));
        CHECK(g_nbw == 2 && g_bw[0].pre == !mirror_overlap && !g_bw[1].pre && !rp_pass_is_open());
    } else {
        const int overlap = shape == CLEAR_XFER_COPY_OVERLAP;
        const NVNcopyRegion region = {0, 0, 0, 8, 8, 1};
        tex_t alias = tex[0]; alias.serial = 399;
        p_copy_b2t *put_tex = put(&list, OP_COPY_B2T, sizeof *put_tex);
        *put_tex = (p_copy_b2t){.src = overlap ? (uintptr_t)tex[2].mem : addr,
                               .tex = &tex[overlap ? 1 : TARGETS], .r = region};
        p_copy_t2t *copy = put_t2t(&list, overlap ? &alias : &tex[TARGETS], &tex[TARGETS + 1]);
        copy->sr = copy->dr = region;
        p_copy_b2t *get_tex = put(&list, OP_COPY_T2B, sizeof *get_tex);
        *get_tex = (p_copy_b2t){.src = overlap ? (uintptr_t)tex[3].mem : addr + PG,
                               .tex = &tex[TARGETS + 1], .r = region};
    }
    for (unsigned group = 0; group < 2; group++) {
        const tex_t *mrt[6];
        for (unsigned i = 0; i < 6; i++) mrt[i] = &tex[group * 6 + i];
        put_set_rt_n(&list, mrt, 6, NULL);
        q_draw(&list);
    }
    end(&list);
    nvn_be_exec(list.b);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    struct rp_tex_fold_stats stats = {0};
    const uint64_t *counts = stats.counts;
    rp_tex_fold_stats_take(&stats);
    const unsigned overlap = shape == CLEAR_XFER_COPY_OVERLAP ? 4 : 0;
    const unsigned hits = mirror ? 0 : TARGETS / 2 - overlap;
    const unsigned target = TARGETS - hits - overlap;
    printf("clear xfer case=%d hit=%llu transfer=%llu target=%llu clears=%d buffer_uploads=%d pre=%d/%d copies=%d/%d/%d\n",
           shape, (unsigned long long)counts[RP_TF_HIT], (unsigned long long)counts[RP_TF_FALL_TRANSFER],
           (unsigned long long)counts[RP_TF_FALL_TARGET], g_cv.n, g_nbw,
           mirror && g_bw[0].pre, mirror && g_bw[1].pre, g_nup, g_nct, g_ntb);
    CHECK(counts[RP_TF_HIT] == hits && counts[RP_TF_FALL_TRANSFER] == overlap);
    CHECK(counts[RP_TF_FALL_TARGET] == target && !counts[RP_TF_FALL_BUFFER]);
    CHECK(!stats.read_cuts && !stats.other_cuts && (unsigned)g_cv.n == TARGETS - hits && !nvn_unimpl_kinds());
    if (!mirror) CHECK(g_nup == 1 && g_nct == 1 && g_ntb == 1);
    nvn_be_pool_del(g_pmem);
    if (shape == CLEAR_XFER_COPY_OVERLAP) nvn_be_pool_del(g_tmem);
    g_buf_cpu_auto = 0;
}

static void c_delay_clear(void) {
    for (int mode = -1; mode <= 1; mode++) {
        const int on = mode != 0;
        clear_fresh();
        delay_clear = mode;
        stream list = {0};
        q_env(&list);
        tex_t target = mk_tex(630, 0x40000, NVN_FORMAT_RGBA8, 64, 36, 1, 0);
        memset(target.mem, 0x36, target.L.size);
        memset(g_qrt.mem, 0x72, g_qrt.L.size);
        warm_tex_clear_targets(&target, 1, &g_qrt);
        append_tex_clear(&list, &target);
        q_draw(&list);
        put_set_rt(&list, &target, NULL);
        q_draw(&list);
        end(&list);
        const int before = g_gdraws;
        submit1(&list);
        fake_complete(NVN_GPU_DONE_OK);
        printf("delay-clear mode=%d transfers=%d loads=%u/%u\n", mode, g_cv.n,
               g_pd[0].color[0].load, g_pd[1].color[0].load);
        CHECK(g_npd == 2 && g_gdraws == before + 2 && !nvn_unimpl_kinds());
        CHECK(g_pd[0].color[0].load == NVN_GPU_LOAD_LOAD);
        CHECK(g_cv.n == !on && g_pd[1].color[0].load == (on ? NVN_GPU_LOAD_CLEAR : NVN_GPU_LOAD_LOAD));
        if (on) CHECK(g_pd[1].color[0].clear.f[0] == 1.0f);
    }
    delay_clear = 0;
}

static void c_delay_clear_draw_tex(void) {
    const uint32_t prev_caps = g_caps_extra;
    g_caps_extra = NVN_GPU_CAP_DRAW_TEX;
    for (int mode = -1; mode <= 0; mode++) {
        const int on = mode != 0;   // -1 = 未设属性，走 rp_exec.c OP_DRAW_TEX 生产缺省（1）；0 = 显式关对照
        clear_fresh();
        delay_clear = mode;
        g_ndt = 0;
        tex_t target = mk_tex(631, 0x40000, NVN_FORMAT_RGBA8, 64, 36, 1, 0);
        tex_t src = mk_tex(632, 0x80000, NVN_FORMAT_RGBA8, 8, 4, 1, 0);
        samp_par sp = {0};
        memset(target.mem, 0x36, target.L.size);
        memset(src.mem, 0x55, src.L.size);
        memset(g_qrt.mem, 0x72, g_qrt.L.size);
        warm_tex_clear_targets(&target, 1, &g_qrt);
        nvn_be_tex_init(&src);
        nvn_be_set_tex_pool_n(16);
        nvn_be_reg_tex(7, &src, NULL);
        nvn_be_reg_samp(3, &sp);
        stream list = {0};
        put_set_rt(&list, &g_qrt, NULL);
        append_tex_clear(&list, &target);
        put_draw_tex(&list, 7, 3, 0, 0, 8, 4, 0, 0, 8, 4);
        put_set_rt(&list, &target, NULL);
        q_draw(&list);
        end(&list);
        submit1(&list);
        fake_complete(NVN_GPU_DONE_OK);
        CHECK(g_ndt == 1 && g_npd == 2 && !nvn_unimpl_kinds());
        CHECK(g_cv.n == !on && g_pd[1].color[0].load == (on ? NVN_GPU_LOAD_CLEAR : NVN_GPU_LOAD_LOAD));
        if (on) CHECK(g_pd[1].color[0].clear.f[0] == 1.0f);
    }
    g_caps_extra = prev_caps;
    delay_clear = 0;
}

static void begin_clear_target(const tex_t *t, const view_t *v) {
    p_set_rt rt = {.n = 1, .color = {t}};
    if (v) { rt.has_cview[0] = 1; rt.cview[0] = *v; }
    rp_pass_set_rt(&g_fake_cmd, &rt);
    rp_pass_prepare_draw(&g_fake_cmd, 0xf);
    CHECK(rp_pass_begin(&g_fake_cmd));
    rp_pass_note_draw(0);
}

static void c_delay_clear_access(void) {
    enum { ATTACH_OTHER_MIP, READ_OTHER_MIP, READ_TARGET, READ_UNKNOWN, COPY_OTHER_MIP,
           COPY_TARGET, BARRIER, ALIAS_MIP, LIST_END };
    static const enum rp_tex_fold_result outcome[] = {
        RP_TF_HIT, RP_TF_HIT, RP_TF_FALL_READ, RP_TF_FALL_READ, RP_TF_HIT,
        RP_TF_FALL_TRANSFER, RP_TF_FALL_BARRIER, RP_TF_FALL_ALIAS, RP_TF_FALL_END,
    };
    delay_clear = 1;
    for (int k = ATTACH_OTHER_MIP; k <= LIST_END; k++) {
        clear_fresh();
        tex_t target = mk_tex(650, 0, NVN_FORMAT_RGBA8, 128, 72, 2, 0);
        tex_t other = mk_tex(651, 0x40000, NVN_FORMAT_RGBA8, 64, 36, 1, 0);
        tex_t alias = target; alias.serial = 652;
        memset(target.mem, 0x18, target.L.size);
        memset(other.mem, 0x2f, other.L.size);
        warm_tex_clear_targets(&target, 1, &other);
        view_t base = {.set_levels = 1, .nlevels = 1}, mip = base;
        mip.base_level = 1;
        const p_clear_tex clear = {.tex = &target, .view = mip, .has_view = 1,
            .r = {0, 0, 0, 64, 36, 1}, .mask = 0xf, .value_type = CLEAR_TEX_FLOAT,
            .c.f = {1, 0, 0, 1}};
        nvn_be_sub_begin();
        rp_op_clear_tex(&g_fake_cmd, &clear, NULL);
        CHECK(rp_tex_clear_active == 1 && g_cv.n == 0);
        if (k == ATTACH_OTHER_MIP) begin_clear_target(&target, &base);
        else begin_clear_target(&other, NULL);
        CHECK(rp_tex_clear_active == 1 && g_cv.n == 0 && g_pd[0].color[0].load == NVN_GPU_LOAD_LOAD);

        if (k >= READ_OTHER_MIP && k <= READ_UNKNOWN) {
            nvn_gpu_view v = rp_view_for(&target, k == READ_TARGET ? &mip : &base, &g_fake_cmd);
            CHECK(v != NULL);
            rp_pass_land_reads(&g_fake_cmd, &(rp_pass_read){.tex = nvn_gpu_view_texture(v),
                .view = k == READ_UNKNOWN ? NULL : v}, 1);
        } else if (k == COPY_OTHER_MIP || k == COPY_TARGET) {
            rp_pass_flush_copy(&g_fake_cmd);
            const p_copy_t2t copy = {.src = &target, .dst = &other,
                .has_sv = 1, .sv = k == COPY_TARGET ? mip : base,
                .sr = {0, 0, 0, 8, 8, 1}, .dr = {0, 0, 0, 8, 8, 1},
            };
            g_clear_at_copy = 0;
            rp_op_copy_t2t(&g_fake_cmd, &copy, NULL);
            CHECK(g_clear_at_copy == (k == COPY_TARGET));
        } else if (k == BARRIER) {
            rp_pass_barrier(NVN_BARRIER_ORDER_FRAGMENTS_BIT);
            CHECK(g_cv.n == 1 && g_cv.npd == 1 && !rp_pass_is_open());
        } else if (k == ALIAS_MIP) {
            begin_clear_target(&alias, &base);
        } else if (k == LIST_END) {
            stream tail = {0}; end(&tail); nvn_be_exec(tail.b);
        }

        const int hit = outcome[k] == RP_TF_HIT;
        CHECK(rp_tex_clear_active == hit && g_cv.n == !hit);
        if (k != LIST_END) begin_clear_target(&target, &mip);
        nvn_be_sub_commit();
        fake_complete(NVN_GPU_DONE_OK);
        CHECK(!rp_tex_clear_active && !nvn_unimpl_kinds());
        CHECK(g_cv.n == !hit);
        CHECK(k == LIST_END || g_pd[g_npd - 1].color[0].load == (hit ? NVN_GPU_LOAD_CLEAR : NVN_GPU_LOAD_LOAD));
        struct rp_tex_fold_stats stats;
        rp_tex_fold_stats_take(&stats);
        CHECK(stats.counts[outcome[k]] == 1 && stats.delayed == 1 && stats.crossed_passes == 1);
        CHECK(stats.delayed_hit == (uint64_t)hit && stats.delayed_fallback == (uint64_t)!hit);
        CHECK(stats.read_cuts == (uint64_t)(k == READ_TARGET || k == READ_UNKNOWN));
        printf("delay-clear access=%d hit=%d transfers=%d passes=%d\n", k, hit, g_cv.n, g_npd);
    }
    delay_clear = 0;
}

static void c_delay_clear_multiple(void) {
    clear_fresh();
    delay_clear = 1;
    tex_t targets[3];
    for (int i = 0; i < 3; i++) {
        targets[i] = mk_tex(660 + i, 0x10000 * i, NVN_FORMAT_RGBA8, 64, 36, 1, 0);
        memset(targets[i].mem, 0x33, targets[i].L.size);
    }
    tex_t other = mk_tex(663, 0x40000, NVN_FORMAT_RGBA8, 64, 36, 1, 0);
    memset(other.mem, 0x77, other.L.size);
    warm_tex_clear_targets(targets, 3, &other);
    nvn_be_sub_begin();
    for (int i = 0; i < 3; i++) {
        p_clear_tex clear = {.tex = &targets[i], .r = {0, 0, 0, 64, 36, 1},
            .mask = 0xf, .value_type = CLEAR_TEX_FLOAT, .c.f = {0, 0, 0, 1}};
        clear.c.f[i] = 1.0f;
        rp_op_clear_tex(&g_fake_cmd, &clear, NULL);
    }
    begin_clear_target(&other, NULL);
    CHECK(rp_tex_clear_active == 3 && g_cv.n == 0);
    CHECK(rp_pass_parked() == 3);   // 普通附件清除表为空时仍须报告独立挂起的 ClearTexture。
    begin_clear_target(&targets[1], NULL);
    CHECK(rp_tex_clear_active == 2 && g_pd[1].color[0].clear.f[1] == 1.0f && g_cv.n == 0);
    nvn_gpu_view a = rp_view_for(&targets[0], NULL, &g_fake_cmd);
    CHECK(a != NULL);
    rp_pass_land_reads(&g_fake_cmd, &(rp_pass_read){.tex = nvn_gpu_view_texture(a), .view = a}, 1);
    CHECK(rp_tex_clear_active == 1 && g_cv.n == 1 && g_cv.f[0] == 1.0f);
    begin_clear_target(&targets[2], NULL);
    CHECK(!rp_tex_clear_active && g_pd[2].color[0].clear.f[2] == 1.0f);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    struct rp_tex_fold_stats stats;
    rp_tex_fold_stats_take(&stats);
    CHECK(g_npd == 3 && g_cv.n == 1 && !nvn_unimpl_kinds());
    CHECK(stats.delayed == 3 && stats.delayed_hit == 2 && stats.delayed_fallback == 1 &&
          stats.crossed_passes == 2 && stats.read_cuts == 1);
    delay_clear = 0;
}

int main(void) {
    c_delay_clear();
    c_delay_clear_draw_tex();
    c_delay_clear_access();
    c_delay_clear_multiple();
    c_clear_barrier();
    c_clear_capacity();
    c_clear_color_order();
    for (enum clear_xfer_case shape = CLEAR_XFER_MIRROR; shape <= CLEAR_XFER_PAGE_OVERLAP; shape++)
        c_clear_xfer(shape);
    hide_fold_cap = 0;
    t_clear_tex_fold();
    test_deferred_clear_first_attachment();
    test_whole_and_order(); test_partial(); test_empty_and_bounds(); test_levels_layers_and_types();
    pass_fresh();
    printf("%s t_nvn_clear_tex：%d 项断言，%d 项失败\n", g_fail ? "✗" : "✓", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
