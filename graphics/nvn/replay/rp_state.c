// 状态类命令的落地（对齐 nvn_mtl.m state_op @10374、state_reset @7222、bind_stages @7177、bb_fresh / bh_fresh @6478）。
#include "rp_state.h"
#include "rp_shader.h"
#include "nvn_plat.h"
#include "nvn_unimpl.h"
#include <string.h>

struct rp_state rp_S;
uint64_t rp_tex_sep_gen[6];
struct rp_target rp_R;
uint8_t rp_pso_dirty, rp_dss_dirty, rp_args_dirty[6], rp_args_ubo[6];
uint8_t rp_bind_dirty[6], rp_ubo_facts_live;
static int ubo_dirty_split = -1;

int rp_ubo_dirty_split_on(void) {
    if (ubo_dirty_split < 0) ubo_dirty_split = nvn_plat_flag("nvk_ubo_dirty_split", 1) == 1;
    return ubo_dirty_split;
}
static uint64_t g_push_seq;
struct rp_ver rp_V; static uint64_t g_ver_seq;
#define VER(f) (rp_V.f = ++g_ver_seq)
static void ver_all_tex(void) { for (int i = 0; i < 6; i++) { VER(tex[i]); VER(samp[i]); } }

int nvn_dpool_base(const void *pool, int tex);   // hle_nvn.c：描述符池的编号在宿主表里的起点

static void args_dirty_all(void) { memset(rp_args_dirty, 1, sizeof rp_args_dirty); }
void rp_dirty_all(void) { rp_pso_dirty = rp_dss_dirty = 1; args_dirty_all(); VER(all); }

// 着色器来源消费的「当前有效图形阶段」与各阶段的键：OP_BIND_PROGRAM 按阶段窄化后的结果。
//   *_of 取任一份状态（推演用它自己那份），不带后缀的取回放状态 rp_S。
uint32_t rp_shader_graphics_stages_of(const struct rp_state *S) {
    uint32_t m = 0;
    for (int st = 0; st < 5; st++) if (S->bser[st]) m |= 1u << st;
    return m;
}
int rp_shader_stage_key_of(const struct rp_state *S, unsigned st, uint8_t key[8]) {
    if (st > 4 || !S->bser[st] || !(S->skey_ok >> st & 1)) return 0;
    if (key) memcpy(key, S->skey[st], 8);
    return 1;
}
uint32_t rp_shader_graphics_stages(void) { return rp_shader_graphics_stages_of(&rp_S); }
int rp_shader_stage_key(unsigned st, uint8_t key[8]) { return rp_shader_stage_key_of(&rp_S, st, key); }

// 变换反馈状态代号：进程内单调（rp_state_reset 清零 rp_S 后也不会和清零前记下的代号撞上）
static uint64_t g_tf_gen_ctr;
void rp_state_reset(void) {
    ubo_dirty_split = -1;
    memset(rp_args_ubo, 0, sizeof rp_args_ubo);
    memset(&rp_S, 0, sizeof rp_S); memset(&rp_R, 0, sizeof rp_R); ver_all_tex(); for (int i = 0; i < 6; i++) { VER(ubo[i]); VER(ssbo[i]); VER(img[i]); } VER(vbuf); VER(dyn); for (int i = 0; i < 6; i++) rp_tex_sep_gen[i]++;
    for (int i = 0; i < 8; i++) rp_S.blend[i] = (blend_st){.target = (unsigned)i, .src_rgb = NVN_BLEND_FUNC_ONE, .dst_rgb = NVN_BLEND_FUNC_ZERO, .src_a = NVN_BLEND_FUNC_ONE, .dst_a = NVN_BLEND_FUNC_ZERO, .eq_rgb = NVN_BLEND_EQUATION_ADD, .eq_a = NVN_BLEND_EQUATION_ADD};
    rp_S.color = (color_st){0, NVN_LOGIC_OP_COPY, NVN_ALPHA_FUNC_ALWAYS}; rp_S.chmask.mask = 0xffffffffu;
    rp_S.ms.enable = 1;
    rp_S.poly = (poly_st){NVN_FACE_NONE, NVN_FRONT_FACE_CCW, NVN_POLYGON_MODE_FILL, 0};
    rp_S.ds = (ds_st){0, 1, NVN_DEPTH_FUNC_LESS, 0, NVN_STENCIL_FUNC_ALWAYS, NVN_STENCIL_FUNC_ALWAYS, 1, 1, 1, 1, 1, 1};
    rp_S.patch_size = 3;
    rp_S.st_vmask[0] = rp_S.st_vmask[1] = rp_S.st_wmask[0] = rp_S.st_wmask[1] = 0xff; rp_S.dr[1] = 1;
    rp_dirty_all();
}

