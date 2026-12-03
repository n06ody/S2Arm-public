// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Downsample（DM_COPY_RESOLVE）端到端契约测试（rp_op_copy_t2t + 真实 Vulkan 1.1 + VVL + SyncVal）：
// 1. 1x 红蓝不对称颜色换格式（RGBA8 与 BGRA8／sRGB 双向）像素精确读回；
// 2. D32F / D16 / D24 4x MSAA -> 1x 精确读回，sample 0 深度与其他样本不同；
// 3. 异尺寸角裁切 4x MSAA -> 1x（8x8 -> 4x4 颜色与 D32F 深度）；
// 4. 不支持边缘组合（整数 MSAA / D24S8 MSAA / 放大 MSAA / 跨格式 MSAA / 1x->4x / 整数 1x 换格式）显式记账拒收。
// 5. 退回的 16 位打包源走真实颜色拷贝：偏移区域、缩放/镜像、线性过滤及错误通道负控。
#define main backend_fixture_main
#include "t_backend_vk.c"
#undef main
#include "nvn_deswizzle.h"
#include "nvn_mtl.h"
#include "nvn_tex.h"
#include "rp_exec.h"
#include "rp_res.h"
#include <math.h>

int rp_tm_on;
static nvn_gpu_cmd active;
static uint64_t fence_signal;
static int g_skip_for_neg;
static int g_wrong_packed_channels;

// Record the attachment description of the actual render pass begun by a copy.
static int check_copy_loads;
static struct { VkRenderPass pass; VkAttachmentLoadOp load, stencil_load; } observed_pass[256];
static unsigned observed_count, begin_count;
static VkAttachmentLoadOp last_load, last_stencil_load;
static pthread_mutex_t trace_mu = PTHREAD_MUTEX_INITIALIZER;

extern void nvn_gpu_vk_test_copy_pass_drain(void);

extern __typeof__(vkCreateRenderPass) __real_vkCreateRenderPass;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo *ci,
        const VkAllocationCallbacks *allocator, VkRenderPass *out) {
    VkResult result = __real_vkCreateRenderPass(device, ci, allocator, out);
    if (check_copy_loads && result == VK_SUCCESS && ci->attachmentCount == 1) {
        pthread_mutex_lock(&trace_mu);
        unsigned i = 0;
        while (i < observed_count && observed_pass[i].pass != *out) i++;
        if (i == sizeof observed_pass / sizeof *observed_pass) abort();
        observed_pass[i].pass = *out;
        observed_pass[i].load = ci->pAttachments[0].loadOp;
        observed_pass[i].stencil_load = ci->pAttachments[0].stencilLoadOp;
        if (i == observed_count) observed_count++;
        pthread_mutex_unlock(&trace_mu);
    }
    return result;
}

static PFN_vkCmdBeginRenderPass driver_begin_pass;
static VKAPI_ATTR void VKAPI_CALL trace_begin_pass(VkCommandBuffer cmd, const VkRenderPassBeginInfo *bi,
                                                       VkSubpassContents contents) {
    if (check_copy_loads) {
        pthread_mutex_lock(&trace_mu);
        last_load = last_stencil_load = VK_ATTACHMENT_LOAD_OP_MAX_ENUM;
        for (unsigned i = 0; i < observed_count; i++) {
            if (observed_pass[i].pass != bi->renderPass) continue;
            last_load = observed_pass[i].load;
            last_stencil_load = observed_pass[i].stencil_load;
            break;
        }
        begin_count++;
        pthread_mutex_unlock(&trace_mu);
    }
    driver_begin_pass(cmd, bi, contents);
}

// DQ resolves command-buffer entry points through the device dispatch table even
// with threaded recording off. Forward to the same validated device entry point.
extern __typeof__(vkGetDeviceProcAddr) __real_vkGetDeviceProcAddr;
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice device, const char *name) {
    PFN_vkVoidFunction fn = __real_vkGetDeviceProcAddr(device, name);
    if (check_copy_loads && fn && !strcmp(name, "vkCmdBeginRenderPass")) {
        driver_begin_pass = (PFN_vkCmdBeginRenderPass)fn;
        return (PFN_vkVoidFunction)trace_begin_pass;
    }
    return fn;
}

static unsigned before_copy(void) {
    if (check_copy_loads) nvn_gpu_vk_test_copy_pass_drain();
    return check_copy_loads ? begin_count : 0;
}

static void check_copy_pass(const char *label, unsigned before, int has_pass, int full, int stencil) {
    nvn_gpu_vk_test_copy_pass_drain();
    const VkAttachmentLoadOp want = full ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
    printf("COPY-LOAD %s whole=%d passes=%u load=%d stencil=%d expected=%d\n", label, full,
           begin_count - before, has_pass ? (int)last_load : -1, stencil ? (int)last_stencil_load : -1,
           has_pass ? (int)want : -1);
    CHECK(begin_count - before == (unsigned)has_pass && (!has_pass || last_load == want) &&
          (!stencil || last_stencil_load == want),
          "%s attachment load: passes=%u actual=%d stencil=%d expected=%d", label, begin_count - before,
          (int)last_load, (int)last_stencil_load, (int)want);
}

