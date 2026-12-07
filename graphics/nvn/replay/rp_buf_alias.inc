// SPDX-License-Identifier: Apache-2.0
// 对齐 MapVirtual 的连续物理段。保留原虚拟 run 供宿主读和不连续映射使用。
// g_bmu 保护。物理池销毁时按 pool 撤记录，虚拟池改映射时按 [lo,hi) 切记录。
struct buf_alias { uint64_t lo, hi, phys, pool; };
static struct buf_alias *aliases;
static size_t alias_count, alias_cap;
static int aliases_live;
static size_t alias_lower_bound(uint64_t addr) {
    size_t lo = 0, hi = alias_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (aliases[mid].hi <= addr) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}
// 写者在 g_bmu 下发布不可变副本。退下的副本随会话进入待回收链，
// 到下一次提交开窗才检查读者；链节点随副本分配，收尾不分配也不会漏记。
struct alias_snap { struct alias_snap *next; size_t n; struct buf_alias a[]; };
static uintptr_t g_alias_pub;   // 0：副本不可用，回落锁内
static struct alias_snap *g_alias_old, *g_alias_deferred;

// 每个读者只写自己的保护槽。登记表只在首次查找、线程退出、收割旧会话时加锁。
struct alias_reader { struct alias_reader *next; uintptr_t protected; };
static pthread_mutex_t g_alias_reader_mu = PTHREAD_MUTEX_INITIALIZER;
static struct alias_reader *g_alias_readers;
static pthread_once_t g_alias_reader_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_alias_reader_key;
static int g_alias_reader_ready;
static _Thread_local struct alias_reader *t_alias_reader;

static void alias_reader_drop(void *ptr) {
    struct alias_reader *r = ptr;
    pthread_mutex_lock(&g_alias_reader_mu);
    struct alias_reader **p = &g_alias_readers;
    while (*p && *p != r) p = &(*p)->next;
    if (*p) *p = r->next;
    pthread_mutex_unlock(&g_alias_reader_mu);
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
    if (old) { old->next = g_alias_old; g_alias_old = old; }
}
static void alias_pub(void) {   // 持 g_bmu：先发布，再让首个读者看到别名已启用
    struct alias_snap *s = NULL;
    if (alias_count && alias_count <= (SIZE_MAX - sizeof *s) / sizeof *aliases) {
        s = malloc(sizeof *s + alias_count * sizeof *aliases);
        if (s) { s->n = alias_count; memcpy(s->a, aliases, alias_count * sizeof *aliases); }
    }
    alias_exchange(s);   // 分配失败发布 0：锁内表仍是真值
    __atomic_store_n(&aliases_live, alias_count != 0, __ATOMIC_RELEASE);
}
static void alias_pub_reset(void) {   // 持 g_bmu：停止发布，本次不收割
    alias_exchange(NULL);
    __atomic_store_n(&aliases_live, 0, __ATOMIC_RELEASE);
    while (g_alias_old) {
        struct alias_snap *s = g_alias_old;
        g_alias_old = s->next;
        s->next = g_alias_deferred;
        g_alias_deferred = s;
    }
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
        else { *p = s->next; free(s); }
    }
    pthread_mutex_unlock(&g_alias_reader_mu);
}
static uint64_t buf_address(uint64_t addr, uint64_t len) {
    if (!__atomic_load_n(&aliases_live, __ATOMIC_ACQUIRE)) return addr;
    struct alias_reader *r = t_alias_reader ? t_alias_reader : alias_reader_add();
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
                addr = s->a[lo].phys + (addr - s->a[lo].lo);
            __atomic_store_n(&r->protected, 0, __ATOMIC_RELEASE);
            return addr;
        }
    }
    pthread_mutex_lock(&g_bmu);
    size_t i = alias_lower_bound(addr);
    if (i < alias_count && aliases[i].lo <= addr && len <= aliases[i].hi - addr)
        addr = aliases[i].phys + (addr - aliases[i].lo);
    pthread_mutex_unlock(&g_bmu);
    return addr;
}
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
