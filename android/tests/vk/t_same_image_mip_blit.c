// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 真实 CopyTextureToTexture 回放：同图不同 mip / 层的缩放、异图对照与同子资源拒绝。
#define main backend_fixture_main
#include "t_backend_vk.c"
#undef main
#include "nvn_tex.h"
#include "rp_exec.h"
#include "rp_res.h"
#include "replay_pre_cmd_fixture.h"
void rp_draw_stats(uint64_t *draws, uint64_t *skips) { if (draws) *draws = 0; if (skips) *skips = 0; }   // rp_res.c 的写时间戳读它（rp_exec.c 不进本夹具）

int rp_tm_on;
static nvn_gpu_cmd active;
static uint64_t fence_signal;
enum { POOL_STRIDE = 65536, SOURCE_SIDE = 8, RECT_SIDE = 2 };
static uint8_t storage[4 * POOL_STRIDE];
static pool_t pool = {.mem = storage, .size = sizeof storage, .flags = NVN_MEMORY_POOL_FLAGS_CPU_CACHED};

int rp_perf_active = 1;   // 宿主替身：打开 rp_perf_add 的内联门
void rp_perf_add_slow(int index, uint64_t value) { (void)index; (void)value; }
uint64_t rp_seg_serial(void) { return fence_signal + 1; }
uint64_t rp_sub_serial(void) { return fence_signal + 1; }
uint64_t rp_sub_fence(void) { return fence_signal + 1; }
int rp_fence_done(uint64_t value) { return nvn_gpu_fence_done() >= value; }
int rp_occl_want(void) { return 0; }
void rp_occl_pass_opened(int declared) { (void)declared; }
void rp_occl_pass_closed(void) {}
void rp_occl_pause(nvn_gpu_cmd c) { (void)c; }
nvn_gpu_cmd rp_xfer_cmd(uint64_t *last_sub) { *last_sub = rp_sub_serial(); return active; }

static tex_t make_mip_tex(unsigned id, unsigned side, unsigned levels, int array) {
    tex_t t = {0};
    t.d.target = array ? NVN_TEXTURE_TARGET_2D_ARRAY : NVN_TEXTURE_TARGET_2D;
    t.d.format = NVN_FORMAT_RGBA8;
    t.d.width = t.d.height = side;
    t.d.depth = array ? 2 : 1;
    t.d.levels = levels;
    t.serial = id;
    t.pool = &pool;
    t.off = (id - 1) * POOL_STRIDE;
    t.mem = storage + t.off;
    t.has_layout = 1;
    nvn_tex_layout(&t.d, &t.L);
    return t;
}

