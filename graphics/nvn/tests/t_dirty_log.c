// 脏页追加日志（#1501 A②，nvn_dirty_log_*）：真实 mprotect / 缺页回调 / 宿主写前准备，含「事件先于页变可写」的交错。
// Apple 宿主（16 KB 页）与 Linux 宿主都跑；安卓的回放核心按开关 debug.s2a.nvk_buf_dirtylog 消费这份日志（graphics/nvn/replay/rp_buf.c）。
#include "../gfx/nvn/nvn_dirty.h"
#include "s2a_t_result.h"
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void (*g_prep)(void *, size_t);
static int (*g_fault)(void *, int, void *);
static _Atomic sig_atomic_t g_fault_count;   // 信号处理里加、测试线程读：原子量，TSan 才不报这条测试自身的竞争
void dm_fault_hook_register(int (*fn)(void *, int, void *)) { g_fault = fn; }
void dm_guest_write_prep_register(void (*fn)(void *, size_t)) { g_prep = fn; }
void dm_log(const char *fmt, ...) { (void)fmt; }
static void on_sig(int sig, siginfo_t *si, void *ctx) {
    if (g_fault && g_fault(si->si_addr, 1, ctx)) { g_fault_count++; return; }
    signal(sig, SIG_DFL);
}
void nvn_dirty_reset_session(void);
extern int (*nvn_dirty_mp_hook)(void *, size_t, int);

static int checks, fails;
#define CK(expr) do { checks++; if (!(expr)) { fails++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #expr); } } while (0)
static _Atomic int g_hold, g_entered, g_release, g_fail_mp;
static _Atomic uintptr_t held_rw_addr;   // 零表示暂停任意页。
static int mp_hook(void *addr, size_t len, int prot) {   // 解保护（PROT_WRITE）进 mprotect 之前停住：此刻页还只读，写入还没发生
    (void)len;
    if (atomic_load(&g_fail_mp)) return 1;
    uintptr_t held = atomic_load(&held_rw_addr);
    if ((prot & PROT_WRITE) && atomic_load(&g_hold) && (!held || held == (uintptr_t)addr)) {
        atomic_fetch_add(&g_entered, 1);
        while (!atomic_load(&g_release)) sched_yield();
    }
    return 0;
}
static void *writer(void *p) { *(volatile uint8_t *)p = 0x6d; return NULL; }   // 真缺页：回调解保护后重新执行这次写

// 追加中途停住（nvn_dirty.c 在 S2A_TEST_DIRTY_LOG 下调用）：ser 已加、槽还没发布，读者必须看到 settled=0。
static _Atomic int g_log_mid_hold, g_log_mid_entered, g_log_mid_release;
void nvn_dirty_test_log_append_mid(void) {
    if (!atomic_load(&g_log_mid_hold)) return;
    atomic_store(&g_log_mid_entered, 1);
    while (!atomic_load(&g_log_mid_release)) sched_yield();
}

// 收事件：把 [a, b) 记成页位图（相对 mem，最多 256 页）
static uint8_t *g_mem; static size_t g_pg; static uint8_t g_hit[256]; static int g_events;
static void collect(void *user, uintptr_t a, uintptr_t b) {
    (void)user; g_events++;
    for (uintptr_t x = a; x < b; x += g_pg) { size_t k = (x - (uintptr_t)g_mem) / g_pg; if (x >= (uintptr_t)g_mem && k < 256) g_hit[k] = 1; }
}
static int read_log(const void *span, uint64_t id, uint64_t *cur) { memset(g_hit, 0, sizeof g_hit); g_events = 0; return nvn_dirty_log_read(span, id, cur, collect, NULL); }

