// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main dispatch_fixture_main
#define guest dispatch_fixture_guest
#define rp_pool_find dispatch_fixture_pool_find
#define nvn_plat_flag dispatch_fixture_flag
#define rp_sub_serial dispatch_fixture_serial
#define rp_sub_fence dispatch_fixture_fence
#define rp_fence_done dispatch_fixture_done
#define rp_xfer_cmd dispatch_fixture_xfer
#include "t_replay_dispatch_barrier.c"
#undef main
#undef guest
#undef rp_pool_find
#undef nvn_plat_flag
#undef rp_sub_serial
#undef rp_sub_fence
#undef rp_fence_done
#undef rp_xfer_cmd

#include <errno.h>
#include <pthread.h>
#include <time.h>

enum { PAGE = 4096, OUT = 256 };
static alignas(PAGE) uint8_t guest[3 * PAGE];
static uint64_t serial = 1, submit_fence = 1;
static unsigned main_writes;
static int owner_off;

int nvn_plat_flag(const char *name, int fallback) {
    if (!strcmp(name, "nvk_buf_range_owner") && owner_off) return 0;
    return dispatch_fixture_flag(name, fallback);
}
uint64_t rp_sub_serial(void) { return serial; }
uint64_t rp_sub_fence(void) { return submit_fence; }
int rp_fence_done(uint64_t fence) { return nvn_gpu_fence_done() >= fence; }
int rp_pool_find(uint64_t addr, uint64_t bytes, const uint8_t **mem, uint64_t *size) {
    const uint64_t base = (uintptr_t)guest;
    if (addr < base || bytes > sizeof guest || addr - base > sizeof guest - bytes) return 0;
    if (mem) *mem = guest;
    if (size) *size = sizeof guest;
    return 1;
}
nvn_gpu_cmd rp_xfer_cmd(uint64_t *last) {
    REQUIRE(*last == serial);
    main_writes++;
    return active;
}

extern void nvn_gpu_vk_test_set_fault(int mode);
extern void rp_buf_pool_gone(const void *mem);
static pthread_mutex_t race_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t race_cv = PTHREAD_COND_INITIALIZER;
static void *pause_dst;
static int in_copy, release_copy, query_returned, terminal_sealed, terminal_returned, late_returned;
static nvn_gpu_upload_route copy_route, late_route;
static nvn_gpu_buf race_buf;
static nvn_gpu_cmd failing;

extern __typeof__(memcpy) __real_memcpy;
extern __typeof__(memcpy) __wrap_memcpy;
void *__wrap_memcpy(void *dst, const void *src, size_t bytes) {
    if (pause_dst && dst == pause_dst) {
        pthread_mutex_lock(&race_mu);
        in_copy = 1;
        pthread_cond_broadcast(&race_cv);
        while (!release_copy) pthread_cond_wait(&race_cv, &race_mu);
        pthread_mutex_unlock(&race_mu);
    }
    return __real_memcpy(dst, src, bytes);
}

static void *copy_thread(void *unused) {
    const uint32_t value = UINT32_C(0x42424242);
    uint64_t size = sizeof value;
    copy_route = nvn_gpu_buf_mirror_upload(race_buf, 0, &value, &size, 0);
    return NULL;
}

static void *query_thread(void *unused) {
    REQUIRE(nvn_gpu_fence_done() == 0);
    pthread_mutex_lock(&race_mu);
    query_returned = 1;
    pthread_cond_broadcast(&race_cv);
    pthread_mutex_unlock(&race_mu);
    return NULL;
}

// Called with race_mu held. Let the blocked actors finish before asserting a red.
static int race_wait(const int *ready) {
    struct timespec deadline;
    REQUIRE(!clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_sec++;
    while (!*ready) {
        const int rc = pthread_cond_timedwait(&race_cv, &race_mu, &deadline);
        if (rc == ETIMEDOUT) break;
        REQUIRE(rc == 0);
    }
    return *ready;
}

void nvn_gpu_vk_test_mirror_upload_sealed(void) {
    pthread_mutex_lock(&race_mu);
    terminal_sealed = 1;
    pthread_cond_broadcast(&race_cv);
    pthread_mutex_unlock(&race_mu);
}

static void *terminal_thread(void *unused) {
    nvn_gpu_err terminal_error = {0};
    if (failing) {
        REQUIRE(nvn_gpu_cmd_commit(failing, 1, done, NULL, &terminal_error).code == NVN_GPU_E_DEVICE);
        REQUIRE(nvn_gpu_fence_failed() == 1);
    } else {
        GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &terminal_error));
    }
    pthread_mutex_lock(&race_mu);
    terminal_returned = 1;
    pthread_cond_broadcast(&race_cv);
    pthread_mutex_unlock(&race_mu);
    return NULL;
}

