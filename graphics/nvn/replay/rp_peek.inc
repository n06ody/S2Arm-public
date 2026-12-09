// 首遇推演（12-04，开关 nvk_fu_peek，鸿蒙缺省 1）：rp_draw.c 末尾收进来编——配方推导要和真绘制用同一批函数
//   （prim_shape / zero_attr_stream / draw_color_mask / draw_uses_ds / replay_pipe_desc / 失败表），不另抄一份。
// 问题：不可跳的首遇管线由回放线程当场建（rp_draw_pipe_async 的接手），一条 45–57 毫秒；驱动对混合 / 深度 / 顶点输入的变化整条重编，
//   一帧里带新管线的往往一来好几条（真机三局：一帧 2–3 条 70 帧、4–8 条 67 帧、≥ 9 条 43 帧），逐条串行建，卡顿按条数叠加。
// 做法：一帧第一次接手当场建之前，从回放此刻的这一条起往后走命令流（OP_CALL 的父列表 → 本次提交剩下的列表 → 队列里排着的提交），
//   用自己那份状态（rp_state_apply）推出后面每笔绘制的配方，后端缓存里没有的按急活踢给后台（单次至多 PK_KICK_MAX 条）：
//   后台 nvk_pipe_workers 条并行建，回放线程建它手上这一条，后面的笔到时多半已建好。接手后 1 秒内每次提交开头再推一遍（rp_peek_submit），
//   接住跨提交 / 推演上限之外的；上一次到时截断在排队提交中途的，轮到那次提交时从截断处接着推（不重扫推过的命令）。
//   程序不在手（本局第一次出现的程序，12-04 真机一款格斗游戏进对局：带新管线的帧主要是它）：rp_shader_peek_fetch 交后台按回放同一先后取库（不现编），
//   取到后在那条后台线程上用推演时留下的状态与挂法求配方、按急活踢（pk_fetch_done）。
// 安全前提：管线按整份描述建键（后端缓存与待定表都按整份描述 + 程序身份），推演猜错只会多建一条没人用的（白建），
//   真绘制照旧自己算配方、自己取；推演一个字节都不写回放状态、录制与着色器来源的回放备忘（rp_state_apply / rp_shader_peek 的合同）。
// 线程：[提交]（回放线程）。读数行「首遇推演」每 5 秒（有活动时）一行。
// 弱链接[replay]：rp_exec_cursor
// 弱链接[replay]：nvn_cmd_call_resolve
int rp_exec_cursor(const uint8_t **at, const uint8_t *const **conts, const uint64_t **rest, int *nrest) __attribute__((weak));
int nvn_cmd_call_resolve(uint64_t h, uint64_t *to) __attribute__((weak));   // hle_nvn.c：同回放的 OP_CALL 目标解析

