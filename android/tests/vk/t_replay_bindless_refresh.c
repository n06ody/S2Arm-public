// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main pool_fixture_main
#define nvn_plat_flag backend_fixture_flag
#include "t_backend_vk.c"
#undef nvn_plat_flag
#undef main
#include "nvn_dirty.h"
#include "nvn_tex.h"
#include <sys/mman.h>
#include "rp_res.h"
#include "rp_state.h"

enum { BASE = 8, SLOTS = 65, PIXELS = 7 };
static nvn_gpu_cmd active;
static uint64_t segment = 1;
static unsigned image_builds, image_slots;
static int incremental, upload_recovery;
static void (*prepare_write)(void *, size_t);

void dm_fault_hook_register(int (*fn)(void *, int, void *)) { CHECK(fn, "dirty fault hook"); }
void dm_guest_write_prep_register(void (*fn)(void *, size_t)) { prepare_write = fn; }
static uint8_t guest[32768];
static pool_t pool = {.mem = guest, .size = sizeof guest, .flags = NVN_MEMORY_POOL_FLAGS_CPU_CACHED};

int rp_tm_on;
int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_bindless_inc_sync")) return incremental;
    if (upload_recovery && !strcmp(name, "nvk_tex_byte_equal")) return 1;
    return backend_fixture_flag(name, dflt);
}
void rp_perf_add(int index, uint64_t value) { (void)index; (void)value; }
uint64_t rp_frame(void) { return segment; }
uint64_t rp_seg_serial(void) { return segment; }
uint64_t rp_sub_serial(void) { return segment; }
int rp_buf_gpu_pending(uint64_t addr, uint64_t size) { (void)addr; (void)size; return 0; }
// This fixture does not establish the guest mapping and page provenance needed to skip reading bytes.
int rp_buf_guest_zero(const void *src, size_t size, const void *pool) {
    (void)src; (void)size; (void)pool;
    return 0;
}
nvn_gpu_cmd rp_xfer_cmd(uint64_t *sub) { *sub = segment; return active; }

nvn_gpu_rc __real_nvn_gpu_pool_create(const nvn_gpu_pool_desc *, nvn_gpu_pool_table *, nvn_gpu_err *);
nvn_gpu_rc __wrap_nvn_gpu_pool_create(const nvn_gpu_pool_desc *desc, nvn_gpu_pool_table *out, nvn_gpu_err *err) {
    if (desc->kind == NVN_GPU_POOL_IMAGE) image_builds++;
    return __real_nvn_gpu_pool_create(desc, out, err);
}

nvn_gpu_rc __real_nvn_gpu_pool_update(nvn_gpu_pool_table, const nvn_gpu_pool_patch *, uint32_t, nvn_gpu_pool_table *, nvn_gpu_err *);
nvn_gpu_rc __wrap_nvn_gpu_pool_update(nvn_gpu_pool_table table, const nvn_gpu_pool_patch *patches,
                                     uint32_t n, nvn_gpu_pool_table *out, nvn_gpu_err *err) {
    image_slots += n;
    return __real_nvn_gpu_pool_update(table, patches, n, out, err);
}

static tex_t make_guest_tex(uint64_t serial, unsigned offset) {
    tex_t tex = {.d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8,
                         .width = 2, .height = 2, .depth = 1, .levels = 1},
                 .serial = serial, .mem = guest + offset, .pool = &pool, .off = offset};
    nvn_tex_layout(&tex.d, &tex.L);
    CHECK(tex.L.size && offset + tex.L.size <= sizeof guest, "guest texture size");
    return tex;
}

static void fill_guest(const tex_t *tex, const uint8_t rgba[4]) {
    for (uint64_t i = 0; i < tex->L.size; i += 4) memcpy(tex->mem + i, rgba, 4);
    nvn_be_tex_cpu_written(tex);
}

