// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 逐帧 GPU 时间（#48 P8）lavapipe 夹具：真后端（backend_vulkan.c）每段首尾时间戳 → 完成回调 time_kind / gpu_dur_ns →
//   回放层按帧累计（graphics/nvn/replay/rp_gpu_time.h，nvn_be_gpu_ms 的账）。每帧交两段（各清屏 + 画一个全屏三角形），等完再读。
// 模式（argv[2]）：
//   on       设备支持时间戳：每段都报 DURATION 且时长 > 0；每帧读数 > 0、且不超过这一帧从交段到等完的墙钟；没交段的帧 -1
//   no-ts    假的设备能力：图形队列 timestampValidBits 报 0（包 vkGetPhysicalDeviceQueueFamilyProperties）→ 每段 NONE、每帧 -1
//   off      开关 nvk_gpu_time=0：同 no-ts
//   withdraw 负对照：开关关着却按 on 验收，必须报红退出 1
//   debug-ts  双方复用逐通道诊断的首尾槽；no-session：只有 #48 的读数
//   legacy-debug 普通会话兼容路径：ADPF 使用原诊断时钟入口
// 每段开段时锁存 ADPF 帧号。上屏段也计入 ADPF 并报告完成，单独检查它的时钟与帧号。
// argv: <shader_dir> <mode> <dq: 0|1>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nvn_backend.h"
#include "vk_die.h"
#include "nvn_plat.h"
#include "vk_device.h"
#include "rp_gpu_time.h"
#define S2A_LONGFRAME_TEST 1
#include "nvn_longframe.h"

static int ATrace_isEnabled(void) { return 0; }
static void ATrace_beginSection(const char *name) { (void)name; }
static void ATrace_endSection(void) {}
static void ATrace_setCounter(const char *name, int64_t value) { (void)name; (void)value; }
#include "../../native/gfx_plat/nvk_longframe.inc"

extern void __real_vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *);
extern __typeof__(vkQueueSubmit) __real_vkQueueSubmit;
extern __typeof__(vkQueueSubmit) __wrap_vkQueueSubmit;
_Static_assert(__builtin_types_compatible_p(__typeof__(&__wrap_vkQueueSubmit), PFN_vkQueueSubmit), "vkQueueSubmit ABI");
extern struct nvn_gpu_diag_hooks nvn_vk_diag_hooks;
static VkSemaphore shadow_wait;
static VkFence shadow_fence;

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueueSubmit(VkQueue q, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    if (!shadow_wait) return __real_vkQueueSubmit(q, count, submits, fence);
    if (count != 1 || submits->pNext || submits->waitSemaphoreCount || submits->signalSemaphoreCount)
        return VK_ERROR_INITIALIZATION_FAILED;
    const uint64_t value = 1;
    const VkTimelineSemaphoreSubmitInfo timeline = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &value,
    };
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo wait = *submits;
    wait.pNext = &timeline;
    wait.waitSemaphoreCount = 1;
    wait.pWaitSemaphores = &shadow_wait;
    wait.pWaitDstStageMask = &stage;
    const VkResult rc = __real_vkQueueSubmit(q, 1, &wait, fence);
    shadow_fence = fence;
    shadow_wait = VK_NULL_HANDLE;
    return rc;
}

