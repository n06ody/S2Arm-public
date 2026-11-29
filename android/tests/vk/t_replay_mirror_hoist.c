// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 真池表、脏页跟踪、镜像解析、提交顺序和 Vulkan 后端。
// 夹具只安排三笔绘制的位置和着色器；回放核心决定前置段和拆遍。
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#define vkQueueSubmit backend_fixture_submit
#include "t_backend_vk.c"
#undef vkQueueSubmit
#undef nvn_plat_flag
#undef main
__typeof__(backend_fixture_flag) nvn_plat_flag;
#include "rp_exec.c"
#include "nvn_dirty.h"
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <signal.h>
#include <stdatomic.h>

static nvn_gpu_err test_err;
static int hoist, exact_guard, span_hoist, prefix_hoist, edge_diag, pass_open, passes;
static uint64_t pending_edge;
static int rot_mixed, rot_wide, rot_range_case, rot_range_enabled, rot_range_dirty;
static int publish_case, publish_enabled;
static uint8_t *publish_pool, *publish_alias;
static size_t publish_length, publish_calls;
static VkSemaphore rot_submit_gate;
static void (*prepare_write)(void *, size_t);
void nvn_be_pool_add_flags(const void *, uint64_t, unsigned);
void rp_buf_land_diag_log(double frames);

#define REQUIRE(expr) do { if (!(expr)) { \
    fprintf(stderr, "mirror fixture line %d: %s (%d %s)\n", __LINE__, #expr, test_err.rc.code, test_err.why); \
    exit(2); \
} } while (0)

int nvn_plat_flag(const char *key, int dflt) {
    if (!strcmp(key, "nvk_mirror_disjoint")) return hoist;
    if (!strcmp(key, "nvk_mirror_exact_guard") && exact_guard) return 1;
    if (!strcmp(key, "nvk_mirror_span_hoist")) return span_hoist;
    if (!strcmp(key, "nvk_mirror_prefix_hoist")) return prefix_hoist;
    if (!strcmp(key, "nvk_xfer_boundary_diag")) return edge_diag;
    if (!strcmp(key, "nvk_pass_io")) return getenv("S2A_TEST_PREFIX_IO") != NULL;
    if (!strcmp(key, "nvk_xfer_batch")) return getenv("S2A_TEST_XFER_BATCH") != NULL;
    if (publish_case) {
        if (!strcmp(key, "nvk_land_defer_cs") || !strcmp(key, "nvk_land_defer_record_rot")) return 1;
        if (!strcmp(key, "nvk_land_protected_publish")) return publish_enabled;
    }
    if (rot_mixed) {
        if (!strcmp(key, "nvk_land_defer_cs") || !strcmp(key, "nvk_land_defer_record_rot") ||
            !strcmp(key, "nvk_land_defer_record_rot_subpage") || !strcmp(key, "nvk_land_defer_record_rot_mixed_copy"))
            return 1;
        if (!strcmp(key, "nvk_land_defer_record_rot_cap32")) return rot_wide;
        if (!strcmp(key, "nvk_land_defer_record_rot_ready_diag"))
            return rot_range_case || getenv("S2A_TEST_ROT_READY_DIAG") != NULL;
        if (!strcmp(key, "nvk_land_defer_record_rot_range_proof")) return rot_range_enabled;
        if (!strcmp(key, "nvk_timeline_fence")) return getenv("S2A_TEST_ROT_TIMELINE") != NULL;
    }
    return backend_fixture_flag(key, dflt);
}

VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    if (!rot_submit_gate) return backend_fixture_submit(queue, count, submits, fence);
    REQUIRE(count == 1 && !submits[0].waitSemaphoreCount);
    REQUIRE((submits[0].signalSemaphoreCount != 0) == (getenv("S2A_TEST_ROT_TIMELINE") != NULL));
    const VkSemaphore gate = rot_submit_gate;
    rot_submit_gate = VK_NULL_HANDLE;
    VkSubmitInfo submit = submits[0];
    VkTimelineSemaphoreSubmitInfoKHR timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR};
    if (submit.pNext) {
        const VkTimelineSemaphoreSubmitInfoKHR *prior = submit.pNext;
        REQUIRE(prior->sType == timeline.sType);
        timeline = *prior;
    }
    const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const uint64_t value = 1;
    timeline.waitSemaphoreValueCount = 1;
    timeline.pWaitSemaphoreValues = &value;
    submit.pNext = &timeline;
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &gate;
    submit.pWaitDstStageMask = &stages;
    return backend_fixture_submit(queue, count, &submit, fence);
}
_Static_assert(__builtin_types_compatible_p(__typeof__(&vkQueueSubmit), PFN_vkQueueSubmit), "vkQueueSubmit ABI");

size_t rp_platform_land_defer_install(struct nvn_dirty_deferred_source *source) {
    (void)source;
    REQUIRE(0);   // This producer is MIXED and must retain the eager path.
    return 0;
}

size_t rp_platform_land_publish_protected(const void *pool, size_t pool_size, void *dst,
                                           const void *src, size_t n, unsigned mirror) {
    REQUIRE(publish_enabled && pool == publish_pool && pool_size == publish_length);
    const size_t off = (uintptr_t)dst - (uintptr_t)publish_pool;
    REQUIRE(off < pool_size && n <= pool_size - off);
    publish_calls++;
    return nvn_dirty_publish_protected(pool, dst, publish_alias + off, src, n, mirror);
}

