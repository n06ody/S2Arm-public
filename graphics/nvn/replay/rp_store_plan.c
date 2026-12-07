// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// 提交内存储前瞻：在同一提交里，从开遍的那一笔往后找同一子资源的「整面 CLEAR」，
// 只有在这之前没有任何 READ / NEED / 再次当附件（含 feedback / barrier / area 等续开）
// 时，才允许把本遍写过的附件存成 DONT_CARE。证据只来自本提交的命令流；扫到提交尾
// 仍没有整面 CLEAR 的一律 STORE（tail_eof），跨提交 / 跨帧不在这里猜。
//
// 这是 DONT_CARE 的安全底座，不是性能计数器：控制流按 exec_list 跟随 OP_JUMP / OP_CALL，
// 未知控制流、表超上限、坏记录才让 g_ok = 0，整提交保守 STORE；未登记句柄按空槽（真回放
// 也采不到），延后绑定从源内存解析。真正的「改 DONT_CARE」计数在 rp_pass.c 里按面 / 字节记，
// rp_present.c 取走打印。
#include <stdlib.h>
#include <string.h>
#include "rp_exec.h"
#include "rp_res.h"
#include "rp_state.h"

int nvn_cmd_call_resolve_rec(const void *a, uint32_t size, uint64_t *to);   // hle_nvn.c / 宿主替身

// 事件：READ/NEED 是任何读；ATT 是再次当附件（续开）；CLEAR/PARTIAL 是整面 / 部分清除。
// plane：0 颜色；1 深度；2 模板；8 深度模板附件（ATT 用）。
enum { SP_READ = 1, SP_NEED, SP_ATT, SP_CLEAR, SP_PARTIAL };
enum {
    SP_MAX_OPS = 1u << 20,
    SP_MAX_EVENTS = 1u << 20,
    SP_BUCKETS_INIT = 2048,
    SP_BUCKETS_MAX = 1u << 16,
    SP_BOUND = 2048,               // 单提交最多 6×256 贴图槽 + 6×32 图像槽 = 1728 个不同句柄，留余量
    SP_OP_HASH_INIT = 4096,
    SP_OP_HASH_MAX = 1u << 20,
    SP_HANDLE_CACHE_INIT = 1024,
    SP_HANDLE_CACHE_MAX = 1u << 20,
};
// 索引失败细分：只打印，用来判断真实命令流到底卡在哪一档；除 handle_miss / defer_bind / dup_ptr 外都会让整提交保守 STORE。
enum { SP_IX_JUMP_CALL, SP_IX_DUP_PTR, SP_IX_OP_CAP, SP_IX_HANDLE_MISS, SP_IX_DEFER_BIND,
       SP_IX_BOUND_CAP, SP_IX_BUCKET_CAP, SP_IX_EVENT_CAP, SP_IX_BAD_REC, SP_IX_N };
typedef struct {
    uint32_t seq, rtseq;
    uint64_t ser;
    uint16_t lv, sl;
    uint8_t kind, plane, anyls, why;
} sp_ev;

typedef struct { const void *p; uint32_t seq; } sp_oph_ent;
typedef struct { uint64_t ser; uint32_t bucket; } sp_bk_ent;
typedef struct { uint64_t h, ser; int done, ok; } sp_hc_ent;
static sp_ev *g_ev, *g_ev_tmp;
static uint32_t g_nev, g_evcap, g_evtmpcap;
static const uint8_t **g_op;
static uint32_t g_nop, g_opcap;
static sp_oph_ent *g_oph;
static uint32_t g_noph, g_ophcap;
static sp_bk_ent *g_bk;
static uint32_t g_nb, g_bkcap;
static uint32_t *g_bcnt, *g_bst; static uint32_t g_bcap;
static uint64_t g_bound[SP_BOUND]; static int g_bound_refs[SP_BOUND]; static int g_nbound;
static sp_hc_ent *g_hc;
static uint32_t g_hcn, g_hccap;
static int g_ok;
static p_set_rt g_rt; static uint32_t g_rtseq;
static p_scissor g_sc; static int g_has_sc;
static uint64_t g_present;   // 上屏（窗口）纹理：永不 DONT_CARE
static int g_tex_base;         // 当前绑定的贴图池在宿主表里的起点（OP_SET_TEX_POOL 更新）
extern int nvn_dpool_base(const void *pool, int tex);   // hle_nvn.c / 宿主替身
static uint64_t g_counts[12];
static uint64_t g_ix[SP_IX_N];