static void trace_depth_stencil_blit(nvn_gpu_cmd cmd, nvn_gpu_view src, const NVNcopyRegion *sr,
                                     nvn_gpu_view dst, const NVNcopyRegion *dr, int full) {
    const unsigned before = before_copy();
    nvn_gpu_blit(cmd, src, sr, dst, dr, 0);
    check_copy_pass("depth-stencil", before, 1, full, 1);
}

#define GPU(call) CHECK(OK(call), "depth/stencil fixture: %s", err.why)
#include "depth_blit_test.h"
#undef GPU

extern __typeof__(vkCreateImageView) __real_vkCreateImageView;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateImageView(VkDevice device, const VkImageViewCreateInfo *info,
                                                        const VkAllocationCallbacks *allocator, VkImageView *out) {
    if (g_wrong_packed_channels && info->subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT &&
        (info->components.r || info->components.g || info->components.b || info->components.a)) {
        VkImageViewCreateInfo wrong = *info;
        wrong.components.r = info->components.b ? info->components.b : VK_COMPONENT_SWIZZLE_B;
        wrong.components.b = info->components.r ? info->components.r : VK_COMPONENT_SWIZZLE_R;
        return __real_vkCreateImageView(device, &wrong, allocator, out);
    }
    return __real_vkCreateImageView(device, info, allocator, out);
}

void rp_perf_add(int index, uint64_t value) { (void)index; (void)value; }
uint64_t rp_seg_serial(void) { return 1; }
uint64_t rp_sub_serial(void) { return 1; }
uint64_t rp_sub_fence(void) { return fence_signal + 1; }
int rp_fence_done(uint64_t value) { return nvn_gpu_fence_done() >= value; }
int rp_occl_want(void) { return 0; }
void rp_occl_pass_opened(int declared) { (void)declared; }
void rp_occl_pass_closed(void) {}
void rp_occl_pause(nvn_gpu_cmd c) { (void)c; }
nvn_gpu_cmd rp_xfer_cmd(uint64_t *last_sub) { *last_sub = rp_sub_serial(); return active; }
static pthread_mutex_t submit_mu = PTHREAD_MUTEX_INITIALIZER;
void nvn_hle_submit_lock(void) { pthread_mutex_lock(&submit_mu); }
void nvn_hle_submit_unlock(void) { pthread_mutex_unlock(&submit_mu); }
uint64_t nvn_be_last_fence(void) { return fence_signal; }
int rp_in_submit(void) { return active != NULL; }
nvn_gpu_cmd rp_side_begin(const char *label) { (void)label; return begin_cmd(); }
uint64_t rp_side_commit(nvn_gpu_cmd cmd) {
    nvn_gpu_err err = {0};
    const uint64_t fence = ++fence_signal;
    const nvn_gpu_rc rc = nvn_gpu_cmd_commit(cmd, fence, on_done, NULL, &err);
    CHECK(OK(rc), "downsample submit: %s", err.why);
    return OK(rc) ? fence : 0;
}

enum { POOL_STRIDE = 65536, MAX_TEX = 41 };
static uint8_t storage[MAX_TEX * POOL_STRIDE];
static pool_t pool = {.mem = storage, .size = sizeof storage, .flags = NVN_MEMORY_POOL_FLAGS_CPU_CACHED};

static tex_t make_guest_tex(uint64_t id, int fmt, int w, int h, int samples) {
    tex_t t = {0};
    t.d.target = samples > 1 ? NVN_TEXTURE_TARGET_2D_MULTISAMPLE : NVN_TEXTURE_TARGET_2D;
    t.d.format = fmt;
    t.d.width = w;
    t.d.height = h;
    t.d.depth = 1;
    t.d.levels = 1;
    t.d.samples = samples > 1 ? samples : 0;
    t.serial = id;
    t.pool = &pool;
    t.off = (id - 1) * POOL_STRIDE;
    t.mem = storage + (id - 1) * POOL_STRIDE;
    t.has_layout = 1;
    nvn_tex_layout(&t.d, &t.L);
    return t;
}

static void clear_color_rt(const tex_t *t, float r, float g, float b, float a) {
    p_set_rt rt = {.n = 1, .color = {t}};
    rp_pass_set_rt(active, &rt);
    const p_clear_color cc = {.index = 0, .mask = 15, .rgba = {r, g, b, a}};
    rp_pass_clear_color(active, &cc, NULL);
    rp_pass_flush(active);
}

static void do_downsample(const tex_t *src, const tex_t *dst) {
    p_copy_t2t op = {0};
    op.src = src;
    op.dst = dst;
    op.flags = (int32_t)DM_COPY_RESOLVE;
    op.sr = (NVNcopyRegion){0, 0, 0, src->d.width, src->d.height, 1};
    op.dr = (NVNcopyRegion){0, 0, 0, dst->d.width, dst->d.height, 1};
    const unsigned before = before_copy();
    rp_op_copy_t2t(active, &op, &op);
    if (check_copy_loads && src->d.format == NVN_FORMAT_DEPTH32F && src->d.samples == 4)
        check_copy_pass("D32F sample0", before, 1, 1, 0);
}