enum { PK_KICK_MAX = 64, PK_SCAN_MAX = 200000, PK_QUEUED_MAX = 512, PK_DEPTH = 64, PK_USE_SET = 4096, PK_COV = 64 };
#define PK_WINDOW_NS 1000000000ull
// 一次推演的时长上限：接手触发的那次回放线程本来就要当场建一条（45–57 毫秒），给 6 毫秒；窗口里每次提交开头那次给 1.5 毫秒，
//   不让推演本身变成每帧的固定开销。到点就停（读数「到时截断」），没推到的由下一次提交开头接着推
#define PK_BUDGET_CLAIM_NS 6000000ull
#define PK_BUDGET_SUB_NS 1500000ull
static int g_pk_on = -1;
static int pk_on(void) {
    if (g_pk_on < 0) g_pk_on = rp_fu_enabled() && nvn_vk_pipe_demand_kick_urgent && rp_shader_peek && rp_exec_cursor && nvn_plat_flag("nvk_fu_peek", 0) != 0;
    return g_pk_on;
}
static struct pk_walk {
    struct rp_state S; struct rp_target R; struct rp_pass_peek pass;
    const uint8_t *ret[PK_DEPTH]; uint64_t tgt[PK_DEPTH]; int depth;   // OP_CALL 返回点与目标（环路保护）
    const uint64_t *rest; int nrest, irest;                             // 本次提交剩下的命令列表
    uint64_t queued[PK_QUEUED_MAX]; int nq, iq, qloaded;                // 队列里排着的提交（0 = 提交分隔）
    uint8_t dirty; uint32_t lprim; int lquads; uint32_t kicks;   // dirty：RP_CHG_PIPE / RP_CHG_DSS（rp_state.h）| PK_PASS
    uint64_t deadline; int cut;
    uint64_t cov[PK_COV]; int ncov;                                     // 这一次推完了的排队提交（第一条命令列表的句柄）
    uint64_t cur_sub;                                                   // 正在推的排队提交（第一条列表的句柄；0 = 还在推演开始时那次提交里）
    const uint8_t *resume_p; int resumable;                             // 截断处：下一次轮到 cur_sub 那次提交开头时从这里接着推（状态 / 通道 / 栈都还是截断时的）
    uint32_t fetches;                                                   // 这一次交后台取库的笔数
} g_pk;
enum { PK_FETCH_MAX = 32 };   // 一次推演至多交后台取库的笔数（后台取库队列 64）
// 上一次推演推完了的排队提交：轮到它们开头时不再推一遍（rp_peek_submit）。句柄会被游戏复用：错当推过只少推一次，不影响回放
static uint64_t g_pk_cov[PK_COV]; static int g_pk_ncov;
enum { PK_PASS = 4 };   // 目标换了（格式没变）/ 一定收通道的命令：通道要重开，管线只在形状变了或深度模板状态变过时重取（同回放）
// 读数（累计，会话收尾清）：推演次数 / 耗时 / 扫的命令 / 绘制 / 求了配方的 / 踢出 / 后端已有 / 已在建或排着 / 程序不在手 / 被真绘制用上；每帧接手笔数分布 1、2–3、4–8、≥ 9
struct pk_count { uint64_t runs, ns, ns_max, recs, draws, evals, kicked, have, building, noprog, used, fr[4], cut, covered, resumed, fetch; };   // cut：到时截断的推演次数；covered：提交开头因已推过而跳过的次数；resumed：从截断处接着推的次数；fetch：交后台取库的笔数
static struct pk_count g_pkt, g_pkl;   // 累计 / 上次打读数行时的累计
static uint64_t g_pk_until, g_pk_use_until, g_pk_frame = ~0ull, g_pk_cframe = ~0ull, g_pk_log_ns, g_pk_ups_l;
static uint32_t g_pk_claims;
static uint64_t g_pkf_kicked, g_pkf_null;     // 取库回调（后台线程）：取到后踢出的配方 / 取不到（回调 NULL）
static uint64_t g_pkf_l[5];                         // 上次读数行时的：取到、取不到、队列满、取库后踢出、回调 NULL
static struct { uint64_t h; uint8_t used; } g_pk_use[PK_USE_SET];   // 踢出去的配方（直接映射，撞了就顶掉：只少记「用上」）