static void sp_ix(int why) { if (why >= 0 && why < SP_IX_N) __atomic_fetch_add(&g_ix[why], 1, __ATOMIC_RELAXED); }
static void sp_fail(int why) { if (g_ok) { g_ok = 0; sp_ix(why); } }

static void sp_miss(int why) { if (why >= 0 && why < 12) __atomic_fetch_add(&g_counts[why], 1, __ATOMIC_RELAXED); }
void rp_store_plan_hit(int faces, uint64_t bytes) {
    if (faces > 0) __atomic_fetch_add(&g_counts[0], (uint64_t)faces, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_counts[1], bytes / 1024, __ATOMIC_RELAXED);
}
void rp_store_plan_try(int faces) { if (faces > 0) __atomic_fetch_add(&g_counts[11], (uint64_t)faces, __ATOMIC_RELAXED); }
void rp_store_plan_miss(int why) {
    if (why == RP_STORE_READ) sp_miss(2);
    else if (why == RP_STORE_CONTINUE) sp_miss(3);
    else if (why == RP_STORE_PARTIAL) sp_miss(4);
    else if (why == RP_STORE_TAIL) sp_miss(5);
    else if (why == RP_STORE_WINDOW) sp_miss(6);
    else if (why == RP_STORE_ALIAS) sp_miss(7);
    else if (why == RP_STORE_INDEX) sp_miss(8);
    else if (why == RP_STORE_UNWRITTEN) sp_miss(9);
    else if (why == RP_STORE_SHADOW) sp_miss(10);
}
uint64_t rp_store_plan_take(uint64_t out[12]) {
    for (int i = 0; i < 12; i++) out[i] = __atomic_exchange_n(&g_counts[i], 0, __ATOMIC_RELAXED);
    return out[0];
}
void rp_store_plan_idx_take(uint64_t out[SP_IX_N]) {
    for (int i = 0; i < SP_IX_N; i++) out[i] = __atomic_exchange_n(&g_ix[i], 0, __ATOMIC_RELAXED);
}
void rp_store_plan_note_present(uint64_t ser) { g_present = ser; }
int rp_store_plan_present(uint64_t ser) { return ser && ser == g_present; }

static int sp_grow(void **p, uint32_t *cap, size_t item, uint32_t want, uint32_t hard, int why) {
    if (want <= *cap) return 1;
    uint32_t c = *cap ? *cap : 256;
    while (c < want) c *= 2;
    if (c > hard) { sp_fail(why); return 0; }
    void *n = realloc(*p, (size_t)c * item);
    if (!n) { sp_fail(why); return 0; }
    *p = n; *cap = c;
    return 1;
}

// 候选子资源桶：只收「在本提交里当过附件」的资源；表按需扩，桶号不变。
static void sp_bk_put(uint64_t ser, uint32_t bucket) {
    uint32_t i = (uint32_t)((ser * 0x9E3779B97F4A7C15ull) >> 53) & (g_bkcap - 1);
    while (g_bk[i].ser) i = (i + 1) & (g_bkcap - 1);
    g_bk[i].ser = ser; g_bk[i].bucket = bucket;
}
static int sp_bk_grow(void) {
    uint32_t nc = g_bkcap ? g_bkcap * 2 : SP_BUCKETS_INIT;
    if (nc > SP_BUCKETS_MAX) { sp_fail(SP_IX_BUCKET_CAP); return 0; }
    void *np = calloc(nc, sizeof *g_bk);
    if (!np) { sp_fail(SP_IX_BUCKET_CAP); return 0; }
    sp_bk_ent *old = g_bk;
    const uint32_t oc = g_bkcap;
    g_bk = np; g_bkcap = nc;
    for (uint32_t i = 0; i < oc; i++) if (old[i].ser) sp_bk_put(old[i].ser, old[i].bucket);
    free(old);
    return 1;
}
static int sp_bucket(uint64_t ser, int add) {
    if (!ser) return -1;
    if (!g_bkcap || (add && (uint64_t)(g_nb + 1) * 10 > (uint64_t)g_bkcap * 7)) {
        if (!sp_bk_grow()) return -1;
    }
    uint32_t i = (uint32_t)((ser * 0x9E3779B97F4A7C15ull) >> 53) & (g_bkcap - 1);
    for (uint32_t n = 0; n < g_bkcap; n++, i = (i + 1) & (g_bkcap - 1)) {
        if (g_bk[i].ser == ser) return (int)g_bk[i].bucket;
        if (!g_bk[i].ser) {
            if (!add) return -1;
            g_bk[i].ser = ser; g_bk[i].bucket = g_nb;
            return (int)g_nb++;
        }
    }
    sp_fail(SP_IX_BUCKET_CAP);
    return -1;
}