static void readback_tex(const tex_t *t, nvn_gpu_buf out, uint64_t row_bytes, uint64_t image_bytes) {
    nvn_gpu_tex gt = rp_tex_resolve_plain(t, active);
    CHECK(gt != NULL, "resolve tex %llu for readback", (unsigned long long)t->serial);
    if (gt) nvn_gpu_copy_tex_buf(active, gt, 0, 0, NULL, out, 0, row_bytes, image_bytes);
}

static void commit_and_wait(void) {
    nvn_gpu_err err = {0};
    const uint64_t f = rp_side_commit(active);
    CHECK(f && OK(nvn_gpu_fence_wait(f, 5000000000ull, &err)), "wait fence %llu: %s", (unsigned long long)f, err.why);
    active = begin_cmd();
}

static void test_1x_color_format_convert(void) {
    tex_t t_rgba = make_guest_tex(1, NVN_FORMAT_RGBA8, 4, 4, 1);
    tex_t t_bgra = make_guest_tex(2, NVN_FORMAT_BGRA8, 4, 4, 1);
    tex_t t_back = make_guest_tex(3, NVN_FORMAT_RGBA8, 4, 4, 1);
    tex_t t_lin  = make_guest_tex(4, NVN_FORMAT_RGBA8, 4, 4, 1);
    tex_t t_srgb = make_guest_tex(5, NVN_FORMAT_RGBA8_SRGB, 4, 4, 1);
    tex_t t_srgb_back = make_guest_tex(25, NVN_FORMAT_RGBA8, 4, 4, 1);

    // 红蓝不对称色：R=220, G=60, B=30, A=255；目标先清黑防止误过。
    clear_color_rt(&t_rgba, 220.0f / 255.0f, 60.0f / 255.0f, 30.0f / 255.0f, 1.0f);
    clear_color_rt(&t_bgra, 0.0f, 0.0f, 0.0f, 0.0f);
    clear_color_rt(&t_back, 0.0f, 0.0f, 0.0f, 0.0f);
    clear_color_rt(&t_lin, 132.0f / 255.0f, 130.0f / 255.0f, 132.0f / 255.0f, 1.0f);
    clear_color_rt(&t_srgb, 0.0f, 0.0f, 0.0f, 0.0f);

    if (!g_skip_for_neg) {
        do_downsample(&t_rgba, &t_bgra);
        do_downsample(&t_bgra, &t_back);
        do_downsample(&t_lin, &t_srgb);
        clear_color_rt(&t_srgb_back, 0.0f, 0.0f, 0.0f, 0.0f);
        do_downsample(&t_srgb, &t_srgb_back);
    }

    nvn_gpu_buf rb_bgra = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rb_back = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rb_srgb = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
    readback_tex(&t_bgra, rb_bgra, 16, 64);
    readback_tex(&t_back, rb_back, 16, 64);
    readback_tex(&t_srgb, rb_srgb, 16, 64);
    nvn_gpu_buf rb_srgb_back = NULL;
    if (!g_skip_for_neg) {
        rb_srgb_back = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
        readback_tex(&t_srgb_back, rb_srgb_back, 16, 64);
    }
    commit_and_wait();

    const uint8_t *bg = buf_cpu(rb_bgra), *bk = buf_cpu(rb_back), *sr = buf_cpu(rb_srgb);
    unsigned bad_bg = 0, bad_bk = 0, bad_sr = 0;
    for (unsigned i = 0; i < 16; i++) {
        // BGRA8 原始字节序为 [B, G, R, A] = [30, 60, 220, 255]
        if (abs((int)bg[i * 4 + 0] - 30) > 1 || abs((int)bg[i * 4 + 1] - 60) > 1 ||
            abs((int)bg[i * 4 + 2] - 220) > 1 || bg[i * 4 + 3] != 255) bad_bg++;
        // RGBA8 原始字节序为 [R, G, B, A] = [220, 60, 30, 255]
        if (abs((int)bk[i * 4 + 0] - 220) > 1 || abs((int)bk[i * 4 + 1] - 60) > 1 ||
            abs((int)bk[i * 4 + 2] - 30) > 1 || bk[i * 4 + 3] != 255) bad_bk++;
        // 线性 0.5176 -> sRGB 编码 ~190（允许 +/-2）
        if (abs((int)sr[i * 4 + 0] - 190) > 2 || abs((int)sr[i * 4 + 1] - 189) > 2 ||
            abs((int)sr[i * 4 + 2] - 190) > 2 || sr[i * 4 + 3] != 255) bad_sr++;
    }
    CHECK(bad_bg == 0, "1x RGBA8->BGRA8 downsample mismatch=%u first=%u,%u,%u,%u (want 30,60,220,255)",
          bad_bg, bg[0], bg[1], bg[2], bg[3]);
    CHECK(bad_bk == 0, "1x BGRA8->RGBA8 downsample mismatch=%u first=%u,%u,%u,%u (want 220,60,30,255)",
          bad_bk, bk[0], bk[1], bk[2], bk[3]);
    CHECK(bad_sr == 0, "1x RGBA8->RGBA8_SRGB downsample mismatch=%u first=%u,%u,%u,%u (want ~190,189,190,255)",
          bad_sr, sr[0], sr[1], sr[2], sr[3]);
    printf("DS-1X-COLOR bgra=%u,%u,%u,%u back=%u,%u,%u,%u srgb=%u,%u,%u,%u\n",
           bg[0], bg[1], bg[2], bg[3], bk[0], bk[1], bk[2], bk[3], sr[0], sr[1], sr[2], sr[3]);

    nvn_gpu_buf_release(rb_bgra, NULL, NULL);
    nvn_gpu_buf_release(rb_back, NULL, NULL);
    nvn_gpu_buf_release(rb_srgb, NULL, NULL);
    if (rb_srgb_back) {
        const uint8_t *pixels = buf_cpu(rb_srgb_back);
        unsigned bad = 0;
        for (unsigned i = 0; i < 16; i++, pixels += 4)
            if (abs((int)pixels[0] - 132) > 1 || abs((int)pixels[1] - 130) > 1 ||
                abs((int)pixels[2] - 132) > 1 || pixels[3] != 255) bad++;
        const uint8_t *first = buf_cpu(rb_srgb_back);
        CHECK(!bad, "1x RGBA8_SRGB->RGBA8 downsample mismatch=%u", bad);
        printf("DS-1X-SRGB-BACK rgba=%u,%u,%u,%u pixels=%u/16\n",
               first[0], first[1], first[2], first[3], 16-bad);
        nvn_gpu_buf_release(rb_srgb_back, NULL, NULL);
    }
}

