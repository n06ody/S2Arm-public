// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Real replay attachment writes, Vulkan image creation and shader sampling.
#define main backend_fixture_main
#include "t_backend_vk.c"
#undef main
#include "nvn_mtl.h"
#include "nvn_tex.h"
#include "rp_exec.h"
#include "rp_res.h"
#include "replay_pre_cmd_fixture.h"
#include "rp_shader.h"
#include "rp_state.h"
#include "nvn_unimpl.h"

int g_s2a_logfd = 2, s2a_nvn_rast_flip;
static struct rp_prog compute, graphics;
int rp_shader_resolve_compute(const struct rp_prog **out) { *out = &compute; return 0; }
// 独立夹具没有平台抓帧目录。
const char *nvn_plat_dir(int which) { (void)which; return NULL; }
int rp_shader_resolve(const struct rp_shader_req *req, const struct rp_prog **out) {
    (void)req;
    *out = &graphics;
    return 0;
}
const prog_t *nvn_prog_snap_get(uint64_t serial, uint8_t keys[6][8], uint8_t *ok, uint8_t stages[6]) {
    (void)serial; (void)keys; (void)ok; (void)stages;
    return NULL;
}
uint64_t nvn_ga2ca(uint64_t addr) { return addr; }
int nvn_dpool_base(const void *pool, int type) { (void)pool; (void)type; return 0; }
int rp_post_gpu_write(uint64_t addr, uint64_t size) { (void)addr; (void)size; CHECK(0, "unexpected buffer writeback"); return 0; }
void rp_occl_draw(nvn_gpu_cmd c) { (void)c; }
static nvn_gpu_cmd active;
static uint64_t fence_signal;
int rp_perf_active = 1;   // 宿主替身：打开 rp_perf_add 的内联门
void rp_perf_add_slow(int index, uint64_t value) { (void)index; (void)value; }
uint64_t rp_seg_serial(void) { return fence_signal + 1; }
uint64_t rp_sub_serial(void) { return fence_signal + 1; }
// Every recorded command is submitted once with the next value in rp_side_commit.
uint64_t rp_sub_fence(void) { return fence_signal + 1; }
int rp_fence_done(uint64_t value) { return nvn_gpu_fence_done() >= value; }
int rp_occl_want(void) { return 0; }
void rp_occl_pass_opened(int declared) { CHECK(!declared, "unexpected occlusion"); }
void rp_occl_pass_closed(void) {}
void rp_occl_pause(nvn_gpu_cmd c) { (void)c; }
nvn_gpu_cmd rp_xfer_cmd(uint64_t *last_sub) {
    *last_sub = rp_sub_serial();
    return active;
}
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
    CHECK(OK(rc), "AFBC submit: %s", err.why);
    return OK(rc) ? fence : 0;
}

enum { RT_WIDTH = 6, RT_HEIGHT = 4 };
static int lose_upgrade_pixels;
static struct {
    VkFormat format;
    VkImageUsageFlags usage;
    VkImageCreateFlags flags;
    uint32_t formats;
    unsigned creates, storage_creates;
} image_create;

extern __typeof__(nvn_plat_flag) __real_nvn_plat_flag;
int __wrap_nvn_plat_flag(const char *name, int value) {
    if (!strcmp(name, "nvk_dq")) {
        const char *dq = getenv("S2A_TEST_NVK_DQ");
        if (dq) return strcmp(dq, "0") != 0;
    }
    return __real_nvn_plat_flag(name, value);
}

extern __typeof__(nvn_gpu_tex_copy_storage) __real_nvn_gpu_tex_copy_storage;
int __wrap_nvn_gpu_tex_copy_storage(nvn_gpu_cmd c, nvn_gpu_tex src, nvn_gpu_tex dst) {
    if (!lose_upgrade_pixels) return __real_nvn_gpu_tex_copy_storage(c, src, dst);
    // Replace the preservation copy with deterministic zeroes across the same subresources.
    nvn_gpu_view view = NULL;
    nvn_gpu_err err = {0};
    const float zero[4] = {0};
    if (!OK(nvn_gpu_view_create(dst, NULL, &view, &err))) return 0;
    nvn_gpu_clear_view(c, view, zero, NULL, 0);
    nvn_gpu_view_release(view);
    return nvn_gpu_cmd_record_ok(c);
}