// 延后绑定：记录里存的是游戏内存地址，回放到这条时才读。
static const p_bind_buf *bb_fresh(const void *a, p_bind_buf *t) {
    const p_bind_buf *b = a; if (!(b->stage & BIND_BUF_DEFER)) return b;
    const NVNbufferRange *r = (const NVNbufferRange *)(uintptr_t)b->addr;
    *t = (p_bind_buf){b->stage & ~BIND_BUF_DEFER, b->index, r ? nvn_ga2ca(r->address) : 0, r ? r->size : 0}; return t;
}
// 延后句柄（BindTexturesDeferred）：回放到这条时从游戏内存读、加池起点。live：照旧改写记录（回放读改写后的记录）；
//   推演（live = 0）：读进 tmp、返回 tmp，记录一个字节都不写（推演可能比回放早、游戏内存还会变，写回会让真回放读到推演时的值）。
static const p_bind_handles *bh_fresh(const p_bind_handles *b, int is_samp, int live, p_bind_handles *tmp) {
    if (b->defer && b->src && b->n > 0 && b->n <= 32) {
        p_bind_pool_bases bases; memcpy(&bases, b->h + b->n, sizeof bases);
        uint64_t *h = live ? (uint64_t *)b->h : tmp->h;
        memcpy(h, (const void *)(uintptr_t)b->src, 8 * (size_t)b->n);
        for (int i = 0; i < b->n; i++) {
            uint64_t tid = h[i] & 0xfffff, sid = h[i] >> 20;
            h[i] = (tid + (uint64_t)bases.tbase) | ((sid || is_samp) ? sid + (uint64_t)bases.sbase : 0) << 20;
        }
        if (!live) { tmp->stage = b->stage; tmp->first = b->first; tmp->n = b->n; tmp->defer = 0; tmp->src = 0; return tmp; }
    }
    return b;
}

