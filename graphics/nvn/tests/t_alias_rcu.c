// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

// Exercise the production alias lookup and reset without a GPU backend.
#include "rp_buf.c"
#include <assert.h>
#include <sched.h>
#include <stdatomic.h>

enum { PAGE = 4096, SESSIONS = 96, REMAPS = 24, READERS = 4 };
static uint8_t pool[2 * PAGE];
static const uint64_t virt = UINT64_C(0x7000000000);
static _Atomic unsigned pinned, ready, reading, stop, first_read;
// rp_buf.c 的 rp_on_submit_thread()（rp_submit_thread.h）只看这个全局；本用例不在提交线程里跑，保持 0。
_Atomic uintptr_t g_sub_tp;
static _Thread_local int pause_after_pin;

size_t nvn_dirty_page_size(void) { return PAGE; }
int rp_pass_is_open(void) { return 0; }
uint64_t rp_pool_mirror_epoch(const uint8_t *mem, uint64_t size) { (void)mem; (void)size; return 0; }
void nvn_gpu_buf_release(nvn_gpu_buf buf, nvn_gpu_retired_fn retired, void *user) {
    (void)buf;
    (void)retired;
    (void)user;
    abort();
}
int nvn_plat_flag(const char *name, int dflt) { (void)name; return dflt; }
int rp_pool_find(uint64_t addr, uint64_t len, const uint8_t **mem, uint64_t *size) {
    const uint64_t phys = (uintptr_t)pool;
    if (!len || addr < phys || addr - phys >= sizeof pool || len > sizeof pool - (addr - phys)) return 0;
    if (mem) *mem = pool;
    if (size) *size = sizeof pool;
    return 1;
}

static void wait_for(_Atomic unsigned *value, unsigned want) {
    for (unsigned i = 0; i < 10000000; ++i) {
        if (atomic_load_explicit(value, memory_order_relaxed) == want) return;
        sched_yield();
    }
    fprintf(stderr, "【红】别名读者没到达步骤 %u\n", want);
    abort();
}

void rp_test_alias_snapshot_pinned(void) {
    if (!pause_after_pin) return;
    // Deliberately relaxed so the harness does not hide a free/read race from TSan.
    atomic_store_explicit(&pinned, 1, memory_order_relaxed);
    wait_for(&pinned, 2);
}

static void open_submit(void) {
    rp_buf_hold_begin();
    rp_buf_hold_end();
}

static void *paused_lookup(void *arg) {
    (void)arg;
    pause_after_pin = 1;
    assert(buf_address(virt + 11, 16) == (uintptr_t)pool + 11);
    return NULL;
}

static void test_paused_reader(void) {
    assert(rp_buf_alias_set(virt, PAGE, (uintptr_t)pool));
    pthread_t reader;
    assert(!pthread_create(&reader, NULL, paused_lookup, NULL));
    wait_for(&pinned, 1);
    rp_buf_reset();
    assert(buf_address(virt + 11, 16) == virt + 11);
    open_submit();
    const int still_protected = g_alias_deferred != NULL;
    atomic_store_explicit(&pinned, 2, memory_order_relaxed);
    assert(!pthread_join(reader, NULL));
    if (!still_protected) {
        // 立即释放变异体在这里红：TSan 不把 free 当访存，普通 free 后的读不报 UAF，
        // 由宽限期不变量判红；ASan 另走 use-after-free 那条。
        fprintf(stderr, "【红】立即释放负对照：被读者钉住的别名快照没有进入宽限期\n");
        abort();
    }
    open_submit();
    assert(!g_alias_deferred && !g_alias_old && !g_alias_readers);
}

static void *read_mappings(void *arg) {
    const size_t id = *(const unsigned *)arg;
    uint64_t n = 0;
    atomic_fetch_add_explicit(&ready, 1, memory_order_release);
    wait_for(&reading, 1);
    do {
        const uint64_t at = virt + 19 + id;
        const uint64_t p = buf_address(at, 32);
        assert(p == at || p == (uintptr_t)pool + 19 + id || p == (uintptr_t)pool + PAGE + 19 + id);
        assert(buf_address(virt + PAGE - 16, 32) == virt + PAGE - 16);
        ++n;
        if (n == 1) atomic_fetch_add_explicit(&first_read, 1, memory_order_release);
    } while (!atomic_load_explicit(&stop, memory_order_relaxed));
    return NULL;
}

static void test_concurrent_sessions(void) {
    pthread_t readers[READERS];
    unsigned id[READERS];
    for (unsigned i = 0; i < READERS; i++) {
        id[i] = i;
        assert(!pthread_create(&readers[i], NULL, read_mappings, &id[i]));
    }
    wait_for(&ready, READERS);
    atomic_store_explicit(&reading, 1, memory_order_relaxed);
    wait_for(&first_read, READERS);
    for (unsigned i = 0; i < SESSIONS; i++) {
        open_submit();
        for (unsigned j = 0; j < REMAPS; j++)
            assert(rp_buf_alias_set(virt, PAGE, (uintptr_t)pool + (j & 1) * PAGE));
        rp_buf_reset();
    }
    atomic_store_explicit(&stop, 1, memory_order_relaxed);
    for (unsigned i = 0; i < READERS; i++) assert(!pthread_join(readers[i], NULL));
    open_submit();
    assert(!g_alias_deferred && !g_alias_old && !g_alias_readers);
    printf("✓ t_alias_rcu：%d 个会话、%d 次重映射、%d 个并发查找线程\n", SESSIONS, SESSIONS * REMAPS, READERS);
}

int main(void) {
    test_paused_reader();
    test_concurrent_sessions();
    return 0;
}