static void sp_op_add(const uint8_t *p) {
    if (!g_ok) return;
    sp_grow((void **)&g_op, &g_opcap, sizeof *g_op, g_nop + 1, SP_MAX_OPS, SP_IX_OP_CAP);
    if (!g_ok) return;
    g_op[g_nop++] = p;
}
// 只给会被 rp_store_plan_allow 查的绘制记录建指针→序号表：真实提交里其余命令占九成以上，没必要全进哈希。
static int sp_oph_grow(void) {
    uint32_t nc = g_ophcap ? g_ophcap * 2 : SP_OP_HASH_INIT;
    if (nc > SP_OP_HASH_MAX) { sp_fail(SP_IX_OP_CAP); return 0; }
    void *np = calloc(nc, sizeof *g_oph);
    if (!np) { sp_fail(SP_IX_OP_CAP); return 0; }
    sp_oph_ent *old = g_oph;
    const uint32_t oc = g_ophcap;
    g_oph = np; g_ophcap = nc;
    for (uint32_t i = 0; i < oc; i++) if (old[i].p) {
        uint32_t h = (uint32_t)(((uintptr_t)old[i].p >> 4) * 2654435761u) & (g_ophcap - 1);
        while (g_oph[h].p) h = (h + 1) & (g_ophcap - 1);
        g_oph[h] = old[i];
    }
    free(old);
    return 1;
}
static void sp_op_idx(const uint8_t *p, uint32_t seq) {
    if (!g_ok) return;
    if (!g_ophcap || (uint64_t)(g_noph + 1) * 10 > (uint64_t)g_ophcap * 7) {
        if (!sp_oph_grow()) return;
    }
    uint32_t h = (uint32_t)(((uintptr_t)p >> 4) * 2654435761u) & (g_ophcap - 1);
    for (uint32_t n = 0; n < g_ophcap; n++, h = (h + 1) & (g_ophcap - 1)) {
        if (!g_oph[h].p) { g_oph[h].p = p; g_oph[h].seq = seq; g_noph++; return; }
        if (g_oph[h].p == p) { sp_ix(SP_IX_DUP_PTR); g_oph[h].seq = UINT32_MAX; return; }   // 同一笔绘制记录被执行两次：这一笔的序号有歧义，只拒这一遍，不整提交作废
    }
    sp_fail(SP_IX_OP_CAP);
}
static int sp_op_seq(const void *p) {
    if (!p || !g_ophcap) return -1;
    uint32_t h = (uint32_t)(((uintptr_t)p >> 4) * 2654435761u) & (g_ophcap - 1);
    for (uint32_t n = 0; n < g_ophcap; n++, h = (h + 1) & (g_ophcap - 1)) {
        if (g_oph[h].p == p) return g_oph[h].seq == UINT32_MAX ? -1 : (int)g_oph[h].seq;
        if (!g_oph[h].p) return -1;
    }
    return -1;
}

static void sp_emit(uint32_t kind, uint32_t seq, uint32_t rtseq, uint64_t ser, uint32_t lv, uint32_t sl,
                    uint8_t plane, uint8_t anyls, uint8_t why) {
    if (!g_ok || !ser || sp_bucket(ser, 0) < 0) return;
    if (!sp_grow((void **)&g_ev, &g_evcap, sizeof *g_ev, g_nev + 1, SP_MAX_EVENTS, SP_IX_EVENT_CAP)) return;
    g_ev[g_nev++] = (sp_ev){seq, rtseq, ser, (uint16_t)lv, (uint16_t)sl, (uint8_t)kind, plane, anyls, why};
}
static void sp_need(uint64_t ser, uint32_t seq) { sp_emit(SP_NEED, seq, 0, ser, 0, 0, 0, 1, 3); }
static void sp_read(uint64_t ser, uint32_t seq) { sp_emit(SP_READ, seq, 0, ser, 0, 0, 0, 1, 1); }