static void run_case(const char *name, unsigned src_id, unsigned dst_id, int array, int reject) {
    const int same = src_id == dst_id;
    const unsigned dst_level = same && !array && !reject ? 1 : 0;
    const unsigned dst_layer = array ? 1 : 0;
    const unsigned dst_side = array || reject ? SOURCE_SIDE : SOURCE_SIDE / 2;
    const uint8_t colors[4][4] = {{17, 39, 105, 129}, {45, 85, 203, 252},
                                   {129, 41, 37, 94}, {201, 152, 14, 211}};
    const uint8_t sentinel[4] = {3, 59, 73, 107};
    uint8_t source_pixels[SOURCE_SIDE * SOURCE_SIDE][4], target_pixels[SOURCE_SIDE * SOURCE_SIDE][4];
    for (unsigned y = 0; y < SOURCE_SIDE; y++) for (unsigned x = 0; x < SOURCE_SIDE; x++)
        memcpy(source_pixels[y * SOURCE_SIDE + x], colors[(x >= 4) + 2 * (y >= 4)], 4);
    for (unsigned i = 0; i < dst_side * dst_side; i++) memcpy(target_pixels[i], sentinel, 4);

    tex_t src = make_mip_tex(src_id, SOURCE_SIDE, dst_level + 1, array);
    tex_t other = make_mip_tex(dst_id, dst_side, 1, 0);
    const tex_t *dst = same ? &src : &other;
    active = begin_cmd();
    if (!active) return;
    nvn_gpu_tex gs = rp_tex_resolve_plain(&src, active);
    nvn_gpu_tex gd = rp_tex_resolve_plain(dst, active);
    CHECK(gs && gd && (gs == gd) == same, "%s backing identity", name);
    if (!gs || !gd) goto abort;
    nvn_gpu_tex_upload(active, gs, 0, 0, NULL, source_pixels, SOURCE_SIDE * 4, sizeof source_pixels);
    rp_tex_mark_gpu_written(&src);
    if (!reject) {
        nvn_gpu_tex_upload(active, gd, dst_level, dst_layer, NULL, target_pixels, dst_side * 4, dst_side * dst_side * 4);
        rp_tex_mark_gpu_written(dst);
    }

    const p_copy_t2t op = {
        .src = &src, .dst = dst, .has_dv = 1,
        .dv = {.set_levels = 1, .base_level = dst_level, .nlevels = 1,
               .set_layers = 1, .min_layer = dst_layer, .nlayers = 1},
        .sr = {0, 0, 0, SOURCE_SIDE, SOURCE_SIDE, 1}, .dr = {1, 1, 0, RECT_SIDE, RECT_SIDE, 1},
    };
    rp_op_copy_t2t(active, &op, &op);

    nvn_gpu_buf rb_src = NULL, rb_dst = NULL;
    if (!reject) {
        rb_src = make_buf(sizeof source_pixels, NVN_GPU_MEM_SHARED, NULL);
        rb_dst = make_buf(dst_side * dst_side * 4, NVN_GPU_MEM_SHARED, NULL);
        if (!rb_src || !rb_dst) {
            nvn_gpu_buf_release(rb_dst, NULL, NULL);
            nvn_gpu_buf_release(rb_src, NULL, NULL);
            goto abort;
        }
        nvn_gpu_copy_tex_buf(active, gs, 0, 0, NULL, rb_src, 0, SOURCE_SIDE * 4, sizeof source_pixels);
        nvn_gpu_copy_tex_buf(active, gd, dst_level, dst_layer, NULL, rb_dst, 0, dst_side * 4, dst_side * dst_side * 4);
    }
    nvn_gpu_err error = {0};
    const uint64_t fence = ++fence_signal;
    nvn_gpu_rc status = nvn_gpu_cmd_commit(active, fence, on_done, NULL, &error);
    active = NULL;
    if (reject) {
        CHECK(status.code == NVN_GPU_E_UNSUPPORTED && strstr(error.why, "同子资源"), "%s rc=%d %s", name, status.code, error.why);
        printf("SAME-IMAGE %s rc=%d %s\n", name, status.code, error.why);
        return;
    }
    if (OK(status)) status = nvn_gpu_fence_wait(fence, S2A_TEST_FENCE_NS, &error);
    CHECK(OK(status), "%s submit/wait rc=%d %s", name, status.code, error.why);
    if (OK(status)) {
        const uint8_t *sp = buf_cpu(rb_src), *dp = buf_cpu(rb_dst);
        unsigned source_bad = 0, inside_bad = 0, outside_bad = 0;
        for (unsigned i = 0; i < SOURCE_SIDE * SOURCE_SIDE; i++)
            source_bad += memcmp(sp + 4 * i, source_pixels[i], 4) != 0;
        for (unsigned y = 0; y < dst_side; y++) for (unsigned x = 0; x < dst_side; x++) {
            const uint8_t *p = dp + 4 * (y * dst_side + x);
            if (x >= 1 && x <= RECT_SIDE && y >= 1 && y <= RECT_SIDE)
                inside_bad += memcmp(p, colors[(x - 1) + 2 * (y - 1)], 4) != 0;
            else
                outside_bad += memcmp(p, sentinel, 4) != 0;
        }
        const unsigned outside = dst_side * dst_side - RECT_SIDE * RECT_SIDE;
        printf("SAME-IMAGE %s source=%u/64 inside=%u/4 outside=%u/%u\n", name, 64 - source_bad,
               4 - inside_bad, outside - outside_bad, outside);
        CHECK(!source_bad && !inside_bad && !outside_bad, "%s pixel mismatch", name);
    }
    nvn_gpu_buf_release(rb_dst, NULL, NULL);
    nvn_gpu_buf_release(rb_src, NULL, NULL);
    return;
abort:
    nvn_gpu_cmd_abort(active);
    active = NULL;
}

int main(int argc, char **argv) {
    const int reject = argc == 2 && !strcmp(argv[1], "--reject-overlap");
    if (argc != 1 && !reject) return 64;
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) { fprintf(stderr, "device: %s\n", why); return 2; }
    printf("device: %s (%s)\n", g_dev.properties.deviceName, g_dev.driver_name);
    g_desc = (nvn_gpu_open_desc){.host_device = &g_dev, .app_label = "same-image-mip-blit"};
    if (!open_backend()) return 2;
    if (reject) {
        run_case("same-subresource", 1, 1, 0, 1);
    } else {
        run_case("different-image", 1, 2, 0, 0);
        run_case("different-mip", 3, 3, 0, 0);
        run_case("different-layer", 4, 4, 1, 0);
    }
    rp_res_reset();
    nvn_gpu_err error = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &error)), "close: %s", error.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy device");
    printf("same-image-mip-blit: failures=%d\n", g_fail);
    return g_fail ? 1 : 0;
}