// Guest little-endian layouts, independent of the Vulkan format or view swizzle.
static const struct { int format; const char *name; unsigned shift[4], bits[4]; } packed_sources[] = {
    {NVN_FORMAT_RGBA4,  "RGBA4",  {0, 4,  8, 12}, {4, 4, 4, 4}},
    {NVN_FORMAT_RGB5,   "RGB5",   {0, 5, 10, 15}, {5, 5, 5, 0}},
    {NVN_FORMAT_RGB5A1, "RGB5A1", {0, 5, 10, 15}, {5, 5, 5, 1}},
    {NVN_FORMAT_RGB565, "RGB565", {0, 5, 11,  0}, {5, 6, 5, 0}},
    {NVN_FORMAT_A1BGR5, "A1BGR5", {11, 6, 1,  0}, {5, 5, 5, 1}},
};

static void test_packed16_blit(void) {
    enum { EDGE = 6, SOURCE_COUNT = sizeof packed_sources / sizeof packed_sources[0] };
    const uint8_t fields[4][4] = {{1, 3, 7, 0}, {4, 11, 13, 1}, {8, 9, 5, 2}, {10, 2, 14, 3}};
    const uint8_t sentinel[4] = {7, 33, 61, 129};
    const unsigned weights[4] = {0, 1, 3, 4};  // Linear 2 -> 4 with edge clamp, in quarters.
    const uint32_t saved_mask = nvn_vk_format_p16_fallback();
    nvn_vk_format_set_p16_fallback(0xffu);
    for (unsigned i = 0; i < SOURCE_COUNT + 3; i++) {
        const int native = i == SOURCE_COUNT + 2;
        const int linear = i == SOURCE_COUNT + 1;
        const int mirror = i == SOURCE_COUNT;
        const int whole = check_copy_loads && i == 0;
        const unsigned side = whole ? EDGE : (linear || mirror) ? 4 : 2;
        const unsigned origin = whole ? 0 : 1;
        const unsigned source = i < SOURCE_COUNT ? i : 0;
        const char *name = native ? "native-BGRA8" : linear ? "linear" : mirror ? "nearest-mirror" : packed_sources[source].name;
        tex_t src = make_guest_tex(26 + i * 2, native ? NVN_FORMAT_BGRA8 : packed_sources[source].format, 2, 2, 1);
        tex_t dst = make_guest_tex(27 + i * 2, NVN_FORMAT_RGBA8, EDGE, EDGE, 1);
        src.set_swz = 1;  // R/B exchange in guest texture state must not affect this copy.
        src.swz = 4 | (3 << 3) | (2 << 6) | (5 << 9);
        uint16_t packed[4] = {0};
        uint8_t expected[4][4], bgra[4][4];
        for (unsigned px = 0; px < 4; px++) {
            for (unsigned channel = 0; channel < 4; channel++) {
                const unsigned bits = packed_sources[source].bits[channel];
                const unsigned max = (1u << bits) - 1;
                if (!max) { expected[px][channel] = 255; continue; }
                const unsigned value = channel == 3 ? (fields[px][3] * max + 1) / 3 : fields[px][channel];
                packed[px] |= (uint16_t)(value << packed_sources[source].shift[channel]);
                expected[px][channel] = (uint8_t)((255 * value + max / 2) / max);
            }
            bgra[px][0] = expected[px][2]; bgra[px][1] = expected[px][1];
            bgra[px][2] = expected[px][0]; bgra[px][3] = expected[px][3];
        }
        uint8_t map[4];
        CHECK(nvn_vk_format_chanmap(src.d.format, map) == !native, "packed16 %s route not selected", name);
        nvn_gpu_tex gs = rp_tex_resolve_plain(&src, active);
        CHECK(gs != NULL, "packed16 %s source unavailable", name);
        if (!gs) break;
        nvn_gpu_tex_upload(active, gs, 0, 0, NULL, native ? (const void *)bgra : (const void *)packed,
                           native ? 8 : 4, native ? sizeof bgra : sizeof packed);
        rp_tex_mark_gpu_written(&src);
        clear_color_rt(&dst, sentinel[0] / 255.0f, sentinel[1] / 255.0f,
                       sentinel[2] / 255.0f, sentinel[3] / 255.0f);
        const p_copy_t2t op = {
            .src = &src, .dst = &dst, .sr = {0, 0, 0, 2, 2, 1}, .dr = {origin, origin, 0, side, side, 1},
            .flags = linear ? NVN_COPY_FLAGS_LINEAR_FILTER_BIT : mirror ? NVN_COPY_FLAGS_MIRROR_X_BIT | NVN_COPY_FLAGS_MIRROR_Y_BIT : 0,
        };
        const unsigned before = before_copy();
        rp_op_copy_t2t(active, &op, &op);
        if (check_copy_loads) check_copy_pass(name, before, !native, whole, 0);
        nvn_gpu_buf rb = make_buf(EDGE * EDGE * 4, NVN_GPU_MEM_SHARED, NULL);
        if (!rb) break;
        readback_tex(&dst, rb, EDGE * 4, EDGE * EDGE * 4);
        nvn_gpu_err err = {0};
        const uint64_t fence = ++fence_signal;
        nvn_gpu_rc result = nvn_gpu_cmd_commit(active, fence, on_done, NULL, &err);
        active = NULL;
        if (OK(result)) result = nvn_gpu_fence_wait(fence, 5000000000ull, &err);
        CHECK(OK(result), "packed16 %s replay submit: rc=%d %s", name, result.code, err.why);
        if (!OK(result)) { nvn_gpu_buf_release(rb, NULL, NULL); break; }
        const uint8_t *pixels = buf_cpu(rb);
        unsigned inside_bad = 0, outside_bad = 0;
        for (unsigned y = 0; y < EDGE; y++) for (unsigned x = 0; x < EDGE; x++) {
            const uint8_t *p = pixels + (y * EDGE + x) * 4;
            if (x < origin || x >= origin + side || y < origin || y >= origin + side) {
                outside_bad += memcmp(p, sentinel, sizeof sentinel) != 0;
                continue;
            }
            const unsigned sx = (x - origin) * 2 / side, sy = (y - origin) * 2 / side;
            const unsigned quadrant = sx + 2 * sy;
            unsigned bad = 0;
            for (unsigned channel = 0; channel < 4; channel++) {
                unsigned want = expected[mirror ? (quadrant ^ 3) : quadrant][channel];
                if (linear) {
                    const unsigned wx = weights[x - 1], wy = weights[y - 1];
                    const unsigned top = (4 - wx) * expected[0][channel] + wx * expected[1][channel];
                    const unsigned bot = (4 - wx) * expected[2][channel] + wx * expected[3][channel];
                    want = ((4 - wy) * top + wy * bot + 8) / 16;
                }
                bad |= abs((int)p[channel] - (int)want) > 1;
            }
            inside_bad += bad;
        }
        printf("PACKED16 %s inside=%u/%u outside=%u/%u\n", name, side * side - inside_bad, side * side,
               EDGE * EDGE - side * side - outside_bad, EDGE * EDGE - side * side);
        CHECK(!inside_bad && !outside_bad, "packed16 %s pixels: inside bad=%u outside bad=%u", name, inside_bad, outside_bad);
        nvn_gpu_buf_release(rb, NULL, NULL);
        if (i + 1 < SOURCE_COUNT + 3) active = begin_cmd();
    }
    nvn_vk_format_set_p16_fallback(saved_mask);
}