enum { W = 256, H = 256, FRAMES = 4, SEGS = 2, FIRST_FRAME = 100 };
static int g_no_ts, g_flag_off, g_dq_on, g_debug_ts, g_legacy_mode, g_sync_diag;
static int legacy_segments, legacy_frames;
static uint64_t adpf_epoch, present_completed_ns;
static _Atomic uint64_t adpf_seq;
static int present_completions;
static int g_shadow_diag, g_all_diag;
static struct { uint64_t ns; int calls, measured; } adpf_frames[FRAMES + 1];
uint64_t s2a_adpf_gpu_session(void) { return adpf_epoch; }
uint64_t s2a_adpf_gpu_seq(void) { return atomic_load(&adpf_seq); }
void s2a_adpf_gpu_segment(uint64_t epoch, uint64_t seq, uint64_t gpu_ns, int measured) {
    if (!adpf_epoch || epoch != adpf_epoch || seq < FIRST_FRAME || seq > FIRST_FRAME + FRAMES) abort();
    const size_t i = (size_t)(seq - FIRST_FRAME);
    adpf_frames[i].ns += gpu_ns;
    adpf_frames[i].calls++;
    adpf_frames[i].measured += measured;
}
void s2a_adpf_gpu_frame_end(uint64_t epoch, uint64_t seq, uint64_t completed) {
    if (!adpf_epoch || epoch != adpf_epoch || seq != FIRST_FRAME + FRAMES) abort();
    present_completions++;
    present_completed_ns = completed;
}
void s2a_adpf_legacy_gpu_segment(uint64_t gpu_ns) {
    if (g_legacy_mode && gpu_ns) legacy_segments++;
}
void s2a_adpf_legacy_gpu_frame_end(void) {
    if (g_legacy_mode) legacy_frames++;
}
const char *const *nvn_plat_vk_instance_exts(uint32_t *count) {
    static const char *const extensions[] = {"VK_KHR_surface", "VK_EXT_headless_surface"};
    *count = 2;
    return extensions;
}
VkResult nvn_plat_vk_surface_create(VkInstance instance, void *native, VkSurfaceKHR *out) {
    (void)native;
    const VkHeadlessSurfaceCreateInfoEXT info = {.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    return vkCreateHeadlessSurfaceEXT(instance, &info, NULL, out);
}
int nvn_plat_window_size(void *native, uint32_t *width, uint32_t *height) {
    (void)native;
    *width = W;
    *height = H;
    return 1;
}
void __wrap_vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice phys, uint32_t *n, VkQueueFamilyProperties *props) {
    __real_vkGetPhysicalDeviceQueueFamilyProperties(phys, n, props);
    if (g_no_ts && props) for (uint32_t i = 0; i < *n; i++) props[i].timestampValidBits = 0;
}
int nvn_plat_flag(const char *name, int dflt) {
    if (!name) return dflt;
    if (!strcmp(name, "nvk_gpu_time")) return g_flag_off ? 0 : dflt;
    if (!strcmp(name, "nvk_diag")) {
        if (g_all_diag) return NVN_DIAG_ALL;
        if (g_debug_ts) return NVN_DIAG_GPUTIME;
        if (g_sync_diag) return NVN_DIAG_SYNC | NVN_DIAG_LAND;
        if (g_shadow_diag) return NVN_DIAG_HAZARD_SHADOW;
        return g_legacy_mode ? NVN_DIAG_LAND : 0;
    }
    if (!strcmp(name, "nvk_dq")) return g_dq_on;
    return dflt;
}
static unsigned long long diag_id;
static unsigned diag_oversize, diag_mismatch, diag_sync_n, diag_land_n;
static int diag_joined;
static unsigned shadow_window_ok, shadow_total_ok, longframe_ok;
extern void nvn_vk_diag_report_window(void) __attribute__((weak));
void nvn_plat_log(int level, const char *cls, const char *text) {
    (void)level;
    if (cls && text && strstr(text, "GPU 时间")) printf("[%s] %s\n", cls, text);
    if (cls && text && !strncmp(cls, "diag_v1_", 8)) {
        unsigned long long id = 0;
        diag_oversize += strlen(text) + strlen(cls) + 64 > 800;
        const int decoded = sscanf(text, "{\"v\":1,\"win_id\":%llu,", &id);
        if (!strcmp(cls, "diag_v1_core")) diag_id = id;
        diag_mismatch += decoded != 1 || !id || id != diag_id || level == NVN_PLAT_LOG_RED;
        if (!strcmp(cls, "diag_v1_land")) diag_land_n++;
        if (!strcmp(cls, "diag_v1_sync")) {
            diag_sync_n++;
            if (strstr(text, "\"fence\":2,\"commit_n\":1,\"guest_n\":1,")) diag_joined = 1;
        }
        if (!strcmp(cls, "diag_v1_hazard")) {
            const int total = strstr(text, "\"scope\":\"total\"") != NULL;
            unsigned *seen = total ? &shadow_total_ok : &shadow_window_ok;
            if (strstr(text, "\"arm\":\"direct\",\"attempts\":2,\"bytes\":8,\"unobserved\":0,") &&
                strstr(text, "\"hits\":1,\"exact_hits\":1,\"bounded_hits\":0,\"conservative_tail_hits\":0"))
                *seen |= 1;
            if (strstr(text, "\"arm\":\"vetoed\",\"attempts\":7,\"bytes\":40,\"unobserved\":0,") &&
                strstr(text, "\"hits\":4,\"exact_hits\":2,\"bounded_hits\":1,\"conservative_tail_hits\":1"))
                *seen |= 2;
            if (!total && !strstr(text, "\"final\":0,")) *seen = 0;
        }
        if (!strcmp(cls, "diag_v1_longframe") &&
            strstr(text, "\"event\":\"fu_late\",\"n\":1,\"ns\":123,\"failed\":0"))
            longframe_ok = 1;
        printf("gpu-time %s %s\n", cls, text);
    }
}