static uint64_t pk_hash(const nvn_gpu_pipe_desc *pd, const uint8_t ident[32]) {
    uint64_t h = 1469598103934665603ull; const uint8_t *b = (const uint8_t *)pd;
    for (size_t i = 0; i < sizeof *pd; i++) { h ^= b[i]; h *= 1099511628211ull; }
    for (int i = 0; i < 32; i++) { h ^= ident[i]; h *= 1099511628211ull; }
    return h | 1;
}
// 真绘制取管线时调（rp_draw_pipe_async）：这条配方是推演踢出去的就记「用上」。推演窗口过后 1 秒不再看（没用上的就是白建）
static void rp_peek_note_use(const nvn_gpu_pipe_desc *pd, const uint8_t ident[32]) {
    if (!g_pk_use_until) return;
    if (rp_fu_now() > g_pk_use_until) { g_pk_use_until = 0; return; }
    const uint64_t h = pk_hash(pd, ident);
    if (g_pk_use[h & (PK_USE_SET - 1)].h == h && !g_pk_use[h & (PK_USE_SET - 1)].used) { g_pk_use[h & (PK_USE_SET - 1)].used = 1; g_pkt.used++; }
}
static void pk_frame_roll(uint64_t f) {
    if (f == g_pk_cframe) return;
    if (g_pk_claims) g_pkt.fr[g_pk_claims == 1 ? 0 : g_pk_claims <= 3 ? 1 : g_pk_claims <= 8 ? 2 : 3]++;
    g_pk_claims = 0; g_pk_cframe = f;
}
static void pk_log_maybe(void) {
    const uint64_t now = rp_fu_now();
    if (!g_pk_log_ns) { g_pk_log_ns = now; return; }
    if (now - g_pk_log_ns < 5000000000ull) return;
    const double sec = (double)(now - g_pk_log_ns) / 1e9;
    g_pk_log_ns = now;
    const struct pk_count *a = &g_pkt, *b = &g_pkl;
    uint64_t fr = 0; for (int i = 0; i < 4; i++) fr += a->fr[i] - b->fr[i];
    if (a->runs == b->runs && !fr) return;   // 后台取库都在推演之后：没推演就没有新的取库
    const uint64_t ups = nvn_vk_pipe_demand_urgent_ups ? nvn_vk_pipe_demand_urgent_ups() : 0;
    uint64_t fg = 0, fm = 0, ff = 0; if (rp_shader_peek_fetch_stats) rp_shader_peek_fetch_stats(&fg, &fm, &ff);
    const uint64_t fk = __atomic_load_n(&g_pkf_kicked, __ATOMIC_RELAXED);
    char line[1000];
    snprintf(line, sizeof line, "首遇推演（近 %.1f 秒）：推演 %llu 次共 %.2f 毫秒（最长 %.2f）、扫命令 %llu 条 / 绘制 %llu 笔、求配方 %llu 笔；"
             "踢给后台 %llu 条、后端已有 %llu、已在建或排着 %llu、程序不在手 %llu；被真绘制用上 %llu 条（白建上限 = 踢出 − 用上）；"
             "每帧接手笔数 1 笔 %llu 帧、2–3 笔 %llu、4–8 笔 %llu、≥ 9 笔 %llu；后台急活升档 %llu 次；到时截断 %llu 次、接着推 %llu 次、提交开头已推过跳过 %llu 次；"
             "程序不在手交后台取库 %llu 笔：程序从离线库取 %llu、取不到 %llu、队列满没交 %llu，取到后踢出 %llu 条",
             sec, (unsigned long long)(a->runs - b->runs), (double)(a->ns - b->ns) / 1e6, (double)a->ns_max / 1e6,
             (unsigned long long)(a->recs - b->recs), (unsigned long long)(a->draws - b->draws), (unsigned long long)(a->evals - b->evals),
             (unsigned long long)(a->kicked - b->kicked), (unsigned long long)(a->have - b->have), (unsigned long long)(a->building - b->building),
             (unsigned long long)(a->noprog - b->noprog), (unsigned long long)(a->used - b->used),
             (unsigned long long)(a->fr[0] - b->fr[0]), (unsigned long long)(a->fr[1] - b->fr[1]), (unsigned long long)(a->fr[2] - b->fr[2]), (unsigned long long)(a->fr[3] - b->fr[3]),
             (unsigned long long)(ups - g_pk_ups_l), (unsigned long long)(a->cut - b->cut), (unsigned long long)(a->resumed - b->resumed), (unsigned long long)(a->covered - b->covered),
             (unsigned long long)(a->fetch - b->fetch), (unsigned long long)(fg - g_pkf_l[0]), (unsigned long long)(fm - g_pkf_l[1]), (unsigned long long)(ff - g_pkf_l[2]),
             (unsigned long long)(fk - g_pkf_l[3]));
    nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", line);
    g_pkl = g_pkt; g_pkt.ns_max = 0; g_pkl.ns_max = 0; g_pk_ups_l = ups;
    g_pkf_l[0] = fg; g_pkf_l[1] = fm; g_pkf_l[2] = ff; g_pkf_l[3] = fk;
}