static int (*dirty_fault)(void *, int, void *);
void dm_fault_hook_register(int (*fn)(void *, int, void *)) { dirty_fault = fn; REQUIRE(fn); }
// 只允许本臂指定的单字写入认领一次缺页。宿主可能把受保护
// 的写报告为 MAPERR 或 ACCERR，交给真实脏页钩子判定它是否能释放这页。
static _Atomic(uintptr_t) landing_word;
static _Atomic(uintptr_t) rot_landing_lo, rot_landing_hi;
static void alias_page_fault(int sig, siginfo_t *info, void *context) {
    uintptr_t address = (uintptr_t)info->si_addr;
    if (info->si_code > 0 && address && dirty_fault &&
        atomic_compare_exchange_strong(&landing_word, &address, 0) &&
        dirty_fault(info->si_addr, 1, context)) return;
    address = (uintptr_t)info->si_addr;
    const uintptr_t lo = atomic_load(&rot_landing_lo), hi = atomic_load(&rot_landing_hi);
    if (info->si_code > 0 && lo && address >= lo && address < hi && dirty_fault &&
        dirty_fault(info->si_addr, 1, context)) return;
    _Exit(128 + sig);
}
void dm_guest_write_prep_register(void (*fn)(void *, size_t)) { prepare_write = fn; }

// 本夹具不录计数器报告、调试转储或贴图快照。若意外进入其失败/回落路径，直接报错。
void rp_debug_dump_poll(uint64_t *fence) { (void)fence; }
void rp_res_xfer_aborted(uint64_t sub) { (void)sub; REQUIRE(0); }
void rp_tex_async_step(nvn_gpu_cmd c) { (void)c; }
uint64_t rp_gpu_wr_gen;
void rp_draw_stats(uint64_t *draws, uint64_t *skips) {
    if (draws) *draws = 0;
    if (skips) *skips = 0;
}
int s2a_guest_tick_from_host_ns(uint64_t ns, uint64_t *out) { (void)ns; (void)out; REQUIRE(0); return 0; }
uint64_t s2a_guest_tick(void) { REQUIRE(0); return 0; }
int s2a_nvn_render_cond(void) { REQUIRE(0); return 0; }

// 只替代游戏的通道规划。切遍要真实结束 VkRenderPass，续遍用 LOAD 保住第一笔像素。
int rp_pass_is_open(void) { return pass_open; }
void rp_pass_end(nvn_gpu_cmd c) {
    if (pass_open) { nvn_gpu_pass_end(c); rp_occl_pass_closed(); pass_open = 0; }
}
void rp_pass_end_xfer_tagged(nvn_gpu_cmd c, uint64_t boundary) {
    if (pass_open) pending_edge = boundary;
    rp_pass_end(c);
}
void rp_pass_end_xfer(nvn_gpu_cmd c) { rp_pass_end_xfer_tagged(c, 0); }
void rp_pass_flush(nvn_gpu_cmd c) { rp_pass_end(c); }

enum { WIDTH = 4, HEIGHT = 4 };
static void write_vertices(uint8_t *dst, int green) {
    const float vertices[][8] = {
        {-1, -1, 0, 1, !green, green, 0, 1},
        { 3, -1, 0, 1, !green, green, 0, 1},
        {-1,  3, 0, 1, !green, green, 0, 1},
    };
    prepare_write(dst, sizeof vertices);
    memcpy(dst, vertices, sizeof vertices);
}

static nvn_gpu_pipe prefix_pipe(const char *dir, int feedback) {
    void *vsm = NULL, *fsm = NULL;
    nvn_gpu_shader vs = NULL, fs = NULL;
    const nvn_gpu_layout_ent ent = {.cls = NVN_GPU_RES_TEX_SAMP, .access = NVN_GPU_ACC_R,
                                    .count = 1, .stages = 1u << NVN_GPU_SH_FS};
    const nvn_gpu_layout layout = {.ent = &ent, .nent = 1};
    const char *frag = feedback ? "mirror_prefix_feedback.frag" : "mirror_prefix.frag";
    REQUIRE(load_shader_pair(dir, "quad.vert", frag, NULL, feedback ? &layout : NULL, &vs, &fs, &vsm, &fsm));
    nvn_gpu_pipe_desc p = {0};
    p.poly.mode = NVN_POLYGON_MODE_FILL;
    p.origin_ll = 1;
    p.color.logic_op = 3;
    p.st[NVN_GPU_SH_VS].sh = vs;
    p.st[NVN_GPU_SH_FS].sh = fs;
    for (unsigned i = 0; i < 4; i++) p.cfmt[i] = NVN_FORMAT_RGBA8;
    p.chmask.mask = 0xffff;
    p.dfmt = NVN_FORMAT_DEPTH32F;
    p.ds.dt = p.ds.dw = 1; p.ds.df = 8;
    p.samples = 1; p.prim = 4;
    p.attr[0].fmt = p.attr[1].fmt = NVN_FORMAT_RGBA32F;
    p.attr[1].offset = 16; p.stream[0].stride = 32;
    nvn_gpu_pipe pipe = NULL;
    REQUIRE(OK(nvn_gpu_pipe_get(&p, NVN_GPU_PIPE_SYNC, &pipe, &test_err)));
    nvn_gpu_shader_release(vs); nvn_gpu_shader_release(fs); free(vsm); free(fsm);
    return pipe;
}