// 暂停已选中旧槽的写准备，确定性地交错注销、复用和另一池的写准备。
static _Thread_local int pause_prep;
static _Atomic int prep_selected, finish_prep, reuse_done;
static _Atomic int waiting_for_fault, registered;
extern int nvn_dirty_test_can_remove(void);
void nvn_dirty_test_fault_drain_wait(void) { atomic_store(&waiting_for_fault, 1); }
void nvn_dirty_test_prep_selected(void) {
    if (!pause_prep) return;
    atomic_store(&prep_selected, 1);
    while (!atomic_load(&finish_prep)) sched_yield();
}
static void *prepare_page(void *p) {
    pause_prep = 1;
    g_prep(p, g_pg);
    return NULL;
}
static void *reuse_pool(void *p) {
    uint8_t *mem = p, *replacement = mem + 16 * g_pg;
    nvn_dirty_remove_range(mem);
    nvn_dirty_add_range(replacement, 4 * g_pg);
    nvn_dirty_protect(replacement, 4 * g_pg);
    atomic_store(&reuse_done, 1);
    return NULL;
}
static void prep_across_reuse(uint8_t *mem, size_t pg) {
    uint8_t *replacement = mem + 16 * pg, *other = mem + 32 * pg;
    nvn_dirty_add_range(mem, 4 * pg);
    nvn_dirty_add_range(other, pg);
    const void *old = nvn_dirty_span(mem, 4 * pg);
    const void *other_span = nvn_dirty_span(other, pg);
    nvn_dirty_protect(mem, 4 * pg);
    nvn_dirty_protect(other, pg);
    uint64_t other_id = 0, other_cur = 0;
    CK(nvn_dirty_log_open(other_span, &other_id, &other_cur));

    pthread_t prep, reuse;
    if (pthread_create(&prep, NULL, prepare_page, mem + pg)) { CK(0); return; }
    while (!atomic_load(&prep_selected)) sched_yield();

    // 同一槽另一页的真实写缺页必须能在普通写准备暂停时完成。
    sig_atomic_t faults = g_fault_count;
    mem[2 * pg] = 0x63;
    CK(g_fault_count == faults + 1 && mem[2 * pg] == 0x63);
    int unlocked = nvn_dirty_test_can_remove();
    CK(unlocked);
    if (!unlocked || pthread_create(&reuse, NULL, reuse_pool, mem)) {
        if (unlocked) CK(0);
        atomic_store(&finish_prep, 1);
        pthread_join(prep, NULL);
        nvn_dirty_remove_range(mem);
        nvn_dirty_remove_range(other);
        return;
    }
    while (!atomic_load(&waiting_for_fault) && !atomic_load(&reuse_done)) sched_yield();
    CK(atomic_load(&waiting_for_fault) && !atomic_load(&reuse_done));
    CK(!nvn_dirty_test_can_remove());
    if (atomic_load(&waiting_for_fault)) {
        // 注销持有槽表锁并等旧准备退出时，冷未命中和另一池的解防都能完成。
        g_prep(other + pg, 1);
        g_prep(other, pg);
        CK(!nvn_dirty_page_armed(other_span, other));
        CK(read_log(other_span, other_id, &other_cur) && g_events == 1 && g_hit[32]);
        CK(!atomic_load(&reuse_done));
    }

    atomic_store(&finish_prep, 1);
    pthread_join(prep, NULL);
    pthread_join(reuse, NULL);
    const void *fresh = nvn_dirty_span(replacement, 4 * pg);
    CK(old && fresh == old);
    CK(nvn_dirty_page_armed(fresh, replacement + pg));
    uint64_t id = 0, cur = 0;
    CK(nvn_dirty_log_open(fresh, &id, &cur));
    CK(read_log(fresh, id, &cur) && g_events == 0);
    faults = g_fault_count;
    *(volatile uint8_t *)(replacement + pg) = 0x49;
    CK(g_fault_count == faults + 1 && replacement[pg] == 0x49);
    CK(read_log(fresh, id, &cur) && g_events == 1 && g_hit[17]);
    nvn_dirty_remove_range(replacement);
    nvn_dirty_remove_range(other);
}