static void *late_copy_thread(void *unused) {
    const uint32_t poison = UINT32_MAX;
    uint64_t bytes = sizeof poison;
    const nvn_gpu_upload_route route = nvn_gpu_buf_mirror_upload(race_buf, 16, &poison, &bytes, 0);
    REQUIRE(bytes == sizeof poison);
    pthread_mutex_lock(&race_mu);
    late_route = route;
    late_returned = 1;
    pthread_cond_broadcast(&race_cv);
    pthread_mutex_unlock(&race_mu);
    return NULL;
}

static void run_upload_race(int closing) {
    const uint8_t initial[64] = {0};
    GPU(nvn_gpu_buf_create(sizeof initial, NVN_GPU_MEM_SHARED, initial, &race_buf, &err));
    REQUIRE(!!nvn_gpu_buf_mirror_track(race_buf, NULL, NULL) == !owner_off);
    pause_dst = nvn_gpu_buf_cpu(race_buf);
    REQUIRE(pause_dst);
    if (!closing) {
        GPU(nvn_gpu_cmd_begin(NULL, &failing, &err));
        nvn_gpu_vk_test_set_fault(1);
    }
    pthread_t writer, query, publisher, late_writer;
    REQUIRE(!pthread_create(&writer, NULL, copy_thread, NULL));
    pthread_mutex_lock(&race_mu);
    REQUIRE(race_wait(&in_copy));
    REQUIRE(!pthread_create(&query, NULL, query_thread, NULL));
    const int query_while_copy_paused = race_wait(&query_returned);
    REQUIRE(!pthread_create(&publisher, NULL, terminal_thread, NULL));
    const int sealed_while_copy_paused = race_wait(&terminal_sealed);
    REQUIRE(!pthread_create(&late_writer, NULL, late_copy_thread, NULL));
    const int late_while_copy_paused = race_wait(&late_returned);
    const int terminal_while_copy_paused = race_wait(&terminal_returned);
    release_copy = 1;
    pthread_cond_broadcast(&race_cv);
    pthread_mutex_unlock(&race_mu);
    REQUIRE(!pthread_join(writer, NULL));
    REQUIRE(!pthread_join(query, NULL));
    REQUIRE(!pthread_join(publisher, NULL));
    REQUIRE(!pthread_join(late_writer, NULL));
    pause_dst = NULL;
    REQUIRE(copy_route == NVN_GPU_UPLOAD_DIRECT);
    REQUIRE(query_while_copy_paused && "a non-publishing fence query must finish while memcpy is paused");
    REQUIRE(sealed_while_copy_paused && "terminal must seal admission with a copy still in flight");
    REQUIRE(late_while_copy_paused && late_route == NVN_GPU_UPLOAD_MAIN &&
            "a sealed upload must refuse before the original copy resumes");
    REQUIRE(!terminal_while_copy_paused && "terminal publication must wait for the actual host copy");
    if (!closing) {
        uint64_t bytes = 4;
        const uint32_t poison = 0;
        REQUIRE(nvn_gpu_buf_mirror_upload(race_buf, 0, &poison, &bytes, 0) == NVN_GPU_UPLOAD_MAIN);
        const uint8_t *read = nvn_gpu_buf_cpu(race_buf);
        for (unsigned i = 0; i < 4; ++i) REQUIRE(read[i] == 0x42 && read[16 + i] == 0);
        nvn_gpu_buf_release(race_buf, NULL, NULL);
    }
    printf("RESULT: PASS（%s：复制期间查询可完成，终态封闭新直写并等实际复制结束，owner=%d）\n",
           closing ? "关闭" : "失败发布", !owner_off);
}

