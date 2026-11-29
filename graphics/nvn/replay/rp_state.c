// 状态类命令的落地（对齐 nvn_mtl.m state_op @10374、state_reset @7222、bind_stages @7177、bb_fresh / bh_fresh @6478）。
#include "rp_state.h"
#include "rp_shader.h"
#include "nvn_unimpl.h"
#include <string.h>

struct rp_state rp_S;
uint64_t rp_tex_sep_gen[6];
struct rp_target rp_R;
uint8_t rp_pso_dirty, rp_dss_dirty, rp_args_dirty[6];
static uint64_t g_push_seq;

int nvn_dpool_base(const void *pool, int tex);   // hle_nvn.c：描述符池的编号在宿主表里的起点

static void args_dirty_all(void) { memset(rp_args_dirty, 1, sizeof rp_args_dirty); }
void rp_dirty_all(void) { rp_pso_dirty = rp_dss_dirty = 1; args_dirty_all(); }

// 着色器来源消费的「当前有效图形阶段」与各阶段的键：OP_BIND_PROGRAM 按阶段窄化后的结果。
uint32_t rp_shader_graphics_stages(void) {
    uint32_t m = 0;
    for (int st = 0; st < 5; st++) if (rp_S.bser[st]) m |= 1u << st;
    return m;
}
int rp_shader_stage_key(unsigned st, uint8_t key[8]) {
    if (st > 4 || !rp_S.bser[st] || !(rp_S.skey_ok >> st & 1)) return 0;
    if (key) memcpy(key, rp_S.skey[st], 8);
    return 1;
}

void rp_state_reset(void) {
    memset(&rp_S, 0, sizeof rp_S); memset(&rp_R, 0, sizeof rp_R); for (int i = 0; i < 6; i++) rp_tex_sep_gen[i]++;
    for (int i = 0; i < 8; i++) rp_S.blend[i] = (blend_st){.target = (unsigned)i, .src_rgb = NVN_BLEND_FUNC_ONE, .dst_rgb = NVN_BLEND_FUNC_ZERO, .src_a = NVN_BLEND_FUNC_ONE, .dst_a = NVN_BLEND_FUNC_ZERO, .eq_rgb = NVN_BLEND_EQUATION_ADD, .eq_a = NVN_BLEND_EQUATION_ADD};
    rp_S.color = (color_st){0, NVN_LOGIC_OP_COPY, NVN_ALPHA_FUNC_ALWAYS}; rp_S.chmask.mask = 0xffffffffu;
    rp_S.ms.enable = 1;
    rp_S.poly = (poly_st){NVN_FACE_NONE, NVN_FRONT_FACE_CCW, NVN_POLYGON_MODE_FILL, 0};
    rp_S.ds = (ds_st){0, 1, NVN_DEPTH_FUNC_LESS, 0, NVN_STENCIL_FUNC_ALWAYS, NVN_STENCIL_FUNC_ALWAYS, 1, 1, 1, 1, 1, 1};
    rp_S.patch_size = 3;
    rp_S.line_width = 1.0f;
    rp_S.st_vmask[0] = rp_S.st_vmask[1] = rp_S.st_wmask[0] = rp_S.st_wmask[1] = 0xff; rp_S.dr[1] = 1;
    rp_dirty_all();
}

// 延后绑定：记录里存的是游戏内存地址，回放到这条时才读。
static const p_bind_buf *bb_fresh(const void *a, p_bind_buf *t) {
    const p_bind_buf *b = a; if (!(b->stage & BIND_BUF_DEFER)) return b;
    const NVNbufferRange *r = (const NVNbufferRange *)(uintptr_t)b->addr;
    *t = (p_bind_buf){b->stage & ~BIND_BUF_DEFER, b->index, r ? nvn_ga2ca(r->address) : 0, r ? r->size : 0}; return t;
}
static void bh_fresh(const p_bind_handles *b, int is_samp) {
    if (b->defer && b->src && b->n > 0 && b->n <= 32) {
        p_bind_pool_bases bases; memcpy(&bases, b->h + b->n, sizeof bases);
        uint64_t *h = (uint64_t *)b->h;
        memcpy(h, (const void *)(uintptr_t)b->src, 8 * (size_t)b->n);
        for (int i = 0; i < b->n; i++) {
            uint64_t tid = h[i] & 0xfffff, sid = h[i] >> 20;
            h[i] = (tid + (uint64_t)bases.tbase) | ((sid || is_samp) ? sid + (uint64_t)bases.sbase : 0) << 20;
        }
    }
}