// 当前最外层列表走完：本次提交的下一条 → 队列里排着的提交（换提交处通道结束）。没有了返回 NULL
static const uint8_t *pk_next_list(struct pk_walk *k) {
    for (;;) {
        uint64_t h;
        if (k->irest < k->nrest) h = k->rest[k->irest++];
        else {
            if (!k->qloaded) { k->qloaded = 1; k->iq = 0; k->nq = nvn_aq_peek ? nvn_aq_peek(k->queued, PK_QUEUED_MAX) : 0; }
            if (k->iq >= k->nq) return NULL;
            h = k->queued[k->iq++];
            if (!h) {   // 下一次提交：通道不跨提交；它的第一条列表记进「推过」（推到一半被截断的在 pk_run 里撤掉）
                rp_pass_peek_end(&k->pass, 0); k->dirty |= PK_PASS;
                k->cur_sub = k->iq < k->nq ? k->queued[k->iq] : 0;
                if (k->cur_sub && k->ncov < PK_COV) k->cov[k->ncov++] = k->cur_sub;
                continue;
            }
        }
        if (h) return (const uint8_t *)(uintptr_t)h;
    }
}
// ---- 程序不在手：交后台取库，取到后在那条后台线程上求配方、按急活踢 ----
// 作业带着推演到这一笔时的状态、目标（贴图快照拷进作业：记录内存只保证到这次回放）、图元与挂法；写掩码 / 零属性 / 深度裁剪按取到的程序在回调里算。
// 挂法是按状态写掩码推的（推演时还没程序的输出掩码），程序少写的槽可能多挂：配方对不上就是白建一条，不影响回放
struct pk_fetch_job { struct rp_state S; p_set_rt rt; tex_t tex[9]; uint32_t prim; int quads, clip_neg1, ds_att; uint8_t colors; };
static void pk_fetch_done(void *ctx, const struct rp_prog *pg) {   // [后台]（rp_shader_peek_fetch 的取库线程）
    struct pk_fetch_job *j = ctx;
    int have_id = 0;
    if (pg && !pg->layer_sel && !pg->is_compute) for (int i = 0; i < 32 && !have_id; i++) have_id = pg->identity[i] != 0;
    if (!pg) __atomic_fetch_add(&g_pkf_null, 1, __ATOMIC_RELAXED);
    if (have_id) {
        uint32_t streams = 0, zattr = 0;
        const int zs = zero_attr_stream(&j->S, pg, &streams, &zattr);
        struct rp_vertex_decode dec;   // CPU 解码属性的合成流：同真绘制（cpu_decode_streams），管线键才一致
        if (zs != -2 && cpu_decode_streams(&j->S, pg, zs, &dec) != UINT32_MAX) {
            const nvn_gpu_pipe_desc pd = replay_pipe_desc(&j->S, pg, &j->rt, j->prim, j->quads, (int)zattr, zs, &dec, j->clip_neg1, draw_color_mask(&j->S, pg), j->colors, j->ds_att, 0, 1, NULL);
            nvn_gpu_pipe cached = NULL; int fresh = 0;
            if (nvn_vk_pipe_demand_kick_urgent(&pd, pg->identity, &cached, &fresh) == RP_FU_DEMAND_PENDING && fresh) {
                __atomic_fetch_add(&g_pkf_kicked, 1, __ATOMIC_RELAXED);
                const uint64_t h = pk_hash(&pd, pg->identity);   // 「用上」表：回放线程也在读写，按格原子存（撞格只少记）
                __atomic_store_n(&g_pk_use[h & (PK_USE_SET - 1)].used, 0, __ATOMIC_RELAXED); __atomic_store_n(&g_pk_use[h & (PK_USE_SET - 1)].h, h, __ATOMIC_RELAXED);
            }
        }
    }
    free(j);
}
static void pk_fetch(struct pk_walk *k, const struct rp_shader_req *q, const p_set_rt *rt, uint32_t prim, int quads, uint8_t colors, int ds_att) {
    struct pk_fetch_job *j = malloc(sizeof *j);
    if (!j) return;
    memcpy(&j->S, &k->S, sizeof j->S);
    j->rt = *rt;
    for (int i = 0; i < 8; i++) if (rt->color[i]) { j->tex[i] = *rt->color[i]; j->rt.color[i] = &j->tex[i]; }
    if (rt->depth) { j->tex[8] = *rt->depth; j->rt.depth = &j->tex[8]; }
    j->prim = prim; j->quads = quads; j->clip_neg1 = !rp_depth_zero(); j->colors = colors; j->ds_att = ds_att;
    if (rp_shader_peek_fetch(&k->S, q, pk_fetch_done, j)) { free(j); return; }   // 没交（已发布 / 在途 / 算不出身份 / 队列满）：作业归还
    k->fetches++; g_pkt.fetch++;
}
// 一笔绘制：同 rp_draw_body 取管线之前的那几步（具名不画的同样不推），求配方、后端没有就按急活踢
static void pk_draw(struct pk_walk *k, const uint8_t *rec, op_hdr hd) {
    g_pkt.draws++;
    p_draw td; p_draw_idx ti; const p_draw *dr = NULL; const p_draw_idx *di = NULL;
    if (hd.op == OP_DRAW) dr = draw_rec(rec + 8, hd.size, &td); else di = draw_idx_rec(rec + 8, hd.size, &ti);
    const struct rp_state *S = &k->S;
    const uint32_t prim = (uint32_t)(di ? di->prim : dr->prim);
    const uint64_t ind = di ? di->ind : dr->ind, mcnt = di ? di->mdi_cnt : dr->mdi_cnt;
    const uint32_t count = ind ? 0 : (uint32_t)(di ? di->count : dr->count);
    if (mcnt || (dr && dr->tfc) || S->tf_on || prim > 13 || (!count && !ind)) return;
    if (ind && (prim == 2 || prim == 7 || prim == 8 || prim == 9 || (di && di->itype == 0))) return;
    if (prim >= 10) { nvn_gpu_caps caps; nvn_gpu_caps_get(&caps); if (!(caps.caps & NVN_GPU_CAP_GEOMETRY)) return; }
    const int restart = di && S->restart.on;
    if (prim == 8 && !restart && (count & ~1u) < 4) return;
    int quads;
    const uint32_t p2 = prim_shape(prim, (rp_shader_graphics_stages_of(S) & 4u) != 0, ind != 0, restart, &quads);
    if (restart && !quads && ind && (p2 == 3 || p2 == 5 || p2 == 6) && di->itype >= 0 && di->itype <= 2) {
        const uint32_t ones = di->itype == 0 ? 0xFFu : di->itype == 1 ? 0xFFFFu : 0xFFFFFFFFu;
        if (((uint32_t)S->restart.index & ones) != ones) return;
    }
    if (!k->dirty && p2 == k->lprim && quads == k->lquads) return;   // 管线相关的状态、目标、通道都没变过：配方同上一笔
    // 回放什么时候重取管线（rp_draw_body：rp_pso_dirty，图元 / 展开方式变了也立它；深度模板状态变过（rp_dss_dirty，#368：通道内只改深度模板
    //   也重取）；开通道时管线形状变了，rp_pass.c pass_begin_colors 末尾）。推演跟着回放走：回放不重取的笔不求新配方——求了就是白建
    const int pipe = (k->dirty & (RP_CHG_PIPE | RP_CHG_DSS)) || p2 != k->lprim || quads != k->lquads;
    k->dirty = 0; k->lprim = p2; k->lquads = quads;
    const p_set_rt *rt = k->pass.rt;
    if (!rt) return;
    g_pkt.evals++;
    struct rp_shader_req q; memset(&q, 0, sizeof q); q.prim = p2; q.rt_count = rt->n;
    for (int i = 0; i < rt->n && i < 8; i++) if (rt->color[i]) q.rt_format[i] = (uint32_t)(rt->has_cview[i] && rt->cview[i].set_format ? rt->cview[i].format : rt->color[i]->d.format);
    const struct rp_prog *pg = NULL;
    int have_id = 0;
    const int pk_rc = rp_shader_peek(S, &q, &pg);
    if (!pk_rc && pg && !pg->layer_sel && !pg->is_compute) for (int i = 0; i < 32 && !have_id; i++) have_id = pg->identity[i] != 0;
    const int want_fetch = pk_rc == 1;   // 只有「不在手」（返回 1）的才交后台取库：失败项 / 算不出身份 / 在手但不推的（选层折叠等）都不取
    uint8_t colors; int ds_att;
    if (!have_id) {   // 程序不在手：通道照常往下推（写掩码按状态的）；「不在手」的交后台取库，取到再求配方
        const int pr0 = rp_pass_peek_draw(&k->pass, S->chmask.mask, draw_uses_ds(S), rec, S->chmask.mask, &colors, &ds_att);
        g_pkt.noprog++;
        if (want_fetch && (pipe || (pr0 & RP_PEEK_SHAPE)) && k->fetches < PK_FETCH_MAX && rp_shader_peek_fetch) pk_fetch(k, &q, rt, p2, quads, colors, ds_att);
        return;
    }
    uint32_t streams = 0, zattr = 0;
    const int zs = zero_attr_stream(S, pg, &streams, &zattr);
    const uint32_t cwm = draw_color_mask(S, pg);
    const int pr = rp_pass_peek_draw(&k->pass, cwm, draw_uses_ds(S), rec, S->chmask.mask, &colors, &ds_att);
    if (!pipe && !((pr & RP_PEEK_OPENED) && (pr & RP_PEEK_SHAPE))) return;   // 回放这一笔不重取管线
    if (zs == -2) return;
    struct rp_vertex_decode dec;   // CPU 解码属性的合成流：同真绘制（cpu_decode_streams），管线键才一致
    if (cpu_decode_streams(S, pg, zs, &dec) == UINT32_MAX) return;
    const nvn_gpu_pipe_desc pd = replay_pipe_desc(S, pg, rt, p2, quads, (int)zattr, zs, &dec, !rp_depth_zero(), cwm, colors, ds_att, 0, 1, rec);
    if (g_pipe_bad.n || g_pipe_retry.n) {   // 失败表里的 / 还在退避的：真绘制也不交后端，不推（只读，不记挡下）
        const rp_pfail_k fk = rp_pfail_key(&pd, (caps_cached()->caps & NVN_GPU_CAP_VERTEX_INPUT_DYNAMIC) != 0);
        if (nvn_hm_get(&g_pipe_bad, &fk) || nvn_hm_get(&g_pipe_retry, &fk)) return;
    }
    nvn_gpu_pipe cached = NULL; int fresh = 0;
    const int r = nvn_vk_pipe_demand_kick_urgent(&pd, pg->identity, &cached, &fresh);
    if (r == RP_FU_DEMAND_READY) g_pkt.have++;
    else if (r == RP_FU_DEMAND_PENDING) {
        if (!fresh) { g_pkt.building++; return; }
        k->kicks++; g_pkt.kicked++;
        const uint64_t h = pk_hash(&pd, pg->identity);
        g_pk_use[h & (PK_USE_SET - 1)].h = h; g_pk_use[h & (PK_USE_SET - 1)].used = 0;
    }
}
static void pk_walk(struct pk_walk *k, const uint8_t *p) {
    for (int n = 0; n < PK_SCAN_MAX && k->kicks < PK_KICK_MAX; n++) {
        if (!(n & 63) && n && rp_fu_now() > k->deadline) { k->cut = 1; k->resume_p = p; return; }
        if (!p && !(p = pk_next_list(k))) return;
        op_hdr h; memcpy(&h, p, sizeof h);
        const void *a = p + 8;
        g_pkt.recs++;
        if (h.size < 8 || (h.size & 7) || h.op >= OP_NVN2_END_ || h.op == OP_BEGIN || h.op == OP_END) {   // 列表结束（坏记录同回放：按这条列表的 END）
            p = k->depth > 0 ? k->ret[--k->depth] : NULL;
            continue;
        }
        switch (h.op) {
            case OP_JUMP: memcpy(&p, a, 8); continue;
            case OP_CALL: {   // 同回放：解析目标、深度上限、环路保护；解析不了的跳过这次调用
                uint64_t t; memcpy(&t, a, 8);
                if (!nvn_cmd_call_resolve || k->depth >= PK_DEPTH) break;
                uint64_t to; int ck = nvn_cmd_call_resolve(t, &to);
                if (ck == 2) { t = to; ck = 0; }
                if (ck < 0 || !t) break;
                int cyc = 0; for (int i = 0; i < k->depth && !cyc; i++) cyc = k->tgt[i] == t;
                if (cyc) break;
                k->ret[k->depth] = p + h.size; k->tgt[k->depth] = t; k->depth++;
                p = (const uint8_t *)(uintptr_t)t;
                continue; }
            case OP_SET_RT: { p_set_rt t; k->dirty |= rp_pass_peek_set_rt(&k->pass, set_rt_rec(a, h.size, &t)) ? RP_CHG_PIPE : PK_PASS; break; }   // 槽数 / 格式变了：回放立 rp_pso_dirty
            case OP_CLEAR_COLOR: case OP_CLEAR_TEX: case OP_COPY_T2B: case OP_COPY_B2T: case OP_COPY_T2T: case OP_DISPATCH:
                rp_pass_peek_end(&k->pass, 0); k->dirty |= PK_PASS; break;
            case OP_CLEAR_DS: rp_pass_peek_end(&k->pass, 1); k->dirty |= PK_PASS; break;
            case OP_DRAW: case OP_DRAW_IDX: pk_draw(k, p, h); break;
            default: (void)rp_state_apply(&k->S, &k->R, h.op, a, h.size, &k->dirty); break;   // 不是状态类命令的返回 0，什么也不做
        }
        p += h.size;
    }
    k->cut = 1; k->resume_p = p;   // 扫满 / 踢满：后面没推到
}
// 从命令 at 起推演（conts[0 .. depth-1]：各层 OP_CALL 的返回点；rest：本次提交剩下的列表）。状态、目标、通道都从回放此刻起
// 走一段（新起或接着截断处），收尾：截断在排队提交中途的记下接着推的位置，那次提交不算推过
static void pk_go(struct pk_walk *k, const uint8_t *p, uint64_t t0, uint64_t budget) {
    k->deadline = t0 + budget; k->cut = 0; k->kicks = 0; k->fetches = 0;
    pk_walk(k, p);
    k->resumable = 0;
    if (k->cut) {
        g_pkt.cut++;
        if (k->cur_sub) { if (k->ncov && k->cov[k->ncov - 1] == k->cur_sub) k->ncov--; k->resumable = 1; }   // 截断在排队提交里：接着推
    }
    memcpy(g_pk_cov, k->cov, (size_t)k->ncov * sizeof *g_pk_cov); g_pk_ncov = k->ncov;
    const uint64_t dt = rp_fu_now() - t0;
    g_pkt.runs++; g_pkt.ns += dt; if (dt > g_pkt.ns_max) g_pkt.ns_max = dt;
    if (k->kicks || k->fetches) g_pk_use_until = rp_fu_now() + 2 * PK_WINDOW_NS;
}
static void pk_run(const uint8_t *at, const uint8_t *const *conts, int depth, const uint64_t *rest, int nrest, uint64_t budget) {
    const uint64_t t0 = rp_fu_now();
    struct pk_walk *k = &g_pk;
    memcpy(&k->S, &rp_S, sizeof k->S); k->R = rp_R;
    rp_pass_peek_init(&k->pass);
    k->depth = 0;
    for (int i = 0; i < depth && i < PK_DEPTH; i++) { k->ret[i] = conts[i]; k->tgt[i] = 0; k->depth = i + 1; }
    k->rest = rest; k->nrest = rest ? nrest : 0; k->irest = 0; k->qloaded = 0; k->nq = 0; k->iq = 0;
    k->dirty = RP_CHG_PIPE; k->lprim = ~0u; k->lquads = -1;
    k->ncov = 0; k->cur_sub = 0;
    pk_go(k, at, t0, budget);
}
// 不可跳的首遇管线要当场建（rp_draw_pipe_async 的接手之前）：记一笔接手；一帧第一次时从回放此刻往后推演，并开 1 秒窗口
static void rp_peek_on_claim(void) {
    if (!pk_on()) return;
    const uint64_t f = rp_frame();
    pk_frame_roll(f); g_pk_claims++;
    g_pk_until = rp_fu_now() + PK_WINDOW_NS;
    if (g_pk_frame == f) return;
    g_pk_frame = f;
    const uint8_t *at = NULL; const uint8_t *const *conts = NULL; const uint64_t *rest = NULL; int nrest = 0;
    const int depth = rp_exec_cursor(&at, &conts, &rest, &nrest);
    if (at) pk_run(at, conts, depth, rest, nrest, PK_BUDGET_CLAIM_NS);
}
// 每次提交开头（rp_exec.c nvn_be_submit）：接手后 1 秒窗口里，从这次提交的第一条列表起再推一遍
void rp_peek_submit(const uint64_t *h, int n) {
    if (!g_pk_on || !pk_on()) return;
    pk_frame_roll(rp_frame());
    pk_log_maybe();
    if (!g_pk_until || n <= 0) return;
    if (rp_fu_now() > g_pk_until) { g_pk_until = 0; g_pk.resumable = 0; return; }
    for (int i = 0; i < g_pk_ncov; i++) if (g_pk_cov[i] == h[0]) { g_pkt.covered++; return; }   // 上一次推演已经推完这次提交
    if (g_pk.resumable && g_pk.cur_sub == h[0]) {   // 上一次截断在这次提交中途：状态、通道、栈都还是截断时的，从截断处接着推（推过的不重扫）
        g_pkt.resumed++;
        pk_go(&g_pk, g_pk.resume_p, rp_fu_now(), PK_BUDGET_SUB_NS);
        return;
    }
    g_pk.resumable = 0;
    pk_run((const uint8_t *)(uintptr_t)h[0], NULL, 0, h + 1, n - 1, PK_BUDGET_SUB_NS);
}
// 单测读数：c 号计数（同 struct pk_count 的次序：0 推演次数、5 求配方、6 踢出、7 后端已有、8 在建、9 程序不在手、10 用上、15 到时截断、16 已推过跳过、
//   17 接着推、18 交后台取库）；c = 100 取库后踢出（后台线程累计）、101 取库回调 NULL
uint64_t rp_peek_count(int c) {
    if (c == 100) return __atomic_load_n(&g_pkf_kicked, __ATOMIC_RELAXED);
    if (c == 101) return __atomic_load_n(&g_pkf_null, __ATOMIC_RELAXED);
    const uint64_t *v = &g_pkt.runs;
    return c >= 0 && c < (int)(sizeof g_pkt / sizeof *v) ? v[c] : 0;
}
static void rp_peek_reset(void) {
    g_pk_on = -1; g_pk_until = g_pk_use_until = 0; g_pk_ncov = 0; g_pk.resumable = 0; memset(g_pkf_l, 0, sizeof g_pkf_l); g_pk_frame = g_pk_cframe = ~0ull; g_pk_claims = 0; g_pk_log_ns = 0; g_pk_ups_l = 0;
    memset(&g_pkt, 0, sizeof g_pkt); memset(&g_pkl, 0, sizeof g_pkl); memset(g_pk_use, 0, sizeof g_pk_use);
}