static void sp_bound_add(uint64_t ser) {
    if (!ser) return;
    for (int i = 0; i < g_nbound; i++) if (g_bound[i] == ser) { g_bound_refs[i]++; return; }
    if (g_nbound >= SP_BOUND) { sp_fail(SP_IX_BOUND_CAP); return; }
    g_bound[g_nbound] = ser; g_bound_refs[g_nbound++] = 1;
}
static void sp_bound_del(uint64_t ser) {
    if (!ser) return;
    for (int i = 0; i < g_nbound; i++) if (g_bound[i] == ser) {
        if (--g_bound_refs[i] == 0) { g_bound[i] = g_bound[g_nbound - 1]; g_bound_refs[i] = g_bound_refs[g_nbound - 1]; g_nbound--; }
        return;
    }
}
static int sp_hc_grow(void) {
    uint32_t nc = g_hccap ? g_hccap * 2 : SP_HANDLE_CACHE_INIT;
    if (nc > SP_HANDLE_CACHE_MAX) { sp_fail(SP_IX_HANDLE_MISS); return 0; }
    void *np = calloc(nc, sizeof *g_hc);
    if (!np) { sp_fail(SP_IX_HANDLE_MISS); return 0; }
    sp_hc_ent *old = g_hc;
    const uint32_t oc = g_hccap;
    g_hc = np; g_hccap = nc;
    for (uint32_t i = 0; i < oc; i++) if (old[i].done) {
        uint32_t h = (uint32_t)((old[i].h * 0x9E3779B97F4A7C15ull) >> 54) & (g_hccap - 1);
        while (g_hc[h].done) h = (h + 1) & (g_hccap - 1);
        g_hc[h] = old[i];
    }
    free(old);
    return 1;
}
static uint64_t sp_handle_ser(uint64_t h, int zero_id) {
    const uint64_t key = h ? h : ((uint64_t)(uint32_t)zero_id | (UINT64_C(1) << 63));
    if (!g_hccap || (uint64_t)(g_hcn + 1) * 10 > (uint64_t)g_hccap * 7) {
        if (!sp_hc_grow()) return 0;
    }
    uint32_t i = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 54) & (g_hccap - 1);
    for (uint32_t n = 0; n < g_hccap; n++, i = (i + 1) & (g_hccap - 1)) {
        if (g_hc[i].done && g_hc[i].h == key) { if (!g_hc[i].ok) sp_ix(SP_IX_HANDLE_MISS); return g_hc[i].ser; }
        if (!g_hc[i].done) {
            const int id = h ? (int)(h & 0xfffff) : zero_id;
            tex_t t;
            const int ok = id >= 0 && rp_tex_snap_by_id(id, &t, NULL, NULL);
            g_hc[i].done = 1; g_hc[i].h = key; g_hc[i].ok = ok; g_hc[i].ser = ok ? t.serial : 0;
            g_hcn++;
            if (!ok) sp_ix(SP_IX_HANDLE_MISS);   // 未登记按空槽处理：真回放也采不到，不整提交作废
            return g_hc[i].ser;
        }
    }
    sp_fail(SP_IX_HANDLE_MISS);
    return 0;
}