#define REQUIRE(cond) do { \
    if (!(cond)) { fprintf(stderr, "【红】gpu-time fixture failed line %d: %s\n", __LINE__, #cond); return 1; } \
} while (0)
#define GPU(call) do { \
    nvn_gpu_rc rc_ = (call); \
    if (!nvn_gpu_ok(rc_)) { fprintf(stderr, "【红】gpu failed line %d: rc=%d why=%s\n", __LINE__, rc_.code, err.why); return 1; } \
} while (0)

static int load_spv(const char *path, void **buf, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return 0; }
    *buf = malloc((size_t)sz);
    if (!*buf || fread(*buf, 1, (size_t)sz, f) != (size_t)sz) { free(*buf); fclose(f); return 0; }
    fclose(f);
    *len = (size_t)sz;
    return 1;
}
static uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

struct done_rec { uint32_t status, kind; uint64_t ns; int calls; };
static void on_done(void *user, const nvn_gpu_done *d) {
    struct done_rec *r = user;
    r->status = d->status; r->kind = d->time_kind; r->ns = d->gpu_dur_ns; r->calls++;
}

int main(int argc, char **argv) {
    if (argc != 4) { fprintf(stderr, "usage: %s <shader_dir> <on|no-ts|off|debug-ts|no-session|legacy-debug|legacy-land|sync-diag|hazard-diag|all-diag|withdraw> <dq>\n", argv[0]); return 2; }
    const char *sdir = argv[1], *mode = argv[2];
    g_dq_on = atoi(argv[3]) != 0;
    const int withdraw = !strcmp(mode, "withdraw");
    if (!strcmp(mode, "no-ts")) g_no_ts = 1;
    else if (!strcmp(mode, "off") || withdraw) g_flag_off = 1;
    else if (!strcmp(mode, "debug-ts")) g_debug_ts = 1;
    else if (!strcmp(mode, "legacy-debug")) g_debug_ts = g_legacy_mode = 1;
    else if (!strcmp(mode, "legacy-land")) g_legacy_mode = 1;
    else if (!strcmp(mode, "sync-diag")) g_sync_diag = 1;
    else if (!strcmp(mode, "hazard-diag")) g_shadow_diag = 1;
    else if (!strcmp(mode, "all-diag")) g_all_diag = g_sync_diag = g_shadow_diag = g_debug_ts = 1;
    else if (strcmp(mode, "on") && strcmp(mode, "no-session")) return 2;
    adpf_epoch = !g_legacy_mode && !g_shadow_diag && strcmp(mode, "no-session") ? 19 : 0;
    const int expect_time = (!g_no_ts && !g_flag_off) || withdraw;

    char vp[512], fp[512];
    snprintf(vp, sizeof vp, "%s/fullscreen.vert.spv", sdir);
    snprintf(fp, sizeof fp, "%s/solid_green.frag.spv", sdir);
    void *vspv = NULL, *fspv = NULL; size_t vlen = 0, flen = 0;
    REQUIRE(load_spv(vp, &vspv, &vlen) && load_spv(fp, &fspv, &flen));

    struct s2a_vk_device dev = {0};
    char why[256] = "";
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);
    nvn_gpu_open_desc od = {0};
    od.host_device = &dev;
    nvn_gpu_err err = {0};
    GPU(nvn_gpu_open(&od, &err));
    nvn_longframe_open();

    static const nvn_gpu_layout empty_layout = {0};
    nvn_gpu_shader vs = NULL, fs = NULL;
    nvn_gpu_shader_src vsd = {.stage = NVN_GPU_SH_VS, .kind = NVN_GPU_BLOB_SPIRV, .blob = vspv, .bytes = vlen, .entry = "main", .layout = &empty_layout};
    nvn_gpu_shader_src fsd = {.stage = NVN_GPU_SH_FS, .kind = NVN_GPU_BLOB_SPIRV, .blob = fspv, .bytes = flen, .entry = "main", .layout = &empty_layout};
    GPU(nvn_gpu_shader_load(&vsd, &vs, &err));
    GPU(nvn_gpu_shader_load(&fsd, &fs, &err));
    nvn_gpu_pipe_desc pd = {0};
    pd.st[NVN_GPU_SH_VS].sh = vs; pd.st[NVN_GPU_SH_FS].sh = fs;
    pd.prim = NVN_DRAW_PRIMITIVE_TRIANGLES; pd.cfmt[0] = NVN_FORMAT_RGBA8; pd.samples = 1; pd.origin_ll = 1;
    pd.poly.mode = NVN_POLYGON_MODE_FILL; pd.color.logic_op = 3; pd.chmask.mask = 0xFu;
    nvn_gpu_pipe pipe = NULL;
    GPU(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err));
    nvn_gpu_tex_desc td = {0};
    td.d.width = W; td.d.height = H; td.d.depth = 1; td.d.levels = 1;
    td.d.target = NVN_TEXTURE_TARGET_2D; td.d.format = NVN_FORMAT_RGBA8; td.usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED;
    nvn_gpu_tex tex = NULL;
    GPU(nvn_gpu_tex_create(&td, &tex, &err));
    nvn_gpu_view view = NULL;
    GPU(nvn_gpu_view_create(tex, NULL, &view, &err));

    struct done_rec rec[FRAMES][SEGS];
    memset(rec, 0, sizeof rec);
    double ms[FRAMES], wall_ms[FRAMES];
    uint64_t signal = 0;
    for (int f = 0; f < FRAMES; f++) {
        const uint64_t frame = FIRST_FRAME + (uint64_t)f, t0 = mono_ns();
        atomic_store(&adpf_seq, frame);
        for (int k = 0; k < SEGS; k++) {
            nvn_gpu_cmd_desc cd = {0};
            nvn_gpu_cmd cmd = NULL;
            GPU(nvn_gpu_cmd_begin(&cd, &cmd, &err));
            nvn_gpu_pass_desc pass = {.ncolor = 1, .color = {{.view = view, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE}}, .w = W, .h = H, .layers = 1};
            pass.color[0].clear.f[3] = 1.0f;
            nvn_gpu_pass_begin(cmd, &pass);
            nvn_gpu_set_pipe(cmd, pipe);
            nvn_gpu_dyn dyn = {.nvp = 1, .vp = {{0, 0, (float)W, (float)H, 0.0f, 1.0f}}, .has_sc = 1, .sc = {0, 0, W, H}, .origin_ll = 1};
            nvn_gpu_set_dyn(cmd, &dyn);
            nvn_gpu_draw_args draw = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 8};
            nvn_gpu_draw(cmd, &draw);
            nvn_gpu_pass_end(cmd);
            // 故意在开段至交段之间切帧：旧段必须归回开段时的帧。
            if (k == SEGS - 1) atomic_store(&adpf_seq, frame + 1);
            GPU(rp_gt_commit(cmd, ++signal, on_done, &rec[f][k], frame, &err));
        }
        GPU(nvn_gpu_fence_wait(signal, S2A_TEST_FENCE_NS, &err));   // done 先于已完成值发布：等到了，这一帧每段的回调都已调过
        wall_ms[f] = (double)(mono_ns() - t0) / 1e6;
        ms[f] = rp_gt_frame_ms(frame);
    }
    const double none_ms = rp_gt_frame_ms(99);   // 没交段的帧

    uint64_t present_begin = 0;
    if (!withdraw) {
        nvn_gpu_surface surface = NULL;
        nvn_gpu_drawable drawable;
        nvn_gpu_present_desc present = {.src = view, .filter = 1};
        GPU(nvn_gpu_surface_attach((void *)1, &surface, &err));
        GPU(nvn_gpu_drawable_acquire(surface, 1000000000ull, NULL, &drawable, &err));
        present_begin = mono_ns();
        GPU(nvn_gpu_present(surface, &drawable, &present, 1, NULL, NULL, &err));
        GPU(nvn_gpu_surface_detach(surface, 5000000000ull, &err));
    }
    nvn_gpu_view_release(view);
    nvn_gpu_tex_release(tex);
    nvn_gpu_shader_release(vs);
    nvn_gpu_shader_release(fs);
    if (g_shadow_diag) {
        REQUIRE(nvn_vk_diag_hooks.shadow_write && dev.timeline_semaphore_enabled);
        const PFN_vkSignalSemaphoreKHR signal_semaphore =
            (PFN_vkSignalSemaphoreKHR)vkGetDeviceProcAddr(dev.device, "vkSignalSemaphoreKHR");
        REQUIRE(signal_semaphore != NULL);
        const VkSemaphoreTypeCreateInfo type = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        };
        const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
        VkSemaphore hold = VK_NULL_HANDLE;
        REQUIRE(vkCreateSemaphore(dev.device, &info, NULL, &hold) == VK_SUCCESS);

        enum { VOLUME_OFF = 4, VOLUME_ROW = 12, VOLUME_SLICE = 24, VOLUME_END = VOLUME_OFF + 44 };
        uint8_t data[64];
        for (unsigned i = 0; i < sizeof data; i++) data[i] = (uint8_t)(19 + i);
        nvn_gpu_buf src = NULL, dst = NULL, volume = NULL;
        GPU(nvn_gpu_buf_create(sizeof data, NVN_GPU_MEM_SHARED, data, &src, &err));
        GPU(nvn_gpu_buf_create(sizeof data, NVN_GPU_MEM_SHARED, NULL, &dst, &err));
        GPU(nvn_gpu_buf_create(sizeof data, NVN_GPU_MEM_SHARED, data, &volume, &err));
        const nvn_gpu_tex_desc td3 = {
            .d = {.target = NVN_TEXTURE_TARGET_3D, .format = NVN_FORMAT_RGBA8,
                  .width = 2, .height = 2, .depth = 2, .levels = 1},
            .usage = NVN_GPU_TEX_SAMPLED,
        };
        nvn_gpu_tex tex3;
        GPU(nvn_gpu_tex_create(&td3, &tex3, &err));
        nvn_gpu_cmd cmd;
        GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
        nvn_gpu_copy_buf(cmd, src, 16, dst, 16, 16);
        nvn_gpu_set_vbuf(cmd, 0, src, 32);
        const NVNcopyRegion slices = {.width = 2, .height = 2, .depth = 2};
        nvn_gpu_copy_buf_tex(cmd, volume, VOLUME_OFF, VOLUME_ROW, VOLUME_SLICE, tex3, 0, 0, &slices);
        for (uint32_t z = 0; z < 2; z++)
            nvn_gpu_copy_tex_buf(cmd, tex3, 0, z, NULL, dst, 32 + z * 16, 8, 16);
        shadow_wait = hold;
        GPU(nvn_gpu_cmd_commit(cmd, ++signal, NULL, NULL, &err));
        const int held = shadow_fence && vkGetFenceStatus(dev.device, shadow_fence) == VK_NOT_READY &&
                         nvn_gpu_fence_done() < signal;
        if (held) {
            // Real old fence is still pending. Exercise overlap without racing actual mapped writes.
            nvn_vk_diag_hooks.shadow_write(src, 20, 4, NVN_GPU_SHADOW_DIRECT);
            nvn_vk_diag_hooks.shadow_write(src, 0, 16, NVN_GPU_SHADOW_VETOED);
            nvn_vk_diag_hooks.shadow_write(src, 20, 4, NVN_GPU_SHADOW_VETOED);
            nvn_vk_diag_hooks.shadow_write(src, 36, 4, NVN_GPU_SHADOW_VETOED);
            nvn_vk_diag_hooks.shadow_write(src, 30, 4, NVN_GPU_SHADOW_VETOED);
            nvn_vk_diag_hooks.shadow_write(dst, 20, 4, NVN_GPU_SHADOW_VETOED);
            nvn_vk_diag_hooks.shadow_write(volume, VOLUME_OFF + VOLUME_SLICE, 4, NVN_GPU_SHADOW_VETOED);
            nvn_vk_diag_hooks.shadow_write(volume, VOLUME_END, 4, NVN_GPU_SHADOW_VETOED);
        }
        const VkSemaphoreSignalInfo release = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = hold, .value = 1,
        };
        REQUIRE(signal_semaphore(dev.device, &release) == VK_SUCCESS);
        GPU(nvn_gpu_fence_wait(signal, S2A_TEST_FENCE_NS, &err));
        REQUIRE(held);
        vkDestroySemaphore(dev.device, hold, NULL);
        nvn_vk_diag_hooks.shadow_write(src, 20, 4, NVN_GPU_SHADOW_DIRECT);
        const uint8_t *mapped = nvn_gpu_buf_cpu(dst);
        REQUIRE(!memcmp(mapped + 16, data + 16, 16));
        for (unsigned z = 0; z < 2; z++)
            for (unsigned y = 0; y < 2; y++)
                REQUIRE(!memcmp(mapped + 32 + z * 16 + y * 8,
                                data + VOLUME_OFF + z * VOLUME_SLICE + y * VOLUME_ROW, 8));
        nvn_gpu_tex_release(tex3);
        nvn_gpu_buf_release(src, NULL, NULL);
        nvn_gpu_buf_release(dst, NULL, NULL);
        nvn_gpu_buf_release(volume, NULL, NULL);
    }
    if (g_all_diag) nvn_longframe_note(NVN_LF_FU_LATE, 123, 0);
    if (nvn_vk_diag_report_window) nvn_vk_diag_report_window();
    REQUIRE(!diag_oversize && !diag_mismatch);
    if (g_sync_diag) REQUIRE(diag_sync_n == 8 && diag_land_n == 1 && diag_joined);
    if (g_shadow_diag) REQUIRE(shadow_window_ok == 3 && shadow_total_ok == 3);
    if (g_all_diag) REQUIRE(longframe_ok);
    if (!g_sync_diag && !g_shadow_diag && !g_debug_ts && !g_legacy_mode) REQUIRE(!diag_id);
    if (g_shadow_diag) shadow_total_ok = 0;
    GPU(nvn_gpu_close(5000000000ull, &err));
    REQUIRE(!diag_oversize && !diag_mismatch);
    if (g_shadow_diag) REQUIRE(shadow_total_ok == 3);
    nvn_longframe_close();
    s2a_vk_device_destroy(&dev, 1);
    free(vspv); free(fspv);

    int ok = none_ms == -1, timed = 0, adpf_timed = 0;
    for (int f = 0; f < FRAMES; f++) {
        for (int k = 0; k < SEGS; k++) {
            const struct done_rec *r = &rec[f][k];
            const int seg_ok = r->calls == 1 && r->status == NVN_GPU_DONE_OK &&
                               (expect_time ? r->kind == NVN_GPU_TIME_DURATION && r->ns > 0 : r->kind == NVN_GPU_TIME_NONE);
            timed += r->kind == NVN_GPU_TIME_DURATION;
            if (!seg_ok) fprintf(stderr, "【红】帧 %d 段 %d：回调 %d 次、状态 %u、时间种类 %u、时长 %llu 纳秒（期望 %s）\n", f, k, r->calls, r->status, r->kind,
                                 (unsigned long long)r->ns, expect_time ? "DURATION 且 > 0" : "NONE");
            ok &= seg_ok;
        }
        const int frame_ok = expect_time ? ms[f] > 0 && ms[f] <= wall_ms[f] : ms[f] == -1;
        if (!frame_ok) fprintf(stderr, "【红】帧 %d 读数 %.4f 毫秒（这一帧墙钟 %.3f 毫秒；期望 %s）\n", f, ms[f], wall_ms[f], expect_time ? "> 0 且不超过墙钟" : "-1");
        ok &= frame_ok;
        const int calls = adpf_epoch ? SEGS : 0;
        const int measured = expect_time ? calls : 0;
        const uint64_t ns = adpf_frames[f].ns;
        adpf_timed += adpf_frames[f].measured;
        const int adpf_ok = adpf_frames[f].calls == calls && adpf_frames[f].measured == measured &&
                            (measured ? ns > 0 && (double)ns / 1e6 <= wall_ms[f] : ns == 0);
        if (!adpf_ok)
            fprintf(stderr, "【红】帧 %d ADPF 回调 %d 次、有效 %d 段、时长 %llu 纳秒（期望回调 %d 次、有效 %d 段）\n",
                    f, adpf_frames[f].calls, adpf_frames[f].measured, (unsigned long long)ns, calls, measured);
        ok &= adpf_ok;
    }
    if (!withdraw) {
        REQUIRE(present_completions == !!adpf_epoch && adpf_frames[FRAMES].calls == !!adpf_epoch);
        REQUIRE(adpf_frames[FRAMES].measured == (adpf_epoch && expect_time));
        REQUIRE(!adpf_epoch || (present_completed_ns >= present_begin && present_completed_ns <= mono_ns()));
    }
    if (g_legacy_mode) {
        const int legacy_expected = g_debug_ts ? FRAMES * SEGS : 0;
        printf("gpu-time diagnostic mask legacy_segments=%d/%d present_complete=%d/1\n",
               legacy_segments, legacy_expected, legacy_frames);
        REQUIRE(legacy_segments == legacy_expected && legacy_frames == 1);
        printf("gpu-time legacy dq=%d segments=%d/%d present_complete=%d\n",
               g_dq_on, legacy_segments, FRAMES * SEGS, legacy_frames);
    }
    printf("gpu-time mode=%s dq=%d timed_segments=%d/%d frame_ms=%.4f,%.4f,%.4f,%.4f none=%.0f ADPF=%d/%d present_complete=%d present_measured=%d %s\n",
           mode, g_dq_on, timed, FRAMES * SEGS, ms[0], ms[1], ms[2], ms[3], none_ms,
           adpf_timed, FRAMES * SEGS, present_completions, adpf_frames[FRAMES].measured, ok ? "ok" : "FAIL");
    return ok ? 0 : 1;
}