static nvn_gpu_shader graphics_shader(const char *dir, const char *file, nvn_gpu_stage stage) {
    char path[512];
    REQUIRE(snprintf(path, sizeof path, "%s/%s.spv", dir, file) < (int)sizeof path);
    FILE *f = fopen(path, "rb");
    REQUIRE(f && !fseek(f, 0, SEEK_END));
    const long bytes = ftell(f);
    REQUIRE(bytes > 0);
    rewind(f);
    void *blob = malloc((size_t)bytes);
    REQUIRE(blob && fread(blob, 1, (size_t)bytes, f) == (size_t)bytes);
    fclose(f);
    const nvn_gpu_layout layout = {0};
    const nvn_gpu_shader_src desc = {.kind = NVN_GPU_BLOB_SPIRV, .stage = stage, .entry = "main",
                                    .blob = blob, .bytes = (size_t)bytes, .layout = &layout};
    nvn_gpu_shader s = NULL;
    GPU(nvn_gpu_shader_load(&desc, &s, &err));
    free(blob);
    return s;
}

static void draw_triangle(nvn_gpu_pipe pipe, nvn_gpu_view view, nvn_gpu_buf mirror, int indexed) {
    const nvn_gpu_pass_desc pass = {.ncolor = 1, .w = 4, .h = 4, .layers = 1,
                                   .color = {{.view = view, .load = NVN_GPU_LOAD_CLEAR,
                                              .store = NVN_GPU_STORE_STORE}}};
    const nvn_gpu_dyn dyn = {.origin_ll = 1, .nvp = 1, .has_sc = 1,
                             .vp = {{0, 0, 4, 4, 0, 1}}, .sc = {0, 0, 4, 4}};
    const nvn_gpu_draw_args draw = {
        .prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .first = indexed ? 0 : 4, .count = 3, .instances = 1,
        .ibuf = indexed ? mirror : NULL, .itype = 0, .ioff = PAGE,
    };
    nvn_gpu_pass_begin(active, &pass);
    nvn_gpu_set_pipe(active, pipe);
    nvn_gpu_set_dyn(active, &dyn);
    nvn_gpu_set_vbuf(active, 0, mirror, 0);
    nvn_gpu_draw(active, &draw);
    nvn_gpu_pass_end(active);
}

static void *retire_pool_thread(void *unused) {
    rp_buf_pool_gone(guest);
    return NULL;
}