static uint32_t sp_level_size(const tex_t *t, int has_v, const view_t *v, uint32_t *w, uint32_t *h) {
    if (!t) return 0;
    const uint32_t lv = has_v && v->set_levels ? v->base_level : 0;
    *w = t->d.width >> lv; *h = t->d.height >> lv;
    if (!*w) *w = 1; if (!*h) *h = 1;
    return 1;
}
static int sp_scissor_full(const tex_t *t, int has_v, const view_t *v) {
    uint32_t w = 0, h = 0;
    if (!sp_level_size(t, has_v, v, &w, &h)) return 0;
    if (!g_has_sc) return 1;
    return g_sc.x <= 0 && g_sc.y <= 0 &&
           (int64_t)g_sc.x + g_sc.w >= (int64_t)w && (int64_t)g_sc.y + g_sc.h >= (int64_t)h;
}
static void sp_att(uint32_t seq) {
    for (int i = 0; i < 8; i++) if (g_rt.color[i]) {
        const view_t *v = &g_rt.cview[i]; const int hv = g_rt.has_cview[i];
        const uint32_t lv = hv && v->set_levels ? v->base_level : 0;
        const uint32_t sl = hv && v->set_layers ? v->min_layer : 0;
        sp_emit(SP_ATT, seq, g_rtseq, g_rt.color[i]->serial, lv, sl, 0, 0, 2);
    }
    if (g_rt.depth) {
        const view_t *v = &g_rt.dview; const int hv = g_rt.has_dview;
        const uint32_t lv = hv && v->set_levels ? v->base_level : 0;
        const uint32_t sl = hv && v->set_layers ? v->min_layer : 0;
        sp_emit(SP_ATT, seq, g_rtseq, g_rt.depth->serial, lv, sl, 8, (uint8_t)!hv, 2);
    }
}
static void sp_draw(uint32_t seq) {
    sp_att(seq);
    for (int i = 0; i < g_nbound; i++) if (sp_bucket(g_bound[i], 0) >= 0) sp_read(g_bound[i], seq);
}
static void sp_read_bound(uint32_t seq) {
    for (int i = 0; i < g_nbound; i++) if (sp_bucket(g_bound[i], 0) >= 0) sp_read(g_bound[i], seq);
}

static void sp_clear_color(const void *a, uint32_t seq) {
    p_clear_color c; memcpy(&c, a, sizeof c);
    if (c.index < 0 || c.index >= 8 || !g_rt.color[c.index]) return;
    const uint8_t mask = (uint8_t)(c.mask & 0xf);
    if (!mask) return;
    const view_t *v = &g_rt.cview[c.index]; const int hv = g_rt.has_cview[c.index];
    const uint32_t lv = hv && v->set_levels ? v->base_level : 0;
    const uint32_t sl = hv && v->set_layers ? v->min_layer : 0;
    const int full = mask == 0xf && sp_scissor_full(g_rt.color[c.index], hv, v);
    sp_emit(full ? SP_CLEAR : SP_PARTIAL, seq, 0, g_rt.color[c.index]->serial, lv, sl, 0, 0, full ? 0 : 5);
}
static void sp_clear_ds(const void *a, uint32_t seq) {
    p_clear_ds c; memcpy(&c, a, sizeof c);
    if (!g_rt.depth) return;
    const view_t *v = &g_rt.dview; const int hv = g_rt.has_dview;
    const uint32_t lv = hv && v->set_levels ? v->base_level : 0;
    const uint32_t sl = hv && v->set_layers ? v->min_layer : 0;
    const int full = sp_scissor_full(g_rt.depth, hv, v);
    if (c.depth_mask) sp_emit(full ? SP_CLEAR : SP_PARTIAL, seq, 0, g_rt.depth->serial, lv, sl, 1, (uint8_t)!hv, full ? 0 : 5);
    if ((c.stencil_mask & 0xff) == 0xff) sp_emit(full ? SP_CLEAR : SP_PARTIAL, seq, 0, g_rt.depth->serial, lv, sl, 2, (uint8_t)!hv, full ? 0 : 5);
    else if (c.stencil_mask & 0xff) sp_emit(SP_PARTIAL, seq, 0, g_rt.depth->serial, lv, sl, 2, (uint8_t)!hv, 5);
}

// 显式槽表：贴图 256、图像 32，按阶段。槽表只用于更新 bound 引用计数。
static uint64_t g_tex_slots[6][RP_NTEX];
static uint64_t g_img_slots[6][32];
static void sp_bind_tex_set(int stage, int slot, uint64_t ser) {
    if (stage < 0 || stage >= 6 || slot < 0 || slot >= RP_NTEX) return;   // 真回放也跳过越界绑定
    uint64_t *dst = &g_tex_slots[stage][slot];
    if (*dst == ser) return;
    sp_bound_del(*dst); *dst = ser; sp_bound_add(ser);
}
static void sp_bind_img_set(int stage, int slot, uint64_t ser) {
    if (stage < 0 || stage >= 6 || slot < 0 || slot >= 32) return;
    uint64_t *dst = &g_img_slots[stage][slot];
    if (*dst == ser) return;
    sp_bound_del(*dst); *dst = ser; sp_bound_add(ser);
}