static int prog_is(const prog_t *p, uint64_t serial) { return p && p->magic == MAGIC('P', 'R', 'O', 'G') && p->serial == serial; }

// 程序对象在绑定之后可能被游戏 Finalize 或复用（nvn_mtl.m:7150 一带的两次崩溃）：之后只认绑定当时的序号 bser，
// bst 只在对象仍是它时非空。bser 为 0 = 该阶段没有绑定。
// iOS 还按「这个程序实际有哪些阶段的着色器」收窄顶点 / 片元位（nvn_mtl.m:7186）；那要等着色器解析接上（M1），
// 在此之前阶段位照单全收。
static void stage_sweep(struct rp_state *state) {
    for (int st = 0; st < 5; st++) if (state->bst[st] && !prog_is(state->bst[st], state->bser[st])) state->bst[st] = NULL;
    if (state->cprog && !prog_is(state->cprog, state->cser)) state->cprog = NULL;
}

static void bind_program(struct rp_state *state, const p_bind_program *bp, int dirty) {
    const prog_t *p = dirty && prog_is(bp->prog, bp->snap.serial) ? bp->prog : NULL; uint64_t ser = bp->prog ? bp->snap.serial : 0;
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
        if (bp->kok >> i & 1) { memcpy(state->skey[st], bp->keys[i], 8); state->skey_ok |= (uint8_t)(1u << st); } else state->skey_ok &= (uint8_t)~(1u << st); }
    for (int st = 0; st < 6; st++) if ((bp->stages >> st & 1) && !ser) state->skey_ok &= (uint8_t)~(1u << st);   // 解绑
    if (bp->stages & 0x20) { if (dirty && state->cser != ser) args_dirty_all(); state->cprog = p; state->cser = ser; }
    if (bp->stages & 0x1f) {
        int ch = 0;
        for (int st = 0; st < 5; st++) {
            if (!(bp->stages >> st & 1)) continue;   // 本次掩码没覆盖的阶段：保留原绑定（NVN 按阶段绑定）
            if (prog_known && !(prog_st >> st & 1)) {
                if (st < 2) continue;   // 顶点 / 片元不能被关：程序没有就保留原绑定（同 iOS bind_stages，太鼓达人）
                if (state->bser[st]) ch = 1;   // 几何 / 细分：程序没有就解绑旧程序（同 iOS，异度 3）
                state->bst[st] = NULL; state->bser[st] = 0; state->skey_ok &= (uint8_t)~(1u << st);
                continue;
            }
            if (st == NVN_GPU_SH_FS) {
                const uint8_t mode = ser ? bp->snap.sample_shading : NVN_SAMPLE_MODE_DEFAULT;
                if (dirty && state->sample_shading != mode) rp_pso_dirty = 1;
                state->sample_shading = mode;
            }
            if (state->bser[st] != ser) ch = 1;
            state->bst[st] = p; state->bser[st] = ser;
        }
        if (dirty && ch) { rp_pso_dirty = 1; args_dirty_all(); }
    }
    if (dirty) stage_sweep(state);
}

static int lookahead_array16(size_t bytes, size_t base, size_t item, int first, int n) {
    return n >= 0 && n <= 16 && first >= 0 && first <= 16 - n && bytes >= base + (size_t)n * item;
}

static void lookahead_unknown_slots(uint64_t *bits, unsigned first, unsigned count, int deferred) {
    for (unsigned slot = first; slot < first + count; slot++) {
        const uint64_t mask = UINT64_C(1) << (slot % 64);
        if (deferred) bits[slot / 64] |= mask;
        else bits[slot / 64] &= ~mask;
    }
}

int rp_state_lookahead_dynamic(const struct rp_state *state, const struct rp_lookahead_unknown *unknown, int compute) {
    for (int stage = compute ? 5 : 0; stage < (compute ? 6 : 5); stage++) {
        // Graphics alignment facts can include SSBOs from any graphics stage.
        if (unknown->buffers[stage] >> 16) return 1;
        if (!compute && !state->bser[stage]) continue;
        if (unknown->buffers[stage] || unknown->images[stage]) return 1;
        for (unsigned word = 0; word < RP_NTEX / 64; word++)
            if (unknown->textures[stage][word]) return 1;
    }
    return 0;
}