static void run_snapshot(const char *dir, int uboa, int pending, int native, int retired) {
    untracked = 1;
    const uint64_t base = (uintptr_t)guest;
    const float vertices[8][4] = {
        [4] = {-1, -1, 0, 1}, [5] = {3, -1, 0, 1}, [6] = {-1, 3, 0, 1},
    };
    const uint32_t input = 37;
    memcpy(guest, vertices, sizeof vertices);
    memcpy(guest + 2 * PAGE, &input, sizeof input);
    nvn_gpu_buf mirror, rb, old_index = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    REQUIRE(rp_buf_resolve(active, base, sizeof guest, &mirror, NULL));
    GPU(nvn_gpu_cmd_commit(active, 1, done, NULL, &err));
    GPU(nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &err));

    if (uboa) {
        const uint64_t target = base + 2 * PAGE;
        memcpy(guest + PAGE, &target, sizeof target);
    } else {
        const uint8_t indices[] = {4, 5, 6};
        memcpy(guest + PAGE, indices, sizeof indices);
    }
    serial = submit_fence = 2;
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    const nvn_gpu_tex_desc image = {.d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8,
                                        .width = 4, .height = 4, .depth = 1, .levels = 1},
                                   .usage = NVN_GPU_TEX_RENDER};
    nvn_gpu_tex tex;
    nvn_gpu_view view;
    GPU(nvn_gpu_tex_create(&image, &tex, &err));
    GPU(nvn_gpu_view_create(tex, NULL, &view, &err));
    nvn_gpu_shader vs = graphics_shader(dir, "tri3.vert", NVN_GPU_SH_VS);
    nvn_gpu_shader fs = graphics_shader(dir, "solid_green.frag", NVN_GPU_SH_FS);
    nvn_gpu_pipe_desc pd = {.cfmt = {NVN_FORMAT_RGBA8}, .samples = 1,
                           .prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .origin_ll = 1};
    pd.st[NVN_GPU_SH_VS].sh = vs;
    pd.st[NVN_GPU_SH_FS].sh = fs;
    pd.attr[0].fmt = NVN_FORMAT_RGBA32F;
    pd.stream[0].stride = sizeof vertices[0];
    pd.chmask.mask = 0xf;
    pd.poly.mode = NVN_POLYGON_MODE_FILL;
    pd.color.logic_op = 3;
    nvn_gpu_pipe pipe;
    GPU(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err));
    draw_triangle(pipe, view, mirror, 0);
    // 让 B 真正与本段的较早读重叠。用例不依赖顶点所有者是否把 B 当作尾段。
    if (!owner_off) {
        GPU(nvn_gpu_buf_create(16, NVN_GPU_MEM_SHARED, NULL, &old_index, &err));
        nvn_gpu_copy_buf(active, mirror, PAGE, old_index, 0, 16);
    }
    nvn_gpu_buf same;
    REQUIRE(rp_buf_resolve(active, base + PAGE, uboa ? 8 : 3, &same, NULL) && same == mirror);
    REQUIRE(main_writes == (owner_off ? 0u : 1u));
    if (!owner_off) REQUIRE(nvn_gpu_buf_cpu(mirror)[PAGE] == 0);
    if (pending) {
        if (uboa) {
            const uint64_t gpu_target = base + 2 * PAGE + 128;
            nvn_gpu_buf_write(active, mirror, PAGE, &gpu_target, sizeof gpu_target);
        } else nvn_gpu_fill_buf(active, mirror, PAGE, 4, UINT32_C(0x00060504));
        REQUIRE(rp_post_gpu_write(base + PAGE, uboa ? 8 : 4));
    }
    if (retired) {
        rp_buf_hold_begin();
        pthread_t finalizer;
        REQUIRE(!pthread_create(&finalizer, NULL, retire_pool_thread, NULL));
        REQUIRE(!pthread_join(finalizer, NULL));
        // 同一个客体地址复用，原镜像因回放窗口延后释放。新影子不能为旧的缓冲提供 CPU 数据。
        REQUIRE(rp_buf_resolve(active, base + PAGE, 3, &same, NULL) && same != mirror);
    }
    if (uboa) {
        rp_state_reset();
        rp_draw_reset();
        nvn_unimpl_reset();
        prog.is_compute = 1;
        prog.nent[0] = 3;
        prog.ent[0][0] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_SSBO, .src_kind = NVN_RB_UBOP,
            .binding = 2, .count = 1, .access = NVN_GPU_ACC_RW, .stages = 1u << NVN_GPU_SH_CS};
        prog.ent[0][1] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_SSBO, .src_kind = NVN_RB_UBOA,
            .count = 1, .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_CS};
        prog.ent[0][2] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_SSBO, .src_kind = NVN_RB_SBUFP,
            .binding = 1, .count = 1, .access = NVN_GPU_ACC_W, .stages = 1u << NVN_GPU_SH_CS};
        const nvn_gpu_layout layout = {.ent = prog.ent[0], .nent = 3};
        prog.sh[0] = shader(dir, "mirror_uboa.comp", &layout);
        rp_S.ubo[5][0].addr = base + PAGE;
        rp_S.ubo[5][0].size = 8;
        rp_S.ssbo[5][0].addr = base + OUT;
        rp_S.ssbo[5][0].size = 4;
        const p_dispatch dispatch = {.x = 1, .y = 1, .z = 1};
        rp_dispatch(active, &dispatch, NULL);
    } else {
        draw_triangle(pipe, view, mirror, 1);
    }
    if (!uboa && (retired || (pending && !native))) {
        REQUIRE(nvn_gpu_cmd_commit(active, 2, done, NULL, &err).code == NVN_GPU_E_UNSUPPORTED);
        REQUIRE(strstr(err.why, "u8 索引没有可读的客体快照"));
        REQUIRE(nvn_gpu_fence_wait(2, S2A_TEST_FENCE_NS, &err).code == NVN_GPU_E_FAILED);
        REQUIRE(nvn_gpu_fence_done() == 1);
        if (retired) rp_buf_hold_end();
        else rp_buf_gpu_write_land(wkey[0], wid[0], 0);
        rp_buf_reset();
        nvn_gpu_view_release(view);
        nvn_gpu_tex_release(tex);
        if (old_index) nvn_gpu_buf_release(old_index, NULL, NULL);
        nvn_gpu_shader_release(vs);
        nvn_gpu_shader_release(fs);
        printf("RESULT: PASS（u8 %s时拒绝 CPU 展开，失败栅栏未发布成功）\n",
               retired ? "池地址复用" : "GPU 写入在途");
        return;
    }
    GPU(nvn_gpu_buf_create(64, NVN_GPU_MEM_SHARED, NULL, &rb, &err));
    nvn_gpu_copy_tex_buf(active, tex, 0, 0, NULL, rb, 0, 16, 64);
    GPU(nvn_gpu_cmd_commit(active, 2, done, NULL, &err));
    GPU(nvn_gpu_fence_wait(2, S2A_TEST_FENCE_NS, &err));
    if (old_index) {
        const uint8_t *old = nvn_gpu_buf_cpu(old_index);
        for (unsigned i = 0; i < 16; i++) REQUIRE(old[i] == 0);
        nvn_gpu_buf_release(old_index, NULL, NULL);
    }
    if (uboa) {
        uint32_t result;
        memcpy(&result, nvn_gpu_buf_cpu(mirror) + OUT, sizeof result);
        if (pending) {
            REQUIRE(result == 0 && nvn_unimpl_count("draw", "uniform_buffer_gpu_pending") == 1);
        } else {
            REQUIRE(result == 74 && "UBOA must consume the current guest pointer despite a queued mirror upload");
            uint32_t written;
            memcpy(&written, nvn_gpu_buf_cpu(mirror) + PAGE, sizeof written);
            REQUIRE(written == UINT32_C(0x51515151));
        }
    }
    const uint8_t green[4] = {0, 255, 0, 255};
    const uint8_t *pixels = nvn_gpu_buf_cpu(rb);
    for (unsigned i = 0; i < 16; ++i)
        REQUIRE(!memcmp(pixels + 4 * i, green, sizeof green) &&
                "u8 CPU index expansion must consume the guest bytes despite a queued mirror upload");
    for (int i = 0; i < nw; ++i) rp_buf_gpu_write_land(wkey[i], wid[i], 0);
    rp_draw_reset();
    rp_buf_reset();
    nvn_gpu_view_release(view);
    nvn_gpu_tex_release(tex);
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_shader_release(vs);
    nvn_gpu_shader_release(fs);
    if (prog.sh[0]) nvn_gpu_shader_release(prog.sh[0]);
    printf("RESULT: PASS（%s GPU 写入在途=%d，native=%d，排障关闭=%d，实际像素与派发读回逐项正确）\n",
           uboa ? "UBOA" : "u8", pending, native, owner_off);
}

