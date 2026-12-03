// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 真实写保护与回放落地，后端缓冲用宿主内存替身。
#include "rp_exec.h"
#include "nvn_dirty.h"
#include "nvn_plat.h"
#include "s2a_direct_host.h"
#include "s2a_track.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { BLOCK = 256 * 1024, COPY = 17 * BLOCK, POOL = COPY + 2 * BLOCK };
static uint8_t *guest;
static int (*fault_hook)(void *, int, void *);
static s2a_guest_write_prep_fn prep_hook;
static volatile sig_atomic_t signals;
static unsigned prepare_calls;
static uint64_t sub_serial = 1;
static int use_dirty_log = 1;
static pthread_mutex_t copy_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t copy_cv = PTHREAD_COND_INITIALIZER;
static int pause_copy, half_copied, resume_copy;

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "land-prep:%d: %s\n", __LINE__, #expr); exit(1); } } while (0)

void s2a_fault_hook_register(s2a_fault_hook_fn fn) { fault_hook = fn; }
void s2a_guest_write_prep_register(s2a_guest_write_prep_fn fn) { prep_hook = fn; }
void s2a_track_write_quiet(uint64_t addr, uint64_t len) {
    CHECK(prep_hook);
    prepare_calls++;
    prep_hook(addr, len);
}
void dm_log(const char *fmt, ...) { (void)fmt; }

static void on_fault(int sig, siginfo_t *info, void *uc) {
    (void)sig;
    if (!fault_hook || !fault_hook(info->si_addr, 1, uc)) _exit(90);
    ++signals;
}

int rp_pool_find(uint64_t addr, uint64_t len, const uint8_t **mem, uint64_t *size) {
    const uint64_t base = (uintptr_t)guest;
    if (addr < base || len > POOL || addr - base > POOL - len) return 0;
    if (mem) *mem = guest;
    if (size) *size = POOL;
    return 1;
}
uint64_t nvn_ga2ca(uint64_t addr) { return addr; }
uint64_t rp_sub_serial(void) { return sub_serial; }
uint64_t rp_sub_fence(void) { return sub_serial; }
int rp_fence_done(uint64_t fence) { (void)fence; return 1; }
nvn_gpu_cmd rp_xfer_cmd(uint64_t *serial) { *serial = sub_serial; return (nvn_gpu_cmd)&sub_serial; }
void rp_perf_add(int key, uint64_t n) { (void)key; (void)n; }
int nvn_plat_flag(const char *name, int fallback) {
    return !strcmp(name, "nvk_buf_dirtylog") ? use_dirty_log : fallback;
}
void nvn_plat_log(int level, const char *cat, const char *line) {
    (void)level;
    fprintf(stderr, "%s: %s\n", cat, line);
}
struct nvn_gpu_buf_s { uint8_t *bytes; };
nvn_gpu_rc nvn_gpu_buf_create(uint64_t bytes, int mem, const void *init, nvn_gpu_buf *out, nvn_gpu_err *err) {
    (void)mem; (void)init; (void)err;
    *out = malloc(sizeof **out);
    CHECK(*out);
    (*out)->bytes = calloc(1, bytes);
    CHECK((*out)->bytes);
    return (nvn_gpu_rc){.code = NVN_GPU_OK};
}
uint8_t *nvn_gpu_buf_cpu(nvn_gpu_buf b) { return b->bytes; }
void nvn_gpu_buf_write(nvn_gpu_cmd cmd, nvn_gpu_buf b, uint64_t off, const void *src, uint64_t bytes) {
    (void)cmd;
    memcpy(b->bytes + off, src, bytes);
}
void nvn_gpu_buf_release(nvn_gpu_buf b, nvn_gpu_retired_fn retired, void *user) {
    (void)retired; (void)user;
    free(b->bytes);
    free(b);
}
void nvn_gpu_caps_get(nvn_gpu_caps *out) { memset(out, 0, sizeof *out); }
void rp_buf_reset(void);
void rp_buf_frame_flip(void);

void rp_test_pool_gone(void) {}
int rp_test_buf_resolve_block(void) { return 0; }
int rp_test_readset_grow_fail(void) { return 0; }
void rp_test_land_copy(void *dst, const void *src, size_t len) {
    if (!pause_copy) {
        memcpy(dst, src, len);
        return;
    }
    const size_t half = len / 2;
    memcpy(dst, src, half);
    pthread_mutex_lock(&copy_mu);
    half_copied = 1;
    pthread_cond_signal(&copy_cv);
    while (!resume_copy) pthread_cond_wait(&copy_cv, &copy_mu);
    pthread_mutex_unlock(&copy_mu);
    memcpy((uint8_t *)dst + half, (const uint8_t *)src + half, len - half);
}

static void check_fill(const uint8_t *bytes, size_t len, uint8_t expected) {
    for (size_t i = 0; i < len; i++) CHECK(bytes[i] == expected);
}