static void fill_depth_quadrants(const tex_t *t, float d0, float d1, float d2, float d3) {
    nvn_gpu_tex gt = rp_tex_resolve_plain(t, active);
    CHECK(gt != NULL, "resolve depth tex %llu", (unsigned long long)t->serial);
    if (!gt) return;
    nvn_gpu_view dv = make_view(gt);
    nvn_gpu_pass_desc pass = {0};
    pass.w = (uint32_t)t->d.width; pass.h = (uint32_t)t->d.height; pass.layers = 1;
    pass.depth.view = dv; pass.depth.load = NVN_GPU_LOAD_CLEAR; pass.depth.store = NVN_GPU_STORE_STORE;
    pass.clear_depth = d0;
    nvn_gpu_pass_begin(active, &pass);
    const float vals[4] = { d0, d1, d2, d3 };
    const uint32_t hw = (uint32_t)t->d.width / 2, hh = (uint32_t)t->d.height / 2;
    for (unsigned q = 1; q < 4; q++) {
        nvn_gpu_clear cl = {0};
        cl.color = -1; cl.depth = 1; cl.depth_value = vals[q];
        cl.x = (int32_t)((q % 2) * hw); cl.y = (int32_t)((q / 2) * hh); cl.w = hw; cl.h = hh;
        nvn_gpu_clear_rect(active, &cl);
    }
    nvn_gpu_pass_end(active);
    nvn_gpu_view_release(dv);
    rp_tex_mark_gpu_written(t);
}