static void draw_column(const nvn_gpu_pass_desc *targets, nvn_gpu_pipe pipe, const void *guest, unsigned col,
                        const nvn_gpu_binding *feedback) {
    nvn_gpu_buf mirror = NULL;
    uint64_t off = 0;
    REQUIRE(rp_buf_resolve(g_cmd, (uint64_t)(uintptr_t)guest, 3 * 8 * sizeof(float), &mirror, &off));
    if (!pass_open) {
        nvn_gpu_pass_desc pass = *targets;
        if (passes) {
            for (uint32_t i = 0; i < pass.ncolor; i++) pass.color[i].load = NVN_GPU_LOAD_LOAD;
            pass.depth.load = NVN_GPU_LOAD_LOAD;
        }
        if (pending_edge) {
            REQUIRE(nvn_vk_replay_xfer_tag);
            nvn_vk_replay_xfer_tag(g_cmd, pending_edge, 1);
            pending_edge = 0;
        }
        nvn_gpu_pass_begin(g_cmd, &pass);
        rp_occl_pass_opened(pass.occlusion);
        pass_open = 1;
        passes++;
    }
    nvn_gpu_dyn dyn = {0};
    dyn.origin_ll = 1; dyn.nvp = 1; dyn.has_sc = 1;
    dyn.vp[0][2] = WIDTH; dyn.vp[0][3] = HEIGHT; dyn.vp[0][5] = 1;
    dyn.sc[0] = col; dyn.sc[2] = 1; dyn.sc[3] = HEIGHT;
    nvn_gpu_set_pipe(g_cmd, pipe);
    nvn_gpu_set_dyn(g_cmd, &dyn);
    nvn_gpu_set_vbuf(g_cmd, 0, mirror, off);
    const nvn_gpu_draw_args draw = {.prim = 4, .count = 3, .instances = 1};
    if (feedback) nvn_gpu_bind(g_cmd, NVN_GPU_SH_FS, feedback, 1);
    rp_occl_draw(g_cmd);
    nvn_gpu_draw(g_cmd, &draw);
}

static void commit_mirror(void) {
    uint64_t fence = nvn_be_sub_commit();
    REQUIRE(OK(nvn_gpu_fence_wait(fence, 5000000000ull, &test_err)));
    REQUIRE(rp_fence_done(fence) && !nvn_gpu_fence_failed());
}

static void copy_guest_word(const uint32_t *word, nvn_gpu_buf out, uint64_t offset) {
    nvn_gpu_buf src = NULL;
    uint64_t src_off = 0;
    REQUIRE(rp_buf_resolve(g_cmd, (uintptr_t)word, sizeof *word, &src, &src_off));
    nvn_gpu_copy_buf(g_cmd, src, src_off, out, offset, sizeof *word);
}

static void check_alias_direction(const char *name, uint32_t *writer, uint32_t *reader,
                                  const uint32_t *guard, uint32_t *physical, int gpu, uint32_t marker,
                                  nvn_gpu_buf readback) {
    const size_t word = sizeof *writer;
    // 提前把两端的旧值读到 GPU；首次分配时从 CPU 上传不能充当别名同步。
    nvn_be_sub_begin();
    copy_guest_word(writer, readback, 0);
    copy_guest_word(reader, readback, word);
    commit_mirror();
    const uint8_t *bytes = nvn_gpu_buf_cpu(readback);
    uint32_t seen[3];
    REQUIRE(bytes);
    memcpy(seen, bytes, 2 * word);
    REQUIRE(seen[0] == 0 && seen[1] == 0);
    nvn_be_sub_begin();
    if (gpu) {
        nvn_gpu_buf dst = NULL;
        uint64_t off = 0;
        REQUIRE(rp_buf_resolve(g_cmd, (uintptr_t)writer, word, &dst, &off));
        REQUIRE(rp_post_gpu_write((uintptr_t)writer, word));
        CHECK(rp_buf_gpu_pending((uintptr_t)reader, word) && !rp_buf_gpu_pending((uintptr_t)guard, word),
              "%s: pending write range did not follow the mapped physical word", name);
        nvn_gpu_fill_buf(g_cmd, dst, off, word, marker);
    } else {
        prepare_write(writer, word);
        *writer = marker;
        REQUIRE(*reader == marker);  // 先证两 CPU VA 确实指向同一文件页。
    }
    copy_guest_word(reader, readback, 0);
    copy_guest_word(writer, readback, word);  // 同地址正控
    copy_guest_word(guard, readback, 2 * word);  // 另一物理页、同页内偏移
    if (gpu) {
        REQUIRE(*physical == 0);  // GPU 写尚未提交，别名读回不能从客体内存取得 marker。
        atomic_store(&landing_word, (uintptr_t)physical);
    }
    commit_mirror();
    atomic_store(&landing_word, 0);
    memcpy(seen, bytes, sizeof seen);
    printf("VPOOL_ALIAS arm=%s expected=%08x cross=%08x same=%08x guard=%08x landed=%08x\n",
           name, marker, seen[0], seen[1], seen[2], *reader);
    CHECK(seen[0] == marker, "%s: GPU read stale bytes through alias", name);
    CHECK(seen[1] == marker && seen[2] == 0x71717171 && *reader == marker,
          "%s: same-address read, disjoint guard or CPU landing failed", name);
}