// 普通线程登记第三个池时，旧池的真实单页缺页停在 mprotect 前。
static void *add_third_pool(void *p) {
    nvn_dirty_add_range(p, 6 * g_pg);
    atomic_store(&registered, 1);
    return NULL;
}
static int publish_during_exact_fault(uint8_t *mem, size_t pg, unsigned chunk) {
    uint8_t *second = mem + pg / 2, *third = mem + pg + pg / 2;
    nvn_dirty_set_chunk_pages(chunk);
    nvn_dirty_add_range(mem, 4 * pg);
    nvn_dirty_add_range(second, pg / 2);
    nvn_dirty_protect(mem, 4 * pg);
    atomic_store(&g_entered, 0); atomic_store(&g_release, 0); atomic_store(&g_hold, 1);
    atomic_store(&held_rw_addr, (uintptr_t)(mem + pg));
    atomic_store(&waiting_for_fault, 0); atomic_store(&registered, 0);
    pthread_t fault, add;
    if (pthread_create(&fault, NULL, writer, mem + pg)) return 0;
    while (!atomic_load(&g_entered)) sched_yield();
    if (pthread_create(&add, NULL, add_third_pool, third)) {
        atomic_store(&g_release, 1); pthread_join(fault, NULL); return 0;
    }
    while (!atomic_load(&registered) && !atomic_load(&waiting_for_fault)) sched_yield();
    int early = nvn_dirty_tracked(third, 6 * pg);
    CK(!early);
    if (early) nvn_dirty_protect(third, 6 * pg);
    // 登记方即使已经开始排空，另一页的新缺页也必须完成。
    sig_atomic_t other_faults = g_fault_count;
    *(volatile uint8_t *)mem = 0x71;
    CK(g_fault_count == other_faults + 1 && *mem == 0x71);
    atomic_store(&g_release, 1);
    pthread_join(fault, NULL); pthread_join(add, NULL); atomic_store(&g_hold, 0);
    atomic_store(&held_rw_addr, 0);

    // 旧写指令在信号返回后还要重试；独立测下一次写，不让这次重试消耗新保护。
    if (!early) nvn_dirty_protect(third, 6 * pg);
    const void *span = nvn_dirty_span(third, 6 * pg);
    CK(span && nvn_dirty_page_armed(span, third));
    uint64_t stamp = nvn_dirty_now();
    sig_atomic_t faults = g_fault_count;
    *(volatile uint8_t *)third = 0x35;
    CK(g_fault_count == faults + 1);
    CK(nvn_dirty_since_span(span, third, 1, stamp));
    nvn_dirty_remove_range(third); nvn_dirty_remove_range(second); nvn_dirty_remove_range(mem);
    nvn_dirty_set_chunk_pages(0);
    return 1;
}

// 并发：多写者持续制造缺页，读者同时读日志 / 序号；事件一条不漏，序号最终 settled。
enum { CM_PAGES = 16, CM_WRITERS = 4, CM_PER = 4 };
struct cm_ctx { const uint8_t *base; size_t pg; uint64_t seen; int events; };
static void cm_collect(void *user, uintptr_t a, uintptr_t b) {
    struct cm_ctx *c = user; c->events++;
    for (uintptr_t x = a; x < b; x += c->pg) {
        if (x < (uintptr_t)c->base) continue;
        const size_t k = (x - (uintptr_t)c->base) / c->pg;
        if (k < CM_PAGES) c->seen |= 1ull << k;
    }
}
struct cm_read { const void *span; uint64_t id, cur; _Atomic int *stop; int rc; struct cm_ctx ctx; };
static void *cm_reader(void *p) {
    struct cm_read *r = p;
    for (;;) {
        uint64_t c = r->cur;
        if (!nvn_dirty_log_read(r->span, r->id, &c, cm_collect, &r->ctx)) { r->rc = 0; break; }
        r->cur = c;
        if (atomic_load_explicit(r->stop, memory_order_acquire)) break;
        sched_yield();
    }
    return NULL;
}
struct cm_writer { uint8_t *mem; size_t pg; int first; };
static void *cm_writer_fn(void *p) {
    struct cm_writer *w = p;
    for (int i = 0; i < CM_PER; i++) w->mem[(w->first + i) * w->pg] = (uint8_t)(0x80 + i);
    return NULL;
}