static const void *g_call_stack[64]; static int g_call_n;
static void sp_walk(const uint8_t *p, int depth) {
    if (!g_ok) return;
    for (uint32_t guard = 0; p && g_ok; guard++) {
        if (guard >= SP_MAX_OPS) { sp_fail(SP_IX_OP_CAP); return; }
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.op >= OP_COUNT_) { sp_fail(SP_IX_BAD_REC); return; }
        const uint32_t seq = g_nop;
        if (h.op != OP_END || depth == 0) sp_op_add(p);   // 子列表的 END 不占序号：父列表返回后接着排
        if (!g_ok) return;
        if (h.op == OP_DRAW || h.op == OP_DRAW_IDX || h.op == OP_MULTI_DRAW) sp_op_idx(p, seq);
        if (!g_ok) return;
        const void *a = p + 8;
        switch (h.op) {
        case OP_END: return;
        case OP_JUMP: {
            const uint8_t *t; memcpy(&t, a, 8);
            if (!t) { sp_fail(SP_IX_JUMP_CALL); return; }
            p = t; continue; }
        case OP_CALL: {
            uint64_t t;
            const int ck = nvn_cmd_call_resolve_rec(a, h.size, &t);
            if (ck < 0) break;   // 目标录制已被复用：真回放跳过这次调用，索引也不跟
            if (g_call_n >= 64) break;   // 同 exec_list：超过 64 层不再执行，索引也不跟
            int cyc = 0; for (int ci = 0; ci < g_call_n && !cyc; ci++) cyc = g_call_stack[ci] == (const void *)(uintptr_t)t;
            if (cyc) break;   // 真回放跳过成环调用
            g_call_stack[g_call_n++] = (const void *)(uintptr_t)t;
            sp_walk((const uint8_t *)(uintptr_t)t, depth + 1);
            g_call_n--;
            break; }
        case OP_SET_RT: {
            p_set_rt t; const p_set_rt *rt = set_rt_rec(a, h.size, &t);
            if (!rt) { sp_fail(SP_IX_BAD_REC); return; }
            g_rt = *rt; g_rtseq = seq;
            for (int i = 0; i < 8; i++) if (g_rt.color[i]) sp_bucket(g_rt.color[i]->serial, 1);
            if (g_rt.depth) sp_bucket(g_rt.depth->serial, 1);
            break; }
        case OP_SCISSOR: if (h.size - 8 < sizeof g_sc) { sp_fail(SP_IX_BAD_REC); return; } memcpy(&g_sc, a, sizeof g_sc); g_has_sc = 1; break;
        case OP_SET_TEX_POOL: if (h.size - 8 < sizeof(p_set_pool)) { sp_fail(SP_IX_BAD_REC); return; } g_tex_base = nvn_dpool_base(((const p_set_pool *)a)->pool, 1); break;
        case OP_CLEAR_COLOR: if (h.size - 8 < sizeof(p_clear_color)) { sp_fail(SP_IX_BAD_REC); return; } sp_clear_color(a, seq); break;
        case OP_CLEAR_DS: if (h.size - 8 < sizeof(p_clear_ds)) { sp_fail(SP_IX_BAD_REC); return; } sp_clear_ds(a, seq); break;
        case OP_DRAW: case OP_DRAW_IDX: case OP_MULTI_DRAW: sp_draw(seq); break;
        case OP_DRAW_TEX: {
            p_draw_tex t; if (h.size - 8 < sizeof t) { sp_fail(SP_IX_BAD_REC); return; }
            memcpy(&t, a, sizeof t);
            const uint64_t ser = sp_handle_ser(t.handle, g_tex_base);
            if (ser) sp_read(ser, seq);
            sp_draw(seq);
            break; }
        case OP_DISPATCH: sp_read_bound(seq); break;
        case OP_COPY_T2T: { p_copy_t2t c; if (h.size - 8 < sizeof c) { sp_fail(SP_IX_BAD_REC); return; } memcpy(&c, a, sizeof c);
            if (c.src) sp_need(c.src->serial, seq); if (c.dst) sp_need(c.dst->serial, seq); break; }
        case OP_COPY_T2B: case OP_COPY_B2T: { p_copy_b2t c; if (h.size - 8 < sizeof c) { sp_fail(SP_IX_BAD_REC); return; } memcpy(&c, a, sizeof c);
            if (c.tex) sp_need(c.tex->serial, seq); break; }
        case OP_CLEAR_TEX: { p_clear_tex c; if (h.size - 8 < sizeof c) { sp_fail(SP_IX_BAD_REC); return; } memcpy(&c, a, sizeof c);
            if (c.tex) sp_need(c.tex->serial, seq); break; }
        case OP_BIND_TEX: case OP_BIND_TEX1: {
            p_bind_handles t1; const p_bind_handles *b = bind_rec(h.op, a, &t1);
            p_bind_handles hb; b = rp_bind_handles_fresh(b, 0, &hb);
            if (b->defer || b->src) sp_ix(SP_IX_DEFER_BIND);   // 源指针不可用：按记录里的零句柄（真回放同样落零）
            if (b->n < 0 || b->n > 32) break;   // 真回放也跳过这条绑定
            for (int k = 0; k < b->n; k++) sp_bind_tex_set(b->stage, b->first + k, sp_handle_ser(b->h[k], g_tex_base));
            break; }
        case OP_BIND_IMG: {
            p_bind_handles t1; const p_bind_handles *b = bind_rec(h.op, a, &t1);
            p_bind_handles hb; b = rp_bind_handles_fresh(b, 0, &hb);
            if (b->defer || b->src) sp_ix(SP_IX_DEFER_BIND);
            if (b->n < 0 || b->n > 32) break;
            for (int k = 0; k < b->n; k++) {
                const uint64_t ser = sp_handle_ser(b->h[k], 0);
                sp_bind_img_set(b->stage, b->first + k, ser);
            }
            break; }
        default: break;
        }
        p += h.size;
    }
}