extern __typeof__(vkCreateImage) __real_vkCreateImage;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateImage(VkDevice dev, const VkImageCreateInfo *ci,
                                                     const VkAllocationCallbacks *alloc, VkImage *out) {
    const VkResult rc = __real_vkCreateImage(dev, ci, alloc, out);
    if (rc == VK_SUCCESS && ci->format == image_create.format &&
        ci->extent.width == RT_WIDTH && ci->extent.height == RT_HEIGHT &&
        (ci->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        image_create.creates++;
        image_create.storage_creates += !!(ci->usage & VK_IMAGE_USAGE_STORAGE_BIT);
        image_create.usage = ci->usage;
        image_create.flags = ci->flags;
        image_create.formats = 0;
        for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
                image_create.formats = ((const VkImageFormatListCreateInfo *)p)->viewFormatCount;
    }
    return rc;
}

static void attachment_sample(nvn_gpu_pipe pipeline, nvn_gpu_samp sampler, int nvn_fmt, VkFormat vk_fmt,
                              const float value[4], uint64_t serial, int has_twin) {
    tex_t texture = {.serial = serial, .d = {
        .target = NVN_TEXTURE_TARGET_2D, .format = nvn_fmt, .width = RT_WIDTH, .height = RT_HEIGHT,
        .depth = 1, .levels = 1, .flags = NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE,
    }};
    nvn_tex_layout(&texture.d, &texture.L);
    image_create.format = vk_fmt;
    image_create.creates = 0;
    const p_set_rt rt = {.n = 1, .color = {&texture}};
    p_clear_color clear = {.index = 0, .mask = 15};
    memcpy(clear.rgba, value, sizeof clear.rgba);
    nvn_gpu_buf output = make_buf(2 * sizeof clear.rgba, NVN_GPU_MEM_SHARED, NULL);

    active = begin_cmd();
    rp_pass_set_rt(active, &rt);
    rp_pass_clear_color(active, &clear, &clear);
    rp_pass_flush(active);
    nvn_gpu_view view = rp_view_for(&texture, NULL, active);
    CHECK(view, "AFBC sampled attachment view format=%d", nvn_fmt);
    if (view) {
        const nvn_gpu_binding bind[] = {
            {.ent = 0, .cls = NVN_GPU_RES_TEX_SAMP, .u.ts = {.view = view, .samp = sampler}},
            {.ent = 1, .cls = NVN_GPU_RES_SSBO, .u.b = {.buf = output, .len = 2 * sizeof clear.rgba}},
        };
        nvn_gpu_set_pipe(active, pipeline);
        nvn_gpu_bind(active, NVN_GPU_SH_CS, bind, 2);
        nvn_gpu_dispatch(active, pipeline, 2, 1, 1, NULL, 0);
    }

    nvn_gpu_err e = {0};
    const uint64_t fence = rp_side_commit(active);
    const int retired = fence && OK(nvn_gpu_fence_wait(fence, S2A_TEST_FENCE_NS, &e));
    CHECK(retired, "AFBC render/sample completion: %s", e.why);
    active = NULL;

    const int storage = !!(image_create.usage & VK_IMAGE_USAGE_STORAGE_BIT);
    const int mut = !!(image_create.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT);
    const int expected_mut = has_twin;
    const uint32_t expected_formats = has_twin ? 2 : 0;
    CHECK(image_create.creates == 1, "AFBC format=%d attachment creates expected=1 actual=%u", nvn_fmt, image_create.creates);
    CHECK(!storage, "AFBC format=%d initial STORAGE expected=0 actual=%d", nvn_fmt, storage);
    CHECK(mut == expected_mut && image_create.formats == expected_formats,
          "AFBC format=%d MUTABLE/list expected=%d/%u actual=%d/%u",
          nvn_fmt, expected_mut, expected_formats, mut, image_create.formats);
    unsigned matched = 0;
    if (retired && view) {
        const float *pixels = (const float *)buf_cpu(output);
        for (unsigned i = 0; i < 2; i++)
            matched += !memcmp(pixels + 4 * i, value, sizeof clear.rgba);
    }
    CHECK(matched == 2, "AFBC format=%d render/sample exact texels %u/2", nvn_fmt, matched);
    printf("AFBC_ATTACHMENT nvn=%d usage=%#x flags=%#x formats=%u texels=%u/2\n",
           nvn_fmt, image_create.usage, image_create.flags, image_create.formats, matched);
    nvn_gpu_buf_release(output, NULL, NULL);
}

enum { UPGRADE_LEVELS = 2, UPGRADE_LAYERS = 2, UPGRADE_SUBRESOURCE_BYTES = 128, UPGRADE_POOL_STRIDE = 65536 };
static _Alignas(65536) uint8_t guest_storage[2 * UPGRADE_POOL_STRIDE];
static pool_t upgrade_pool = {.mem = guest_storage, .size = sizeof guest_storage, .flags = NVN_MEMORY_POOL_FLAGS_CPU_CACHED};
void nvn_be_tex_cpu_inferred(const tex_t *texture);

static const nvn_gpu_layout_ent img_entry = {.binding = 0, .cls = NVN_GPU_RES_IMAGE,
    .count = 1, .access = NVN_GPU_ACC_RW, .src_kind = NVN_RB_IMG, .src_reg2 = UINT16_MAX};

static int upgrade_shaders(const char *dir) {
    compute.is_compute = 1;
    compute.nent[0] = graphics.nent[1] = 1;
    compute.ent[0][0] = graphics.ent[1][0] = img_entry;
    compute.ent[0][0].stages = 1u << NVN_GPU_SH_CS;
    graphics.ent[1][0].stages = 1u << NVN_GPU_SH_FS;
    compute.dtt[0][0] = graphics.dtt[1][0] = NVN_TEXTURE_TARGET_2D + 1;
    graphics.color_out_mask = 15;
    const nvn_gpu_layout cs = {.ent = compute.ent[0], .nent = 1};
    const nvn_gpu_layout fs = {.ent = graphics.ent[1], .nent = 1};
    compute.sh[0] = load_one_shader(dir, "afbc_storage.comp", NVN_GPU_SH_CS, &cs);
    graphics.sh[0] = load_one_shader(dir, "libpack_full.vert", NVN_GPU_SH_VS, NULL);
    graphics.sh[1] = load_one_shader(dir, "afbc_storage.frag", NVN_GPU_SH_FS, &fs);
    return compute.sh[0] && graphics.sh[0] && graphics.sh[1];
}

// 覆盖底图不带 STORAGE，以及底图带 STORAGE 但附件专用视图剥掉该位两种情况。
static void reject_nonstorage_view(int attachment_only) {
    nvn_gpu_tex_desc desc = {.d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8,
                                  .width = 4, .height = 4, .depth = 1, .levels = 1},
                             .usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED};
    if (attachment_only) desc.usage |= NVN_GPU_TEX_STORAGE;
    nvn_gpu_err err = {0};
    nvn_gpu_tex tex = NULL;
    nvn_gpu_view view = NULL;
    nvn_gpu_pipe pipe = NULL;
    const nvn_gpu_stage_desc cs = {.sh = compute.sh[0]};
    CHECK(OK(nvn_gpu_tex_create(&desc, &tex, &err)), "unsupported bind texture setup: %s", err.why);
    if (tex) {
        const nvn_gpu_rc rc = attachment_only ? nvn_gpu_view_create_color_attachment(tex, NULL, &view, &err)
                                              : nvn_gpu_view_create(tex, NULL, &view, &err);
        CHECK(OK(rc), "unsupported bind view setup: %s", err.why);
    }
    CHECK(OK(nvn_gpu_cpipe_get(&cs, NVN_GPU_PIPE_SYNC, &pipe, &err)), "unsupported bind pipeline: %s", err.why);
    if (view && pipe) {
        nvn_gpu_cmd cmd = begin_cmd();
        const nvn_gpu_binding bind = {.ent = 0, .cls = NVN_GPU_RES_IMAGE, .u.view = view};
        nvn_gpu_set_pipe(cmd, pipe);
        CHECK(nvn_gpu_cmd_record_ok(cmd), "storage rejection probe starts recordable");
        nvn_gpu_bind(cmd, NVN_GPU_SH_CS, &bind, 1);
        CHECK(!nvn_gpu_cmd_record_ok(cmd), "invalid IMAGE must fail at bind, attachment_only=%d", attachment_only);
        nvn_gpu_cmd_abort(cmd);
    }
    if (view) nvn_gpu_view_release(view);
    if (tex) nvn_gpu_tex_release(tex);
}