// 状态类命令落进 S / R。live = 1：就是回放的 rp_S / rp_R，同时立脏位、换版本号、记未接（原 rp_state_op 的全部行为）；
//   live = 0（推演，rp_state_apply）：只改 S / R，不写任何全局（脏位、版本号、代号、推送序号、未接计数）也不写录制；
//   *chg（可空）按位并上：RP_CHG_PIPE = 改了管线描述或选程序用得到的状态（回放立 rp_pso_dirty / 图形阶段 rp_args_dirty，下一笔重取管线）；
//   RP_CHG_DSS = 改了深度模板状态（回放立 rp_dss_dirty：绘制不消费它，只在下一次开通道时重取管线，见 rp_pass.c pass_begin_colors 末尾）。
#define LIVE(x) do { if (live) { x; } } while (0)
#define VERL(f) LIVE(rp_V.f = ++g_ver_seq)
#define PSO_DIRTY() do { if (live) rp_pso_dirty = 1; if (chg) *chg |= RP_CHG_PIPE; } while (0)
#define DSS_DIRTY() do { if (live) rp_dss_dirty = 1; if (chg) *chg |= RP_CHG_DSS; } while (0)
#define ARGS(st) do { const int st_ = (st); if (live) rp_args_dirty[st_] = 1; if (chg && st_ < 3) *chg |= RP_CHG_PIPE; } while (0)
#define ARGS_ALL() do { if (live) args_dirty_all(); if (chg) *chg |= RP_CHG_PIPE; } while (0)
#define LIVE_UNIMPL(...) LIVE(nvn_unimpl(__VA_ARGS__))
static int state_apply(struct rp_state *S, struct rp_target *R, int live, uint8_t *chg, uint32_t op, const void *a, uint32_t size) {
    switch (op) {
        case OP_SCISSOR: if (!R->has_sc || memcmp(&R->sc, a, sizeof R->sc)) VERL(dyn);
            R->sc = *(const p_scissor *)a; R->has_sc = 1; return 1;
        case OP_PUSH_CONST: case OP_PUSH_CONST_PTR: { if (!live) return 1;   // 推送常量不进管线描述、不参与选程序：推演不碰
            const p_push_const *pc = a; int c = pc->compute ? 1 : 0;
            const void *src = op == OP_PUSH_CONST ? (const void *)(pc + 1) : (const void *)(uintptr_t)((const p_push_const_ptr *)a)->data;
            if (pc->offset + pc->size > NVN2_PUSH_BYTES || !src) return 1;
            memcpy(S->push[c][pc->slot & (NVN2_PUSH_SLOTS - 1)] + pc->offset, src, pc->size); S->push_ver[c][pc->slot & (NVN2_PUSH_SLOTS - 1)] = ++g_push_seq;
            if (c) ARGS(5); else LIVE(memset(rp_bind_dirty, 1, 5));   // 图形：推送常量不参与选程序，只要重发绑定
            return 1; }
        case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: { int tex = op == OP_SET_TEX_POOL, b = nvn_dpool_base(((const p_set_pool *)a)->pool, tex);
            if (b != (tex ? S->tex_base : S->samp_base)) { if (tex) S->tex_base = b; else S->samp_base = b; ARGS_ALL(); LIVE(ver_all_tex()); }
            { const dpool_t *dp = ((const p_set_pool *)a)->pool; int n = dp ? dp->n : 0;
              if (tex) { if (S->tex_pool_n != n) { S->tex_pool_n = n; PSO_DIRTY(); LIVE(ver_all_tex()); } } else if (S->samp_pool_n != n) { S->samp_pool_n = n; PSO_DIRTY(); LIVE(ver_all_tex()); } }   // 池容量是着色器编译事实
            return 1; }
        case OP_BIND_PROGRAM: { p_bind_program t; const p_bind_program *bp = bind_program_rec(a, size, &t);
            // 客体程序内存可在录制后释放，回放只保留录制时的序号和键。
            uint64_t ser = bp->prog ? bp->snap.serial : 0;
            // 程序实际有哪些阶段的着色器：快照的 stage_of[]（同旧 vk_record.c 的取法），nstage 是着色器项数。
            // 取不到（快照缺 / 有认不出的阶段）时 known=0，沿用旧规则（本次掩码照单全收），留给绘制时按名字报。
            uint32_t prog_st = 0; int prog_known = 0;
            if (bp->snap.nstage > 0) {
                uint32_t m = 0; int ok = 1;
                for (uint32_t i = 0; i < bp->snap.nstage && i < 6u; i++) {
                    unsigned st = bp->stage_of[i];
                    if (st > 5) { ok = 0; break; }
                    m |= 1u << st;
                }
                if (ok) { prog_st = m; prog_known = 1; }
            }
            // 各阶段的着色器键：记录里的 keys 按程序的着色器数组序，stage_of 给出每一项是哪个 NVN 阶段
            for (int i = 0; i < 6; i++) { unsigned st = bp->stage_of[i]; if (st > 5 || !(bp->stages >> st & 1)) continue;
                if (bp->kok >> i & 1) { memcpy(S->skey[st], bp->keys[i], 8); S->skey_ok |= (uint8_t)(1u << st); } else S->skey_ok &= (uint8_t)~(1u << st); }
            for (int st = 0; st < 6; st++) if ((bp->stages >> st & 1) && !ser) S->skey_ok &= (uint8_t)~(1u << st);   // 解绑
            if (bp->stages & 0x20) { if (S->cser != ser) ARGS_ALL(); S->cser = ser; }
            if (bp->stages & 0x1f) {
                int ch = 0;
                for (int st = 0; st < 5; st++) {
                    if (!(bp->stages >> st & 1)) continue;   // 本次掩码没覆盖的阶段：保留原绑定（NVN 按阶段绑定）
                    if (prog_known && !(prog_st >> st & 1)) {
                        if (st < 2) continue;   // 顶点 / 片元不能被关：程序没有就保留原绑定（同 iOS bind_stages，太鼓达人）
                        if (S->bser[st]) ch = 1;   // 几何 / 细分：程序没有就解绑旧程序（同 iOS，异度 3）
                        S->bser[st] = 0; S->skey_ok &= (uint8_t)~(1u << st);
                        continue;
                    }
                    if (S->bser[st] != ser) ch = 1;
                    S->bser[st] = ser;
                }
                if (ch) { PSO_DIRTY(); ARGS_ALL(); }
            }
            return 1; }
        case OP_BIND_STATE: {
            p_bind_state rec; memcpy(&rec, a, sizeof rec); nvn_state_canon(rec.kind, rec.bytes);   // 不是状态的位不进 rp_S / 管线描述
            const p_bind_state *b = &rec; void *dst = NULL; size_t n = 0; blend_st bs;
            switch (b->kind) {
                case 0: memcpy(&bs, b->bytes, sizeof bs); dst = &S->blend[bs.target]; n = sizeof bs; break;
                case 1: dst = &S->color; n = sizeof S->color; break;
                case 2: dst = &S->chmask; n = sizeof S->chmask; break;
                case 3: dst = &S->ms; n = sizeof S->ms; break;
                case 4: dst = &S->poly; n = sizeof S->poly; break;
                case 5: dst = &S->ds; n = sizeof S->ds; break;
            }
            if (dst && memcmp(dst, b->bytes, n)) { if (b->kind == 4 || b->kind == 5) VERL(dyn); memcpy(dst, b->bytes, n); if (b->kind == 5) DSS_DIRTY(); else PSO_DIRTY(); }
            return 1; }
        case OP_BIND_VATTR: {
            const p_bind_vattr *b = a; va_st at[16]; if (b->n < 0 || b->n > 16) return 1;
            memcpy(at, b->st, 4 * (size_t)b->n); for (int i = 0; i < b->n; i++) at[i].fmt = nvn_vattr_fmt_canon(at[i].fmt);
            if (S->nattr != b->n || memcmp(S->attr, at, 4 * (size_t)b->n)) { memcpy(S->attr, at, 4 * (size_t)b->n); S->nattr = b->n; PSO_DIRTY(); VERL(vbuf); }
            return 1; }
        case OP_BIND_VSTREAM: { const p_bind_vstream *b = a; if (b->n < 0 || b->n > 16) return 1;
            if (S->nstream != b->n || memcmp(S->stream, b->st, 8 * (size_t)b->n)) { memcpy(S->stream, b->st, 8 * (size_t)b->n); S->nstream = b->n; PSO_DIRTY(); VERL(vbuf); }
            return 1; }
        case OP_BIND_VBUF: { p_bind_vbuf t; const p_bind_vbuf *b = bind_vbuf_rec(a, size, &t);
            if (b->first >= 0 && b->n >= 0 && b->first + b->n <= 16 && memcmp(&S->vbuf[b->first], b->r, sizeof *b->r * (size_t)b->n)) { VERL(vbuf); memcpy(&S->vbuf[b->first], b->r, sizeof *b->r * (size_t)b->n); }
            return 1; }
        case OP_BIND_UBO: case OP_BIND_SSBO: { p_bind_buf bt; const p_bind_buf *b = bb_fresh(a, &bt);
            if (b->stage >= 0 && b->stage < 6 && b->index >= 0 && b->index < 16) {
                p_bind_buf *d = op == OP_BIND_UBO ? &S->ubo[b->stage][b->index] : &S->ssbo[b->stage][b->index];
                if (memcmp(d, b, sizeof *b)) {
                    const int bind_only = op == OP_BIND_UBO && !rp_ubo_facts_live && (d->size != 0) == (b->size != 0);   // 常量缓冲只换地址 / 长度、有没有绑不变
                    if (op == OP_BIND_UBO) VERL(ubo[b->stage]); else VERL(ssbo[b->stage]);
                    *d = *b;
                    // 常量缓冲脏位拆分（S2Arm）：只换地址 / 长度时只重发常量缓冲，不重取程序——
                    // input_sig / fill_facts 只按「槽有没有绑」（size != 0）出编译事实，地址与长度不进程序身份。
                    // 例外是两个都依赖 UBO 内容的地方：rp_ubo_facts_live（有程序从常量缓冲内容里学句柄）时按原路立 ARGS；
                    // 有没有绑变了（bind_only 为假）同样立 ARGS。这两种情况仍保留 rp_args_ubo，让绑定走 patch 分支。
                    if (op == OP_BIND_UBO && b->stage < RP_PROG_STAGES && rp_ubo_dirty_split_on()) LIVE(rp_args_ubo[b->stage] = 1);
                    if (bind_only) { if (!rp_ubo_dirty_split_on()) LIVE(rp_bind_dirty[b->stage] = 1); }
                    else ARGS(b->stage);
                }
            }
            return 1; }
        case OP_BIND_TEX: case OP_BIND_TEX1: { p_bind_handles t1; const p_bind_handles *b = bind_rec(op, a, &t1);
            if (b->n < 0 || b->n > 32) { LIVE_UNIMPL("rec", "bind_tex_count_overwritten", a); return 1; }
            p_bind_handles hb; b = bh_fresh(b, op == OP_BIND_SAMP, live, &hb);
            if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->first + b->n <= RP_NTEX && memcmp(&S->tex[b->stage][b->first], b->h, 8 * (size_t)b->n)) {
                memcpy(&S->tex[b->stage][b->first], b->h, 8 * (size_t)b->n); ARGS(b->stage); VERL(tex[b->stage]);
                if (b->first + b->n > 128) LIVE(rp_tex_sep_gen[b->stage]++); }   // 分离贴图槽（128 起）变了
            return 1; }
        case OP_BIND_SAMP: { const p_bind_handles *b = a; if (b->n < 0 || b->n > 32) return 1; p_bind_handles hb; b = bh_fresh(b, 1, live, &hb);
            if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->first + b->n <= 128) {
                for (int i = 0; i < b->n; ++i) {
                    int slot = b->first + i;
                    if (!S->samp_bound[b->stage][slot] || S->samp[b->stage][slot] != b->h[i]) { ARGS(b->stage); VERL(samp[b->stage]); }
                    S->samp_bound[b->stage][slot] = 1; S->samp[b->stage][slot] = b->h[i];
                }
            }
            return 1; }
        case OP_BIND_IMG: { const p_bind_handles *b = a; if (b->n < 0 || b->n > 32) return 1; p_bind_handles hb; b = bh_fresh(b, op == OP_BIND_SAMP, live, &hb);
            if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->first + b->n <= 32) {
                if (memcmp(&S->img[b->stage][b->first], b->h, 8 * (size_t)b->n)) { memcpy(&S->img[b->stage][b->first], b->h, 8 * (size_t)b->n); ARGS(b->stage); VERL(img[b->stage]); }
            } else LIVE_UNIMPL("rec", "bind_img_out_of_range", a);
            return 1; }
        case OP_STENCIL: { const p_stencil *b = a;
            if (b->which != 2) DSS_DIRTY();
            VERL(dyn);   // 模板三个动态量：命令来得少，不逐项比
            for (int f = 0; f < 2; f++) if (b->face & (1 << f)) { if (b->which == 0) S->st_vmask[f] = (uint32_t)b->value_mask; else if (b->which == 1) S->st_wmask[f] = (uint32_t)b->mask; else S->st_ref[f] = (uint32_t)b->ref; }
            return 1; }
        case OP_POLY_OFFSET: if (memcmp(&S->po, a, sizeof S->po)) VERL(dyn);
            S->po = *(const p_poly_offset *)a; return 1;
        case OP_VIEWPORTS: { const p_viewports *b = a; if (b->first < 0 || b->n < 0 || b->first + b->n > 16) return 1;
            for (int i = 0; i < b->n; i++) { if (memcmp(S->vp[b->first + i], b->v[i], 16)) VERL(dyn); memcpy(S->vp[b->first + i], b->v[i], 16); }
            if (!S->has_vp) VERL(dyn);
            S->has_vp = 1; return 1; }
        case OP_DEPTH_RANGE: { const p_depth_range *b = a; if (memcmp(&S->dr[0], &b->n, 4) || memcmp(&S->dr[1], &b->f, 4)) VERL(dyn); S->dr[0] = b->n; S->dr[1] = b->f; return 1; }
        case OP_DEPTH_CLAMP: { int on = ((const p_depth_clamp *)a)->on; if ((on != 0) != (S->depth_clamp != 0)) PSO_DIRTY();   // 原生接口里深度夹取是管线状态
            S->depth_clamp = on; return 1; }
        case OP_VP_SWIZZLE: { const p_vp_swizzle *b = a; if (b->first < 0 || b->n < 0 || b->first + b->n > 16) return 1;
            if (memcmp(S->vp_sw[b->first], b->sw, 4 * (size_t)b->n)) VERL(dyn);
            memcpy(S->vp_sw[b->first], b->sw, 4 * (size_t)b->n); return 1; }
        case OP_BLEND_COLOR: if (memcmp(S->blend_color, ((const p_blend_color *)a)->rgba, 16)) VERL(dyn);
            memcpy(S->blend_color, ((const p_blend_color *)a)->rgba, 16); return 1;
        case OP_TF_BIND: { const p_tf_bind *b = a; if (b->index >= 0 && b->index < 4) { S->tf[b->index] = *b; S->tf_reset |= 1u << b->index; S->tf_gen = ++g_tf_gen_ctr; } return 1; }
        case OP_TF_STATE: { const p_tf_state *b = a;
            if (b->what == 0) { S->tf_on = 1; S->tf_ctl = b->ctl; memset(S->tf_off, 0, sizeof S->tf_off); S->tf_reset = 0xF; } else S->tf_on = b->what == 3;
            S->tf_gen = ++g_tf_gen_ctr;
            return 1; }
        case OP_PRIM_RESTART: { const p_prim_restart *r = a;
            if ((r->on != 0) != (S->restart.on != 0)) PSO_DIRTY();
            S->restart = *r; return 1; }
        case OP_ALPHA_REF: { float r = ((const p_alpha_ref *)a)->ref;   // 透明测试开着时参考值是着色器编译事实：变了要重新取程序
            if (r != S->alpha_ref) { S->alpha_ref = r; if (S->color.alpha_func >= 1 && S->color.alpha_func <= 7) PSO_DIRTY(); }
            return 1; }
        case OP_SET_PATCH_SIZE: { int sz = ((const p_set_patch_size *)a)->size;
            if (sz > 0 && sz <= 32 && sz != S->patch_size) { S->patch_size = sz; PSO_DIRTY(); } return 1; }
        case OP_RAST_DISCARD: { int on = ((const p_rast_discard *)a)->on;
            if ((on != 0) != (S->rast_discard != 0)) PSO_DIRTY();
            S->rast_discard = on; return 1; }
        default: return 0;
    }
}
#undef LIVE_UNIMPL
#undef ARGS_ALL
#undef ARGS
#undef DSS_DIRTY
#undef PSO_DIRTY
#undef VERL
#undef LIVE
int rp_state_op(uint32_t op, const void *a, uint32_t size) { return state_apply(&rp_S, &rp_R, 1, NULL, op, a, size); }
int rp_state_apply(struct rp_state *S, struct rp_target *R, uint32_t op, const void *a, uint32_t size, uint8_t *chg) { return state_apply(S, R, 0, chg, op, a, size); }