static uint64_t note(uint8_t *dst, size_t range, size_t bytes, uint64_t *key) {
    const uint64_t id = rp_buf_gpu_write_note_prefix((uintptr_t)dst, range, bytes, key, NULL);
    CHECK(id);
    return id;
}

static uint64_t mp_calls(void) {
    uint64_t calls, pages, ns;
    nvn_dirty_mp_stats(&calls, &pages, &ns);
    return calls;
}

static void protected_landing(void) {
    uint8_t *src = malloc(COPY);
    CHECK(src);
    for (size_t i = 0; i < COPY; i++) src[i] = (uint8_t)(i * 23u + (i >> 12));
    uint8_t *dst = guest + BLOCK;
    nvn_dirty_protect(guest, POOL);
    uint64_t key = 0;
    const uint64_t id = note(dst, COPY + BLOCK, COPY, &key);
    const uint64_t before = mp_calls(), stamp = nvn_dirty_now();
    const sig_atomic_t before_signals = signals;
    rp_buf_gpu_write_land_from(key, id, 1, src, NULL);
    const uint64_t mprotects = mp_calls() - before;
    const int faults = signals - before_signals;
    const int exact = !memcmp(dst, src, COPY);
    printf("land-prep bytes=%d blocks=%d faults=%d mprotect=%llu exact=%d\n",
           COPY, COPY / BLOCK, faults, (unsigned long long)mprotects, exact);
    CHECK(exact);
    CHECK(nvn_dirty_since(dst, COPY, stamp));
    CHECK(faults == 0 && mprotects == 1);
    CHECK(prepare_calls == 1);
    CHECK(nvn_dirty_page_armed(nvn_dirty_span(guest, POOL), guest));
    CHECK(nvn_dirty_page_armed(nvn_dirty_span(guest, POOL), dst + COPY));
    check_fill(guest, BLOCK, 0xa5);
    check_fill(dst + COPY, BLOCK, 0xa5);

    const uint64_t retry = note(dst, COPY, COPY, &key);
    const uint64_t writable = mp_calls();
    memset(src, 0x63, COPY);
    rp_buf_gpu_write_land_from(key, retry, 1, src, NULL);
    CHECK(mp_calls() == writable && signals == before_signals);
    CHECK(!memcmp(dst, src, COPY));
    printf("writable landing mprotect=0 exact=1\n");
    free(src);
}

static void skipped_landing(void) {
    const uint64_t before = mp_calls(), stamp = nvn_dirty_now();
    const unsigned calls = prepare_calls;
    uint64_t key = 0;
    CHECK(!rp_buf_gpu_write_note_prefix((uintptr_t)guest, BLOCK, 0, &key, NULL));
    uint8_t unused = 0;
    rp_buf_gpu_write_land_from(key, 0, 1, &unused, NULL);   // 没有可落地的登记
    const uint64_t id = note(guest, BLOCK, 1, &key);
    rp_buf_gpu_write_land_from(key, id, 0, &unused, NULL);  // 后端未执行
    CHECK(!rp_buf_gpu_write_pending((uintptr_t)guest, 1));
    CHECK(mp_calls() == before && prepare_calls == calls);
    CHECK(nvn_dirty_now() == stamp && nvn_dirty_page_armed(nvn_dirty_span(guest, POOL), guest));
    CHECK(guest[0] == 0xa5);
    printf("zero and skipped landing prepare=0 mprotect=0\n");
}

static void boundary_landing(size_t page) {
    // 两个相邻跟踪范围，回写前缀覆盖边界两侧的半页。绑定尾部的保护与内容仍保留。
    const size_t split = 9 * BLOCK;
    uint8_t *boundary = guest + split, *dst = boundary - page / 2;
    nvn_dirty_remove_range(guest);
    nvn_dirty_add_range(guest, split);
    nvn_dirty_add_range(boundary, POOL - split);
    nvn_dirty_protect(guest, split);
    nvn_dirty_protect(boundary, POOL - split);
    const void *left = nvn_dirty_span(guest, split), *right = nvn_dirty_span(boundary, POOL - split);
    uint8_t *src = malloc(page);
    CHECK(src);
    memset(src, 0x79, page);
    const uint64_t before = mp_calls(), stamp = nvn_dirty_now();
    const sig_atomic_t before_signals = signals;
    uint64_t key = 0;
    const uint64_t id = note(dst, 2 * BLOCK, page, &key);
    rp_buf_gpu_write_land_from(key, id, 1, src, NULL);
    CHECK(mp_calls() - before == 2 && signals == before_signals);
    CHECK(!memcmp(dst, src, page) && dst[-1] == 0x63 && dst[page] == 0x63);
    CHECK(!nvn_dirty_page_armed(left, boundary - BLOCK) && !nvn_dirty_page_armed(right, boundary + BLOCK - page));
    CHECK(nvn_dirty_since_span(left, boundary - BLOCK, page, stamp) && nvn_dirty_since_span(right, boundary, page, stamp));
    CHECK(nvn_dirty_page_armed(left, boundary - 2 * BLOCK) && nvn_dirty_page_armed(right, boundary + BLOCK));
    CHECK(!nvn_dirty_since_span(left, boundary - 2 * BLOCK, page, stamp));
    CHECK(!nvn_dirty_since_span(right, boundary + BLOCK, page, stamp));
    printf("boundary landing mprotect=2 faults=0 adjacent_blocks_armed=1 exact=1\n");
    free(src);
    nvn_dirty_remove_range(boundary);
    nvn_dirty_remove_range(guest);
    nvn_dirty_add_range(guest, POOL);
}