// 先给全部样本同一个哨兵值，再只写 sample 0 的四个象限。
static void draw_depth_sample0(const tex_t *t, nvn_gpu_shader vs, nvn_gpu_shader fs) {
    nvn_gpu_tex tex = rp_tex_resolve_plain(t, active);
    CHECK(tex != NULL, "resolve multisample depth %#x", t->d.format);
    if (!tex) return;
    nvn_gpu_pipe_desc pd = {0};
    pd.dfmt = (uint32_t)t->d.format;
    pd.samples = 4;
    pd.prim = 4;
    pd.origin_ll = 1;
    pd.poly.mode = NVN_POLYGON_MODE_FILL;
    pd.ds.dt = pd.ds.dw = 1;
    pd.ds.df = NVN_DEPTH_FUNC_ALWAYS;
    pd.st[NVN_GPU_SH_VS].sh = vs;
    pd.st[NVN_GPU_SH_FS].sh = fs;
    nvn_gpu_pipe pipe = NULL;
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err)) && pipe,
          "sample 0 depth pipe %#x: %s", t->d.format, err.why);
    if (!pipe) return;
    nvn_gpu_view view = make_view(tex);
    if (!view) return;
    nvn_gpu_pass_desc pass = {.w = 4, .h = 4, .layers = 1, .clear_depth = 0.9375f};
    pass.depth.view = view;
    pass.depth.load = NVN_GPU_LOAD_CLEAR;
    pass.depth.store = NVN_GPU_STORE_STORE;
    nvn_gpu_pass_begin(active, &pass);
    nvn_gpu_set_pipe(active, pipe);
    nvn_gpu_dyn dyn;
    full_dyn(&dyn);
    dyn.vp[0][2] = dyn.vp[0][3] = 4;
    dyn.sc[2] = dyn.sc[3] = 4;
    dyn.ds = pd.ds;
    dyn.poly = pd.poly;
    nvn_gpu_set_dyn(active, &dyn);
    const nvn_gpu_draw_args draw = {.prim = 4, .count = 3, .instances = 1};
    nvn_gpu_draw(active, &draw);
    nvn_gpu_pass_end(active);
    nvn_gpu_view_release(view);
    rp_tex_mark_gpu_written(t);
}