static unsigned sample(nvn_gpu_pipe pipe, const float first[4], const float other[4], const char *label) {
    nvn_gpu_err err = {0};
    active = begin_cmd();
    const char *reason = NULL;
    rp_view_pin_begin();
    nvn_gpu_pool_table tex = rp_pool_table(active, 0, BASE, SLOTS, NVN_TEXTURE_TARGET_2D + 1, 0, &reason);
    CHECK(tex && !reason, "%s image table %s", label, reason ? reason : "");
    nvn_gpu_pool_table samp = rp_pool_table(active, 1, BASE, SLOTS, 0, 0, &reason);
    CHECK(samp && !reason, "%s sampler table %s", label, reason ? reason : "");
    nvn_gpu_buf readback = make_buf(PIXELS * 16, NVN_GPU_MEM_SHARED, NULL);
    CHECK(readback, "%s readback", label);
    if (!tex || !samp || !readback) { rp_view_pin_end(); return PIXELS; }
    nvn_gpu_set_pipe(active, pipe);
    nvn_gpu_binding out = {.ent = 2, .cls = NVN_GPU_RES_SSBO};
    out.u.b.buf = readback;
    out.u.b.len = PIXELS * 16;
    nvn_gpu_bind(active, NVN_GPU_SH_CS, &out, 1);
    CHECK(OK(nvn_gpu_pool_bind(active, NVN_GPU_SH_CS, 0, tex, &err)), "%s bind image %s", label, err.why);
    CHECK(OK(nvn_gpu_pool_bind(active, NVN_GPU_SH_CS, 1, samp, &err)), "%s bind sampler %s", label, err.why);
    rp_view_pin_end();

    nvn_gpu_dispatch(active, pipe, PIXELS, 1, 1, NULL, 0);
    CHECK(OK(nvn_gpu_cmd_commit(active, segment, on_done, NULL, &err)), "%s commit %s", label, err.why);
    CHECK(OK(nvn_gpu_fence_wait(segment++, 5000000000ull, &err)), "%s retire %s", label, err.why);
    active = NULL;

    const uint8_t *pixels = buf_cpu(readback);
    static const float zero[4];
    unsigned bad = 0;
    for (unsigned i = 0; i < PIXELS; i++) {
        const float *want = i < 2 ? first : i == 2 ? other : zero;
        bad += !pixels || memcmp(pixels + i * 16, want, 16) != 0;
    }
    nvn_gpu_buf_release(readback, NULL, NULL);
    printf("bindless-refresh %s pixels=%u/%u image-builds=%u image-patches=%u\n",
           label, PIXELS - bad, PIXELS, image_builds, image_slots);
    return bad;
}

static void write_bc3(const tex_t *tex, uint16_t rgb565) {
    prepare_write(tex->mem, tex->L.size);
    memset(tex->mem, 0, tex->L.size);
    tex->mem[0] = tex->mem[1] = 255;
    tex->mem[8] = (uint8_t)rgb565;
    tex->mem[9] = (uint8_t)(rgb565 >> 8);
    nvn_be_tex_cpu_written(tex);
}

static void check_upload_recovery(nvn_gpu_pipe pipe) {
    const size_t size = nvn_dirty_page_size();
    uint8_t *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mem != MAP_FAILED, "upload recovery guest mapping");
    if (mem == MAP_FAILED) return;
    pool_t backing = {.mem = mem, .size = size, .flags = NVN_MEMORY_POOL_FLAGS_CPU_CACHED};
    tex_t tex = {.d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA_DXT5,
                      .width = 4, .height = 4, .depth = 1, .levels = 1},
                 .serial = 52, .mem = mem, .pool = &backing};
    nvn_tex_layout(&tex.d, &tex.L);
    CHECK(tex.L.size >= 16 && tex.L.size <= size, "upload recovery BC3 guest layout");
    if (tex.L.size < 16 || tex.L.size > size) { munmap(mem, size); return; }
    CHECK(nvn_dirty_log_configure(1), "upload recovery dirty log");
    nvn_dirty_add_range(mem, size);
    CHECK(prepare_write, "upload recovery write hook");
    if (!prepare_write) { nvn_dirty_remove_range(mem); munmap(mem, size); return; }

    static const float red[] = {1, 0, 0, 1}, blue[] = {0, 0, 1, 1},
                       green[] = {0, 1, 0, 1}, zero[4];
    write_bc3(&tex, 0xf800);
    nvn_be_set_tex_pool_n(80);
    nvn_be_reg_tex(BASE, &tex, NULL);
    CHECK(!sample(pipe, red, zero, "recovery-initial"), "initial BC3 sample");
    const uint64_t registry = rp_tex_reg_gen();
    CHECK(rp_res_uploads() == 1 && image_builds == 1, "initial BC3 upload and image table");

    const struct {
        uint16_t rgb565;
        const float *pixels;
        const char *label;
    } failures[] = {{0x001f, blue, "pre-abort-recovery"}, {0x07e0, green, "async-failure-recovery"}};
    for (unsigned i = 0; i < sizeof failures / sizeof *failures; i++) {
        write_bc3(&tex, failures[i].rgb565);
        const uint64_t before = rp_res_uploads();
        active = begin_cmd();
        const char *why = NULL;
        rp_view_pin_begin();
        nvn_gpu_pool_table table = rp_pool_table(active, 0, BASE, SLOTS, NVN_TEXTURE_TARGET_2D + 1, 0, &why);
        rp_view_pin_end();
        CHECK(table && !why && rp_res_uploads() == before + 1, "%s records an upload through the same table", failures[i].label);
        nvn_gpu_cmd_abort(active);
        active = NULL;

        // Model the two production notifications for discarded transfer work.
        if (i == 0) rp_res_xfer_aborted(segment);
        else rp_res_byte_upload_failed();
        segment++;
        const unsigned bad = sample(pipe, failures[i].pixels, zero, failures[i].label);
        CHECK(!bad && rp_res_uploads() == before + 2 && rp_tex_reg_gen() == registry,
              "%s must re-upload and sample the same registered image (uploads %llu, expected %llu)",
              failures[i].label, (unsigned long long)rp_res_uploads(), (unsigned long long)(before + 2));

        const unsigned builds = image_builds, patches = image_slots;
        const uint64_t uploads = rp_res_uploads();
        CHECK(!sample(pipe, failures[i].pixels, zero, "recovery-reuse") &&
              rp_res_uploads() == uploads && image_builds == builds && image_slots == patches,
              "%s subsequent sample must reuse the table without an upload", failures[i].label);
    }
    rp_res_reset();
    nvn_dirty_remove_range(mem);
    munmap(mem, size);
}