static void test_aligned_aliases(void) {
    const size_t page = nvn_dirty_page_size();
    FILE *file = tmpfile();
    REQUIRE(file && !ftruncate(fileno(file), 2 * page));
    uint32_t *phys = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(file), 0);
    uint32_t *va = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(file), page);
    uint32_t *vb = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(file), page);
    REQUIRE(phys != MAP_FAILED && va != MAP_FAILED && vb != MAP_FAILED);
    struct sigaction action = {.sa_sigaction = alias_page_fault, .sa_flags = SA_SIGINFO}, old_action;
    REQUIRE(atomic_is_lock_free(&landing_word));
    sigemptyset(&action.sa_mask);
    REQUIRE(!sigaction(SIGSEGV, &action, &old_action));
    uint32_t *mapped = phys + page / sizeof *phys;
    memset(phys, 0x71, page);
    mapped[0] = 0x12345678;
    REQUIRE(va[0] == mapped[0] && vb[0] == mapped[0]);
    // 对齐 MapVirtual 的回放入口：物理池登记脏页，两个虚拟 run 各有独立 VA。
    REQUIRE(nvn_dirty_log_configure(1));
    nvn_be_pool_add(phys, 2 * page);
    nvn_dirty_add_range(phys, 2 * page);
    REQUIRE(rp_buf_alias_set((uintptr_t)va, page, (uintptr_t)mapped));
    nvn_be_pool_add(va, page);
    REQUIRE(rp_buf_alias_set((uintptr_t)vb, page, (uintptr_t)mapped));
    nvn_be_pool_add(vb, page);
    REQUIRE(prepare_write && nvn_dirty_tracked(phys, 2 * page));
    nvn_gpu_buf out = make_buf(3 * sizeof *phys, NVN_GPU_MEM_SHARED, NULL);
    REQUIRE(out);
    check_alias_direction("gpu-virtual-physical", va + 1, mapped + 1, phys + 1, mapped + 1, 1, 0x23456781, out);
    check_alias_direction("gpu-physical-virtual", mapped + 2, vb + 2, phys + 2, mapped + 2, 1, 0x34567812, out);
    check_alias_direction("gpu-virtual-virtual", va + 3, vb + 3, phys + 3, mapped + 3, 1, 0x45678123, out);
    check_alias_direction("cpu-virtual-physical", vb + 4, mapped + 4, phys + 4, mapped + 4, 0, 0x56781234, out);
    check_alias_direction("cpu-physical-virtual", mapped + 5, va + 5, phys + 5, mapped + 5, 0, 0x67812345, out);
    // 将一个别名改映到物理第一页，另一个仍映到第二页。批量解析和单段解析都读实字节。
    REQUIRE(mmap(vb, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fileno(file), 0) == vb);
    REQUIRE(rp_buf_alias_set((uintptr_t)vb, page, (uintptr_t)phys));
    uint64_t addr[] = {(uintptr_t)(vb + 2), (uintptr_t)(va + 2)};
    const uint64_t len[] = {4, 4};
    nvn_gpu_buf bufs[2];
    uint64_t offsets[2];
    unsigned char ok[2];
    nvn_be_sub_begin();
    REQUIRE(rp_buf_resolve_multi(2, addr, len, bufs, offsets, ok) && ok[0] && ok[1]);
    for (int i = 0; i < 2; i++) nvn_gpu_copy_buf(g_cmd, bufs[i], offsets[i], out, 4 * i, 4);
    commit_mirror();
    uint32_t remapped[2];
    memcpy(remapped, nvn_gpu_buf_cpu(out), sizeof remapped);
    printf("VPOOL_ALIAS remap expected=71717171,34567812 actual=%08x,%08x\n", remapped[0], remapped[1]);
    CHECK(remapped[0] == 0x71717171 && remapped[1] == 0x34567812, "alias remap changed the other alias");
    CHECK(!nvn_unimpl_kinds(), "alias: replay reported unsupported calls");
    nvn_gpu_buf_release(out, NULL, NULL);
    REQUIRE(rp_buf_alias_set((uintptr_t)vb, page, 0));
    REQUIRE(rp_buf_alias_set((uintptr_t)va, page, 0));
    nvn_be_pool_del(vb);
    nvn_be_pool_del(va);
    nvn_be_pool_del(phys);
    nvn_dirty_remove_range(phys);
    REQUIRE(!munmap(vb, page) && !munmap(va, page) && !munmap(phys, 2 * page));
    REQUIRE(!fclose(file));
    REQUIRE(!sigaction(SIGSEGV, &old_action, NULL));
}