int main(void) {
    struct sigaction sa = {0}; sa.sa_sigaction = on_sig; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, NULL); sigaction(SIGSEGV, &sa, NULL);
    size_t pg = (size_t)getpagesize(), total = 320 * pg; g_pg = pg;
    uint8_t *mapping = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (mapping == MAP_FAILED) return 2;
    uint8_t *mem = (uint8_t *)(((uintptr_t)mapping + 64 * pg - 1) & ~(uintptr_t)(64 * pg - 1)); g_mem = mem;
    nvn_dirty_mp_hook = mp_hook;
    nvn_dirty_set_chunk_pages(0);   // 逐页保护（Apple 缺省）
    uint64_t id = 0, cur = 0;

    // 缺省关：池没有日志
    CK(nvn_dirty_log_configure(0));
    nvn_dirty_add_range(mem, 256 * pg);
    const void *span = nvn_dirty_span(mem, 256 * pg);
    CK(span && !nvn_dirty_log_open(span, &id, &cur));
    CK(!nvn_dirty_log_configure(1));   // 有活池时不能中途启用
    nvn_dirty_remove_range(mem); nvn_dirty_reset_session();

    // 开：缺页写一页 → 一条事件正好是这一页；写之前的页「只读」，写之后不是
    CK(nvn_dirty_log_configure(1));
    nvn_dirty_add_range(mem, 256 * pg); span = nvn_dirty_span(mem, 256 * pg);
    CK(span && nvn_dirty_log_open(span, &id, &cur));
    nvn_dirty_protect(mem, 256 * pg);
    CK(nvn_dirty_page_armed(span, mem + 10 * pg));
    CK(read_log(span, id, &cur) && g_events == 0);   // 只加保护不产生事件
    sig_atomic_t f0 = g_fault_count; mem[10 * pg] = 0x31;
    CK(g_fault_count == f0 + 1 && mem[10 * pg] == 0x31);
    CK(!nvn_dirty_page_armed(span, mem + 10 * pg));
    CK(read_log(span, id, &cur) && g_events == 1 && g_hit[10] && !g_hit[9] && !g_hit[11]);
    mem[10 * pg + 1] = 0x32;   // 已可写：不再缺页、不再有事件（两次加保护之间一页至多一条）
    CK(g_fault_count == f0 + 1 && read_log(span, id, &cur) && g_events == 0);
    nvn_dirty_protect(mem + 10 * pg, pg); CK(nvn_dirty_page_armed(span, mem + 10 * pg));

    // 宿主写前准备整段解除：一条事件覆盖整段
    g_prep(mem + 32 * pg, 16 * pg);
    CK(read_log(span, id, &cur) && g_hit[32] && g_hit[47] && !g_hit[48] && !g_hit[31]);

    // 日志序号：空闲时 settled=1；真缺页追加后序号前进、仍 settled=1
    int st = -1;
    const uint64_t s_idle = nvn_dirty_log_serial(&st);
    CK(st == 1);
    // 事件先于页变可写：解保护停在 mprotect 之前时，读者已经看得到这一页的事件（写入只可能在它之后）
    atomic_store(&g_hold, 1); atomic_store(&g_entered, 0); atomic_store(&g_release, 0);
    pthread_t t1; if (pthread_create(&t1, NULL, writer, mem + 70 * pg)) return 2;
    while (atomic_load(&g_entered) != 1) sched_yield();
    CK(read_log(span, id, &cur) && g_hit[70]);
    CK(mem[70 * pg] != 0x6d);   // 写入还没发生
    atomic_store(&g_release, 1); pthread_join(t1, NULL); atomic_store(&g_hold, 0);
    CK(mem[70 * pg] == 0x6d);
    const uint64_t s_after = nvn_dirty_log_serial(&st);
    CK(st == 1 && s_after > s_idle);

    // 追加中途：ser 已加、槽未发布，读者必须看到 settled=0，且序号已是新事件号；发布完回到 settled=1。
    nvn_dirty_protect(mem + 90 * pg, pg);
    atomic_store(&g_log_mid_hold, 1); atomic_store(&g_log_mid_entered, 0); atomic_store(&g_log_mid_release, 0);
    pthread_t t2; if (pthread_create(&t2, NULL, writer, mem + 90 * pg)) return 2;
    while (!atomic_load(&g_log_mid_entered)) sched_yield();
    const uint64_t s_mid = nvn_dirty_log_serial(&st);
    CK(st == 0 && s_mid > s_after);
    atomic_store(&g_log_mid_release, 1); pthread_join(t2, NULL); atomic_store(&g_log_mid_hold, 0);
    const uint64_t s_done = nvn_dirty_log_serial(&st);
    CK(st == 1 && s_done == s_mid);
    CK(mem[90 * pg] == 0x6d);

    // 读者游标之后只有自己没读过的：另一个游标（另一份镜像）各读各的
    uint64_t id2 = 0, cur2 = 0; CK(nvn_dirty_log_open(span, &id2, &cur2) && id2 == id);
    nvn_dirty_protect(mem + 80 * pg, pg); mem[80 * pg] = 1;
    CK(read_log(span, id, &cur) && g_hit[80]);
    CK(read_log(span, id2, &cur2) && g_hit[80]);
    CK(read_log(span, id, &cur) && g_events == 0);

    // 环绕：256 页的池日志容量 64 条，落后 70 条的游标判不可用；重新起游标就好
    uint64_t lag_id = id, lag = cur;
    for (int i = 0; i < 70; i++) { nvn_dirty_protect(mem + 100 * pg, pg); mem[100 * pg] = (uint8_t)i; }
    CK(!read_log(span, lag_id, &lag));
    CK(nvn_dirty_log_open(span, &id, &cur) && read_log(span, id, &cur) && g_events == 0);

    // 与别的池共用宿主页：两边的日志都作废
    nvn_dirty_add_range(mem + 255 * pg, 4 * pg);
    CK(!read_log(span, id, &cur) && !nvn_dirty_log_open(span, &id, &cur));
    nvn_dirty_remove_range(mem + 255 * pg);
    nvn_dirty_remove_range(mem);

    // 同址重新登记：新日志、新身份；旧游标对不上
    uint64_t old_id = id;
    nvn_dirty_add_range(mem, 256 * pg); span = nvn_dirty_span(mem, 256 * pg);
    CK(nvn_dirty_log_open(span, &id, &cur) && id != old_id);
    uint64_t c_old = cur; CK(!read_log(span, old_id, &c_old));
    // 换底：日志里没有「整段变了」，作废
    CK(nvn_dirty_replace_range(mem, 256 * pg));
    CK(!read_log(span, id, &cur) && !nvn_dirty_log_open(span, &id, &cur));
    nvn_dirty_remove_range(mem);

    prep_across_reuse(mem, pg);
    if (!publish_during_exact_fault(mem, pg, 0) || !publish_during_exact_fault(mem, pg, 64)) return 2;

    // 并发：4 个写者各写 4 页（一次性保护），读者同时按自己的游标读日志；16 条事件一条不漏，序号最终 settled=1。
    {
        uint8_t *cm = mem + 160 * pg;
        nvn_dirty_add_range(cm, CM_PAGES * pg);
        const void *cspan = nvn_dirty_span(cm, CM_PAGES * pg);
        uint64_t cid = 0, ccur = 0;
        CK(cspan && nvn_dirty_log_open(cspan, &cid, &ccur));
        nvn_dirty_protect(cm, CM_PAGES * pg);
        _Atomic int stop = 0;
        struct cm_read rd = {.span = cspan, .id = cid, .cur = ccur, .stop = &stop, .rc = 1, .ctx = {.base = cm, .pg = pg}};
        pthread_t rt;
        if (pthread_create(&rt, NULL, cm_reader, &rd)) return 2;
        struct cm_writer wr[CM_WRITERS]; pthread_t wt[CM_WRITERS];
        for (int i = 0; i < CM_WRITERS; i++) {
            wr[i] = (struct cm_writer){cm, pg, i * CM_PER};
            if (pthread_create(&wt[i], NULL, cm_writer_fn, &wr[i])) return 2;
        }
        for (int i = 0; i < CM_WRITERS; i++) pthread_join(wt[i], NULL);
        atomic_store(&stop, 1); pthread_join(rt, NULL);
        CK(rd.rc == 1);
        CK(rd.ctx.events >= CM_PAGES && (rd.ctx.seen & ((1ull << CM_PAGES) - 1)) == ((1ull << CM_PAGES) - 1));
        CK(nvn_dirty_log_serial(&st) > s_done && st == 1);
        nvn_dirty_remove_range(cm);
    }

    // 跟踪不可靠（mprotect 失败过）：一律不可用、页不算只读。全局状态，放最后
    nvn_dirty_add_range(mem, 256 * pg); span = nvn_dirty_span(mem, 256 * pg);
    CK(nvn_dirty_log_open(span, &id, &cur));
    atomic_store(&g_fail_mp, 1); nvn_dirty_protect(mem, pg); atomic_store(&g_fail_mp, 0);
    CK(!read_log(span, id, &cur) && !nvn_dirty_log_open(span, &id, &cur) && !nvn_dirty_page_armed(span, mem + 5 * pg));
    nvn_dirty_remove_range(mem); nvn_dirty_reset_session();

    printf("t_dirty_log：%d 项检查，%d 项红\n", checks, fails);
    return S2A_T_RESULT("t_dirty_log", fails);
}