static void test_msaa_depth_resolve(const char *shader_dir) {
    nvn_gpu_shader vs = load_one_shader(shader_dir, "fullscreen.vert", NVN_GPU_SH_VS, NULL);
    nvn_gpu_shader fs = load_one_shader(shader_dir, "downsample_sample0.frag", NVN_GPU_SH_FS, NULL);
    if (!vs || !fs) {
        if (vs) nvn_gpu_shader_release(vs);
        if (fs) nvn_gpu_shader_release(fs);
        return;
    }
    // 1. D32F 4x MSAA -> 1x (4x4 同尺寸四象限精确深度)
    tex_t d32_ms = make_guest_tex(6, NVN_FORMAT_DEPTH32F, 4, 4, 4);
    tex_t d32_1x = make_guest_tex(7, NVN_FORMAT_DEPTH32F, 4, 4, 1);
    draw_depth_sample0(&d32_ms, vs, fs);
    fill_depth_quadrants(&d32_1x, 0.9375f, 0.9375f, 0.9375f, 0.9375f);
    if (!g_skip_for_neg) do_downsample(&d32_ms, &d32_1x);

    // 2. D16 4x MSAA -> 1x (4x4 单平面 16-bit 深度)
    tex_t d16_ms = make_guest_tex(8, NVN_FORMAT_DEPTH16, 4, 4, 4);
    tex_t d16_1x = make_guest_tex(9, NVN_FORMAT_DEPTH16, 4, 4, 1);
    draw_depth_sample0(&d16_ms, vs, fs);
    fill_depth_quadrants(&d16_1x, 0.9375f, 0.9375f, 0.9375f, 0.9375f);
    do_downsample(&d16_ms, &d16_1x);

    tex_t d24_ms = make_guest_tex(23, NVN_FORMAT_DEPTH24, 4, 4, 4);
    tex_t d24_1x = make_guest_tex(24, NVN_FORMAT_DEPTH24, 4, 4, 1);
    draw_depth_sample0(&d24_ms, vs, fs);
    fill_depth_quadrants(&d24_1x, 0.9375f, 0.9375f, 0.9375f, 0.9375f);
    do_downsample(&d24_ms, &d24_1x);

    // 3. 异尺寸角裁切 MSAA -> 1x：8x8 4x MSAA -> 4x4 1x（颜色 + D32F 深度）
    tex_t c_big = make_guest_tex(10, NVN_FORMAT_RGBA8, 8, 8, 4);
    tex_t c_sml = make_guest_tex(11, NVN_FORMAT_RGBA8, 4, 4, 1);
    {
        // 左上 4x4 清纯红，其余清纯蓝
        nvn_gpu_tex gt = rp_tex_resolve_plain(&c_big, active);
        nvn_gpu_view cv = make_view(gt);
        nvn_gpu_pass_desc pass = {0};
        pass.w = 8; pass.h = 8; pass.layers = 1; pass.ncolor = 1;
        pass.color[0].view = cv; pass.color[0].load = NVN_GPU_LOAD_CLEAR; pass.color[0].store = NVN_GPU_STORE_STORE;
        pass.color[0].clear.f[2] = 1.0f; pass.color[0].clear.f[3] = 1.0f;
        nvn_gpu_pass_begin(active, &pass);
        nvn_gpu_clear cl = {0}; cl.color = 0; cl.color_mask = 0xf;
        cl.value.f[0] = 1.0f; cl.value.f[3] = 1.0f; cl.w = 4; cl.h = 4;
        nvn_gpu_clear_rect(active, &cl);
        nvn_gpu_pass_end(active);
        nvn_gpu_view_release(cv);
        rp_tex_mark_gpu_written(&c_big);
    }
    clear_color_rt(&c_sml, 0.0f, 0.0f, 0.0f, 0.0f);
    do_downsample(&c_big, &c_sml);

    tex_t d_big = make_guest_tex(12, NVN_FORMAT_DEPTH32F, 8, 8, 4);
    tex_t d_sml = make_guest_tex(13, NVN_FORMAT_DEPTH32F, 4, 4, 1);
    fill_depth_quadrants(&d_big, 0.25f, 0.75f, 0.75f, 0.75f);
    fill_depth_quadrants(&d_sml, 0.9375f, 0.9375f, 0.9375f, 0.9375f);
    do_downsample(&d_big, &d_sml);

    nvn_gpu_buf rb_d32 = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rb_d16 = make_buf(32, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rb_d24 = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rb_csml = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rb_dsml = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
    readback_tex(&d32_1x, rb_d32, 16, 64);
    readback_tex(&d16_1x, rb_d16, 8, 32);
    readback_tex(&d24_1x, rb_d24, 16, 64);
    readback_tex(&c_sml, rb_csml, 16, 64);
    readback_tex(&d_sml, rb_dsml, 16, 64);
    commit_and_wait();

    const float *fd32 = (const float *)(const void *)buf_cpu(rb_d32);
    const uint16_t *ud16 = (const uint16_t *)(const void *)buf_cpu(rb_d16);
    const uint32_t *ud24 = (const uint32_t *)(const void *)buf_cpu(rb_d24);
    const uint8_t *pcs = buf_cpu(rb_csml);
    const float *fds = (const float *)(const void *)buf_cpu(rb_dsml);
    const float exp32[4] = { 0.125f, 0.375f, 0.625f, 0.875f };
    unsigned bad32 = 0, bad16 = 0, bad24 = 0, badcs = 0, badds = 0;
    for (unsigned y = 0; y < 4; y++) {
        for (unsigned x = 0; x < 4; x++) {
            unsigned i = y * 4 + x;
            unsigned q = (y / 2) * 2 + (x / 2);
            if (fabsf(fd32[i] - exp32[q]) > 1e-5f) bad32++;
            if (fabsf((float)ud16[i] / 65535.0f - exp32[q]) > 1e-3f) bad16++;
            if (fabsf((ud24[i] & 0xffffffu) / 16777215.0f - exp32[q]) > 1e-6f) bad24++;
            if (pcs[i * 4 + 0] != 255 || pcs[i * 4 + 1] != 0 || pcs[i * 4 + 2] != 0 || pcs[i * 4 + 3] != 255) badcs++;
            if (fabsf(fds[i] - 0.25f) > 1e-5f) badds++;
        }
    }
    CHECK(bad32 == 0, "D32F 4x->1x sample0 depth resolve mismatch=%u q=(%.4f,%.4f,%.4f,%.4f)",
          bad32, fd32[0], fd32[2], fd32[8], fd32[10]);
    CHECK(bad16 == 0, "D16 4x->1x sample0 depth resolve mismatch=%u q=(%u,%u,%u,%u)",
          bad16, ud16[0], ud16[2], ud16[8], ud16[10]);
    CHECK(bad24 == 0, "D24 4x->1x sample0 depth resolve mismatch=%u q=(%#x,%#x,%#x,%#x)",
          bad24, ud24[0], ud24[2], ud24[8], ud24[10]);
    printf("DS-D24 sample0=(%.3f,%.3f,%.3f,%.3f) other_samples=0.9375 pixels=%u/16\n",
           (ud24[0] & 0xffffffu) / 16777215.0f, (ud24[2] & 0xffffffu) / 16777215.0f,
           (ud24[8] & 0xffffffu) / 16777215.0f, (ud24[10] & 0xffffffu) / 16777215.0f, 16-bad24);
    CHECK(badcs == 0, "8x8->4x4 color MSAA corner resolve mismatch=%u first=%u,%u,%u,%u",
          badcs, pcs[0], pcs[1], pcs[2], pcs[3]);
    CHECK(badds == 0, "8x8->4x4 D32F MSAA corner resolve mismatch=%u first=%.4f", badds, fds[0]);
    printf("DS-MSAA-DEPTH d32=(%.3f,%.3f,%.3f,%.3f) d16=(%.3f,%.3f,%.3f,%.3f) corner_c=%u,%u,%u,%u corner_d=%.3f\n",
           fd32[0], fd32[2], fd32[8], fd32[10],
           ud16[0] / 65535.0f, ud16[2] / 65535.0f, ud16[8] / 65535.0f, ud16[10] / 65535.0f,
           pcs[0], pcs[1], pcs[2], pcs[3], fds[0]);

    nvn_gpu_buf_release(rb_d32, NULL, NULL);
    nvn_gpu_buf_release(rb_d16, NULL, NULL);
    nvn_gpu_buf_release(rb_d24, NULL, NULL);
    nvn_gpu_shader_release(vs);
    nvn_gpu_shader_release(fs);
    nvn_gpu_buf_release(rb_csml, NULL, NULL);
    nvn_gpu_buf_release(rb_dsml, NULL, NULL);
}

static void test_unsupported_rejects(void) {
    uint64_t mr0 = nvn_unimpl_count("tex", "t2t_multisample_resolve");
    uint64_t dc0 = nvn_unimpl_count("tex", "t2t_downsample_case");

    // 1. 整数 MSAA -> 1x（拒绝）
    tex_t ui_ms = make_guest_tex(14, NVN_FORMAT_R32UI, 4, 4, 4);
    tex_t ui_1x = make_guest_tex(15, NVN_FORMAT_R32UI, 4, 4, 1);
    do_downsample(&ui_ms, &ui_1x);

    // 2. 深度+模板合一 MSAA -> 1x（拒绝）
    tex_t ds_ms = make_guest_tex(16, NVN_FORMAT_DEPTH24_STENCIL8, 4, 4, 4);
    tex_t ds_1x = make_guest_tex(17, NVN_FORMAT_DEPTH24_STENCIL8, 4, 4, 1);
    do_downsample(&ds_ms, &ds_1x);

    // 3. 放大 MSAA -> 1x（4x4 -> 8x8，拒绝）
    tex_t up_ms = make_guest_tex(18, NVN_FORMAT_RGBA8, 4, 4, 4);
    tex_t up_1x = make_guest_tex(19, NVN_FORMAT_RGBA8, 8, 8, 1);
    do_downsample(&up_ms, &up_1x);

    // 4. 跨格式 MSAA -> 1x（RGBA8 4x -> BGRA8 1x，拒绝）
    tex_t xf_ms = make_guest_tex(20, NVN_FORMAT_RGBA8, 4, 4, 4);
    tex_t xf_1x = make_guest_tex(21, NVN_FORMAT_BGRA8, 4, 4, 1);
    do_downsample(&xf_ms, &xf_1x);

    // 5. 1x -> 4x 反向（拒绝）
    do_downsample(&xf_1x, &xf_ms);

    // 6. 整数 1x 换格式 Downsample（R32UI 1x -> RGBA8 1x，拒绝）
    tex_t c1x = make_guest_tex(22, NVN_FORMAT_RGBA8, 4, 4, 1);
    do_downsample(&ui_1x, &c1x);

    uint64_t mr1 = nvn_unimpl_count("tex", "t2t_multisample_resolve");
    uint64_t dc1 = nvn_unimpl_count("tex", "t2t_downsample_case");
    CHECK(mr1 - mr0 == 4, "expected 4 t2t_multisample_resolve rejects, got %llu", (unsigned long long)(mr1 - mr0));
    CHECK(dc1 - dc0 == 2, "expected 2 t2t_downsample_case rejects, got %llu", (unsigned long long)(dc1 - dc0));
    printf("DS-NEG-REJECTS ms_resolve=%llu ds_case=%llu\n",
           (unsigned long long)(mr1 - mr0), (unsigned long long)(dc1 - dc0));
}

int main(int argc, char **argv) {
    check_copy_loads = argc == 3 && !strcmp(argv[2], "--copy-loads");
    g_wrong_packed_channels = argc == 3 && !strcmp(argv[2], "--negative-packed16");
    const int packed_only = g_wrong_packed_channels || (argc == 3 && !strcmp(argv[2], "--packed16-only"));
    if (argc == 3 && !strcmp(argv[2], "--negative")) g_skip_for_neg = 1;
    else if (argc != 2 && !packed_only && !check_copy_loads) return 64;

    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) { fprintf(stderr, "device: %s\n", why); return 2; }
    printf("device: %s (%s)\n", g_dev.properties.deviceName, g_dev.driver_name);
    g_desc = (nvn_gpu_open_desc){.host_device = &g_dev, .app_label = "downsample-fmt-depth"};
    if (!open_backend()) return 2;

    active = begin_cmd();
    if (!packed_only) {
        test_1x_color_format_convert();
        test_msaa_depth_resolve(argv[1]);
        if (!g_skip_for_neg && !check_copy_loads) test_unsupported_rejects();
        commit_and_wait();
    }
    if (!g_skip_for_neg) test_packed16_blit();
    if (check_copy_loads) test_depth_blit(trace_depth_stencil_blit);
    if (active) nvn_gpu_cmd_abort(active);
    active = NULL;

    rp_pass_reset();
    rp_res_reset();
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close: %s", err.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy device");
    printf("downsample-fmt-depth: failures=%d\n", g_fail);
    return g_fail ? 1 : 0;
}
