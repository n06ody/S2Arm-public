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
// 别名表的无锁读（开关 nvk_alias_rcu，缺省关，每 4096 次重读，局内可切）：游戏用了虚拟映射后表一直非空，
//   buf_address 每次（rp_buf_gpu_pending / resolve 每个缓冲）都锁 g_bmu 二分查找——鸿蒙剖析里这把锁约占回放线程 1.7%。
//   写者（持 g_bmu，改映射时才有，很少）改完表就发布一份不可变副本；读者原子取指针、不加锁查。换下的副本留到会话收尾再放（读者可能还在用）。
struct alias_snap { size_t n; struct buf_alias a[]; };
static struct alias_snap *g_alias_pub;   // 最新副本（NULL = 没有，读者走锁）
static struct alias_snap **g_alias_old; static size_t g_alias_nold, g_alias_cold;   // 换下的副本，g_bmu 下
static int g_alias_rcu = -1; static unsigned g_alias_rcu_k;
uint64_t rp_alias_rcu_hits;   // 无锁答出的次数（单测读）
void rp_alias_rcu_test_reset(void) { g_alias_rcu = -1; }
static void alias_pub(void) {   // 持 g_bmu：每次改完 aliases / alias_count 调
    struct alias_snap *s = malloc(sizeof *s + alias_count * sizeof *aliases);
    if (s) { s->n = alias_count; if (alias_count) memcpy(s->a, aliases, alias_count * sizeof *aliases); }
    struct alias_snap *old = __atomic_exchange_n(&g_alias_pub, s, __ATOMIC_ACQ_REL);   // 分配失败发布 NULL：读者回落锁内
    alias_gen_bump();   // 发布新副本之后再推进代际：读者拿到新代际时一定看得到新副本，拿旧代际算出的条目随即作废
    if (!old) return;
    if (g_alias_nold == g_alias_cold) {
        const size_t c = g_alias_cold ? g_alias_cold * 2 : 16; struct alias_snap **q = realloc(g_alias_old, c * sizeof *q);
        if (!q) return;   // 记不下就不放（宁可漏一点内存，不放读者可能还在读的）
        g_alias_old = q; g_alias_cold = c;
    }
    g_alias_old[g_alias_nold++] = old;
}
static void alias_pub_reset(void) {   // 持 g_bmu、会话收尾：没有读者了
    free(__atomic_exchange_n(&g_alias_pub, (struct alias_snap *)NULL, __ATOMIC_ACQ_REL));
    alias_gen_bump();   // 同 alias_pub：先撤发布、再推进代际
    for (size_t i = 0; i < g_alias_nold; i++) free(g_alias_old[i]);
    free(g_alias_old); g_alias_old = NULL; g_alias_nold = g_alias_cold = 0;
}
// 每笔 resolve 的地址换算备忘（C 波方案 2）：8E 分时实测每帧 26,025 段缓冲解析，同一批虚拟地址在相邻笔里反复查。
//   64 格直接映射，键 = 查询地址 + 长度 + 别名表代际；命中直接答物理地址，不再走 RCU 快照 / 锁内二分。
//   表一变 alias_pub / alias_pub_reset 推进代际，整张备忘一起失效；别名表为空时仍走上面的一次 load 快路径。
enum { ALIAS_MEMO_N = 64 };
struct alias_memo_ent { uint64_t addr, len, phys, gen; };
static _Thread_local struct { uint64_t hits, lookups; struct alias_memo_ent e[ALIAS_MEMO_N]; } g_alias_memo;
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
    const uint64_t gen = __atomic_load_n(&g_alias_gen, __ATOMIC_ACQUIRE);
    struct alias_memo_ent *e = &g_alias_memo.e[alias_memo_slot(addr, len)];
    g_alias_memo.lookups++;
    if (e->gen == gen && e->addr == addr && e->len == len) { g_alias_memo.hits++; return e->phys; }
    const unsigned k = __atomic_load_n(&g_alias_rcu_k, __ATOMIC_RELAXED); __atomic_store_n(&g_alias_rcu_k, k + 1, __ATOMIC_RELAXED);   // 只作抽样重读
    if (g_alias_rcu < 0 || !(k & 4095)) g_alias_rcu = nvn_plat_flag("nvk_alias_rcu", 0) != 0;
    const struct alias_snap *sn = g_alias_rcu ? __atomic_load_n(&g_alias_pub, __ATOMIC_ACQUIRE) : NULL;
    uint64_t out = addr;
    if (sn) {
        size_t lo = 0, hi = sn->n;
        while (lo < hi) { const size_t mid = lo + (hi - lo) / 2; if (sn->a[mid].hi <= addr) lo = mid + 1; else hi = mid; }
        if (lo < sn->n && sn->a[lo].lo <= addr && len <= sn->a[lo].hi - addr) out = sn->a[lo].phys + (addr - sn->a[lo].lo);
        __atomic_store_n(&rp_alias_rcu_hits, __atomic_load_n(&rp_alias_rcu_hits, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    } else {
        pthread_mutex_lock(&g_bmu);
        size_t i = alias_lower_bound(addr);
        if (i < alias_count && aliases[i].lo <= addr && len <= aliases[i].hi - addr)
            out = aliases[i].phys + (addr - aliases[i].lo);
        pthread_mutex_unlock(&g_bmu);
    }
    e->addr = addr; e->len = len; e->phys = out; e->gen = gen;
    return out;
}
uint64_t rp_alias_test_resolve(uint64_t addr, uint64_t len) { return buf_address(addr, len); }   // 宿主用例：直接核换算结果与备忘命中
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
    __atomic_store_n(&aliases_live, alias_count != 0, __ATOMIC_RELEASE);
    alias_pub();
    pthread_mutex_unlock(&g_bmu);
    return 1;
}