void rp_store_plan_invalidate(void) { g_ok = 0; }

void rp_store_plan_build(const uint64_t *h, int n) {
    g_nev = g_nop = g_nb = g_nbound = g_noph = g_hcn = g_call_n = 0;
    g_rtseq = 0; g_has_sc = 0; g_ok = 1;
    if (!g_bkcap && !sp_bk_grow()) return;
    memset(g_bk, 0, (size_t)g_bkcap * sizeof *g_bk);
    if (g_ophcap) memset(g_oph, 0, (size_t)g_ophcap * sizeof *g_oph);
    if (g_hccap) memset(g_hc, 0, (size_t)g_hccap * sizeof *g_hc);
    memset(g_tex_slots, 0, sizeof g_tex_slots); memset(g_img_slots, 0, sizeof g_img_slots);
    p_set_rt seed; memset(&seed, 0, sizeof seed); rp_pass_store_seed_rt(&seed); g_rt = seed;
    for (int i = 0; i < 8; i++) if (g_rt.color[i]) sp_bucket(g_rt.color[i]->serial, 1);
    if (g_rt.depth) sp_bucket(g_rt.depth->serial, 1);
    g_sc = rp_R.sc; g_has_sc = rp_R.has_sc; g_tex_base = rp_S.tex_base;
    for (int st = 0; st < 6 && g_ok; st++) {
        for (int k = 0; k < RP_NTEX && g_ok; k++) {
            const uint64_t ser = sp_handle_ser(rp_S.tex[st][k], g_tex_base);
            if (!g_ok) break;
            g_tex_slots[st][k] = ser; sp_bound_add(ser);
        }
        for (int k = 0; k < 32 && g_ok; k++) {
            const uint64_t ser = sp_handle_ser(rp_S.img[st][k], 0);
            if (!g_ok) break;
            g_img_slots[st][k] = ser; sp_bound_add(ser);
        }
    }
    for (int i = 0; i < n && g_ok; i++) sp_walk((const uint8_t *)(uintptr_t)h[i], 0);
    if (!g_ok || !g_nb) return;
    if (!sp_grow((void **)&g_bcnt, &g_bcap, sizeof *g_bcnt, g_nb + 1, SP_BUCKETS_MAX, SP_IX_BUCKET_CAP)) return;
    if (g_nb) { g_bst = realloc(g_bst, (g_nb + 1) * sizeof *g_bst); if (!g_bst) { sp_fail(SP_IX_BUCKET_CAP); return; } }
    memset(g_bcnt, 0, (size_t)(g_nb + 1) * sizeof *g_bcnt);
    for (uint32_t i = 0; i < g_nev; i++) g_bcnt[sp_bucket(g_ev[i].ser, 0)]++;
    if (!sp_grow((void **)&g_ev_tmp, &g_evtmpcap, sizeof *g_ev_tmp, g_nev ? g_nev : 1, SP_MAX_EVENTS, SP_IX_EVENT_CAP)) return;
    uint32_t acc = 0;
    for (uint32_t b = 0; b <= g_nb; b++) { g_bst[b] = acc; acc += g_bcnt[b]; g_bcnt[b] = g_bst[b]; }
    for (uint32_t i = 0; i < g_nev; i++) g_ev_tmp[g_bcnt[sp_bucket(g_ev[i].ser, 0)]++] = g_ev[i];
    sp_ev *t = g_ev; g_ev = g_ev_tmp; g_ev_tmp = t;
    const uint32_t tc = g_evcap; g_evcap = g_evtmpcap; g_evtmpcap = tc;
}