int rp_state_lookahead(struct rp_state *state, struct rp_lookahead_unknown *unknown,
                       uint32_t op, const void *a, uint32_t size) {
    if (size < sizeof(op_hdr)) return 0;
    const size_t bytes = size - sizeof(op_hdr);
    switch (op) {
    case OP_BIND_PROGRAM: {
        p_bind_program decoded;
        const p_bind_program *bp = bind_program_rec(a, size, &decoded);
        if (bytes != sizeof(p_bind_program_id)) return 0;
        if (bp->prog && !bp->snap.nstage) state->skey_ok &= (uint8_t)~bp->stages;
        bind_program(state, bp, 0);
        return 1;
    }
    case OP_BIND_STATE: {
        if (bytes < sizeof(p_bind_state)) return 0;
        const p_bind_state *b = a;
        switch (b->kind) {
        case 0: {
            blend_st blend;
            memcpy(&blend, b->bytes, sizeof blend);
            if (blend.target >= 8) return 0;
            state->blend[blend.target] = blend;
            return 1;
        }
        case 1: memcpy(&state->color, b->bytes, sizeof state->color); return 1;
        case 2: memcpy(&state->chmask, b->bytes, sizeof state->chmask); return 1;
        case 3: memcpy(&state->ms, b->bytes, sizeof state->ms); return 1;
        case 4: memcpy(&state->poly, b->bytes, sizeof state->poly); return 1;
        case 5: memcpy(&state->ds, b->bytes, sizeof state->ds); return 1;
        case NVN_BIND_LINE_WIDTH: return 1;  // Dynamic; not in the PSO key.
        case NVN_BIND_DEPTH_BOUNDS: memcpy(&state->depth_bounds, b->bytes, sizeof state->depth_bounds); return 1;
        default: return 0;
        }
    }
    case OP_BIND_VATTR: {
        const p_bind_vattr *b = a;
        if (bytes < offsetof(p_bind_vattr, st) || b->n < 0 || b->n > 16 ||
            bytes < offsetof(p_bind_vattr, st) + (size_t)b->n * sizeof *b->st) return 0;
        memcpy(state->attr, b->st, (size_t)b->n * sizeof *b->st);
        for (int i = 0; i < b->n; i++) state->attr[i].fmt = nvn_vattr_fmt_canon(state->attr[i].fmt);
        state->nattr = b->n;
        return 1;
    }
    case OP_BIND_UBO: case OP_BIND_SSBO: {
        const p_bind_buf *b = a;
        if (bytes < sizeof *b || b->index < 0 || b->index >= 16) return 0;
        const int stage = b->stage & ~BIND_BUF_DEFER;
        if (stage < 0 || stage >= 6) return 0;
        const int deferred = (b->stage & BIND_BUF_DEFER) != 0;
        lookahead_unknown_slots(&unknown->buffers[stage], (unsigned)b->index + (op == OP_BIND_SSBO ? 16u : 0u),
                                1, deferred);
        if (deferred) return 1;   // 等静态绑定覆盖该槽，期间不按旧槽构造这个阶段的请求
        p_bind_buf *dst = op == OP_BIND_UBO ? &state->ubo[stage][b->index] : &state->ssbo[stage][b->index];
        *dst = *b;
        return 1;
    }
    case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: {
        if (bytes < sizeof(p_set_pool)) return 0;
        const dpool_t *pool = ((const p_set_pool *)a)->pool;
        const int tex = op == OP_SET_TEX_POOL;
        const int base = nvn_dpool_base(pool, tex), n = pool ? pool->n : 0;
        if (tex) { state->tex_base = base; state->tex_pool_n = n; }
        else { state->samp_base = base; state->samp_pool_n = n; }
        return 1;
    }
    case OP_BIND_TEX: case OP_BIND_TEX1: case OP_BIND_SAMP: case OP_BIND_IMG: {
        if (op == OP_BIND_TEX1) {
            const p_bind_tex1 *b = a;
            if (bytes < sizeof *b) return 0;
            if (b->slot & BIND_TEX1_AT) {
                const int slot = b->slot & ~BIND_TEX1_AT;
                if (bytes < sizeof *b + sizeof(uint64_t) || b->stage < 0 || b->stage >= 6 ||
                    slot < 0 || slot >= RP_NTEX) return 0;
                lookahead_unknown_slots(unknown->textures[b->stage], (unsigned)slot, 1, 1);
                return 1;
            }
        } else if (bytes < offsetof(p_bind_handles, h)) return 0;
        p_bind_handles decoded;
        const p_bind_handles *b = bind_rec(op, a, &decoded);
        const int limit = op == OP_BIND_IMG ? 32 : op == OP_BIND_SAMP ? 128 : RP_NTEX;
        if (b->stage < 0 || b->stage >= 6 || b->n < 0 || b->n > 32 || b->first < 0 || b->first > limit - b->n) return 0;
        const size_t handles = (size_t)b->n * sizeof *b->h;
        const size_t need = offsetof(p_bind_handles, h) + handles;
        if (op != OP_BIND_TEX1 && bytes < need + (b->defer ? sizeof(p_bind_pool_bases) : 0)) return 0;
        // 采样器值只在绑定时使用；采样类型来自贴图视图，数组长度在池绑定处跟踪。
        if (op == OP_BIND_SAMP) return 1;
        uint64_t *bits = op == OP_BIND_IMG ? &unknown->images[b->stage] : unknown->textures[b->stage];
        lookahead_unknown_slots(bits, (unsigned)b->first, (unsigned)b->n, b->defer);
        if (b->defer) return 1;
        uint64_t *slots = op == OP_BIND_IMG ? state->img[b->stage] : state->tex[b->stage];
        memcpy(slots + b->first, b->h, handles);
        return 1;
    }
    case OP_TF_STATE: {
        if (bytes < sizeof(p_tf_state)) return 0;
        const int what = ((const p_tf_state *)a)->what;
        if (what < 0 || what > 3) return 0;
        state->tf_on = what == 0 || what == 3;   // 活动期间的绘制在取请求之前止步
        return 1;
    }
    case OP_ALPHA_REF:
        if (bytes < sizeof(p_alpha_ref)) return 0;
        state->alpha_ref = ((const p_alpha_ref *)a)->ref;
        return 1;
    // 只改变附件内容和通道顺序。着色器请求只读描述符事实，采样与附件的别名仍由前瞻检查。
    case OP_CLEAR_COLOR: return bytes >= sizeof(p_clear_color);
    case OP_CLEAR_DS: return bytes >= sizeof(p_clear_ds);
    case OP_BARRIER: return bytes >= sizeof(uint32_t);
    // 推常量只在真实绘制时绑定，不参与请求。延迟形式的指针也不在这里读。
    case OP_PUSH_CONST: {
        const p_push_const *p = a;
        return bytes >= sizeof *p && p->size <= bytes - sizeof *p;
    }
    case OP_PUSH_CONST_PTR: return bytes >= sizeof(p_push_const_ptr);
    // 动态绘制参数 / 管线状态。重启状态决定四边形带按什么图元生成着色器请求。
    case OP_SCISSOR: return bytes >= sizeof(p_scissor);
    case OP_DEPTH_RANGE: return bytes >= sizeof(p_depth_range);
    case OP_DEPTH_CLAMP: return bytes >= sizeof(p_depth_clamp);
    case OP_VP_SWIZZLE: return bytes >= sizeof(p_vp_swizzle);
    case OP_BLEND_COLOR: return bytes >= sizeof(p_blend_color);
    case OP_STENCIL: return bytes >= sizeof(p_stencil);
    case OP_POLY_OFFSET: return bytes >= sizeof(p_poly_offset);
    case OP_RAST_DISCARD: return bytes >= sizeof(p_rast_discard);
    case OP_PRIM_RESTART:
        if (bytes < sizeof(p_prim_restart)) return 0;
        state->restart = *(const p_prim_restart *)a;
        return 1;
    case OP_SET_PATCH_SIZE: return bytes >= sizeof(p_set_patch_size);
    case OP_TF_BIND: return bytes >= sizeof(p_tf_bind);
    case OP_VIEWPORTS: {
        const p_viewports *p = a;
        const size_t base = offsetof(p_viewports, v);
        return bytes >= base && lookahead_array16(bytes, base, sizeof *p->v, p->first, p->n);
    }
    case OP_BIND_VSTREAM: {
        const p_bind_vstream *p = a;
        const size_t base = offsetof(p_bind_vstream, st);
        if (bytes < base || !lookahead_array16(bytes, base, sizeof *p->st, 0, p->n)) return 0;
        memcpy(state->stream, p->st, (size_t)p->n * sizeof *p->st);
        state->nstream = p->n;
        return 1;
    }
    case OP_BIND_VBUF: {
        if (bytes == sizeof(p_bind_vbuf_single)) {
            const p_bind_vbuf_single *p = a;
            return p->first >= 0 && p->first < 16;
        }
        const p_bind_vbuf *p = a;
        const size_t base = offsetof(p_bind_vbuf, r);
        return bytes >= base && lookahead_array16(bytes, base, sizeof *p->r, p->first, p->n);
    }
    default:
        return 0;
    }
}