int main(int argc, char **argv) {
    REQUIRE(argc == 3);
    owner_off = strstr(argv[2], "-off") != NULL;
    struct s2a_vk_device dev;
    char why[256];
    REQUIRE(!s2a_vk_device_create(&dev, why, sizeof why));
    const nvn_gpu_open_desc open = {.host_device = &dev};
    GPU(nvn_gpu_open(&open, &err));
    if (!strncmp(argv[2], "race", 4)) {
        const int closing = !strncmp(argv[2], "race-close", 10);
        run_upload_race(closing);
        if (closing) {
            // 旧映射已由 close 释放。新会话自己开租约，不得沿用旧会话的关闭位。
            GPU(nvn_gpu_open(&open, &err));
            nvn_gpu_buf mirror;
            GPU(nvn_gpu_buf_create(64, NVN_GPU_MEM_SHARED, NULL, &mirror, &err));
            REQUIRE(!!nvn_gpu_buf_mirror_track(mirror, NULL, NULL) == !owner_off);
            const uint32_t word = UINT32_C(0x56565656);
            uint64_t bytes = sizeof word;
            REQUIRE(nvn_gpu_buf_mirror_upload(mirror, 0, &word, &bytes, 0) == NVN_GPU_UPLOAD_DIRECT);
            REQUIRE(!memcmp(nvn_gpu_buf_cpu(mirror), &word, sizeof word));
            nvn_gpu_buf_release(mirror, NULL, NULL);
        }
    } else {
        const int uboa = !strncmp(argv[2], "uboa", 4);
        const int native = !strcmp(argv[2], "u8-native");
        const int pending = native || strstr(argv[2], "-pending") != NULL;
        const int retired = !strcmp(argv[2], "u8-retired");
        REQUIRE(uboa || !strncmp(argv[2], "u8", 2));
        if (!native || dev.index_type_uint8_enabled) run_snapshot(argv[1], uboa, pending, native, retired);
        else puts("u8-native: ICD 未启用原生 8 位索引");
    }
    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    REQUIRE(!s2a_vk_device_destroy(&dev, 1));
    return 0;
}