static int sp_match_att(const sp_ev *e, int plane, uint32_t lv, uint32_t sl) {
    if (plane == 0) return e->plane == 0 && e->lv == lv && e->sl == sl;
    return e->plane == 8 && (e->anyls || (e->lv == lv && e->sl == sl));
}
static int sp_match_clear(const sp_ev *e, int plane, uint32_t lv, uint32_t sl) {
    if (plane == 0) return e->plane == 0 && e->lv == lv && e->sl == sl;
    return e->plane == plane && (e->anyls || (e->lv == lv && e->sl == sl));
}
static uint32_t sp_pass_end(uint32_t seq) {
    for (uint32_t i = seq + 1; i < g_nop; i++) {
        op_hdr h; memcpy(&h, g_op[i], sizeof h);
        switch (h.op) {
        case OP_SET_RT: case OP_CLEAR_COLOR: case OP_CLEAR_DS: case OP_CLEAR_TEX:
        case OP_COPY_T2B: case OP_COPY_B2T: case OP_COPY_T2T: case OP_DISPATCH:
        case OP_BARRIER: case OP_WAIT_SYNC: return i;   // OP_END 不截：一个提交可以有多条命令列表，后面列表的读 / 清仍要看见
        default: break;
        }
    }
    return g_nop;
}

int rp_store_plan_allow(const void *rec, uint64_t ser, uint32_t lv, uint32_t sl, int plane, int written, int *why) {
    if (why) *why = RP_STORE_INDEX;
    if (rp_store_plan_present(ser)) { if (why) *why = RP_STORE_WINDOW; return 0; }
    if (!g_ok) return 0;
    if (!written) { if (why) *why = RP_STORE_UNWRITTEN; return 0; }
    const int seq = sp_op_seq(rec); if (seq < 0) return 0;
    const int b = sp_bucket(ser, 0); if (b < 0) { if (why) *why = RP_STORE_TAIL; return 0; }
    const uint32_t P = (uint32_t)seq, end = sp_pass_end(P);
    uint32_t lo = g_bst[b], hi = g_bst[b + 1];
    while (lo < hi) { const uint32_t m = (lo + hi) / 2; if (g_ev[m].seq < P) lo = m + 1; else hi = m; }
    int partial = 0;
    for (uint32_t i = lo; i < g_bst[b + 1]; i++) {
        const sp_ev *e = &g_ev[i];
        if (e->kind == SP_READ || e->kind == SP_NEED) { if (why) *why = RP_STORE_READ; return 0; }
        if (e->kind == SP_PARTIAL) { if (sp_match_clear(e, plane, lv, sl)) partial = 1; continue; }
        if (e->kind == SP_CLEAR) { if (sp_match_clear(e, plane, lv, sl)) { if (why) *why = RP_STORE_CLEAR; return 1; } continue; }
        if (e->kind == SP_ATT) {
            if (!sp_match_att(e, plane, lv, sl)) continue;
            if (e->seq < end && e->rtseq < P) continue;   // 本遍自己的绘制：不是读、不是续开
            if (why) *why = RP_STORE_CONTINUE; return 0;
        }
    }
    if (why) *why = partial ? RP_STORE_PARTIAL : RP_STORE_TAIL;
    return 0;
}
