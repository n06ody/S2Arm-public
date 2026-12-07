// 「和上一笔一样」的段短路（rp_draw_same.inc，开关 nvk_draw_same）：随机命令流，穿插写跟踪事件、镜像登记与落地、换镜像、重登记贴图 / 采样器、释放贴图、换池、换命令段。
//   每笔绘制发到后端时，把后端此刻真正持有的状态（管线、动态状态、顶点流、各阶段绑定）与之前发生的同步 / 上传写散列成一行；三档各跑一遍，
//   0 档是基准：1 档（真短路）必须逐行相同；2 档（比对）逐行相同且一条「说相同而结果不同」都没有。编译与链接同 t_nvn_replay（重命名它的 main 与几个替身后 include）。
#define main replay_main
#define nvn_gpu_set_dyn base_set_dyn
#define nvn_gpu_set_vbuf base_set_vbuf
#define nvn_gpu_bind base_bind
#define nvn_gpu_draw base_draw
#define nvn_gpu_buf_write base_buf_write
#define nvn_gpu_tex_upload base_tex_upload
#define nvn_gpu_cmd_begin base_cmd_begin
#define nvn_plat_flag base_plat_flag
#define rp_shader_resolve base_shader_resolve
#define nvn_gpu_buf_create base_buf_create
#define nvn_gpu_view_release base_view_release
#define nvn_dirty_page_armed base_page_armed
#define nvn_plat_log base_plat_log
#include "t_nvn_replay.c"
#undef main
#undef nvn_gpu_set_dyn
#undef nvn_gpu_set_vbuf
#undef nvn_gpu_bind
#undef nvn_gpu_draw
#undef nvn_gpu_buf_write
#undef nvn_gpu_tex_upload
#undef nvn_gpu_cmd_begin
#undef nvn_plat_flag
#undef rp_shader_resolve
#undef nvn_gpu_buf_create
#undef nvn_gpu_view_release
#undef nvn_dirty_page_armed
#undef nvn_plat_log
static int g_mode, g_rec; static uint64_t g_row[200000]; static int g_nrow; static uint64_t g_pend_h = 0;   // g_pend_h：自上一笔以来的写
// 认对象按内容与创建序号，不按地址（释放后地址会被复用）：缓冲 = 建的先后；贴图 = 替身的递增序号；视图 = 贴图 + 视图记录；采样器 = 替身记的环绕
static struct { const void *p; uint64_t ord; } g_bufs[4096]; static int g_nbufs; static uint64_t g_buf_ord;
static uint64_t cbuf(const void *p) { if (!p) return 0; if (p == &g_arena_buf) return 1; for (int i = g_nbufs - 1; i >= 0; i--) if (g_bufs[i].p == p) return g_bufs[i].ord + 2; return 2; }
nvn_gpu_rc nvn_gpu_buf_create(uint64_t bytes, int mem, const void *init, nvn_gpu_buf *out, nvn_gpu_err *err) { const nvn_gpu_rc r = base_buf_create(bytes, mem, init, out, err); if (*out && g_nbufs < 4096) { g_bufs[g_nbufs].p = *out; g_bufs[g_nbufs++].ord = ++g_buf_ord; } return r; }
static uint64_t mix(uint64_t h, uint64_t v) { h ^= v; h *= 0x9E3779B97F4A7C15ull; return h ^ h >> 31; }
static uint64_t blk(uint64_t h, const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) h = mix(h, b[i]); return h; }
static uint64_t cview(nvn_gpu_view v) { if (!v) return 0; uint64_t h = v->of ? (uint64_t)v->of->ord : 0; h = mix(h, v->has_v); if (v->has_v) h = blk(h, &v->v, sizeof v->v); h = mix(h, cbuf(v->buf)); h = mix(h, v->off); return mix(h, v->bytes); }
static uint64_t csamp(nvn_gpu_samp p) { return p ? 1 + (uint64_t)(uint32_t)p->x : 0; }
static int g_mask = 31;
int nvn_plat_flag(const char *n, int d) { return !strcmp(n, "nvk_draw_same_mask") ? g_mask : !strcmp(n, "nvk_draw_same") ? g_mode : !strcmp(n, "nvk_view_memo") ? 1 : base_plat_flag(n, d); }
static struct { nvn_gpu_dyn dyn; int has_dyn; nvn_gpu_buf vb[16]; uint64_t vo[16]; uint32_t vbs; nvn_gpu_binding b[3][16]; uint32_t nb[3]; nvn_gpu_cmd c; } E;
nvn_gpu_rc nvn_gpu_cmd_begin(const nvn_gpu_cmd_desc *d, nvn_gpu_cmd *out, nvn_gpu_err *err) { const nvn_gpu_rc r = base_cmd_begin(d, out, err); if (*out && !(*out)->is_pre) { memset(&E, 0, sizeof E); } return r; }   // 后端的命令段是新的：什么都没设过
void nvn_gpu_set_dyn(nvn_gpu_cmd c, const nvn_gpu_dyn *d) { E.dyn = *d; E.has_dyn = 1; E.c = c; base_set_dyn(c, d); }
void nvn_gpu_set_vbuf(nvn_gpu_cmd c, uint32_t s, nvn_gpu_buf b, uint64_t o) { if (s < 16) { E.vb[s] = b; E.vo[s] = o; E.vbs |= 1u << s; } base_set_vbuf(c, s, b, o); }
void nvn_gpu_bind(nvn_gpu_cmd c, nvn_gpu_stage st, const nvn_gpu_binding *b, uint32_t n) { if ((int)st < 2) { E.nb[st] = n; memcpy(E.b[st], b, (n < 16 ? n : 16) * sizeof *b); } base_bind(c, st, b, n); }
void nvn_gpu_buf_write(nvn_gpu_cmd c, nvn_gpu_buf dst, uint64_t off, const void *src, uint64_t n) { if (g_rec) { g_pend_h = mix(g_pend_h, 1); g_pend_h = mix(g_pend_h, cbuf(dst)); g_pend_h = mix(g_pend_h, off); g_pend_h = blk(g_pend_h, src, (size_t)n); } base_buf_write(c, dst, off, src, n); }
void nvn_gpu_tex_upload(nvn_gpu_cmd c, nvn_gpu_tex t, uint32_t l, uint32_t y, const NVNcopyRegion *r, const void *src, uint64_t rb, uint64_t ib) { if (g_rec) { g_pend_h = mix(g_pend_h, 2); g_pend_h = mix(g_pend_h, t ? (uint64_t)t->ord : 0); g_pend_h = blk(g_pend_h, src, ib < 256 ? (size_t)ib : 256); } base_tex_upload(c, t, l, y, r, src, rb, ib); }
static const void *g_freed_view; static int g_freed_hit; void nvn_gpu_view_release(nvn_gpu_view v) { if (g_freed_view && v == g_freed_view) g_freed_hit++; base_view_release(v); }
static char g_same_red1[1200];   // 第一条「说相同而结果不同」
static int g_report_lines;       // 短路判定周期行（每 20000 笔）实际打了几条
void nvn_plat_log(int level, const char *cls, const char *text) {
    if (text && strstr(text, "短路判定（")) g_report_lines++;
    if (text && strstr(text, "短路判定说") && !g_same_red1[0]) snprintf(g_same_red1, sizeof g_same_red1, "%s", text);
    base_plat_log(level, cls, text);
}
static uint8_t g_pm_unarmed[NPG];   // 1 = 这一页加保护被并发解保护挡住：日志路同步了也不清旧页，之后的写不进日志
int nvn_dirty_page_armed(const void *span, const void *addr) { if (span == g_pmem) { const size_t k = (size_t)((const uint8_t *)addr - g_pmem) / PG; if (k < NPG && g_pm_unarmed[k]) return 0; } return base_page_armed(span, addr); }
static uint32_t g_seed; static uint32_t rnd(void) { g_seed ^= g_seed << 13; g_seed ^= g_seed >> 17; g_seed ^= g_seed << 5; return g_seed; }
static void event(void);
static int g_in_draw_ev; static int g_pg_was;
void nvn_gpu_draw(nvn_gpu_cmd c, const nvn_gpu_draw_args *a) {
    if (g_rec) {
        uint64_t h = g_pend_h; g_pend_h = 0;
        h = mix(h, E.has_dyn); if (E.has_dyn) h = blk(h, &E.dyn, sizeof E.dyn);
        for (int i = 0; i < 16; i++) if (E.vbs >> i & 1) { h = mix(h, cbuf(E.vb[i])); h = mix(h, E.vo[i]); }
        for (int s = 0; s < 2; s++) { h = mix(h, E.nb[s]); for (uint32_t i = 0; i < E.nb[s] && i < 16; i++) { const nvn_gpu_binding *b = &E.b[s][i]; h = mix(h, b->ent << 8 | b->cls);
            if (b->cls == NVN_GPU_RES_UBO || b->cls == NVN_GPU_RES_SSBO) { h = mix(h, cbuf(b->u.b.buf)); h = mix(h, b->u.b.off); h = mix(h, b->u.b.len); } else { h = mix(h, cview(b->u.ts.view)); h = mix(h, csamp(b->u.ts.samp)); } } }
        h = mix(h, cbuf(a->ibuf)); h = mix(h, a->ioff); h = mix(h, a->prim); h = mix(h, a->count);
        if (g_nrow < 200000) g_row[g_nrow++] = h;
    }
    base_draw(c, a);
    if (g_rec && g_in_draw_ev && rnd() % 3 == 0) event();
}
static struct rp_prog g_pr[3];
int rp_shader_resolve(const struct rp_shader_req *q, const struct rp_prog **out) { g_resolves++; g_last_req = *q; *out = &g_pr[rp_S.bser[0] == 41 ? 1 : rp_S.bser[0] == 51 ? 2 : 0]; return 0; }
static void ent(struct rp_prog *p, int st, uint32_t cls, uint32_t kind, uint32_t reg) { nvn_gpu_layout_ent *e = &p->ent[st][p->nent[st]++]; e->cls = (uint8_t)cls; e->src_kind = (uint8_t)kind; e->src_reg = (uint16_t)reg; e->src_reg2 = UINT16_MAX; e->count = 1; e->access = NVN_GPU_ACC_R; }
// 绑定掩码用 0x07（顶点 / 片元 / 几何）：这里的程序没有细分阶段，按号绑定又没有快照可窄化，0x1f 会把细分两阶段当成已绑（本仓支持细分），每笔按「细分没配补丁图元」跳过
static void progs(void) {
    for (int k = 0; k < 3; k++) { struct rp_prog *p = &g_pr[k]; memset(p, 0, sizeof *p); for (int st = 0; st < RP_PROG_INLINE_STAGES; st++) for (int i = 0; i < RP_PROG_ENT_MAX; i++) p->ent[st][i].src_reg2 = UINT16_MAX; p->sh[0] = &g_fsh[0]; p->sh[1] = &g_fsh[1]; p->support_bytes = 2608; p->attr_mask = 3; p->color_out_mask = 0xf;
        ent(p, 0, NVN_GPU_RES_UBO, NVN_RB_SUPPORT, 0); if (k == 2) ent(p, 0, NVN_GPU_RES_SSBO, NVN_RB_SBUFP, 0); ent(p, 0, NVN_GPU_RES_UBO, NVN_RB_CBUF, 2); if (k == 0) ent(p, 0, NVN_GPU_RES_SSBO, NVN_RB_SBUFP, 0);   // 同样的缓冲、程序不同则项号不同
        ent(p, 1, NVN_GPU_RES_TEX_SAMP, NVN_RB_TEX, 5); p->dtt[1][0] = NVN_TEXTURE_TARGET_2D + 1; if (k == 0) { ent(p, 1, NVN_GPU_RES_TEX_SAMP, NVN_RB_TEX, 6); p->dtt[1][1] = NVN_TEXTURE_TARGET_2D + 1; ent(p, 1, NVN_GPU_RES_UBO, NVN_RB_CBUF, 1); } }
}
static prog_t PA = {.magic = MAGIC('P', 'R', 'O', 'G'), .serial = 31}, PB = {.magic = MAGIC('P', 'R', 'O', 'G'), .serial = 41}, PC = {.magic = MAGIC('P', 'R', 'O', 'G'), .serial = 51};
static tex_t TX[6], RT[2]; static samp_par SP[3]; static uint64_t g_base; static uint64_t g_land_key, g_land_id; static int g_tx_gen;
static void tex_fill(int k) { memset(TX[k].mem, (int)(0x10 + k + g_tx_gen++), 64); }
static pool_t g_tpp;
static void mk_texs(void) { g_tpp = g_tp; g_tpp.mem = g_pmem; g_tpp.size = sizeof g_pmem; for (int k = 0; k < 6; k++) { TX[k] = mk_tex((uint64_t)(400 + k), 0x20000 + 0x4000 * k, NVN_FORMAT_RGBA8, 8, 8, 1, 0); TX[k].pool = &g_tpp; TX[k].off = 6 * PG + k * 1024; TX[k].mem = g_pmem + TX[k].off; memset(TX[k].mem, 0x10 + k, 256); if (k & 1) nvn_be_tex_cpu_written(&TX[k]); nvn_be_tex_init(&TX[k]); nvn_be_reg_tex(7 + k, &TX[k], NULL); } for (int i = 0; i < 3; i++) { memset(&SP[i], 0, sizeof SP[i]); SP[i].ws = (uint32_t)(i + 1); nvn_be_reg_samp(3 + i, &SP[i]); } RT[0] = mk_tex(301, 0x100000, NVN_FORMAT_RGBA8, 64, 36, 1, 0); RT[1] = mk_tex(302, 0x140000, NVN_FORMAT_RGBA8, 32, 32, 1, 0); }
static uint64_t g_lser, g_lpub; static int g_lpend = -1;   // 开始追加 / 发布完的日志事件数（真实现：缺页时先于推代际变）；g_lpend：正写到一半的那页（-1 = 没有）
uint64_t nvn_dirty_log_serial(int *settled) { if (settled) *settled = g_lpub == g_lser; return g_lser; }
static void page_dirty(uint32_t k) { g_lser++; g_lpub++; g_pg_gen[k % NPG] = ++g_dirty_now; memset(g_pmem + (k % NPG) * PG + 300, (int)(rnd() & 0xff), 16); }
// 会让解析结果失效的事：都发生在两笔绘制之间
static void event(void) {
    if (g_lpend >= 0 && rnd() % 2) { g_pg_gen[g_lpend] = g_dirty_now + 1; memset(g_pmem + (size_t)g_lpend * PG + 600, (int)(rnd() & 0xff), 8); g_lpub++; g_lpend = -1; return; }   // 写到一半的事件写完：日志里这才看得见
    switch (rnd() % 19) {
    case 0: case 1: page_dirty(rnd()); break;                                   // 写跟踪事件：这一页要重新同步
    case 2: rp_buf_frame_flip(); break;                                          // 换到另一份镜像
    case 3: case 15: if (!g_land_id) g_land_id = rp_buf_gpu_write_note(g_base + (rnd() % 6) * PG + 64, 64, &g_land_key); else { rp_buf_gpu_write_land(g_land_key, g_land_id, (int)(rnd() & 1)); g_land_id = 0; } break;   // GPU 写登记 / 落地
    case 4: { const int k = (int)(rnd() % 6); tex_fill(k); nvn_be_tex_cpu_written(&TX[k]); g_dirty_written = ++g_dirty_now; break; }   // CPU 写贴图（显式通知）
    case 11: { const int k = 1 + 2 * (int)(rnd() % 3); tex_fill(k); g_dirty_written = g_dirty_now + 1; g_dirty_now += 2; break; }   // CPU 写已在册的贴图：只有页脏

    case 5: { const int k = (int)(rnd() % 6); nvn_be_reg_tex(7 + (int)(rnd() % 6), &TX[k], NULL); break; }        // 重登记
    case 6: { const int k = (int)(rnd() % 3); SP[k].ws = rnd() % 5; nvn_be_reg_samp(3 + (int)(rnd() % 3), &SP[k]); break; }
    case 7: g_dirty_map++; g_pg_gen[rnd() % NPG] = g_dirty_now + 1; break;       // 映射代号（换底：页代号推了、全局写代号没动）
    case 8: { const int k = (int)(rnd() % 6); nvn_be_tex_release(&TX[k]); TX[k].serial += 100; nvn_be_tex_init(&TX[k]); nvn_be_reg_tex(7 + k, &TX[k], NULL); break; }   // 释放再建
    case 9: rp_tex_mark_gpu_written(&TX[rnd() % 6]); break;
    case 10: g_block_unreliable = (int)(rnd() % 8 == 0); break;
    case 12: { const uint32_t p = rnd() % 5; memset(g_pmem + p * PG + 40, (int)(rnd() & 0xff), 8); rp_write_note(g_base + p * PG + 40, 8); break; }   // 回放自己改游戏内存（三条按序写）
    case 13: { const uint32_t p = rnd() % 6; if (g_pm_unarmed[p]) { memset(g_pmem + p * PG + 200, (int)(rnd() & 0xff), 8); g_pm_unarmed[p] = rnd() & 1; } else { page_dirty(p); g_pm_unarmed[p] = 1; } break; }   // 加保护没落地：写不进日志、也不推代号，只靠「每次都重传」
    case 16: { const uint32_t p = rnd() % 6; g_lser++; g_lpub++; g_pg_gen[p] = g_dirty_now + 1; memset(g_pmem + p * PG + 500, (int)(rnd() & 0xff), 8); break; }   // 缺页的空窗：日志已追加、页已可写，全局写代号还没推（下一次写跟踪事件才推）
    case 17: if (g_lpend < 0) { g_lpend = (int)(rnd() % 6); g_lser++; } break;   // 日志事件写到一半：开始数已加、读者还看不见（游标停在它前面）
    case 14: if (rnd() % 6 == 0) { g_pg_tracked = !g_pg_tracked && g_pg_was; g_dirty_map++; } break;     // 跟踪区间撤掉 / 恢复（映射代号随之变）：撤掉期间受跟踪的池取不到页代号，逐页路每次都整段传
    default: rp_buf_alias_set(0x7000000000ull + (rnd() % 3) * 0x10000, 0x8000, rnd() & 1 ? g_base : 0); break;
    }
}
static void bind_all(stream *s) {
    p_bind_vattr *va = put(s, OP_BIND_VATTR, sizeof *va); va->n = 2; va_st a0 = {.fmt = 0x2A, .offset = 0, .stream = 1}, a1 = {.fmt = 0x2A, .offset = 4, .stream = 2}; memcpy(&va->st[0], &a0, 4); memcpy(&va->st[1], &a1, 4);
    p_bind_vstream *vs = put(s, OP_BIND_VSTREAM, sizeof *vs); vs->n = 3; vs->st[1].stride = 16; vs->st[2].stride = 32;
    for (int i = 1; i <= 2; i++) { p_bind_vbuf_single *vb = put(s, OP_BIND_VBUF, sizeof *vb); vb->first = i; vb->size = 64; vb->addr = g_base + (uint64_t)i * PG + 32 - 0x1000; }
    p_bind_buf *ub = put(s, OP_BIND_UBO, sizeof *ub); ub->stage = 0; ub->index = 2; ub->addr = g_base + 128; ub->size = 256;
    ub = put(s, OP_BIND_UBO, sizeof *ub); ub->stage = 1; ub->index = 1; ub->addr = g_base + 3 * PG; ub->size = 256;
    ub = put(s, OP_BIND_SSBO, sizeof *ub); ub->stage = 0; ub->index = 0; ub->addr = g_base + 4 * PG; ub->size = 256;
    p_bind_handles *bh = put(s, OP_BIND_TEX, sizeof *bh); bh->stage = 1; bh->first = 5; bh->n = 1; bh->h[0] = 7 | 3 << 20;
    bh = put(s, OP_BIND_TEX, sizeof *bh); bh->stage = 1; bh->first = 6; bh->n = 1; bh->h[0] = 8 | 4 << 20;
    p_viewports *vp = put(s, OP_VIEWPORTS, sizeof *vp); vp->n = 1; vp->v[0][2] = 64; vp->v[0][3] = 36;
}
static void change(stream *s) {
    switch (rnd() % 16) {
    case 0: { p_bind_handles *b = put(s, OP_BIND_TEX, sizeof *b); b->stage = 1; b->first = 5 + (int)(rnd() & 1); b->n = 1; b->h[0] = (7 + rnd() % 6) | (uint64_t)(3 + rnd() % 3) << 20; break; }
    case 1: { p_bind_vbuf_single *b = put(s, OP_BIND_VBUF, sizeof *b); b->first = 1 + (int)(rnd() & 1); b->size = 64; b->addr = g_base + (1 + rnd() % 5) * PG + 32 - 0x1000; break; }
    case 2: { p_bind_buf *b = put(s, OP_BIND_UBO, sizeof *b); const int f = (int)(rnd() & 1); b->stage = f; b->index = f ? 1 : 2; b->addr = g_base + (rnd() % 5) * PG + 256; b->size = 256; break; }
    case 3: { p_bind_buf *b = put(s, OP_BIND_SSBO, sizeof *b); b->stage = 0; b->index = 0; b->addr = rnd() % 6 == 0 ? 0x7000000000ull + (rnd() % 3) * 0x10000 : g_base + (rnd() % 3) * PG; b->size = 64 + (rnd() % 4) * 1500; break; }
    case 4: { p_viewports *v = put(s, OP_VIEWPORTS, sizeof *v); v->n = 1; v->v[0][2] = (float)(32 + rnd() % 3); v->v[0][3] = 36; break; }
    case 5: { p_scissor *c = put(s, OP_SCISSOR, sizeof *c); c->x = 0; c->y = 0; c->w = rnd() % 3 ? 8 + (int)(rnd() % 3) : 80; c->h = 20; break; }
    case 6: { p_stencil *c = put(s, OP_STENCIL, sizeof *c); c->which = (int)(rnd() % 3); c->face = 3; c->value_mask = (int)(rnd() & 3); c->mask = (int)(rnd() & 3); c->ref = (int)(rnd() & 3); break; }
    case 7: { p_poly_offset *c = put(s, OP_POLY_OFFSET, sizeof *c); c->factor = (float)(rnd() & 1); break; }
    case 8: { p_blend_color *c = put(s, OP_BLEND_COLOR, sizeof *c); c->rgba[0] = (float)(rnd() & 1); break; }
    case 9: { p_depth_range *c = put(s, OP_DEPTH_RANGE, sizeof *c); c->n = 0; c->f = (float)(1 + (rnd() & 1)); break; }
    case 10: { const int k = (int)(rnd() % 3); p_bind_program_id *id = put(s, OP_BIND_PROGRAM, sizeof *id); id->prog = k == 0 ? &PA : k == 1 ? &PB : &PC; id->serial = k == 0 ? 31 : k == 1 ? 41 : 51; id->stages = 0x07; break; }
    case 11: put_set_rt(s, &RT[rnd() & 1], NULL); break;
    case 12: { p_vp_swizzle *c = put(s, OP_VP_SWIZZLE, sizeof *c); c->n = 1; c->sw[0][1] = (uint8_t)(rnd() & 1); break; }
    case 13: { uint8_t *b = put(s, OP_BARRIER, 8); int32_t bits = (int32_t)(1u << (rnd() % 5)); memcpy(b, &bits, 4); break; }
    case 14: { p_bind_state *b = put(s, OP_BIND_STATE, sizeof *b); b->kind = 5; ds_st d = {0, 1, NVN_DEPTH_FUNC_LESS, 0, NVN_STENCIL_FUNC_ALWAYS, NVN_STENCIL_FUNC_ALWAYS, 1, 1, 1, 1, 1, 1}; d.dt = rnd() & 1; memcpy(b->bytes, &d, sizeof d); break; }
    default: { p_depth_clamp *c = put(s, OP_DEPTH_CLAMP, sizeof *c); c->on = (int)(rnd() & 1); break; }
    }
}
static void run(int seed, int subs) {
    pass_fresh(); memset(g_pg_gen, 0, sizeof g_pg_gen); g_pg_tracked = g_pg_was = seed % 3 != 0; memset(g_pm_unarmed, 0, sizeof g_pm_unarmed); g_dirty_now = 100; g_lser = g_lpub = 0; g_lpend = -1; g_dirty_written = 0; g_dirty_map = 1; g_block_unreliable = 0; memset(g_pmem, 0, sizeof g_pmem);
    g_buf_cpu_auto = 1; g_base = (uint64_t)(uintptr_t)g_pmem; nvn_be_pool_add(g_pmem, sizeof g_pmem); progs(); g_seed = (uint32_t)seed * 2654435761u | 1; g_land_id = 0; mk_texs();
    g_nrow = 0; g_rec = 1; g_in_draw_ev = 1; g_pend_h = 0; g_nbufs = 0; g_buf_ord = 0;
    for (int u = 0; u < subs; u++) {
        g_arena_used = 0; stream s = {0};
        if (!u) { p_bind_program_id *id = put(&s, OP_BIND_PROGRAM, sizeof *id); id->prog = &PA; id->serial = 31; id->stages = 0x07; put_set_rt(&s, &RT[0], NULL); bind_all(&s); }
        while (s.n < 3000) { for (int k = (int)(rnd() % 3); k-- > 0;) change(&s); const int rep = 1 + (int)(rnd() % 5); for (int d = 0; d < rep && s.n < 3200; d++) { if (rnd() & 1) { p_draw_idx *di = put(&s, OP_DRAW_IDX, sizeof *di); di->prim = 4; di->itype = 1; di->count = 3; di->ibuf = g_base + 5 * PG + 8 + (rnd() % 3) * 2; } else q_draw(&s); } }
        end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK);
        for (int k = (int)(rnd() % 3); k-- > 0;) event();
    }
    g_rec = 0;
}
static int unit(void) {   // 取视图跟踪：不归备忘管的不沿用；沿用要把表里的视图标成本轮已交出
    pass_fresh(); g_buf_cpu_auto = 1; g_dirty_now = 100; mk_texs(); nvn_be_pool_add(g_pmem, sizeof g_pmem);
    tex_t a = mk_tex(901, 0x180000, NVN_FORMAT_RGBA8, 64, 64, 1, 0); nvn_be_reg_tex(40, &a, NULL); nvn_be_sub_begin();
    struct rp_view_track t; rp_view_pin_begin(); rp_view_track_begin(); (void)rp_view_by_id_decl(40, 0, 0, 0, &g_fake_cmd, NULL);
    const int first = rp_view_track_end(&t); rp_view_pin_end();
    rp_view_pin_begin(); rp_view_track_begin(); (void)rp_view_by_id_decl(8, NVN_TEXTURE_TARGET_2D + 1, 0, 1, &g_fake_cmd, NULL); CHECK(!rp_view_track_end(&t) && !t.ok); rp_view_pin_end();   // 数组元素不归备忘管
    rp_view_pin_begin(); rp_view_track_begin(); nvn_gpu_view v = rp_view_by_id_decl(40, NVN_TEXTURE_TARGET_2D_ARRAY + 1, 0, 0, &g_fake_cmd, NULL); const int ok = rp_view_track_end(&t); rp_view_pin_end();
    CHECK(v && ok && t.n >= 1); (void)first;   // 声明成阵列的二维图：桥接视图在按存储取视图的表里
    rp_view_pin_begin(); CHECK(rp_view_track_reuse(&t)); g_freed_view = v; g_freed_hit = 0;
    for (int i = 0; i < 6000; i++) { view_t vv; memset(&vv, 0, sizeof vv); vv.set_levels = 1; vv.base_level = (uint8_t)(i & 255); vv.nlevels = 1; vv.set_layers = 1; vv.min_layer = (uint16_t)(i >> 8); vv.nlayers = 1; (void)rp_view_for(&a, &vv, &g_fake_cmd); }
    CHECK(!g_freed_hit); g_freed_view = NULL; rp_view_pin_end();
    {   // CPU 内容的贴图：沿用前提含日志序号——缺页时先追加日志、后推写代号，空窗里写代号没变、日志里已有这次写
        nvn_be_reg_tex(7, &TX[0], NULL); struct rp_view_track u; int cpu = 0;
        for (int k = 0; k < 2 && !cpu; k++) { rp_view_pin_begin(); rp_view_track_begin(); (void)rp_view_by_id_decl(7, NVN_TEXTURE_TARGET_2D + 1, 0, 0, &g_fake_cmd, NULL); cpu = rp_view_track_end(&u) && u.cpu; rp_view_pin_end(); }
        CHECK(cpu);   // 第二次取走备忘，记成 CPU 内容
        rp_view_pin_begin(); CHECK(rp_view_track_reuse(&u)); rp_view_pin_end();
        g_dirty_now++; rp_view_pin_begin(); CHECK(!rp_view_track_reuse(&u)); rp_view_pin_end();   // 仅写代号变（日志序号未动）：也必须失效
        g_dirty_now--;
        g_lser++; rp_view_pin_begin(); CHECK(!rp_view_track_reuse(&u)); rp_view_pin_end();
        g_lpub = g_lser; g_lser++;   // 日志事件写到一半时取：这一轮的核对不作数，不给下一笔沿用
        rp_view_pin_begin(); rp_view_track_begin(); (void)rp_view_by_id_decl(7, NVN_TEXTURE_TARGET_2D + 1, 0, 0, &g_fake_cmd, NULL); CHECK(!rp_view_track_end(&u)); rp_view_pin_end();
        g_lpub = g_lser;
        rp_view_pin_begin(); rp_view_track_begin(); (void)rp_view_by_id_decl(7, NVN_TEXTURE_TARGET_2D + 1, 0, 0, &g_fake_cmd, NULL); CHECK(rp_view_track_end(&u) && u.cpu); rp_view_pin_end();   // 写完了：照常可沿用
    }
    nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);
    {   // 1) rp_dirty_all() + 程序布局内常量采样器变更、2) rp_S.samp_base 变更、3) GS 阶段（st=2）贴图变更：same_tex 均不能沿用上一笔
        pass_fresh(); g_buf_cpu_auto = 0; g_dirty_now = 100; g_gdraws = 0; g_resolve_rc = 0; g_base = (uint64_t)(uintptr_t)g_pmem;
        mk_texs(); nvn_be_pool_add(g_pmem, sizeof g_pmem);
        tex_t ft = mk_tex(949, 0x160000, NVN_FORMAT_RGBA8, 4, 4, 1, 0); nvn_be_reg_tex(19, &ft, NULL);
        samp_par sp = {0}; sp.ws = 5; nvn_be_reg_samp(11, &sp); sp.ws = 7; nvn_be_reg_samp(9, &sp); sp.ws = 6; nvn_be_reg_samp(16, &sp);
        tex_t gt = mk_tex(950, 0x1a0000, NVN_FORMAT_RGBA8, 8, 8, 1, 0); nvn_be_reg_tex(20, &gt, NULL);
        tex_t gt2 = mk_tex(951, 0x1c0000, NVN_FORMAT_RGBA8, 16, 16, 1, 0); nvn_be_reg_tex(21, &gt2, NULL);
        struct rp_prog *p = &g_pr[0]; progs();
        p->nent[1] = 1; p->ent[1][0].cls = NVN_GPU_RES_TEX_SAMP; p->ent[1][0].src_kind = NVN_RB_TEX; p->ent[1][0].src_reg = 130; p->ent[1][0].count = 1; p->ent[1][0].src_reg2 = NVN_GPU_SAMP2_CONST | 3; p->dtt[1][0] = NVN_TEXTURE_TARGET_2D + 1;
        p->sh[2] = &g_fsh[0]; p->nent[2] = 1; p->ent[2][0].cls = NVN_GPU_RES_TEX_SAMP; p->ent[2][0].src_kind = NVN_RB_TEX; p->ent[2][0].src_reg = 5; p->ent[2][0].count = 1; p->ent[2][0].src_reg2 = UINT16_MAX; p->dtt[2][0] = NVN_TEXTURE_TARGET_2D + 1;
        stream s0 = {0}; p_bind_program_id *id = put(&s0, OP_BIND_PROGRAM, sizeof *id); id->prog = &PA; id->serial = 31; id->stages = 0x07;
        put_set_rt(&s0, &RT[0], NULL); bind_all(&s0);
        p_bind_handles *b = put(&s0, OP_BIND_TEX, sizeof *b); b->stage = 1; b->first = 130; b->n = 1; b->h[0] = 19 | (uint64_t)9 << 20;
        b = put(&s0, OP_BIND_TEX, sizeof *b); b->stage = 2; b->first = 5; b->n = 1; b->h[0] = 20 | (uint64_t)3 << 20;
        q_draw(&s0); q_draw(&s0); end(&s0); submit1(&s0); fake_complete(NVN_GPU_DONE_OK);
        CHECK(g_fb[1][0].u.ts.samp && g_fb[1][0].u.ts.samp->x == 5);
        // 1) 同程序指针改常量采样器 + rp_dirty_all()：不能沿用旧的 5，必须重取到 9（标记 7）
        p->ent[1][0].src_reg2 = NVN_GPU_SAMP2_CONST | 0; rp_dirty_all();
        stream s1 = {0}; q_draw(&s1); end(&s1); submit1(&s1); fake_complete(NVN_GPU_DONE_OK);
        CHECK(g_fb[1][0].u.ts.samp && g_fb[1][0].u.ts.samp->x == 7);
        // 2) 同一提交内（rp_V.all 不变）仅改 samp_base（|3 → 11+5=16 标记 6）：不能沿用上一笔
        // 3) 同一提交内（rp_V.all 不变）GS 阶段（st=2）换贴图句柄（20 -> 21，宽 8 -> 16）：same_tex 必须看到 rp_V.tex[2] 变化
        p->ent[1][0].src_reg2 = NVN_GPU_SAMP2_CONST | 3; rp_dirty_all();
        nvn_be_sub_begin();
        stream s2a = {0}; q_draw(&s2a); end(&s2a); nvn_be_exec(s2a.b);
        CHECK(g_fb[1][0].u.ts.samp && g_fb[1][0].u.ts.samp->x == 5);
        rp_S.samp_base = 5;
        stream s2b = {0}; q_draw(&s2b); end(&s2b); nvn_be_exec(s2b.b);
        CHECK(g_fb[1][0].u.ts.samp && g_fb[1][0].u.ts.samp->x == 6);
        rp_S.samp_base = 0;
        stream s3a = {0}; q_draw(&s3a); end(&s3a); nvn_be_exec(s3a.b);
        CHECK(g_fb[2][0].u.ts.view && g_fb[2][0].u.ts.view->of->d.d.width == 8);
        stream s3b = {0}; b = put(&s3b, OP_BIND_TEX, sizeof *b); b->stage = 2; b->first = 5; b->n = 1; b->h[0] = 21 | (uint64_t)3 << 20;
        q_draw(&s3b); end(&s3b); nvn_be_exec(s3b.b);
        nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);
        CHECK(g_fb[2][0].u.ts.view && g_fb[2][0].u.ts.view->of->d.d.width == 16);
    }
    {   // same_report：每 20000 笔一行；档 1 + diag=0 不打 logcat；g_sm_draws 每笔都数（rp_draw_same_stats 契约）
        void rp_draw_same_test_report(int);
        void rp_draw_same_stats(uint64_t *, uint64_t *, uint64_t *);
        void rp_same_reset(void);
        rp_same_reset(); g_report_lines = 0;
        for (int i = 0; i < 20001; i++) rp_draw_same_test_report(1);
        uint64_t sm[5], rd[5], draws = 0; rp_draw_same_stats(sm, rd, &draws);
        CHECK(draws == 20001 && g_report_lines == 0);
        rp_same_reset(); g_report_lines = 0;
        for (int i = 0; i < 20001; i++) rp_draw_same_test_report(2);
        CHECK(g_report_lines == 1);
    }
    printf("unit %d 项 %d 红\n", g_checks, g_fail); printf("%s t_nvn_draw_same：单元 %s\n", g_fail ? "✗" : "✓", g_fail ? "有红" : "全过"); return g_fail;
}
int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "unit")) { g_mode = 1; return unit(); }
    g_mask = argc > 4 ? atoi(argv[4]) : 31; g_mode = atoi(argv[1]); const int seed = atoi(argv[2]), subs = atoi(argv[3]); run(seed, subs);
    uint64_t same[5], reds[5]; void rp_same_stats(uint64_t *, uint64_t *); rp_same_stats(same, reds);
    for (int i = 0; i < g_nrow; i++) printf("%016llx\n", (unsigned long long)g_row[i]);
    fprintf(stderr, "档 %d 种子 %d：绘制 %d 笔；相同 %llu/%llu/%llu/%llu/%llu 红 %llu/%llu/%llu/%llu/%llu 用例内红 %d\n", g_mode, seed, g_nrow, (unsigned long long)same[0], (unsigned long long)same[1], (unsigned long long)same[2], (unsigned long long)same[3], (unsigned long long)same[4], (unsigned long long)reds[0], (unsigned long long)reds[1], (unsigned long long)reds[2], (unsigned long long)reds[3], (unsigned long long)reds[4], g_fail);
    { uint64_t tk[5]; void rp_same_took(uint64_t *); rp_same_took(tk); fprintf(stderr, "真沿用 %llu/%llu/%llu/%llu/%llu\n", (unsigned long long)tk[0], (unsigned long long)tk[1], (unsigned long long)tk[2], (unsigned long long)tk[3], (unsigned long long)tk[4]); }
    if (reds[0] + reds[1] + reds[2] + reds[3] + reds[4]) fprintf(stderr, "第一条：%s\n", g_same_red1);
    return 0;
}
