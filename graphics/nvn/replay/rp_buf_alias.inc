// SPDX-License-Identifier: Apache-2.0
// 对齐 MapVirtual 的连续物理段。保留原虚拟 run 供宿主读和不连续映射使用。
// g_bmu 保护。物理池销毁时按 pool 撤记录，虚拟池改映射时按 [lo,hi) 切记录。
struct buf_alias { uint64_t lo, hi, phys, pool; };
static struct buf_alias *aliases;
static size_t alias_count, alias_cap;
static int aliases_live;
// 别名表代际：表一变就推进。buf_address 的 64 格直接映射备忘据此整体失效，池指针 / 映射区被复用时不会答旧物理地址。
static uint64_t g_alias_gen = 1;
static inline void alias_gen_bump(void) { __atomic_add_fetch(&g_alias_gen, 1, __ATOMIC_RELEASE); }
static size_t alias_lower_bound(uint64_t addr) {
    size_t lo = 0, hi = alias_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (aliases[mid].hi <= addr) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}
// 写者在 g_bmu 下发布不可变副本。换下的副本直接进待回收链，到下一次开提交
// （rp_buf_hold_begin → alias_reap）才检查读者；链节点随副本分配，收尾不分配也不会漏记。
struct alias_snap { struct alias_snap *next; size_t n; struct buf_alias a[]; };
static uintptr_t g_alias_pub;   // 0：副本不可用，回落锁内
static struct alias_snap *g_alias_deferred;
static uint64_t g_alias_snap_freed;
uint64_t rp_alias_snap_freed(void) { return g_alias_snap_freed; }   // 用例：已回收的旧副本数

// 每个读者只写自己的保护槽。登记表只在首次查找、线程退出、收割旧会话时加锁。
struct alias_reader;
// 别名表的线程内状态合成一个对象：读者保护槽与 64 格地址换算备忘原先各是一个 _Thread_local，
// 动态装载的 .so 里每次取址各走一次 tlsdesc；合成一个后只剩一个 TLS 符号。
enum { ALIAS_MEMO_N = 64 };
struct alias_memo_ent { uint64_t addr, len, phys, gen; };
struct alias_tls { struct alias_reader *reader; uint64_t hits, lookups; struct alias_memo_ent e[ALIAS_MEMO_N]; };
static _Thread_local struct alias_tls g_alias_tls;
// 提交线程（持提交锁串行）把本线程这份的地址装进普通全局：回放里每笔 resolve 读它，不再解析 TLS 描述符；
// 别的线程永远读自己那份（与 rp_entry.c / rp_res.c / rp_buf.c 的 claim 同一套约定）。
static _Atomic(struct alias_tls *) g_alias_rt;
void rp_alias_tls_claim(void) { atomic_store_explicit(&g_alias_rt, &g_alias_tls, memory_order_relaxed); }
static inline struct alias_tls *alias_tls_cur(void) {
    if (rp_on_submit_thread()) {
        struct alias_tls *const t = atomic_load_explicit(&g_alias_rt, memory_order_relaxed);
        if (t) return t;   // 指针没装好就退回本线程那份，绝不返回空
    }
    return &g_alias_tls;
}
#define t_alias_reader (alias_tls_cur()->reader)
#define g_alias_memo (*alias_tls_cur())
struct alias_reader { struct alias_reader *next; uintptr_t protected; };
static pthread_mutex_t g_alias_reader_mu = PTHREAD_MUTEX_INITIALIZER;
static struct alias_reader *g_alias_readers;
static pthread_once_t g_alias_reader_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_alias_reader_key;
static int g_alias_reader_ready;

static void alias_reader_drop(void *ptr) {
    struct alias_reader *r = ptr;
    pthread_mutex_lock(&g_alias_reader_mu);
    struct alias_reader **p = &g_alias_readers;
    while (*p && *p != r) p = &(*p)->next;
    if (*p) *p = r->next;
    pthread_mutex_unlock(&g_alias_reader_mu);
    if (t_alias_reader == r) t_alias_reader = NULL;   // 线程退出后可能还有 TLS 析构再进 buf_address：不再碰已释放的节点
    free(r);
}
static void alias_reader_init(void) {
    g_alias_reader_ready = pthread_key_create(&g_alias_reader_key, alias_reader_drop) == 0;
}
static struct alias_reader *alias_reader_add(void) {
    if (pthread_once(&g_alias_reader_once, alias_reader_init) || !g_alias_reader_ready) return NULL;
    struct alias_reader *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    if (pthread_setspecific(g_alias_reader_key, r)) { free(r); return NULL; }
    pthread_mutex_lock(&g_alias_reader_mu);
    r->next = g_alias_readers;
    g_alias_readers = r;
    pthread_mutex_unlock(&g_alias_reader_mu);
    t_alias_reader = r;
    return r;
}