int rp_state_op(uint32_t op, const void *a, uint32_t size) {
    switch (op) {
        case OP_SCISSOR: rp_R.sc = *(const p_scissor *)a; rp_R.has_sc = 1; return 1;
        case OP_PUSH_CONST: case OP_PUSH_CONST_PTR: { const p_push_const *pc = a; int c = pc->compute ? 1 : 0;
            const void *src = op == OP_PUSH_CONST ? (const void *)(pc + 1) : (const void *)(uintptr_t)((const p_push_const_ptr *)a)->data;
            if (pc->offset + pc->size > NVN2_PUSH_BYTES || !src) return 1;
            memcpy(rp_S.push[c][pc->slot & (NVN2_PUSH_SLOTS - 1)] + pc->offset, src, pc->size); rp_S.push_ver[c][pc->slot & (NVN2_PUSH_SLOTS - 1)] = ++g_push_seq;
            if (c) rp_args_dirty[5] = 1; else memset(rp_args_dirty, 1, 5);
            return 1; }
        case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: { int tex = op == OP_SET_TEX_POOL, b = nvn_dpool_base(((const p_set_pool *)a)->pool, tex);
            if (b != (tex ? rp_S.tex_base : rp_S.samp_base)) { if (tex) rp_S.tex_base = b; else rp_S.samp_base = b; args_dirty_all(); }
            { const dpool_t *dp = ((const p_set_pool *)a)->pool; int n = dp ? dp->n : 0;
              if (tex) { if (rp_S.tex_pool_n != n) { rp_S.tex_pool_n = n; rp_pso_dirty = 1; } } else if (rp_S.samp_pool_n != n) { rp_S.samp_pool_n = n; rp_pso_dirty = 1; } }   // 池容量是着色器编译事实
            return 1; }
        case OP_BIND_PROGRAM: {
            p_bind_program decoded;
            bind_program(&rp_S, bind_program_rec(a, size, &decoded), 1);
            return 1; }
        case OP_BIND_STATE: {
            const p_bind_state *b = a; void *dst = NULL; size_t n = 0; blend_st bs;
            switch (b->kind) {
                case 0: memcpy(&bs, b->bytes, sizeof bs); dst = &rp_S.blend[bs.target]; n = sizeof bs; break;
                case 1: dst = &rp_S.color; n = sizeof rp_S.color; break;
                case 2: dst = &rp_S.chmask; n = sizeof rp_S.chmask; break;
                case 3: dst = &rp_S.ms; n = sizeof rp_S.ms; break;
                case 4: dst = &rp_S.poly; n = sizeof rp_S.poly; break;
                case 5: dst = &rp_S.ds; n = sizeof rp_S.ds; break;
                case NVN_BIND_LINE_WIDTH:
                    memcpy(&rp_S.line_width, b->bytes, sizeof rp_S.line_width);
                    return 1;  // 动态状态，不影响管线键
                case NVN_BIND_DEPTH_BOUNDS: {
                    p_depth_bounds next;
                    memcpy(&next, b->bytes, sizeof next);
                    if (rp_S.depth_bounds.enable != next.enable) rp_pso_dirty = 1;
                    rp_S.depth_bounds = next;
                    break;
                }
            }
            if (dst && memcmp(dst, b->bytes, n)) { memcpy(dst, b->bytes, n); if (b->kind == 5) rp_dss_dirty = 1; else rp_pso_dirty = 1; }
            return 1; }
        case OP_BIND_VATTR: {
            const p_bind_vattr *b = a; va_st at[16]; if (b->n < 0 || b->n > 16) return 1;
            memcpy(at, b->st, 4 * (size_t)b->n); for (int i = 0; i < b->n; i++) at[i].fmt = nvn_vattr_fmt_canon(at[i].fmt);
            if (rp_S.nattr != b->n || memcmp(rp_S.attr, at, 4 * (size_t)b->n)) { memcpy(rp_S.attr, at, 4 * (size_t)b->n); rp_S.nattr = b->n; rp_pso_dirty = 1; }
            return 1; }
        case OP_BIND_VSTREAM: { const p_bind_vstream *b = a; if (b->n < 0 || b->n > 16) return 1;
            if (rp_S.nstream != b->n || memcmp(rp_S.stream, b->st, 8 * (size_t)b->n)) { memcpy(rp_S.stream, b->st, 8 * (size_t)b->n); rp_S.nstream = b->n; rp_pso_dirty = 1; }
            return 1; }
        case OP_BIND_VBUF: { p_bind_vbuf t; const p_bind_vbuf *b = bind_vbuf_rec(a, size, &t);
            if (b->first >= 0 && b->n >= 0 && b->first + b->n <= 16) memcpy(&rp_S.vbuf[b->first], b->r, sizeof *b->r * (size_t)b->n);
            return 1; }
        case OP_BIND_UBO: case OP_BIND_SSBO: { p_bind_buf bt; const p_bind_buf *b = bb_fresh(a, &bt);
            if (b->stage >= 0 && b->stage < 6 && b->index >= 0 && b->index < 16) {
                p_bind_buf *d = op == OP_BIND_UBO ? &rp_S.ubo[b->stage][b->index] : &rp_S.ssbo[b->stage][b->index];
                if (memcmp(d, b, sizeof *b)) { *d = *b; rp_args_dirty[b->stage] = 1; }
            }
            return 1; }
        case OP_BIND_TEX: case OP_BIND_TEX1: { p_bind_handles t1; const p_bind_handles *b = bind_rec(op, a, &t1);
            if (b->n < 0 || b->n > 32) { nvn_unimpl("rec", "bind_tex_count_overwritten", a); return 1; }
            bh_fresh(b, op == OP_BIND_SAMP);
            if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->first + b->n <= RP_NTEX && memcmp(&rp_S.tex[b->stage][b->first], b->h, 8 * (size_t)b->n)) {
                memcpy(&rp_S.tex[b->stage][b->first], b->h, 8 * (size_t)b->n); rp_args_dirty[b->stage] = 1;
                if (b->first + b->n > 128) rp_tex_sep_gen[b->stage]++; }   // 分离贴图槽（128 起）变了
            return 1; }
        case OP_BIND_SAMP: { const p_bind_handles *b = a; if (b->n < 0 || b->n > 32) return 1; bh_fresh(b, 1);
            if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->first + b->n <= 128) {
                for (int i = 0; i < b->n; ++i) {
                    int slot = b->first + i;
                    if (!rp_S.samp_bound[b->stage][slot] || rp_S.samp[b->stage][slot] != b->h[i]) rp_args_dirty[b->stage] = 1;
                    rp_S.samp_bound[b->stage][slot] = 1; rp_S.samp[b->stage][slot] = b->h[i];
                }
            }
            return 1; }
        case OP_BIND_IMG: { const p_bind_handles *b = a; if (b->n < 0 || b->n > 32) return 1; bh_fresh(b, op == OP_BIND_SAMP);
            if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->first + b->n <= 32) {
                if (memcmp(&rp_S.img[b->stage][b->first], b->h, 8 * (size_t)b->n)) { memcpy(&rp_S.img[b->stage][b->first], b->h, 8 * (size_t)b->n); rp_args_dirty[b->stage] = 1; }
            } else nvn_unimpl("rec", "bind_img_out_of_range", a);
            return 1; }
        case OP_STENCIL: { const p_stencil *b = a;
            if (b->which != 2) rp_dss_dirty = 1;
            for (int f = 0; f < 2; f++) if (b->face & (1 << f)) { if (b->which == 0) rp_S.st_vmask[f] = (uint32_t)b->value_mask; else if (b->which == 1) rp_S.st_wmask[f] = (uint32_t)b->mask; else rp_S.st_ref[f] = (uint32_t)b->ref; }
            return 1; }
        case OP_POLY_OFFSET: rp_S.po = *(const p_poly_offset *)a; return 1;
        case OP_VIEWPORTS: { const p_viewports *b = a; if (b->first < 0 || b->n < 0 || b->first + b->n > 16) return 1;
            for (int i = 0; i < b->n; i++) { memcpy(rp_S.vp[b->first + i], b->v[i], 16); }
            rp_S.has_vp = 1; return 1; }
        case OP_DEPTH_RANGE: { const p_depth_range *b = a; rp_S.dr[0] = b->n; rp_S.dr[1] = b->f; return 1; }
        case OP_DEPTH_CLAMP: { int on = ((const p_depth_clamp *)a)->on; if ((on != 0) != (rp_S.depth_clamp != 0)) rp_pso_dirty = 1;   // 原生接口里深度夹取是管线状态
            rp_S.depth_clamp = on; return 1; }
        case OP_VP_SWIZZLE: { const p_vp_swizzle *b = a; if (b->first < 0 || b->n < 0 || b->first + b->n > 16) return 1;
            if (b->first == 0 && b->n && memcmp(rp_S.vp_sw[0], b->sw[0], 4)) rp_pso_dirty = 1;
            memcpy(rp_S.vp_sw[b->first], b->sw, 4 * (size_t)b->n); return 1; }
        case OP_BLEND_COLOR: memcpy(rp_S.blend_color, ((const p_blend_color *)a)->rgba, 16); return 1;
        case OP_TF_BIND: { const p_tf_bind *b = a; if (b->index >= 0 && b->index < 4) rp_S.tf[b->index] = *b; return 1; }
        case OP_TF_STATE: { const p_tf_state *b = a;
            if (b->what == 0) { rp_S.tf_on = 1; rp_S.tf_ctl = b->ctl; memset(rp_S.tf_off, 0, sizeof rp_S.tf_off); } else rp_S.tf_on = b->what == 3;
            return 1; }
        case OP_PRIM_RESTART: { const p_prim_restart *r = a;
            if ((r->on != 0) != (rp_S.restart.on != 0)) rp_pso_dirty = 1;
            rp_S.restart = *r; return 1; }
        case OP_ALPHA_REF: { float r = ((const p_alpha_ref *)a)->ref;   // 透明测试开着时参考值是着色器编译事实：变了要重新取程序
            if (r != rp_S.alpha_ref) { rp_S.alpha_ref = r; if (rp_S.color.alpha_func >= 1 && rp_S.color.alpha_func <= 7) rp_pso_dirty = 1; }
            return 1; }
        case OP_SET_PROVOKING_VERTEX: {
            if (size < sizeof(op_hdr) + sizeof(p_provoking_vertex)) return 0;
            uint32_t mode = ((const p_provoking_vertex *)a)->mode;
            if (mode > 1) return 0;
            uint8_t next = mode ? RP_PROVOKING_LAST : RP_PROVOKING_FIRST;
            if (next != rp_S.provoking_vertex) { rp_S.provoking_vertex = next; rp_pso_dirty = 1; }
            return 1;
        }
        case OP_SET_PATCH_SIZE: { int sz = ((const p_set_patch_size *)a)->size;
            if (sz > 0 && sz <= 32 && sz != rp_S.patch_size) { rp_S.patch_size = sz; rp_pso_dirty = 1; } return 1; }
        case OP_SAMPLE_MASK: {
            uint16_t disabled = (uint16_t)~((const p_sample_mask *)a)->mask;
            if (rp_S.disabled_samples != disabled) rp_pso_dirty = 1;
            rp_S.disabled_samples = disabled;
            return 1;
        }
        case OP_RAST_DISCARD: { int on = ((const p_rast_discard *)a)->on;
            if ((on != 0) != (rp_S.rast_discard != 0)) rp_pso_dirty = 1;
            rp_S.rast_discard = on; return 1; }
        default: return 0;
    }
}
