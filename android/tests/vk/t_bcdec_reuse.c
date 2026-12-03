// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main backend_fixture_main
#define __wrap_vkCreateComputePipelines backend_fixture_wrap_compute
#include "t_backend_vk.c"
#undef __wrap_vkCreateComputePipelines
#undef main
#include "nvn_bcdec.h"
#include "s2a_t_result.h"

static pthread_t test_main;
static atomic_uint decoder_calls, decoder_background, decoder_cached;
static atomic_int hold_warm, warm_entered;

static int wait_for(atomic_int *flag) {
    for (unsigned n = 0; n < 2000; n++) {
        if (atomic_load(flag)) return 1;
        nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    return 0;
}

VkResult __wrap_vkCreateComputePipelines(VkDevice d, VkPipelineCache cache, uint32_t count,
                                       const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                       VkPipeline *out) {
    const VkSpecializationInfo *spec = ci->stage.pSpecializationInfo;
    if (spec && spec->mapEntryCount == 2 && spec->dataSize == 8) {
        atomic_fetch_add(&decoder_calls, count);
        if (cache && cache == g_plc_rec.last_cache) atomic_fetch_add(&decoder_cached, count);
        if (!pthread_equal(pthread_self(), test_main)) {
            if (atomic_load(&hold_warm)) {
                atomic_store(&warm_entered, 1);
                while (atomic_load(&hold_warm)) nanosleep(&(struct timespec){0, 1000000}, NULL);
            }
            atomic_fetch_add(&decoder_background, count);
        }
    }
    return __real_vkCreateComputePipelines(d, cache, count, ci, a, out);
}

static unsigned output_temps, input_images, private_pools, image_binds, image_views;

extern __typeof__(vkCreateImage) __real_vkCreateImage;
VkResult __wrap_vkCreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out) {
    VkResult rc = __real_vkCreateImage(d, ci, a, out);
    if (rc == VK_SUCCESS && ci->usage == (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        output_temps++;
    if (rc == VK_SUCCESS && ci->usage == (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) &&
        (ci->format == VK_FORMAT_R32G32_UINT || ci->format == VK_FORMAT_R32G32B32A32_UINT))
        input_images++;
    return rc;
}

extern __typeof__(vkCreateDescriptorPool) __real_vkCreateDescriptorPool;
VkResult __wrap_vkCreateDescriptorPool(VkDevice d, const VkDescriptorPoolCreateInfo *ci,
                                       const VkAllocationCallbacks *a, VkDescriptorPool *out) {
    VkResult rc = __real_vkCreateDescriptorPool(d, ci, a, out);
    if (rc == VK_SUCCESS && ci->maxSets == 1 && ci->poolSizeCount == 2 &&
        ci->pPoolSizes[0].type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
        ci->pPoolSizes[1].type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE)
        private_pools++;
    return rc;
}

extern __typeof__(vkBindImageMemory) __real_vkBindImageMemory;
VkResult __wrap_vkBindImageMemory(VkDevice d, VkImage image, VkDeviceMemory memory, VkDeviceSize offset) {
    VkResult rc = __real_vkBindImageMemory(d, image, memory, offset);
    if (rc == VK_SUCCESS) image_binds++;
    return rc;
}

extern __typeof__(vkCreateImageView) __real_vkCreateImageView;
VkResult __wrap_vkCreateImageView(VkDevice d, const VkImageViewCreateInfo *ci,
                                 const VkAllocationCallbacks *a, VkImageView *out) {
    VkResult rc = __real_vkCreateImageView(d, ci, a, out);
    if (rc == VK_SUCCESS) image_views++;
    return rc;
}

// 每层各用不同的压缩字节；BC7 固定合法的 mode 6，BC6H 固定合法的单区模式。
static void family_blocks(uint32_t format, unsigned layer, unsigned mip, unsigned count, unsigned bb, uint8_t *dst) {
    uint64_t rng = UINT64_C(0x9e3779b97f4a7c15) ^ ((uint64_t)format << 40) ^ (layer * 257 + mip * 17);
    for (unsigned i = 0; i < count * bb; i++) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        dst[i] = (uint8_t)rng;
    }
    for (unsigned i = 0; i < count; i++) {
        uint8_t *block = dst + i * bb;
        if (format == 0x4d || format == 0x4e) block[0] = (block[0] & 0x80) | 0x40;
        if (format == 0x4f || format == 0x50) block[0] = (block[0] & 0xe0) | 3;
    }
}

static void test_family(uint32_t format, int poison, uint64_t ticket, nvn_gpu_tex reuse, int overwrite) {
    enum { W = 9, H = 7, MIPS = 2, LAYERS = 2, N = MIPS * LAYERS, SLOT = 512 };
    static const uint32_t physical[] = {
        NVN_FORMAT_RGBA8, NVN_FORMAT_RGBA8, NVN_FORMAT_RGBA8, NVN_FORMAT_RGBA8,
        NVN_FORMAT_RGBA8, NVN_FORMAT_RGBA8, NVN_FORMAT_RGBA8, NVN_FORMAT_RGBA8,
        NVN_FORMAT_R8, NVN_FORMAT_R8SN, NVN_FORMAT_RG8, NVN_FORMAT_RG8SN,
        NVN_FORMAT_RGBA8, NVN_FORMAT_RGBA8, NVN_FORMAT_RGBA16F, NVN_FORMAT_RGBA16F,
    };
    nvn_gpu_tex_desc desc = {.d = {.format = format, .target = NVN_TEXTURE_TARGET_2D_ARRAY,
        .width = W, .height = H, .depth = LAYERS, .levels = MIPS}, .usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD};
    int block_width, block_height;
    const unsigned bb = (unsigned)nvn_fmt_bpb(format, &block_width, &block_height);
    uint32_t cpu_format;
    int bpp = 0;
    nvn_gpu_err err = {0};
    nvn_gpu_tex tex = NULL, bytes_tex = NULL;
    nvn_gpu_buf pix = NULL, blocks = NULL;
    CHECK(nvn_bc_unpacked(format, &cpu_format, &bpp) && (bb == 8 || bb == 16), "BC family fixture format %#x", format);
    if (!bpp || (bb != 8 && bb != 16)) goto done;
    tex = reuse;
    if (!tex) CHECK(OK(nvn_gpu_tex_create(&desc, &tex, &err)) && tex, "BC family %#x texture: %s", format, err.why);
    desc.d.format = physical[format - 0x41];
    CHECK(OK(nvn_gpu_tex_create(&desc, &bytes_tex, &err)) && bytes_tex, "BC family %#x readback texture: %s", format, err.why);
    pix = make_buf(N * SLOT, NVN_GPU_MEM_SHARED, NULL);
    blocks = make_buf(N * SLOT, NVN_GPU_MEM_SHARED, NULL);
    if (!tex || !bytes_tex || !pix || !blocks) goto done;

    uint64_t expected[N][SLOT / 8];
    uint8_t src[N][96];
    for (unsigned i = 0; i < N; i++) {
        const unsigned l = i / LAYERS, y = i % LAYERS, w = W >> l, h = H >> l;
        const unsigned bw = (w + 3) / 4, bh = (h + 3) / 4, pitch = bw * bb;
        family_blocks(format, y, l, bw * bh, bb, src[i]);
        uint8_t *want = (uint8_t *)expected[i];
        CHECK(!nvn_bc_decode(format, src[i], pitch, w, h, want, w * bpp), "BC CPU reference %#x", format);
        if (format == 0x41 || format == 0x45)
            for (unsigned k = 3; k < w * h * 4; k += 4) want[k] = 255;
    }

    nvn_gpu_cmd c = begin_cmd();
    const unsigned first_input = input_images, first_output = output_temps, first_pool = private_pools;
    const unsigned first_views = image_views, first_binds = image_binds;
    for (unsigned i = 0; i < N; i++) {
        const unsigned l = i / LAYERS, y = i % LAYERS, w = W >> l, h = H >> l;
        const unsigned pitch = ((w + 3) / 4) * bb, size = pitch * ((h + 3) / 4);
        const NVNcopyRegion region = {0, 0, 0, (int)w, (int)h, 1};
        uint8_t submitted[96];
        memcpy(submitted, src[i], size);
        if ((poison && i == 1) || overwrite) memset(submitted, 0, bb);
        nvn_gpu_tex_upload(c, tex, l, y, &region, submitted, pitch, size);
        if (overwrite) nvn_gpu_tex_upload(c, tex, l, y, &region, src[i], pitch, size);
    }
    const unsigned in = input_images - first_input, out = output_temps - first_output;
    const unsigned pools = private_pools - first_pool;
    const unsigned views = image_views - first_views, binds = image_binds - first_binds;
    CHECK(in == MIPS && out == MIPS && !pools && views == 2 * MIPS && binds == 2 * MIPS,
          "BC scratch reuse %#x input=%u output=%u private-pools=%u binds=%u views=%u expected=2/2/0/4/4",
          format, in, out, pools, binds, views);
    for (unsigned i = 0; i < N; i++) {
        const unsigned l = i / LAYERS, y = i % LAYERS, w = W >> l, h = H >> l;
        const unsigned pitch = ((w + 3) / 4) * bb, height = (h + 3) / 4;
        nvn_gpu_copy_tex(c, tex, l, y, NULL, bytes_tex, l, y, NULL);
        nvn_gpu_copy_tex_buf(c, bytes_tex, l, y, NULL, pix, i * SLOT, w * bpp, w * h * bpp);
        nvn_gpu_copy_tex_buf(c, tex, l, y, NULL, blocks, i * SLOT, pitch, pitch * height);
    }
    const int waited = OK(nvn_gpu_cmd_commit(c, ticket, on_done, NULL, &err)) &&
                       OK(nvn_gpu_fence_wait(ticket, 5000000000ull, &err));
    CHECK(waited, "BC family %#x submit/wait: %s", format, err.why);
    if (!waited) goto done;

    unsigned dp = 0, db = 0;
    for (unsigned i = 0; i < N; i++) {
        const unsigned l = i / LAYERS, w = W >> l, h = H >> l;
        const unsigned nblocks = ((w + 3) / 4) * ((h + 3) / 4);
        for (unsigned k = 0; k < w * h; k++)
            dp += memcmp(buf_cpu(pix) + i * SLOT + k * bpp, (uint8_t *)expected[i] + k * bpp, bpp) != 0;
        for (unsigned k = 0; k < nblocks; k++)
            db += memcmp(buf_cpu(blocks) + i * SLOT + k * bb, src[i] + k * bb, bb) != 0;
    }
    printf("BC family %#x input=%u output=%u private-pools=%u binds=%u views=%u pixels=150 blocks=14 mismatches=%u/%u\n",
           format, in, out, pools, binds, views, dp, db);
    CHECK(!dp && !db, "BC family pixel/block mismatch format=%#x pixels=%u blocks=%u", format, dp, db);
done:
    if (pix) nvn_gpu_buf_release(pix, NULL, NULL);
    if (blocks) nvn_gpu_buf_release(blocks, NULL, NULL);
    if (tex && !reuse) nvn_gpu_tex_release(tex);
    if (bytes_tex) nvn_gpu_tex_release(bytes_tex);
}

struct warm_test_submit {
    nvn_gpu_cmd cmd;
    nvn_gpu_tex tex;
    uint64_t serial;
    atomic_int entered, done;
    nvn_gpu_rc rc;
    nvn_gpu_err err;
};

static void *warm_test_submit(void *arg) {
    struct warm_test_submit *test = arg;
    atomic_store(&test->entered, 1);
    if (test->tex) {
        const uint8_t blocks[8] = {0x00, 0xf8, 0x00, 0xf8};
        const NVNcopyRegion region = {0, 0, 0, 4, 4, 1};
        nvn_gpu_tex_upload(test->cmd, test->tex, 0, 0, &region, blocks, 8, 8);
    }
    test->rc = nvn_gpu_cmd_commit(test->cmd, test->serial, on_done, NULL, &test->err);
    atomic_store(&test->done, 1);
    return NULL;
}

static void test_decoder_warm(int no_cache) {
    struct warm_test_submit empty = {.serial = 1}, upload = {.serial = 2};
    const int entered = wait_for(&warm_entered);
    CHECK(entered, "BC warm expected a background build before first upload");
    int submitted_while_held = 0;
    if (entered) {
        empty.cmd = begin_cmd();
        pthread_t thread;
        const int started = pthread_create(&thread, NULL, warm_test_submit, &empty) == 0;
        CHECK(started, "BC warm empty submit thread");
        const int submitted = started && wait_for(&empty.done);
        submitted_while_held = submitted && OK(empty.rc);
        CHECK(submitted_while_held, "BC warm queue submit while compilation is held");
        if (started && !submitted) atomic_store(&hold_warm, 0);
        if (started) pthread_join(thread, NULL);
    }

    upload.tex = make_tex(4, 4, NVN_FORMAT_RGBA_DXT1, NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD);
    upload.cmd = begin_cmd();
    if (entered) {
        pthread_t thread;
        const int started = pthread_create(&thread, NULL, warm_test_submit, &upload) == 0;
        CHECK(started, "BC warm first upload thread");
        if (started && atomic_load(&hold_warm)) {
            CHECK(wait_for(&upload.entered), "BC warm first upload entered");
            struct timespec scheduling_window = {0, 20000000};
            nanosleep(&scheduling_window, NULL);
            CHECK(!atomic_load(&upload.done) && atomic_load(&decoder_calls) == 1,
                  "BC warm first upload waits for the reserved decoder");
        }
        atomic_store(&hold_warm, 0);
        if (started) pthread_join(thread, NULL);
    } else {
        atomic_store(&hold_warm, 0);
        warm_test_submit(&upload);
    }
    CHECK(atomic_load(&upload.done) && OK(upload.rc), "BC warm first upload: %s", upload.err.why);
    if (atomic_load(&upload.done) && OK(upload.rc))
        CHECK(OK(nvn_gpu_fence_wait(upload.serial, 5000000000ull, &upload.err)), "BC warm upload fence: %s", upload.err.why);
    nvn_gpu_tex_release(upload.tex);

    const unsigned calls = atomic_load(&decoder_calls), background = atomic_load(&decoder_background);
    const unsigned cached = atomic_load(&decoder_cached);
    printf("BC warm pipelines=%u background=%u cached=%u submit_while_held=%d\n",
           calls, background, cached, submitted_while_held);
    CHECK(calls == 11 && background == 11 && cached == (no_cache ? 0 : 11),
          "BC warm expected 11 background builds using the device cache when enabled, got total=%u background=%u cached=%u",
          calls, background, cached);
}

static void test_warm_close(void) {
    atomic_store(&hold_warm, 1);
    atomic_store(&warm_entered, 0);
    nvn_gpu_err e = {0};
    if (!open_backend()) { CHECK(0, "BC warm second open"); return; }
    CHECK(wait_for(&warm_entered), "BC warm close has a live build");
    nvn_gpu_rc first = nvn_gpu_close(10000000ull, &e);
    atomic_store(&hold_warm, 0);
    nvn_gpu_rc second = nvn_gpu_close(5000000000ull, &e);
    printf("BC warm close first=%d retry=%d\n", first.code, second.code);
    CHECK(first.code == NVN_GPU_E_TIMEOUT && OK(second), "BC warm close preserves resources on timeout");
}

int main(int argc, char **argv) {
    const int wrong_block = argc == 2 && !strcmp(argv[1], "--wrong-block");
    const int no_cache = argc == 2 && !strcmp(argv[1], "--warm-no-cache");
    const int warm = no_cache || (argc == 2 && !strcmp(argv[1], "--warm"));
    if (argc != 1 && !wrong_block && !warm) return 2;
    test_main = pthread_self();
    if (warm) atomic_store(&hold_warm, 1);
    g_plc_flag_off = no_cache;
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "BC scratch device: %s\n", why);
        return 2;
    }
    printf("device: %s\n", g_dev.properties.deviceName);
    g_desc.host_device = &g_dev;
    CHECK(g_dev.bc_decode_forced && g_dev.bc_decode_mask == 0xffffu, "BC scratch needs all 16 forced routes");
    if (!open_backend()) return 2;
    nvn_gpu_err e = {0};
    if (warm) test_decoder_warm(no_cache);
    else if (wrong_block) test_family(0x44, 1, 1, NULL, 0);
    else {
        for (uint32_t f = 0x41; f <= 0x50; f++) test_family(f, 0, f - 0x41 + 1, NULL, 0);
        // 同一张图跨段复用；第二段先写错块再原位覆盖，检验布局和重传顺序。
        nvn_gpu_tex tex = NULL;
        const nvn_gpu_tex_desc desc = {.d = {.format = 0x44, .target = NVN_TEXTURE_TARGET_2D_ARRAY,
            .width = 9, .height = 7, .depth = 2, .levels = 2}, .usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD};
        CHECK(OK(nvn_gpu_tex_create(&desc, &tex, &e)) && tex, "BC overwrite texture: %s", e.why);
        if (tex) {
            test_family(0x44, 0, 17, tex, 0);
            test_family(0x44, 0, 18, tex, 1);
            nvn_gpu_tex_release(tex);
        }
    }
    CHECK(OK(nvn_gpu_close(5000000000ull, &e)), "BC scratch close: %s", e.why);
    if (warm && !no_cache) test_warm_close();
    s2a_vk_device_destroy(&g_dev, 1);
    printf("BC scratch reuse: failures=%d\n", g_fail);
    return S2A_T_RESULT("t_bcdec_reuse", g_fail);
}