static void test_protected_publish(const char *shader_dir) {
    const size_t page = nvn_dirty_page_size(), bytes = 3 * page;
    char name[32];
    snprintf(name, sizeof name, "/s2apk-%ld", (long)getpid());
    const int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    REQUIRE(fd >= 0 && !shm_unlink(name) && !ftruncate(fd, (off_t)bytes));
    uint8_t *guest = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    uint8_t *alias = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    REQUIRE(!close(fd) && guest != MAP_FAILED && alias != MAP_FAILED);
    publish_pool = guest;
    publish_alias = alias;
    publish_length = bytes;
    memset(guest, 0x52, bytes);
    struct sigaction action = {.sa_sigaction = alias_page_fault, .sa_flags = SA_SIGINFO}, old_action;
    REQUIRE(!sigaction(SIGSEGV, &action, &old_action));
    REQUIRE(nvn_dirty_log_configure(1));
    nvn_dirty_add_range(guest, bytes);
    nvn_be_pool_add_flags(guest, bytes, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    const void *span = nvn_dirty_span(guest, bytes);
    REQUIRE(span);

    const nvn_gpu_layout_ent entry = {.cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_W,
                                      .count = 1, .stages = 1u << NVN_GPU_SH_CS};
    const nvn_gpu_layout layout = {.ent = &entry, .nent = 1};
    nvn_gpu_shader shader;
    const nvn_gpu_pipe pipe = mk_cpipe(shader_dir, "compute_read_args.comp", &layout, &shader);
    REQUIRE(pipe && shader);
    nvn_be_sub_begin();
    nvn_gpu_buf mirror = NULL;
    REQUIRE(rp_buf_resolve(g_cmd, (uintptr_t)guest, bytes, &mirror, NULL));
    commit_mirror();
    REQUIRE(nvn_dirty_page_armed(span, guest + page));

    uint64_t before, after, tracked_pages, time_ns;
    nvn_dirty_mp_stats(&before, &tracked_pages, &time_ns);
    nvn_be_sub_begin();
    const nvn_gpu_binding binding = {.cls = NVN_GPU_RES_SSBO, .u.b = {mirror, page, 16}};
    nvn_gpu_set_pipe(g_cmd, pipe);
    nvn_gpu_bind(g_cmd, NVN_GPU_SH_CS, &binding, 1);
    nvn_gpu_dispatch(g_cmd, pipe, 1, 1, 1, NULL, 0);
    REQUIRE(rp_post_gpu_write_tagged((uintptr_t)guest + page, 64, 16, 64, 64, 1, 1,
                                   RP_LAND_SSBO, NVN_GPU_SH_CS + 1));
    atomic_store(&rot_landing_hi, (uintptr_t)guest + page + 16);
    atomic_store(&rot_landing_lo, (uintptr_t)guest + page);
    commit_mirror();
    atomic_store(&rot_landing_lo, 0);
    nvn_dirty_mp_stats(&after, &tracked_pages, &time_ns);
    uint32_t seen;
    memcpy(&seen, guest + page, sizeof seen);
    REQUIRE(seen == 3 && guest[page - 1] == 0x52 && guest[page + 16] == 0x52);
    REQUIRE(publish_calls == (size_t)publish_enabled && after - before == (uint64_t)!publish_enabled);
    REQUIRE(nvn_dirty_page_armed(span, guest + page) == publish_enabled);
    if (publish_enabled) {
        volatile uint8_t *changed = guest + page + 16;
        atomic_store(&landing_word, (uintptr_t)changed);
        *changed = 0x63;
        REQUIRE(!atomic_load(&landing_word) && !nvn_dirty_page_armed(span, guest + page));
    }
    rp_buf_land_diag_log(1);
    printf("PROTECTED_PUBLISH enabled=%d calls=%zu landing_mp=%llu bytes_and_guest_fault_ok=1\n",
           publish_enabled, publish_calls, (unsigned long long)(after - before));
    nvn_gpu_shader_release(shader);
    nvn_be_pool_del(guest);
    nvn_dirty_remove_range(guest);
    REQUIRE(!munmap(alias, bytes) && !munmap(guest, bytes));
    REQUIRE(!sigaction(SIGSEGV, &old_action, NULL));
}

static void test_rotation_cap32(const char *shader_dir) {
    enum { WRITES = 18, RANGE_BYTES = 20 };
    const int switch_mirror = rot_wide && (!rot_range_case || (rot_range_enabled && !rot_range_dirty));
    const size_t page = nvn_dirty_page_size(), bytes = (WRITES + 2) * page;
    uint8_t *guest = NULL;
    REQUIRE(!posix_memalign((void **)&guest, page, bytes));
    memset(guest, 0x52, bytes);
    const uint64_t base = (uintptr_t)guest;
    REQUIRE(nvn_dirty_log_configure(1));
    nvn_dirty_add_range(guest, bytes);
    REQUIRE(prepare_write && nvn_dirty_tracked(guest, bytes));
    nvn_be_pool_add_flags(guest, bytes, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    const nvn_gpu_layout_ent entry = {.cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_W,
                                      .count = 1, .stages = 1u << NVN_GPU_SH_CS};
    const nvn_gpu_layout layout = {.ent = &entry, .nent = 1};
    nvn_gpu_shader shader;
    const nvn_gpu_pipe pipe = mk_cpipe(shader_dir, "compute_read_args.comp", &layout, &shader);
    REQUIRE(pipe && shader);
    nvn_gpu_buf a = NULL, b = NULL, readback = NULL;
    REQUIRE(OK(nvn_gpu_buf_create(WRITES * 3 * sizeof(uint32_t), NVN_GPU_MEM_POOL_MIRROR, NULL, &readback, &test_err)));

    nvn_be_sub_begin();
    REQUIRE(rp_buf_resolve(g_cmd, base, rot_range_case ? page : bytes, &a, NULL));
    commit_mirror();
    const struct sigaction action = {.sa_sigaction = alias_page_fault, .sa_flags = SA_SIGINFO};
    struct sigaction old_action;
    REQUIRE(!sigaction(SIGSEGV, &action, &old_action));

    nvn_be_sub_begin();
    for (unsigned i = 0; i < WRITES; i++) {
        const uint64_t off = (i + 1) * page;
        if (rot_range_case) {
            nvn_gpu_buf resolved = NULL;
            REQUIRE(rp_buf_resolve(g_cmd, base + off, page, &resolved, NULL) && resolved == a);
        }
        const nvn_gpu_binding binding = {.cls = NVN_GPU_RES_SSBO, .u.b = {a, off, 16}};
        nvn_gpu_set_pipe(g_cmd, pipe);
        nvn_gpu_bind(g_cmd, NVN_GPU_SH_CS, &binding, 1);
        nvn_gpu_dispatch(g_cmd, pipe, 1, 1, 1, NULL, 0);
        REQUIRE(rp_post_gpu_write_tagged(base + off, 64, 16, 64, 64, 1, 1, RP_LAND_SSBO, NVN_GPU_SH_CS + 1));
        const uint64_t args[] = {base + off, base + off + 16, 4};
        REQUIRE(rp_op_copy_b2b_gpu(g_cmd, args, NULL));  // production OP_COPY_B2B GPU branch
    }
    REQUIRE(g_dev.timeline_semaphore_enabled && !g_pre);
    const VkSemaphoreTypeCreateInfoKHR type = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO_KHR, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE_KHR,
    };
    const VkSemaphoreCreateInfo gate_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
    VkSemaphore gate = VK_NULL_HANDLE;
    REQUIRE(vkCreateSemaphore(g_dev.device, &gate_info, NULL, &gate) == VK_SUCCESS);
    rot_submit_gate = gate;
    const uint64_t first = nvn_be_sub_commit();
    REQUIRE(!rot_submit_gate && !rp_fence_done(first));
    if (rot_range_dirty) {
        volatile uint8_t *dirty = guest + (WRITES + 1) * page - 1;
        atomic_store(&landing_word, (uintptr_t)dirty);
        *dirty = 0x63;
        REQUIRE(!atomic_load(&landing_word));  // The normal fault hook opened the page.
    }

    nvn_be_sub_begin();
    REQUIRE(rp_buf_resolve_readonly(g_cmd, base + page, RANGE_BYTES, &b, NULL));
    REQUIRE(b && (b != a) == switch_mirror && (g_pre != NULL) == switch_mirror);
    for (unsigned i = 0; i < WRITES; i++) {
        const uint64_t off = (i + 1) * page, dst = i * 3 * sizeof(uint32_t);
        REQUIRE(guest[off] == 0x52 && guest[off + 16] == 0x52 && guest[off + RANGE_BYTES] == 0x52);
        nvn_gpu_copy_buf(g_cmd, b, off, readback, dst, 4);
        nvn_gpu_copy_buf(g_cmd, b, off + 16, readback, dst + 4, 4);
        nvn_gpu_copy_buf(g_cmd, b, off + RANGE_BYTES, readback, dst + 8, 4);
    }
    const uint64_t second = nvn_be_sub_commit();
    REQUIRE(!rp_fence_done(first));
    atomic_store(&rot_landing_hi, base + bytes);
    atomic_store(&rot_landing_lo, base);
    const PFN_vkSignalSemaphoreKHR signal = (PFN_vkSignalSemaphoreKHR)vkGetDeviceProcAddr(g_dev.device, "vkSignalSemaphoreKHR");
    const VkSemaphoreSignalInfoKHR signal_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO_KHR, .semaphore = gate, .value = 1,
    };
    REQUIRE(signal && signal(g_dev.device, &signal_info) == VK_SUCCESS);
    REQUIRE(OK(nvn_gpu_fence_wait(second, 5000000000ull, &test_err)));
    atomic_store(&rot_landing_lo, 0);
    REQUIRE(rp_fence_done(first) && rp_fence_done(second) && !nvn_gpu_fence_failed());
    const uint32_t *seen = (const uint32_t *)nvn_gpu_buf_cpu(readback);
    REQUIRE(seen);
    for (unsigned i = 0; i < WRITES; i++) {
        const uint64_t off = (i + 1) * page;
        uint32_t landed;
        memcpy(&landed, guest + off + 16, sizeof landed);
        REQUIRE(seen[i * 3] == 3 && seen[i * 3 + 1] == 3 && seen[i * 3 + 2] == UINT32_C(0x52525252));
        REQUIRE(landed == 3 && guest[off + RANGE_BYTES] == 0x52);
    }
    REQUIRE(!nvn_unimpl_kinds());
    nvn_gpu_shader_release(shader);
    nvn_gpu_buf_release(readback, NULL, NULL);
    vkDestroySemaphore(g_dev.device, gate, NULL);
    nvn_be_pool_del(guest);
    nvn_dirty_remove_range(guest);
    free(guest);
    REQUIRE(!sigaction(SIGSEGV, &old_action, NULL));
    rp_buf_land_diag_log(1);
    if (rot_range_case)
        printf("ROT_RANGE enabled=%d dirty=%d writes=%u switched=%d exact_copy_and_eager_ok=1\n",
               rot_range_enabled, rot_range_dirty, WRITES, switch_mirror);
    else
        printf("ROT_CAP wide=%d writes=%u switched=%d exact_copy_and_eager_ok=1\n", rot_wide, WRITES, switch_mirror);
}

