// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include "nvn_backend.h"
#include "vk_device.h"
#include "nvn_plat_vk.h"
#include "vk_die.h"
#include "nvn_vk_format.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 8, HEIGHT = 8 };
static int dq_mode;
static nvn_gpu_err err;
static PFN_vkCmdSetVertexInputEXT real_set_input;
static pthread_t submitter;
static _Atomic int input_calls, layout_replaced;
static int feature_queried;
static uint64_t occlusion;
static const char *mode;
uint32_t nvn_vk_dbg_pipe_hash(const nvn_gpu_pipe_desc *);
int nvn_vk_dbg_pipe_same(const nvn_gpu_pipe_desc *, const nvn_gpu_pipe_desc *);
int nvn_vk_pipe_try_cached(const nvn_gpu_pipe_desc *, const uint8_t[32], nvn_gpu_pipe *);
void nvn_vk_test_vids_direct(nvn_gpu_cmd);
uint64_t nvn_vk_test_vids_dq_bytes(void);

#define REQUIRE(check) do { if (!(check)) { \
    fprintf(stderr, "FAIL vids line %d: %s (%d %s)\n", __LINE__, #check, err.rc.code, err.why); \
    s2a_vk_die(1); } } while (0)
#define OK(call) REQUIRE(nvn_gpu_ok(call))

void __real_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice, VkPhysicalDeviceFeatures2 *);
void __wrap_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice dev, VkPhysicalDeviceFeatures2 *query) {
    __real_vkGetPhysicalDeviceFeatures2(dev, query);
    for (VkBaseOutStructure *p = query->pNext; p; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT) continue;
        feature_queried++;
        if (!strcmp(mode, "feature-off"))
            ((VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT *)p)->vertexInputDynamicState = VK_FALSE;
    }
}

static VKAPI_ATTR void VKAPI_CALL trace_set_input(VkCommandBuffer cb,
    uint32_t nb, const VkVertexInputBindingDescription2EXT *b,
    uint32_t na, const VkVertexInputAttributeDescription2EXT *a) {
    const int call = atomic_fetch_add_explicit(&input_calls, 1, memory_order_relaxed);
    REQUIRE((pthread_equal(submitter, pthread_self()) == 0) == dq_mode);
    if (dq_mode && call == 0) {
        // Read the first record only after the producer overwrites both command-side arrays.
        while (!atomic_load_explicit(&layout_replaced, memory_order_acquire)) sched_yield();
    }
    REQUIRE(nb == 1 && na == 1 && b[0].binding == 0 && a[0].binding == 0 && a[0].location == 0);
    REQUIRE(b[0].inputRate == VK_VERTEX_INPUT_RATE_VERTEX && b[0].divisor == 1);
    REQUIRE(b[0].stride == (call ? 20u : 8u));
    REQUIRE(a[0].offset == (call ? 4u : 0u));
    REQUIRE(a[0].format == (call ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R32G32_SFLOAT));
    real_set_input(cb, nb, b, na, a);
}

PFN_vkVoidFunction __real_vkGetDeviceProcAddr(VkDevice, const char *);
PFN_vkVoidFunction __wrap_vkGetDeviceProcAddr(VkDevice dev, const char *name) {
    PFN_vkVoidFunction entry = __real_vkGetDeviceProcAddr(dev, name);
    if (strcmp(name, "vkCmdSetVertexInputEXT")) return entry;
    if (!strcmp(mode, "entry-off")) return NULL;
    if (!entry) return NULL;
    real_set_input = (PFN_vkCmdSetVertexInputEXT)entry;
    return (PFN_vkVoidFunction)trace_set_input;
}

const char *const *nvn_plat_vk_instance_exts(uint32_t *count) { *count = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *win, VkSurfaceKHR *out) {
    (void)i; (void)win; *out = VK_NULL_HANDLE; return VK_ERROR_EXTENSION_NOT_PRESENT;
}
int nvn_plat_window_size(void *win, uint32_t *w, uint32_t *h) { (void)win; (void)w; (void)h; return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *name, int def) {
    if (!strcmp(name, "nvk_dq")) return dq_mode;
    if (!strcmp(name, "nvk_diag_vids")) return 1;
    return def;
}
void nvn_plat_log(int level, const char *category, const char *line) {
    (void)level; fprintf(stderr, "[%s] %s\n", category, line);
}