static view_t upgrade_view(uint32_t level, uint32_t layer) {
    return (view_t){.set_levels = 1, .base_level = level, .nlevels = 1, .set_layers = 1,
                    .min_layer = layer, .nlayers = 1, .set_target = 1, .target = NVN_TEXTURE_TARGET_2D};
}

static void test_storage_upgrade(int graphic, unsigned round) {
    tex_t texture = {.serial = 10 + 10 * graphic + round, .pool = &upgrade_pool,
                     .mem = guest_storage, .off = graphic * UPGRADE_POOL_STRIDE, .d = {
        .target = NVN_TEXTURE_TARGET_2D_ARRAY, .format = NVN_FORMAT_RGBA8, .width = RT_WIDTH,
        .height = RT_HEIGHT, .depth = UPGRADE_LAYERS, .levels = UPGRADE_LEVELS,
        .flags = NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE,
    }};
    texture.mem += texture.off;
    nvn_tex_layout(&texture.d, &texture.L);
    CHECK(texture.L.size && texture.L.size <= UPGRADE_POOL_STRIDE, "AFBC upgrade pool bounds: %llu", (unsigned long long)texture.L.size);
    tex_t raster_out = {.serial = 4, .d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8,
                         .width = 4, .height = 4, .depth = 1, .levels = 1}};
    const unsigned before = image_create.storage_creates;
    const unsigned create_before = image_create.creates;

    // CPU-backed lifetime makes the old physical image leave the replay table at Finalize.
    nvn_be_tex_cpu_inferred(&texture);
    const view_t img_view = upgrade_view(0, 0);
    nvn_be_reg_tex(1, &texture, &img_view);
    rp_S.img[graphic ? 1 : 5][0] = 1;
    active = begin_cmd();
    for (uint32_t level = 0; level < UPGRADE_LEVELS; level++) {
        for (uint32_t layer = 0; layer < UPGRADE_LAYERS; layer++) {
            const p_set_rt rt = {.n = 1, .color = {&texture}, .has_cview = {1},
                                 .cview = {upgrade_view(level, layer)}};
            const p_clear_color clear = {.index = 0, .mask = 15, .rgba = {1, layer, level, 1}};
            rp_pass_set_rt(active, &rt);
            rp_pass_clear_color(active, &clear, &clear);
            rp_pass_flush(active);
        }
    }
    const unsigned storage_at_creation = image_create.storage_creates - before;
    CHECK(image_create.creates - create_before == 1, "AFBC %s round=%u physically recreated one texture",
          graphic ? "FS" : "CS", round);
    const unsigned expected_premarked = round > 1;
    CHECK(storage_at_creation == expected_premarked,
          "AFBC %s round=%u premarked expected=%u actual=%u", graphic ? "FS" : "CS",
          round, expected_premarked, storage_at_creation);
    nvn_gpu_buf output = make_buf(5 * UPGRADE_SUBRESOURCE_BYTES, NVN_GPU_MEM_SHARED, NULL);
    if (graphic) {
        const p_set_rt rt = {.n = 1, .color = {&raster_out}};
        rp_pass_set_rt(active, &rt);
        rp_pass_prepare_draw(active, 15);
        CHECK(rp_pass_begin(active), "AFBC graphic upgrade starts with an active unrelated pass");
        const p_draw draw = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
        rp_draw(active, &draw, NULL, &draw);
    } else {
        const p_dispatch dispatch = {.x = 1, .y = 1, .z = 1};
        rp_dispatch(active, &dispatch, &dispatch);
    }
    rp_pass_flush(active);

    const unsigned upgraded = image_create.storage_creates - before - storage_at_creation;
    CHECK(upgraded == (unsigned)(round == 1),
          "AFBC %s round=%u upgrades expected=%d actual=%u",
          graphic ? "FS" : "CS", round, round == 1, upgraded);
    nvn_gpu_tex host = rp_tex_backend_by_serial(texture.serial);
    CHECK(host, "AFBC upgraded texture is still in the replay table");
    if (host) for (uint32_t level = 0; level < UPGRADE_LEVELS; level++) {
        for (uint32_t layer = 0; layer < UPGRADE_LAYERS; layer++) {
            const uint32_t row = (RT_WIDTH >> level) * 4;
            nvn_gpu_copy_tex_buf(active, host, level, layer, NULL, output,
                                 (level * UPGRADE_LAYERS + layer) * UPGRADE_SUBRESOURCE_BYTES,
                                 row, row * (RT_HEIGHT >> level));
        }
    }
    if (graphic) {
        host = rp_tex_backend_by_serial(raster_out.serial);
        if (host) nvn_gpu_copy_tex_buf(active, host, 0, 0, NULL, output, 4 * UPGRADE_SUBRESOURCE_BYTES, 16, 64);
    }
    nvn_gpu_err err = {0};
    const uint64_t fence = rp_side_commit(active);
    const int retired = fence && OK(nvn_gpu_fence_wait(fence, S2A_TEST_FENCE_NS, &err));
    CHECK(retired, "AFBC storage upgrade commands completed: %s", err.why);
    active = NULL;
    unsigned matched = 0, total = 0;
    if (retired) {
        const uint8_t *pixels = buf_cpu(output);
        for (unsigned level = 0; level < UPGRADE_LEVELS; level++) {
            for (unsigned layer = 0; layer < UPGRADE_LAYERS; layer++) {
                const uint8_t *part = pixels + (level * UPGRADE_LAYERS + layer) * UPGRADE_SUBRESOURCE_BYTES;
                const unsigned n = (RT_WIDTH >> level) * (RT_HEIGHT >> level);
                for (unsigned i = 0; i < n; i++) {
                    const uint8_t want[] = {255, (layer || (!level && !i)) ? 255 : 0, level ? 255 : 0, 255};
                    matched += !memcmp(part + i * 4, want, sizeof want);
                }
                total += n;
            }
        }
        if (graphic) {
            const uint8_t want[] = {255, 0, 0, 255};
            CHECK(!memcmp(pixels + 4 * UPGRADE_SUBRESOURCE_BYTES, want, sizeof want),
                  "AFBC FS imageLoad reads exact pre-upgrade color");
        }
    }
    CHECK(total == 60 && matched == total && !nvn_unimpl_kinds(), "AFBC subresources exact=%u/60", matched);
    printf("AFBC_STORAGE stage=%s round=%u premarked=%u upgrades=%u texels=%u/60\n",
           graphic ? "FS" : "CS", round, storage_at_creation, upgraded, matched);
    nvn_gpu_buf_release(output, NULL, NULL);
    // Remove the target snapshots before Finalize so the next round starts from a new backing.
    rp_pass_reset();
    nvn_be_tex_release(&texture);
    CHECK(!rp_tex_backend_by_serial(texture.serial), "AFBC Finalize removed the texture serial");
}