struct landing { uint64_t key, id; uint8_t source[32]; };
static void *complete_landing(void *opaque) {
    const struct landing *landing = opaque;
    rp_buf_gpu_write_land_from(landing->key, landing->id, 1, landing->source, NULL);
    return NULL;
}

static void concurrent_landing(size_t page) {
    rp_buf_reset();
    uint8_t *base = guest + BLOCK, *dst = base + 64;
    memset(base, 0x31, page);
    const uint64_t addr = (uintptr_t)base;
    nvn_gpu_buf mirrors[2] = {0};
    uint64_t offset = 0;
    for (int i = 0; i < 2; i++) {
        sub_serial++;
        CHECK(rp_buf_resolve(NULL, addr, page, &mirrors[i], &offset));
        CHECK(nvn_gpu_buf_cpu(mirrors[i])[offset + page - 1] == 0x31);
        rp_buf_frame_flip();
    }
    CHECK(mirrors[0] != mirrors[1]);
    const void *span = nvn_dirty_span(guest, POOL);
    CHECK(nvn_dirty_page_armed(span, dst));

    struct landing landing = {0};
    memset(landing.source, 0x57, sizeof landing.source);
    sub_serial++;
    landing.id = note(dst, sizeof landing.source, sizeof landing.source, &landing.key);
    pause_copy = 1;
    half_copied = resume_copy = 0;
    pthread_t worker;
    CHECK(!pthread_create(&worker, NULL, complete_landing, &landing));
    pthread_mutex_lock(&copy_mu);
    while (!half_copied) pthread_cond_wait(&copy_cv, &copy_mu);
    CHECK(rp_buf_gpu_write_pending((uintptr_t)dst, sizeof landing.source));
    CHECK(dst[0] == 0x57 && dst[sizeof landing.source - 1] == 0x31);

    // 回写期间重新设只读，随后 CPU 改同页中 GPU 没写的字节。即使已批量解防过，也必须记录这次写。
    nvn_dirty_protect(base, page);
    CHECK(nvn_dirty_page_armed(span, base));
    const uint64_t stamp = nvn_dirty_now();
    const sig_atomic_t before_signals = signals;
    ((volatile uint8_t *)base)[page - 1] = 0x9c;
    CHECK(signals - before_signals == 1 && nvn_dirty_since_span(span, base, page, stamp));
    resume_copy = 1;
    pthread_cond_signal(&copy_cv);
    pthread_mutex_unlock(&copy_mu);
    CHECK(!pthread_join(worker, NULL));
    pause_copy = 0;
    CHECK(!rp_buf_gpu_write_pending((uintptr_t)dst, sizeof landing.source));
    CHECK(!memcmp(dst, landing.source, sizeof landing.source) && base[page - 1] == 0x9c);
    for (int i = 0; i < 2; i++) {
        nvn_gpu_buf mirror = NULL;
        sub_serial++;
        CHECK(rp_buf_resolve(NULL, addr, page, &mirror, &offset));
        CHECK(mirror == mirrors[i]);
        CHECK(!memcmp(nvn_gpu_buf_cpu(mirror) + offset, base, page));
        rp_buf_frame_flip();
    }
    CHECK(nvn_dirty_page_armed(span, base));
    CHECK(!nvn_dirty_tracking_unreliable());
    printf("concurrent landing dirtylog=%d cpu_faults=1 pending_until_copy=1 mirrors_exact=2/2 rearmed=1\n",
           use_dirty_log);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(argc == 1 || (argc == 2 && !strcmp(argv[1], "--plain")));
    use_dirty_log = argc == 1;
    const size_t page = nvn_dirty_page_size();
    CHECK(page && BLOCK % page == 0);
    nvn_dirty_set_chunk_pages((uint32_t)(BLOCK / page));
    CHECK(nvn_dirty_log_configure(1));
    guest = mmap(NULL, POOL, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(guest != MAP_FAILED);
    memset(guest, 0xa5, POOL);
    struct sigaction sa = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    sigemptyset(&sa.sa_mask);
    CHECK(!sigaction(SIGSEGV, &sa, NULL) && !sigaction(SIGBUS, &sa, NULL));
    nvn_dirty_add_range(guest, POOL);
    protected_landing();
    skipped_landing();
    boundary_landing(page);
    concurrent_landing(page);
    rp_buf_reset();
    nvn_dirty_remove_range(guest);
    CHECK(!munmap(guest, POOL));
    return 0;
}