int main(int argc, char **argv) {
    upload_recovery = argc == 4 && !strcmp(argv[3], "--upload-recovery");
    if (argc != 3 && !upload_recovery) return 2;
    incremental = atoi(argv[2]);
    char why[256] = {0};
    nvn_gpu_err err = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) { fprintf(stderr, "device: %s\n", why); return 2; }
    g_desc = (nvn_gpu_open_desc){.host_device = &g_dev, .app_label = "bindless-refresh"};
    if (!open_backend()) return 2;

    const nvn_gpu_layout_ent ent[] = {
        {.set = 0, .binding = 0, .cls = NVN_GPU_RES_TEX, .count = SLOTS + 1,
         .src_kind = NVN_RB_TEXP, .stages = 1u << NVN_GPU_SH_CS},
        {.set = 0, .binding = 1, .cls = NVN_GPU_RES_SAMP, .count = SLOTS + 1,
         .src_kind = NVN_RB_SAMPP, .stages = 1u << NVN_GPU_SH_CS},
        {.set = 0, .binding = 2, .cls = NVN_GPU_RES_SSBO, .count = 1,
         .stages = 1u << NVN_GPU_SH_CS, .access = NVN_GPU_ACC_W},
    };
    const nvn_gpu_layout layout = {.nent = 3, .ent = ent};
    nvn_gpu_shader shader = load_one_shader(argv[1], "pool_table.comp", NVN_GPU_SH_CS, &layout);
    nvn_gpu_pipe pipe = NULL;
    const nvn_gpu_stage_desc cs = {.sh = shader};
    if (!shader || !OK(nvn_gpu_cpipe_get(&cs, NVN_GPU_PIPE_SYNC, &pipe, &err))) {
        fprintf(stderr, "bindless-refresh pipeline: %s\n", err.why);
        return 2;
    }

    if (upload_recovery) {
        check_upload_recovery(pipe);
    } else {
        static const uint8_t red8[] = {255, 0, 0, 255}, green8[] = {0, 255, 0, 255}, blue8[] = {0, 0, 255, 255};
        static const float red[] = {1, 0, 0, 1}, green[] = {0, 1, 0, 1}, blue[] = {0, 0, 1, 1};
        const tex_t a = make_guest_tex(41, 0), b = make_guest_tex(42, 16384);
        fill_guest(&a, red8);
        fill_guest(&b, green8);
        nvn_be_set_tex_pool_n(80);
        nvn_be_reg_tex(BASE, &a, NULL);
        nvn_be_reg_tex(BASE + 64, &b, NULL);

        CHECK(!sample(pipe, red, green, "first-read") && image_builds == 1, "first dynamic read must materialize both textures");
        nvn_be_set_tex_pool_n(100);
        CHECK(!sample(pipe, red, green, "unrelated-grow") && image_builds == 1 && image_slots == 0,
              "unrelated pool growth should not rebuild an existing window");
        if (incremental) {
            const unsigned builds = image_builds;
            fill_guest(&a, blue8);
            fill_guest(&a, blue8);  // 同一槽的多次写入只需再次解析一次
            CHECK(!sample(pipe, blue, green, "cpu-write") && image_builds == builds && image_slots == 1,
                  "CPU-written slot must read new pixels and only refresh one entry");
            CHECK(!sample(pipe, blue, green, "repeat") && image_builds == builds && image_slots == 1,
                  "completed refresh must not repeat");

            nvn_be_set_tex_pool_n(0);
            nvn_be_set_tex_pool_n(100);
            CHECK(!sample(pipe, blue, green, "unknown-capacity") && image_builds == builds + 1,
                  "unknown capacity must take the full verification path");
        }

        rp_res_reset();
    }
    nvn_gpu_shader_release(shader);
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "backend close %s", err.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy device");
    printf("bindless-refresh Vulkan enabled=%d failures=%d\n", incremental, g_fail);
    return g_fail ? 1 : 0;
}