static void test_cross_format(nvn_gpu_pipe pipeline, nvn_gpu_samp sampler, int parked_clear) {
    tex_t texture = {.serial = parked_clear ? 5 : 2, .d = {
        .target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA16F, .width = RT_WIDTH, .height = RT_HEIGHT,
        .depth = 1, .levels = 1, .flags = NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE,
    }};
    const view_t as_uint = {.set_format = 1, .format = NVN_FORMAT_RG32UI};
    image_create.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    const unsigned before = image_create.creates;
    nvn_gpu_buf output = make_buf(16, NVN_GPU_MEM_SHARED, NULL);
    active = begin_cmd();
    if (parked_clear) {
        texture.pool = &upgrade_pool;
        texture.mem = guest_storage;
        nvn_tex_layout(&texture.d, &texture.L);
        const p_set_rt rt = {.n = 1, .color = {&texture}, .has_cview = {1}, .cview = {as_uint}};
        const p_clear_tex clear = {.tex = &texture, .r = {0, 0, 0, RT_WIDTH, RT_HEIGHT, 1},
                                   .mask = 15, .value_type = CLEAR_TEX_FLOAT,
                                   .c.f = {0.25f, -0.5f, 2.0f, 0.125f}};
        rp_pass_set_rt(active, &rt);
        rp_op_clear_tex(active, &clear, &clear);
        CHECK(rp_tex_clear_active == 1, "AFBC full ClearTex is parked before attachment format upgrade");
        rp_pass_prepare_draw(active, 15);
        CHECK(rp_pass_begin(active), "AFBC begin pass with RG32UI attachment");
        rp_pass_end(active);
    }
    nvn_be_reg_tex(2, &texture, &as_uint);
    nvn_gpu_view view = rp_view_by_id(2, active, NULL);
    CHECK(view, "AFBC RGBA16F -> RG32UI view built");
    if (view) {
        const nvn_gpu_binding binds[] = {
            {.ent = 0, .cls = NVN_GPU_RES_TEX_SAMP, .u.ts = {.view = view, .samp = sampler}},
            {.ent = 1, .cls = NVN_GPU_RES_SSBO, .u.b = {.buf = output, .len = 16}},
        };
        nvn_gpu_set_pipe(active, pipeline);
        nvn_gpu_bind(active, NVN_GPU_SH_CS, binds, 2);
        nvn_gpu_dispatch(active, pipeline, 1, 1, 1, NULL, 0);
    }
    nvn_gpu_err err = {0};
    const uint64_t fence = rp_side_commit(active);
    const int retired = fence && OK(nvn_gpu_fence_wait(fence, S2A_TEST_FENCE_NS, &err));
    active = NULL;
    const uint32_t want[] = {0xb8003400u, 0x30004000u, 0, 1};
    const int exact = view && retired && !memcmp(buf_cpu(output), want, sizeof want);
    const unsigned upgrades = image_create.creates - before;
    const unsigned expected_creates = parked_clear ? 2 : 1;
    CHECK(exact && upgrades == expected_creates,
          "AFBC RGBA16F -> RG32UI expected exact bits after one upgrade (parked=%d)", parked_clear);
    printf("AFBC_%s creates=%u exact=%d\n", parked_clear ? "PARKED_VIEW" : "VIEW", upgrades, exact);
    nvn_gpu_buf_release(output, NULL, NULL);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    lose_upgrade_pixels = getenv("S2A_TEST_AFBC_LOSE_PIXELS") != NULL;
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "device creation failed: %s\n", why);
        return 2;
    }
    printf("device: %s\n", g_dev.properties.deviceName);
    g_desc = (nvn_gpu_open_desc){.host_device = &g_dev, .app_label = "replay-afbc-rt"};
    if (!open_backend()) return 2;
    CHECK(g_dev.image_format_list_enabled, "AFBC fixture requires the real image format list extension");
    const nvn_gpu_layout_ent entries[] = {
        {.binding = 0, .cls = NVN_GPU_RES_TEX_SAMP, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_CS},
        {.binding = 1, .cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_W, .count = 1, .stages = 1u << NVN_GPU_SH_CS},
    };
    const nvn_gpu_layout layout = {.ent = entries, .nent = 2};
    nvn_gpu_shader shader = NULL;
    nvn_gpu_pipe pipeline = mk_cpipe(argv[1], "afbc_sample.comp", &layout, &shader);
    const samp_par sp = {0};
    nvn_gpu_samp sampler = NULL;
    nvn_gpu_err e = {0};
    CHECK(pipeline && OK(nvn_gpu_samp_create(&sp, &sampler, &e)), "AFBC sampling setup: %s", e.why);
    if (pipeline && sampler) {
        const float rgba8[4] = {1, 0, 1, 1};
        const float rgba16[4] = {0.25f, -0.5f, 2.0f, 0.125f};
        attachment_sample(pipeline, sampler, NVN_FORMAT_RGBA8, VK_FORMAT_R8G8B8A8_UNORM, rgba8, 1, 1);
        attachment_sample(pipeline, sampler, NVN_FORMAT_RGBA16F, VK_FORMAT_R16G16B16A16_SFLOAT, rgba16, 2, 0);
        const float rg11b10[4] = {0.5f, 0.25f, 1.0f, 1.0f};
        attachment_sample(pipeline, sampler, NVN_FORMAT_R11G11B10F, VK_FORMAT_B10G11R11_UFLOAT_PACK32,
                          rg11b10, 3, 0);
        nvn_gpu_shader uint_shader = NULL;
        const nvn_gpu_pipe uint_pipe = mk_cpipe(argv[1], "afbc_uint_sample.comp", &layout, &uint_shader);
        CHECK(uint_pipe, "AFBC load uint sampling shader");
        if (uint_pipe) {
            test_cross_format(uint_pipe, sampler, 0);
            test_cross_format(uint_pipe, sampler, 1);
        }
        if (uint_shader) nvn_gpu_shader_release(uint_shader);
    }
    rp_pass_reset();
    image_create.format = VK_FORMAT_R8G8B8A8_UNORM;
    const int shaders_ok = upgrade_shaders(argv[1]);
    CHECK(shaders_ok, "AFBC load compute and graphics storage shaders");
    if (shaders_ok) {
        reject_nonstorage_view(0);
        reject_nonstorage_view(1);
        rp_state_reset();
        rp_draw_reset();
        nvn_unimpl_reset();
        rp_S.color.logic_op = NVN_LOGIC_OP_COPY;
        rp_S.chmask.mask = 15;
        rp_S.poly.mode = NVN_POLYGON_MODE_FILL;
        for (int graphic = 0; graphic < 2; graphic++)
            for (unsigned round = 1; round <= 3; round++)
                test_storage_upgrade(graphic, round);
        rp_draw_reset();
    }
    if (compute.sh[0]) nvn_gpu_shader_release(compute.sh[0]);
    if (graphics.sh[0]) nvn_gpu_shader_release(graphics.sh[0]);
    if (graphics.sh[1]) nvn_gpu_shader_release(graphics.sh[1]);
    uint64_t counts[4] = {0};
    CHECK(rp_tex_afbc_take(counts), "AFBC ledger is available on the Vulkan backend");
    const uint64_t want[4] = {7, 2, 2, 4};
    CHECK(!memcmp(counts, want, sizeof counts), "AFBC ledger counts actual creations, upgrades and premarks");
    printf("AFBC_LEDGER created_no_storage=%llu upgraded_storage=%llu upgraded_view_fmt=%llu premarked_storage=%llu\n",
           (unsigned long long)counts[0], (unsigned long long)counts[1],
           (unsigned long long)counts[2], (unsigned long long)counts[3]);
    rp_res_reset();
    if (shader) nvn_gpu_shader_release(shader);
    if (sampler) nvn_gpu_samp_release(sampler);
    CHECK(OK(nvn_gpu_close(5000000000ull, &e)), "AFBC close: %s", e.why);
    s2a_vk_device_destroy(&g_dev, 1);
    printf("AFBC_RESULT failures=%d\n", g_fail);
    return g_fail != 0;
}