static nvn_gpu_shader shader(const char *dir, const char *name, nvn_gpu_stage stage) {
    char path[1024];
    REQUIRE(snprintf(path, sizeof path, "%s/%s.spv", dir, name) < (int)sizeof path);
    FILE *file = fopen(path, "rb");
    REQUIRE(file && !fseek(file, 0, SEEK_END));
    long n = ftell(file);
    REQUIRE(n > 0);
    rewind(file);
    void *data = malloc((size_t)n);
    REQUIRE(data && fread(data, 1, (size_t)n, file) == (size_t)n);
    fclose(file);
    nvn_gpu_shader_src src = {.stage = stage, .kind = NVN_GPU_BLOB_SPIRV, .entry = "main",
        .blob = data, .bytes = (size_t)n};
    nvn_gpu_shader result = NULL;
    OK(nvn_gpu_shader_load(&src, &result, &err));
    free(data);
    return result;
}

static nvn_gpu_buf buffer(size_t bytes, const void *data) {
    nvn_gpu_buf out = NULL;
    OK(nvn_gpu_buf_create(bytes, NVN_GPU_MEM_SHARED, data, &out, &err));
    return out;
}

static void target(nvn_gpu_tex *tex, nvn_gpu_view *view, uint32_t usage) {
    nvn_gpu_tex_desc d = {.d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8,
        .width = WIDTH, .height = HEIGHT, .depth = 1, .levels = 1}, .usage = usage};
    OK(nvn_gpu_tex_create(&d, tex, &err));
    OK(nvn_gpu_view_create(*tex, NULL, view, &err));
}

static void begin_pass(nvn_gpu_cmd cmd, nvn_gpu_view view, float red) {
    nvn_gpu_pass_desc pass = {.ncolor = 1, .w = WIDTH, .h = HEIGHT, .layers = 1, .occlusion = 1};
    pass.color[0].view = view;
    pass.color[0].load = NVN_GPU_LOAD_CLEAR;
    pass.color[0].store = NVN_GPU_STORE_STORE;
    pass.color[0].clear.f[0] = red;
    pass.color[0].clear.f[3] = 1;
    nvn_gpu_pass_begin(cmd, &pass);
}

static void draw_band(nvn_gpu_cmd cmd, nvn_gpu_pipe pipe, nvn_gpu_buf vertices, int row) {
    const nvn_gpu_dyn dyn = {.nvp = 1, .vp = {{0, 0, WIDTH, HEIGHT, 0, 1}},
        .has_sc = 1, .sc = {0, row, WIDTH, 2}};
    const nvn_gpu_draw_args draw = {.prim = 4, .count = 3, .instances = 1};
    nvn_gpu_set_pipe(cmd, pipe);
    nvn_gpu_set_vbuf(cmd, 0, vertices, 0);
    nvn_gpu_set_dyn(cmd, &dyn);
    nvn_gpu_draw(cmd, &draw);
}

static void draw_done(void *user, const nvn_gpu_done *d) {
    (void)user;
    REQUIRE(d->status == NVN_GPU_DONE_OK && d->nocclusion == 1 && d->occlusion);
    occlusion = d->occlusion[0];
}