int main(int argc, char **argv) {
    REQUIRE(argc == 3);
    const char *arm = argv[2];
    const int span_read = !strcmp(arm, "span-read");
    const int prefix_pre = !strncmp(arm, "prefix-", 7);
    const int prefix_clear = !strcmp(arm, "prefix-clear");
    const int prefix_query = !strcmp(arm, "prefix-query");
    const int prefix_feedback = !strcmp(arm, "prefix-feedback");
    const int prefix_consumed = !strcmp(arm, "prefix-consumed") || prefix_clear || prefix_query || prefix_feedback;
    const int prefix_earlier = !strcmp(arm, "prefix-earlier");
    const int prefix_alias = !strcmp(arm, "prefix-alias");
    const int prefix_partial = !strcmp(arm, "prefix-partial");
    const int prefix_overflow = !strcmp(arm, "prefix-overflow");
    prefix_hoist = prefix_pre && strcmp(arm, "prefix-off");
    edge_diag = prefix_pre && strcmp(arm, "prefix-no-diag");
    span_hoist = span_read || !strcmp(arm, "span-pending");
    const int overlap = !strcmp(arm, "overlap") || span_read;
    const int pending_gap = !strcmp(arm, "exact-pending-gap");
    const int pending_hit = !strcmp(arm, "exact-pending-hit") || span_hoist || prefix_partial;
    const int grown_gap = !strcmp(arm, "exact-grown-gap");
    const int pending = !strcmp(arm, "pending") || pending_gap || pending_hit;
    const int off = !strcmp(arm, "off");
    const int alias = !strcmp(arm, "alias");
    publish_enabled = !strcmp(arm, "rot-publish-on");
    publish_case = publish_enabled || !strcmp(arm, "rot-publish-off");
    rot_range_dirty = !strcmp(arm, "rot-range-dirty");
    rot_range_enabled = rot_range_dirty || !strcmp(arm, "rot-range-on");
    rot_range_case = rot_range_enabled || !strcmp(arm, "rot-range-off");
    rot_wide = rot_range_case || !strcmp(arm, "rot-cap32-on");
    rot_mixed = rot_wide || !strcmp(arm, "rot-cap32-off");
    REQUIRE(publish_case || rot_mixed || alias || overlap || pending || grown_gap || off || prefix_pre || !strcmp(arm, "gap"));
    hoist = !off;
    exact_guard = pending_gap || pending_hit || grown_gap || prefix_pre;
    char why[256] = {0};
    REQUIRE(!s2a_vk_device_create(&g_dev, why, sizeof why));
    printf("device: %s (%s)\n", g_dev.properties.deviceName, g_dev.driver_name);
    g_desc.host_device = &g_dev;
    g_desc.app_label = "replay-mirror-hoist";
    REQUIRE(open_backend());

    if (alias || rot_mixed || publish_case) {
        if (alias) test_aligned_aliases();
        else if (publish_case) test_protected_publish(argv[1]);
        else test_rotation_cap32(argv[1]);
        CHECK(OK(nvn_gpu_close(5000000000ull, &test_err)), "backend close failed: %s", test_err.why);
        CHECK(!s2a_vk_device_destroy(&g_dev, 1), "device destroy failed");
        return g_fail ? 1 : 0;
    }

    const size_t page = nvn_dirty_page_size(), bytes = 8 * page;
    uint8_t *guest = NULL;
    REQUIRE(!posix_memalign((void **)&guest, page, bytes));
    memset(guest, 0, bytes);
    REQUIRE(nvn_dirty_log_configure(1));
    nvn_dirty_add_range(guest, bytes);
    nvn_be_pool_add(guest, bytes);
    REQUIRE(prepare_write && nvn_dirty_tracked(guest, bytes));
    uint8_t *const target = guest + 3 * page;
    write_vertices(guest, 0);
    write_vertices(guest + 6 * page, 0);
    write_vertices(target, 0);
    write_vertices(target + 128, 0);

    nvn_gpu_buf mirror = NULL;
    nvn_be_sub_begin();
    REQUIRE(rp_buf_resolve(g_cmd, (uint64_t)(uintptr_t)guest, bytes, &mirror, NULL));
    commit_mirror();

    nvn_gpu_pipe pipe = prefix_pre ? prefix_pipe(argv[1], 0) : color_pipe(argv[1], 0);
    nvn_gpu_pass_desc targets = {.ncolor = prefix_pre ? 4u : 1u, .w = WIDTH, .h = HEIGHT, .layers = 1};
    nvn_gpu_tex tex[5] = {0};
    nvn_gpu_view view[5] = {0};
    const unsigned attachments = prefix_pre ? 5 : 1;
    const size_t pixel_bytes = WIDTH * HEIGHT * 4;
    nvn_gpu_buf readback = make_buf(attachments * pixel_bytes, NVN_GPU_MEM_SHARED, NULL);
    REQUIRE(pipe && readback);
    for (unsigned i = 0; i < attachments; i++) {
        const unsigned usage = NVN_GPU_TEX_RENDER | (prefix_feedback && i == 0 ? NVN_GPU_TEX_SAMPLED : 0);
        tex[i] = make_tex(WIDTH, HEIGHT, i == 4 ? NVN_FORMAT_DEPTH32F : NVN_FORMAT_RGBA8, usage);
        REQUIRE(tex[i]);
        view[i] = make_view(tex[i]);
        REQUIRE(view[i]);
        nvn_gpu_att *a = i == 4 ? &targets.depth : &targets.color[i];
        a->view = view[i]; a->load = NVN_GPU_LOAD_CLEAR; a->store = NVN_GPU_STORE_STORE;
        if (i == 4) targets.clear_depth = 1;
        else a->clear.f[3] = 1;
    }
    nvn_gpu_pipe feedback_pipe = NULL;
    nvn_gpu_binding feedback = {.cls = NVN_GPU_RES_TEX_SAMP, .u.ts.view = view[0]};
    if (prefix_feedback) {
        const samp_par sampler = {0};
        REQUIRE(OK(nvn_gpu_samp_create(&sampler, &feedback.u.ts.samp, &test_err)));
        feedback_pipe = prefix_pipe(argv[1], 1);
    }
    const uint64_t gpu_off = prefix_partial ? 4 * page - 16 : pending_hit ? 4 * page - sizeof(uint32_t) : 5 * page;
    struct sigaction old_action;
    if (pending_hit) {
        struct sigaction action = {.sa_sigaction = alias_page_fault, .sa_flags = SA_SIGINFO};
        REQUIRE(atomic_is_lock_free(&landing_word));
        REQUIRE(!sigemptyset(&action.sa_mask) && !sigaction(SIGSEGV, &action, &old_action));
        atomic_store(&landing_word, (uintptr_t)(guest + gpu_off));
    }
    if (prefix_alias) nvn_be_pool_add(guest + page, page);
    if (prefix_query) { g_occ_used = g_occ_counting = 1; targets.occlusion = 1; }
    nvn_be_sub_begin();
    if (pending) {
        const uint32_t marker = 0xdecafbad;
        // 完成回调在宿主写回；把目标页开放给它，回写数据仍必须来自 GPU。
        prepare_write(guest + gpu_off, sizeof marker);
        if (prefix_partial)
            REQUIRE(rp_post_gpu_write_prefix((uintptr_t)(guest + gpu_off), 16, sizeof marker));
        else REQUIRE(rp_post_gpu_write((uintptr_t)(guest + gpu_off), sizeof marker));
        nvn_gpu_buf_write(g_cmd, mirror, gpu_off, &marker, sizeof marker);
        REQUIRE(rp_buf_gpu_pending((uint64_t)(uintptr_t)(guest + gpu_off), sizeof marker));
    }
    if (prefix_pre) {
        REQUIRE(rp_buf_resolve(g_cmd, (uintptr_t)guest, 16, &mirror, NULL));
        const uint64_t hint = (uintptr_t)target + 128, bytes = 16;
        write_vertices(target + 128, 0);
        // 提前同步间接参数页，先不绑定这段目标页。
        rp_buf_pre_resolve_indirect(1, &hint, &bytes);
    }
    // [第 0 页，第 6 页] 的老桶包络罩住第 3 页。overlap 臂再让第一笔真实读取第 3 页。
    draw_column(&targets, pipe, prefix_earlier ? target + 128 : overlap ? target : guest, 0, NULL);
    if (prefix_earlier) rp_pass_end(g_cmd);
    draw_column(&targets, prefix_feedback ? feedback_pipe : pipe, prefix_consumed ? target + 128 : guest + 6 * page,
                1, prefix_feedback ? &feedback : NULL);
    if (prefix_clear) {
        const nvn_gpu_clear clear = {.color = 0, .value.f = {0, 0, 1, 1}, .color_mask = 15,
                                     .depth = 1, .depth_value = 0.5f, .x = 3, .w = 1, .h = HEIGHT};
        nvn_gpu_clear_rect(g_cmd, &clear);
    }
    if (grown_gap) {
        for (unsigned i = 0; i < 40; i++) {
            REQUIRE(rp_buf_resolve(g_cmd, (uintptr_t)(guest + page + 2 * i), 1, &mirror, NULL));
            REQUIRE(rp_buf_resolve(g_cmd, (uintptr_t)(guest + 5 * page + 2 * i), 1, &mirror, NULL));
        }
    }
    if (prefix_overflow) {
        for (unsigned i = 0; i < 4400; i++)
            REQUIRE(rp_buf_resolve(g_cmd, (uintptr_t)(guest + 4 * page + 2 * i), 1, &mirror, NULL));
    }
    if (overlap) write_vertices(target, 1);
    if (prefix_pre && !prefix_consumed) {
        const uint64_t hint = (uintptr_t)target + 128, bytes = 16;
        write_vertices(target + 128, 0);
        rp_buf_pre_resolve_indirect(1, &hint, &bytes);
    }
    write_vertices(target + 128, 1);
    draw_column(&targets, pipe, target + 128, 2, NULL);
    const int pre = g_pre != NULL;
    rp_pass_end(g_cmd);
    for (unsigned i = 0; i < attachments; i++)
        nvn_gpu_copy_tex_buf(g_cmd, tex[i], 0, 0, NULL, readback, i * pixel_bytes, WIDTH * 4, pixel_bytes);
    const void *span = pending_hit ? nvn_dirty_span(guest + gpu_off, sizeof(uint32_t)) : NULL;
    REQUIRE(!pending_hit || (span && nvn_dirty_page_armed(span, guest + gpu_off)));
    const uint64_t before_landing = nvn_dirty_now();
    commit_mirror();
    if (pending_hit) REQUIRE(!sigaction(SIGSEGV, &old_action, NULL));

    static const uint8_t row[WIDTH][4] = {{255, 0, 0, 255}, {255, 0, 0, 255},
                                           {0, 255, 0, 255}, {0, 0, 0, 255}};
    const uint8_t *pixels = nvn_gpu_buf_cpu(readback);
    REQUIRE(pixels);
    unsigned bad = 0;
    for (unsigned i = 0; i < attachments; i++) {
        for (unsigned y = 0; y < HEIGHT; y++) for (unsigned x = 0; x < WIDTH; x++) {
            const uint8_t *actual = pixels + i * pixel_bytes + 4 * (y * WIDTH + x);
            const uint8_t r = row[x][0], g = row[x][1];
            const int cleared = prefix_clear && x == 3;
            const uint8_t expected[4][4] = {{r, g, cleared ? 255 : 0, 255}, {g, 0, r, 255}, {0, r, g, 255},
                                             {r, x < 3 ? 255 : 0, g, 255}};
            const float depth = x < 2 ? 0.25f : x == 2 ? 0.75f : cleared ? 0.5f : 1.0f;
            bad += memcmp(actual, i == 4 ? (const void *)&depth : expected[i], 4) != 0;
        }
    }
    uint32_t landed = 0;
    memcpy(&landed, guest + gpu_off, sizeof landed);
    printf("MIRROR_HOIST arm=%s pre=%d passes=%d draw1=%02x%02x%02x%02x bad_pixels=%u landed=%08x attachments=%u\n",
           arm, pre, passes, pixels[0], pixels[1], pixels[2], pixels[3], bad, landed, attachments);
    const int conflict = prefix_consumed || prefix_earlier || prefix_alias || prefix_partial || prefix_overflow;
    const int want_pre = prefix_pre ? prefix_hoist && !conflict :
        !off && !overlap && (!pending || pending_gap || span_hoist);
    CHECK(pre == want_pre && passes == 2 - want_pre + prefix_earlier, "%s: wrong pre-submit placement / pass count", arm);
    CHECK(!bad, "%s: rendered bytes changed", arm);
    CHECK(landed == (pending ? 0xdecafbadu : 0), "%s: GPU writeback changed", arm);
    if (prefix_partial) {
        const uint8_t zero[12] = {0};
        CHECK(!memcmp(guest + gpu_off + sizeof landed, zero, sizeof zero), "%s: short producer changed adjacent bytes", arm);
    }
    if (prefix_query) {
        printf("MIRROR_QUERY passed=%llu\n", (unsigned long long)g_occ_acc);
        CHECK(g_occ_acc == 3 * HEIGHT, "%s: occlusion count changed", arm);
    }
    CHECK(!pending_hit || nvn_dirty_since_span(span, guest + gpu_off, sizeof landed, before_landing),
          "%s: landing did not dirty the protected page", arm);
    CHECK(!nvn_unimpl_kinds(), "%s: replay reported unsupported calls", arm);

    nvn_gpu_buf_release(readback, NULL, NULL);
    if (prefix_feedback) nvn_gpu_samp_release(feedback.u.ts.samp);
    for (unsigned i = 0; i < attachments; i++) {
        nvn_gpu_view_release(view[i]); nvn_gpu_tex_release(tex[i]);
    }
    if (prefix_alias) nvn_be_pool_del(guest + page);
    nvn_be_pool_del(guest);
    nvn_dirty_remove_range(guest);
    free(guest);
    CHECK(OK(nvn_gpu_close(5000000000ull, &test_err)), "backend close failed: %s", test_err.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "device destroy failed");
    return g_fail ? 1 : 0;
}