static void alias_exchange(struct alias_snap *s) {   // 持 g_bmu
    struct alias_snap *old = (struct alias_snap *)__atomic_exchange_n(&g_alias_pub, (uintptr_t)s, __ATOMIC_SEQ_CST);
    if (old) { old->next = g_alias_deferred; g_alias_deferred = old; }   // 下一次开提交时查读者回收
}
static void alias_pub(void) {   // 持 g_bmu：先发布，再让首个读者看到别名已启用
    struct alias_snap *s = NULL;
    if (alias_count && alias_count <= (SIZE_MAX - sizeof *s) / sizeof *aliases) {
        s = malloc(sizeof *s + alias_count * sizeof *aliases);
        if (s) { s->n = alias_count; memcpy(s->a, aliases, alias_count * sizeof *aliases); }
    }
    alias_exchange(s);   // 分配失败发布 0：锁内表仍是真值
    alias_gen_bump();    // 先发布新副本、再推进代际：拿到新代际的读者一定看得到新副本，旧代际的备忘条目随即作废
    __atomic_store_n(&aliases_live, alias_count != 0, __ATOMIC_RELEASE);
}
static void alias_pub_reset(void) {   // 持 g_bmu：停止发布，本次不收割（旧副本已在 alias_exchange 里进待回收链）
    alias_exchange(NULL);
    alias_gen_bump();   // 同 alias_pub：先撤发布、再推进代际
    __atomic_store_n(&aliases_live, 0, __ATOMIC_RELEASE);
}
static void alias_reap(void) {   // 持 g_bmu：下一次开提交后，仍被读者保护的副本留待再查
    if (!g_alias_deferred) return;
    pthread_mutex_lock(&g_alias_reader_mu);
    struct alias_snap **p = &g_alias_deferred;
    while (*p) {
        struct alias_snap *s = *p;
        struct alias_reader *r = g_alias_readers;
        while (r && __atomic_load_n(&r->protected, __ATOMIC_SEQ_CST) != (uintptr_t)s) r = r->next;
        if (r) p = &s->next;
        else { *p = s->next; free(s); g_alias_snap_freed++; }
    }
    pthread_mutex_unlock(&g_alias_reader_mu);
}
// 每笔 resolve 的地址换算备忘（C 波方案 2）：8E 分时实测每帧 26,025 段缓冲解析，同一批虚拟地址在相邻笔里反复查。
//   64 格直接映射，键 = 查询地址 + 长度 + 别名表代际；命中直接答物理地址，不再走 RCU 快照 / 锁内二分。
//   表一变 alias_pub / alias_pub_reset 推进代际，整张备忘一起失效；别名表为空时仍走上面的一次 load 快路径。
static unsigned alias_memo_slot(uint64_t addr, uint64_t len) {
    const uint64_t h = ((addr >> 12) * UINT64_C(0x9E3779B97F4A7C15)) ^ (len * UINT64_C(0xC2B2AE3D27D4EB4F));
    return (unsigned)(h >> 58) & (ALIAS_MEMO_N - 1);
}
void rp_alias_memo_stats(uint64_t *hits, uint64_t *lookups) { if (hits) *hits = g_alias_memo.hits; if (lookups) *lookups = g_alias_memo.lookups; }
void rp_alias_memo_test_reset(void) { memset(&g_alias_memo, 0, sizeof g_alias_memo); }
int rp_alias_memo_probe(uint64_t addr, uint64_t len) {
    const struct alias_memo_ent *e = &g_alias_memo.e[alias_memo_slot(addr, len)];
    return e->gen == __atomic_load_n(&g_alias_gen, __ATOMIC_ACQUIRE) && e->addr == addr && e->len == len;
}
static uint64_t buf_address(uint64_t addr, uint64_t len) {
    if (!__atomic_load_n(&aliases_live, __ATOMIC_ACQUIRE)) return addr;
    struct alias_tls *const t = alias_tls_cur();   // 一次取址：后面备忘 / 读者槽都从这份来
    const uint64_t gen = __atomic_load_n(&g_alias_gen, __ATOMIC_ACQUIRE);
    struct alias_memo_ent *e = &t->e[alias_memo_slot(addr, len)];
    t->lookups++;
    if (e->gen == gen && e->addr == addr && e->len == len) { t->hits++; return e->phys; }
    struct alias_reader *r = t->reader ? t->reader : alias_reader_add();
    uint64_t out = addr;
    if (r) {
        // 先保护再复读。在同一个 SC 次序中，回收者先撤发布、再查读者槽。
        // 查槽时若没看见本读者，复读就不能再用已经撤下的副本。
        uintptr_t token;
        do {
            token = __atomic_load_n(&g_alias_pub, __ATOMIC_SEQ_CST);
            __atomic_store_n(&r->protected, token, __ATOMIC_SEQ_CST);
        } while (token != __atomic_load_n(&g_alias_pub, __ATOMIC_SEQ_CST));
        if (token) {
#ifdef S2A_TEST_ALIAS_RCU
            void rp_test_alias_snapshot_pinned(void);
            rp_test_alias_snapshot_pinned();
#endif
            const struct alias_snap *s = (const struct alias_snap *)token;
            size_t lo = 0, hi = s->n;
            while (lo < hi) { const size_t mid = lo + (hi - lo) / 2; if (s->a[mid].hi <= addr) lo = mid + 1; else hi = mid; }
            if (lo < s->n && s->a[lo].lo <= addr && len <= s->a[lo].hi - addr)
                out = s->a[lo].phys + (addr - s->a[lo].lo);
            __atomic_store_n(&r->protected, 0, __ATOMIC_RELEASE);
            goto memo;
        }
    }
    {
        pthread_mutex_lock(&g_bmu);
        size_t i = alias_lower_bound(addr);
        if (i < alias_count && aliases[i].lo <= addr && len <= aliases[i].hi - addr)
            out = aliases[i].phys + (addr - aliases[i].lo);
        pthread_mutex_unlock(&g_bmu);
    }
memo:
    e->addr = addr; e->len = len; e->phys = out; e->gen = gen;
    return out;
}
uint64_t rp_alias_test_resolve(uint64_t addr, uint64_t len) { return buf_address(addr, len); }   // 宿主用例：直接核换算结果与备忘命中
#ifdef S2A_GPU_LAND_TEST
int rp_alias_tls_is_own(void) { return alias_tls_cur() == &g_alias_tls; }   // 用例：快路读的是不是调用线程自己那份
#endif
static void alias_stale(struct shadow *s, struct mirror *m, uint64_t at, uint64_t len) {
    if (!m->synced) return;
    ep_bump();
    const size_t ps = nvn_dirty_page_size();
    uint64_t p = (at - s->page0) / ps, q = (at + len - 1 - s->page0) / ps;
    if (p >= s->npages) return;
    if (q >= s->npages) q = s->npages - 1;
    if (m->path == MP_LOG) stale_set(m, p, q);
    memset(m->synced + p, 0, (q - p + 1) * sizeof *m->synced);
}
static void alias_dirty(const struct buf_alias *a, uint64_t lo, uint64_t hi) {
    struct shadow *s = nvn_hm_get(&g_shadow, &a->pool);
    if (!s || s->failed) return;
    for (int i = 0; i < 2; i++) alias_stale(s, &s->m[i], a->phys + (lo - a->lo), hi - lo);
}
int rp_buf_alias_set(uint64_t at, uint64_t len, uint64_t phys) {
    const uint8_t *pool = NULL;
    if (!len || len > UINT64_MAX - at || len > UINT64_MAX - phys) return 0;
    if (phys && !rp_pool_find(phys, len, &pool, NULL)) return 0;
    pthread_mutex_lock(&g_bmu); ep_bump();
    const uint64_t end = at + len;
    size_t first = alias_lower_bound(at), last = first;
    struct buf_alias put[3];
    size_t n = 0;
    if (first < alias_count && aliases[first].lo < at) {
        put[n] = aliases[first]; put[n++].hi = at;
    }
    if (phys) put[n++] = (struct buf_alias){at, end, phys, (uintptr_t)pool};
    while (last < alias_count && aliases[last].lo < end) last++;
    if (last > first && aliases[last - 1].hi > end) {
        put[n] = aliases[last - 1]; put[n].phys += end - put[n].lo; put[n++].lo = end;
    }
    size_t count = alias_count - (last - first) + n;
    if (count > alias_cap) {
        size_t cap = count * 2;
        struct buf_alias *p = realloc(aliases, cap * sizeof *p);
        if (!p) { pthread_mutex_unlock(&g_bmu); return 0; }
        aliases = p; alias_cap = cap;
    }
    for (size_t i = first; i < last; i++)
        alias_dirty(&aliases[i], at > aliases[i].lo ? at : aliases[i].lo,
                    end < aliases[i].hi ? end : aliases[i].hi);
    if (last < alias_count)
        memmove(aliases + first + n, aliases + last, (alias_count - last) * sizeof *aliases);
    if (n) memcpy(aliases + first, put, n * sizeof *put);
    alias_count = count;
    size_t i = first ? first - 1 : first;
    while (i + 1 < alias_count && aliases[i].lo <= end) {
        struct buf_alias *a = &aliases[i], *b = a + 1;
        if (a->hi == b->lo && a->pool == b->pool && a->phys + (a->hi - a->lo) == b->phys) {
            a->hi = b->hi;
            memmove(b, b + 1, (--alias_count - i - 1) * sizeof *b);
        } else i++;
    }
    if (phys) {
        struct buf_alias a = {at, end, phys, (uintptr_t)pool};
        alias_dirty(&a, at, end);
    }
    alias_pub();
    pthread_mutex_unlock(&g_bmu);
    return 1;
}