int main(int argc, char **argv) {
    REQUIRE(argc == 5);
    const int vids = atoi(argv[2]);
    dq_mode = atoi(argv[3]);
    mode = argv[4];
    submitter = pthread_self();
    struct s2a_vk_device device;
    char why[256];
    if (s2a_vk_device_create(&device, why, sizeof why)) {
        fprintf(stderr, "FAIL vids create device: %s\n", why);
        return 1;
    }
    const nvn_gpu_open_desc open = {.host_device = &device, .app_label = "vertex-input-dynamic-state"};
    OK(nvn_gpu_open(&open, &err));
    nvn_gpu_caps caps;
    nvn_gpu_caps_get(&caps);
    REQUIRE(feature_queried == 1);
    REQUIRE((device.set_vertex_input != NULL) == vids);
    REQUIRE(((caps.caps & NVN_GPU_CAP_VERTEX_INPUT_DYNAMIC) != 0) == vids);
    REQUIRE(nvn_gpu_format_caps(NVN_FORMAT_RG32F) & NVN_GPU_FMT_VERTEX);
    nvn_gpu_shader vs = shader(argv[1], "vids.vert", NVN_GPU_SH_VS);
    nvn_gpu_shader fs = shader(argv[1], "solid_green.frag", NVN_GPU_SH_FS);
    nvn_gpu_pipe_desc a = {.cfmt = {NVN_FORMAT_RGBA8}, .samples = 1, .prim = 4,
        .poly = {.mode = NVN_POLYGON_MODE_FILL}, .color = {.logic_op = NVN_LOGIC_OP_COPY},
        .chmask = {.mask = 15}, .attr = {{.fmt = NVN_FORMAT_RG32F}}, .stream = {{.stride = 8}}};
    a.st[NVN_GPU_SH_VS].sh = vs; a.st[NVN_GPU_SH_FS].sh = fs;
    nvn_gpu_pipe_desc b = a;
    b.attr[0].fmt = NVN_FORMAT_RGBA32F; b.attr[0].offset = 4; b.stream[0].stride = 20;
    nvn_gpu_pipe p = NULL, q = NULL;
    OK(nvn_gpu_pipe_get(&a, NVN_GPU_PIPE_SYNC, &p, &err));
    OK(nvn_gpu_pipe_get(&b, NVN_GPU_PIPE_SYNC, &q, &err));
    if ((p == q) != vids) {
        fprintf(stderr, "FAIL vids physical PSO reuse: expected %d saw %d\n", vids, p == q);
        return 1;
    }
    REQUIRE(nvn_vk_dbg_pipe_same(&a, &b) == vids);
    if (vids) REQUIRE(nvn_vk_dbg_pipe_hash(&a) == nvn_vk_dbg_pipe_hash(&b));
    nvn_gpu_pipe cached = NULL;
    const uint8_t identity[32] = {1};
    REQUIRE(nvn_vk_pipe_try_cached(&b, identity, &cached) == 1 && cached == q);

    const float pos_a[][2] = {{-1, -1}, {3, -1}, {-1, 3}};
    const float pos_b[][5] = {{9, -1, -1, 0, 0}, {9, 3, -1, 0, 0}, {9, -1, 3, 0, 0}};
    nvn_gpu_buf vb_a = buffer(sizeof pos_a, pos_a), vb_b = buffer(sizeof pos_b, pos_b);
    nvn_gpu_buf rb = buffer(WIDTH * HEIGHT * 4, NULL);
    nvn_gpu_tex tex, src;
    nvn_gpu_view dst_view, src_view;
    target(&tex, &dst_view, NVN_GPU_TEX_RENDER);
    target(&src, &src_view, NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED);
    nvn_gpu_samp sampler = NULL;
    samp_par sp = {0};
    OK(nvn_gpu_samp_create(&sp, &sampler, &err));

    nvn_gpu_cmd cmd = NULL;
    const nvn_gpu_cmd_desc segment = {.occlusion_slots = 1};
    OK(nvn_gpu_cmd_begin(&segment, &cmd, &err));
    begin_pass(cmd, src_view, 1);
    nvn_gpu_pass_end(cmd);
    nvn_gpu_barrier(cmd, NVN_BARRIER_ORDER_FRAGMENTS_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
    begin_pass(cmd, dst_view, 0);
    if (!strcmp(mode, "unmapped") || !strcmp(mode, "chanmap") || !strcmp(mode, "decode")) {
        const char *expected;
        if (!strcmp(mode, "unmapped")) {
            a.attr[0].fmt = UINT8_MAX;
            expected = "vertex_input_format";
        } else if (!strcmp(mode, "chanmap")) {
            nvn_vk_format_set_p16_fallback(1u); // RGBA4 的设备回退路由。
            a.attr[0].fmt = NVN_FORMAT_RGBA4;
            expected = "vertex_input_chanmap";
        } else {
            a.attr[0].fmt = NVN_FORMAT_R32_UI2F;
            expected = "vertex_input_cpu_decode";
        }
        REQUIRE(nvn_gpu_set_vertex_input(cmd, a.attr, a.stream, &err).code == NVN_GPU_E_UNSUPPORTED);
        REQUIRE(strstr(err.why, expected));
        REQUIRE(atomic_load_explicit(&input_calls, memory_order_relaxed) == 0);
        a.attr[0].fmt = NVN_FORMAT_RG32F;
        OK(nvn_gpu_set_vertex_input(cmd, a.attr, a.stream, &err));
        draw_band(cmd, p, vb_a, 0);
        REQUIRE(atomic_load_explicit(&input_calls, memory_order_relaxed) == 1);
        nvn_gpu_cmd_abort(cmd);
        printf("PASS before-set %s; subsequent valid draw recorded\n", expected);
        s2a_vk_die(0);
    }
    if (vids) OK(nvn_gpu_set_vertex_input(cmd, a.attr, a.stream, &err));
    draw_band(cmd, p, vb_a, 0);
    if (vids) OK(nvn_gpu_set_vertex_input(cmd, b.attr, b.stream, &err));
    atomic_store_explicit(&layout_replaced, 1, memory_order_release);
    draw_band(cmd, q, vb_b, 2);
    draw_band(cmd, q, vb_b, 2); // Same layout and no invalidation: no additional SetVertexInput.
    if (vids && dq_mode) {
        nvn_vk_test_vids_direct(cmd);
        draw_band(cmd, q, vb_b, 2);
    }
    const nvn_gpu_clear clear = {.color = 0, .value.f = {1, 0, 0, 1}, .color_mask = 1,
        .x = 0, .y = 4, .w = WIDTH, .h = 2};
    nvn_gpu_clear_rect(cmd, &clear);
    draw_band(cmd, q, vb_b, 4);
    const nvn_gpu_draw_tex_desc draw_tex = {.src = src_view, .samp = sampler, .dst = {0, 6, WIDTH, 2},
        .uv = {0, 0, 1, 1}, .color_mask = 15};
    nvn_gpu_draw_tex(cmd, &draw_tex);
    nvn_gpu_occlusion(cmd, 0);
    draw_band(cmd, q, vb_b, 6);
    nvn_gpu_occlusion(cmd, -1);
    nvn_gpu_pass_end(cmd);
    nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, NULL, rb, 0, WIDTH * 4, WIDTH * HEIGHT * 4);
    OK(nvn_gpu_cmd_commit(cmd, 1, draw_done, NULL, &err));
    OK(nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &err));
    REQUIRE(occlusion == WIDTH * 2);

    const int calls = atomic_load_explicit(&input_calls, memory_order_relaxed);
    const uint64_t dq_bytes = nvn_vk_test_vids_dq_bytes();
    REQUIRE(calls == (vids ? 4 + dq_mode : 0));
    const size_t size = sizeof(VkCommandBuffer) + 4 * sizeof(uint32_t) +
                        sizeof(VkVertexInputBindingDescription2EXT) + sizeof(VkVertexInputAttributeDescription2EXT);
    const size_t dq_record_bytes = (size + 15) & ~(size_t)15;
    REQUIRE(dq_bytes == (dq_mode ? (uint64_t)calls * dq_record_bytes : 0));
    const unsigned char *pixels = nvn_gpu_buf_cpu(rb);
    const unsigned char green[] = {0, 255, 0, 255};
    REQUIRE(pixels);
    for (int i = 0; i < WIDTH * HEIGHT; ++i) REQUIRE(!memcmp(pixels + 4 * i, green, sizeof green));
    nvn_gpu_samp_release(sampler);
    nvn_gpu_view_release(src_view); nvn_gpu_view_release(dst_view);
    nvn_gpu_tex_release(src); nvn_gpu_tex_release(tex);
    nvn_gpu_buf_release(vb_a, NULL, NULL); nvn_gpu_buf_release(vb_b, NULL, NULL); nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_shader_release(vs); nvn_gpu_shader_release(fs);
    OK(nvn_gpu_close(5000000000ull, &err));
    const int use_gpl = device.graphics_pipeline_library_enabled;
    REQUIRE(!s2a_vk_device_destroy(&device, 1));
    printf("PASS vids=%d dq=%d mode=%s physical-reuse=%d pixels=%d calls=%d dq_bytes=%llu GPL=%d occlusion=%llu\n",
           vids, dq_mode, mode, p == q, WIDTH * HEIGHT, calls, (unsigned long long)dq_bytes,
           use_gpl, (unsigned long long)occlusion);
    return 0;
}
