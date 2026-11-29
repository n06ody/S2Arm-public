// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 新回放层「首用管线异步」的绘制级宿主用例：真 rp_draw.c / rp_pass.c（取管线、skip_safe、fresh / seen 标记）+ 真 nvn_vk_pipe_demand.c /
// nvn_pipe_pend.c（后台建管线、待定表、项标）+ 真 nvn_first_use.c（判定表、帧预算），后端与平台件用 t_nvn_replay.c 的替身。
// 建管线换成可控替身：按调用顺序给每次后台建一个闸（放行 / 延时放行 / 一直挡），建出的管线对象各不相同、记下自己的描述，
// 设管线时能核「这一笔拿到的是不是为它建的那条」。
// 期望值只从合同来（docs/设计_管线首用异步与跳过.md §2–3、nvn_first_use.h 的判定表、iOS pso_pend 语义），不读被测实现的输出：
//   可跳 = 不写 storage、不开 TF、每个目标本帧整张清过且近两帧画过；可跳的笔在帧预算内等、等不到就跳；
//   不可跳的笔按 unsafe 上限等，0 = 不设限；late 只挡可跳的笔，stuck 挡一切；预算按单调钟扣、每帧重置；
//   停局后在途的结果不得发布进下一局。
// 运行：nvk_pipe_async_draw_test main | unbounded（两组开关值各一个进程：开关值在进程内只读一次）。
#include "nvn_plat.h"

#define main replay_fixture_main
#define nvn_gpu_pipe_get fixture_pipe_get
#define nvn_gpu_set_pipe fixture_set_pipe
#define nvn_plat_log fixture_plat_log
#define nvn_plat_flag fixture_plat_flag
#define nvn_gpu_draw fixture_draw
#include "../../graphics/nvn/tests/t_nvn_replay.c"
#undef nvn_gpu_draw
#undef nvn_plat_log
#undef nvn_plat_flag
#undef nvn_gpu_set_pipe
#undef nvn_gpu_pipe_get
#undef main

#include <pthread.h>
#include <time.h>
#include "nvn_vk_pipe_demand.h"
#include "nvn_first_use.h"

void nvk_pipe_demand_worker_enter(void) {}
nvn_gpu_rc nvn_gpu_pipe_get(const nvn_gpu_pipe_desc *d, int mode, nvn_gpu_pipe *out, nvn_gpu_err *err);
void nvn_gpu_set_pipe(nvn_gpu_cmd c, nvn_gpu_pipe p);
void nvn_gpu_draw(nvn_gpu_cmd c, const nvn_gpu_draw_args *a);
int nvn_gpu_pipe_lookup(const nvn_gpu_pipe_desc *d, nvn_gpu_pipe *out);

// ---------- 开关：两组值（进程参数选） ----------
static int g_item_ms = 20, g_frame_ms = 100, g_unsafe_ms = 300;
static int g_preview_mode, g_preview_lines, g_pipe_serial, g_preview_ledger, g_preview_attachments;
static char g_preview_summary[1024];
void nvn_plat_log(int level, const char *cls, const char *msg) {
    if (cls && !strcmp(cls, "pipe-lookahead")) {
        ++g_preview_lines;
        snprintf(g_preview_summary, sizeof g_preview_summary, "%s", msg);
    }
    fixture_plat_log(level, cls, msg);
}

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_pipe_lookahead")) return g_preview_mode;
    if (g_preview_attachments && !strcmp(name, "nvk_pass_idle_ds_drop")) return 1;
    if (!strcmp(name, "nvk_pipe_serial")) return g_pipe_serial;
    if (!strcmp(name, "nvk_pipe_async")) return 1;
    if (!strcmp(name, "fu_item_ms")) return g_item_ms;
    if (!strcmp(name, "fu_frame_ms")) return g_frame_ms;
    if (!strcmp(name, "fu_unsafe_ms")) return g_unsafe_ms;
    return fixture_plat_flag(name, dflt);
}

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void sleep_ms(unsigned ms) { struct timespec t = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L}; nanosleep(&t, NULL); }

// ---------- 建管线替身：后端缓存 + 按调用序号的闸 ----------
enum { MAXP = 64, GATE_OPEN = 0, GATE_HOLD = 1 };
struct fpipe { struct nvn_gpu_pipe_s s; nvn_gpu_pipe_desc d; int session; };
static struct fpipe g_p[MAXP]; static int g_np;
static pthread_mutex_t g_bmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_bcv = PTHREAD_COND_INITIALIZER;
static int g_gate[MAXP];          // 第 k 次后台建（从 0 数）的闸；缺省放行
static int g_bg_builds, g_fg_builds, g_bg_entered;
static uint32_t g_entered_prim[MAXP];
static int g_session = 1;         // 当前「后端会话」号：建出的管线带上它，设管线时核不能用上一局的
static pthread_t g_main;
static void gate_reset(void) { pthread_mutex_lock(&g_bmu); memset(g_gate, 0, sizeof g_gate); g_bg_builds = g_fg_builds = g_bg_entered = 0; pthread_mutex_unlock(&g_bmu); }
static void gate_hold(int k) { pthread_mutex_lock(&g_bmu); g_gate[k] = GATE_HOLD; pthread_mutex_unlock(&g_bmu); }
static void gate_open(int k) { pthread_mutex_lock(&g_bmu); g_gate[k] = GATE_OPEN; pthread_cond_broadcast(&g_bcv); pthread_mutex_unlock(&g_bmu); }
static int bg_entered(void) { pthread_mutex_lock(&g_bmu); int n = g_bg_entered; pthread_mutex_unlock(&g_bmu); return n; }
static int same_desc(const nvn_gpu_pipe_desc *a, const nvn_gpu_pipe_desc *b) { return !memcmp(a, b, sizeof *a); }
nvn_gpu_rc nvn_gpu_pipe_get(const nvn_gpu_pipe_desc *d, int mode, nvn_gpu_pipe *out, nvn_gpu_err *err) {
    (void)mode; if (err) memset(err, 0, sizeof *err);
    const int bg = !pthread_equal(pthread_self(), g_main);
    pthread_mutex_lock(&g_bmu);
    const int sess = g_session;   // 开建时的会话：卡在闸里跨过停局的那条仍属于上一局（真后端里它用的是上一局的着色器与设备对象）
    if (bg) {
        int k = g_bg_entered++;
        if (k < MAXP) g_entered_prim[k] = d->prim;
        pthread_cond_broadcast(&g_bcv);
        while (k < MAXP && g_gate[k] == GATE_HOLD) pthread_cond_wait(&g_bcv, &g_bmu);
        g_bg_builds++;
    }
    else g_fg_builds++;
    struct fpipe *p = NULL;
    for (int i = 0; i < g_np && !p; i++) if (g_p[i].session == sess && same_desc(&g_p[i].d, d)) p = &g_p[i];
    if (!p && g_np < MAXP) { p = &g_p[g_np++]; p->d = *d; p->session = sess; }
    pthread_mutex_unlock(&g_bmu);
    *out = p ? &p->s : NULL;
    return (nvn_gpu_rc){p ? NVN_GPU_OK : NVN_GPU_E_OOM};
}
int nvn_gpu_pipe_lookup(const nvn_gpu_pipe_desc *d, nvn_gpu_pipe *out) {
    pthread_mutex_lock(&g_bmu);
    struct fpipe *p = NULL;
    for (int i = 0; i < g_np && !p; i++) if (g_p[i].session == g_session && same_desc(&g_p[i].d, d)) p = &g_p[i];
    pthread_mutex_unlock(&g_bmu);
    if (out) *out = p ? &p->s : NULL;
    return p != NULL;
}
static const struct fpipe *g_last_set; static int g_bad_draw;   // 画下去的这一笔用的管线不是为它的图元建的 / 是上一局的
void nvn_gpu_set_pipe(nvn_gpu_cmd c, nvn_gpu_pipe p) { g_last_set = (const struct fpipe *)p; fixture_set_pipe(c, p); }
void nvn_gpu_draw(nvn_gpu_cmd c, const nvn_gpu_draw_args *a) {
    if (!g_last_set || g_last_set->session != g_session || g_last_set->d.prim != a->prim) g_bad_draw++;
    fixture_draw(c, a);
}

// ---------- 程序借用替身：只认当前程序的身份 ----------
static int g_borrows, g_returns;
int rp_shader_prog_borrow(const uint8_t identity[32], const struct rp_prog **out) {
    if (memcmp(identity, g_fprog.identity, 32)) { *out = NULL; return 0; }
    __atomic_fetch_add(&g_borrows, 1, __ATOMIC_RELAXED); *out = &g_fprog; return 1;
}
// This fixture's published shader is fixed for point, line, and triangle draws.
int rp_shader_preview_borrow(const struct rp_state *state, const struct rp_shader_req *q,
                             const p_set_rt *targets, const struct rp_prog **out) {
    if (state == &rp_S || !q || !targets || q->rt_count != targets->n) return 0;
    for (int i = 0; i < targets->n; ++i) {
        unsigned format = targets->has_cview[i] && targets->cview[i].set_format ? targets->cview[i].format :
                          targets->color[i] ? (unsigned)targets->color[i]->d.format : 0;
        if (q->rt_format[i] != format) return 0;
    }
    if (g_preview_ledger && q->prim == 3) return 0;  // No published module at preview time.
    int borrowed = rp_shader_prog_borrow(g_fprog.identity, out);
    if (borrowed && g_preview_ledger && q->prim == 1) {
        // The bound module changes after prediction, before replay. Both handles
        // are live; real draw must still bind its own complete logical descriptor.
        static struct rp_prog alternate;
        alternate = g_fprog;
        alternate.sh[1] = &g_variant_fs;
        *out = &alternate;
    }
    return borrowed;
}
void rp_shader_prog_return(const uint8_t identity[32]) { (void)identity; __atomic_fetch_add(&g_returns, 1, __ATOMIC_RELAXED); }

// ---------- 一帧：清目标（可选）→ 可选绑 SSBO / 开 TF → 若干笔绘制；返回这次提交的墙钟（毫秒） ----------
enum { F_CLEAR = 1, F_SSBO = 2, F_TF = 4 };
static int prim_count(int prim) { return prim == 0 ? 1 : (prim == 1 || prim == 3) ? 2 : 3; }
static double run_frame(uint64_t frame, int flags, const int *prims, int n) {
    nvn_be_set_frame(frame);
    stream s = {0}; q_env(&s);
    memset(g_fprog.identity, 0, sizeof g_fprog.identity); g_fprog.identity[0] = 0x5a; g_fprog.identity[31] = 0xa5;   // 有内容身份才走异步
    if (flags & F_CLEAR) { p_clear_color *cc = put(&s, OP_CLEAR_COLOR, sizeof *cc); cc->index = 0; cc->mask = 0xf; cc->rgba[3] = 1; }
    if (flags & F_SSBO) { p_bind_buf *b = put(&s, OP_BIND_SSBO, sizeof *b); b->stage = 1; b->index = 0; b->addr = 0x10000; b->size = 64; }
    if (flags & F_TF) { p_tf_state *t = put(&s, OP_TF_STATE, sizeof *t); t->what = 0; }
    for (int i = 0; i < n; i++) { p_draw *d = put(&s, OP_DRAW, sizeof *d); d->prim = (uint32_t)prims[i]; d->count = (uint32_t)prim_count(prims[i]); d->instances = 1; }
    end(&s);
    const uint64_t t0 = now_ns(); submit1(&s); const double ms = (double)(now_ns() - t0) / 1e6;
    fake_complete(NVN_GPU_DONE_OK);
    return ms;
}
static const int TRI[] = {4};
// 后台建完第 k 次（从 0 数）为止：按事件等，不设墙钟上限（挂死交门禁分组超时）
static int wait_bg_built(int k) { for (;;) { pthread_mutex_lock(&g_bmu); int b = g_bg_builds; pthread_mutex_unlock(&g_bmu); if (b > k) return 1; sleep_ms(1); } }
// 放闸后等结果真发布进待取表（需求模块 published 涨过放闸前的值）再画下一帧：后台建好（g_bg_builds）在发布之前，
//   中间若下一帧先到，那笔管线还挂着「卡住」标记，同管线直接跳过（0 ms），用例 6 就红在「建好后照画」。
//   一台测试主机上 16 路并跑：只等建好 80 次红 16 次（全在 :212，现场 gdraws=0、第 2 帧 0 ms、built=1）；等发布 128 次全绿。
static uint64_t demand_published(void) { struct nvn_pipe_demand_stats st; nvn_vk_pipe_demand_stats(&st); return st.published; }
static int open_and_wait_published(int k) {
    const uint64_t p0 = demand_published();
    gate_open(k);
    if (!wait_bg_built(k)) return 0;
    while (demand_published() <= p0) sleep_ms(1);   // 按事件等发布，不设墙钟上限
    return 1;
}
// 等待超时次数（需求模块：一笔按上限等、到点没建好 = 1 次）。「第二笔不再等」「不按首用等」按这个计数判，不量墙钟
static uint64_t demand_timeouts(void) { struct nvn_pipe_demand_stats st; nvn_vk_pipe_demand_stats(&st); return st.timeouts; }
// 定时放闸：ms 毫秒后放第 k 次
struct rel { int k; unsigned ms; };
static void *rel_main(void *a) { struct rel *r = a; sleep_ms(r->ms); gate_open(r->k); return NULL; }
static pthread_t release_after(struct rel *r) { pthread_t t; pthread_create(&t, NULL, rel_main, r); return t; }
static void session_begin(void) {
    pass_fresh(); g_gdraws = 0; g_bad_draw = 0; g_last_set = NULL; gate_reset();
    pthread_mutex_lock(&g_bmu); g_session++; pthread_mutex_unlock(&g_bmu);
    nvn_vk_pipe_demand_start();
    CHECK(nvn_vk_pipe_demand_worker_count() == (g_preview_mode == 2 && !g_pipe_serial ? 2 : 1));   // 前提：本局后台 worker 真起来了（没起来时被测的笔会走前台同步建，后面的断言全错位）
}
// 停局 + 放开所有闸 + 按事件等旧 worker 真退出：产品的 stop 只有界等 worker（卡在闸里的那条要等放闸后才退出），
//   不等它退出就进下一个用例，下一局 start 会因旧 worker 还在跑而不启动（负载高时 11-21 车道偶发红在用例 6）
static void session_end(void) {
    nvn_vk_pipe_demand_stop(); for (int k = 0; k < MAXP; k++) gate_open(k);
    while (!nvn_vk_pipe_demand_quiescent()) sleep_ms(1);
}
// 目标先画两帧（三角形，后台建、闸开着）：第 3 帧起这张目标「近两帧画过」
static void steady_target(void) {
    CHECK(run_frame(1, F_CLEAR, TRI, 1) >= 0 && g_gdraws == 1);
    CHECK(run_frame(2, F_CLEAR, TRI, 1) >= 0 && g_gdraws == 2);
}
static int g_case_fail;
#define CASE_BEGIN() int f0_ = g_fail
#define CASE_END(name) do { printf("%s %s\n", g_fail == f0_ ? "通" : "【红】", name); if (g_fail != f0_) g_case_fail++; } while (0)

// 1) 可跳的笔（目标本帧清过、近两帧画过、不写 storage）：后台还没建好 → 等到单项上限就跳，不画；同一管线再来一笔：late 项标，直接跳不再等。
//    闸放开、建好之后：下一帧画出来，用的是后台为它建的那条（提交线程没自己建）。
static void c_steady_skip(void) {
    CASE_BEGIN(); session_begin(); steady_target();
    const int k = bg_entered(); gate_hold(k);
    const int pts2[] = {0, 0};
    const uint64_t to0 = demand_timeouts();
    const double ms = run_frame(3, F_CLEAR, pts2, 2);
    CHECK(g_gdraws == 2);                                         // 两笔都跳了
    CHECK(ms >= g_item_ms - 2);                                   // 第一笔等满单项上限（下界：负载只会更长）
    CHECK(demand_timeouts() == to0 + 1);                          // 第二笔 late、不再等：只有第一笔那一次超时
    CHECK(open_and_wait_published(k));
    const int fg0 = g_fg_builds;
    const int pts1[] = {0};
    run_frame(4, F_CLEAR, pts1, 1);
    CHECK(g_gdraws == 3 && g_bad_draw == 0 && g_fg_builds == fg0);
    session_end(); CASE_END("可跳的笔：等满单项上限后跳过、late 后同管线直接跳、建好后下一帧照画");
}
// 2) 目标第一帧（没有近两帧画过的证据）：不可跳，一直等到后台建好才画（等的时长 ≥ 放闸时刻）。
static void c_first_frame_waits(void) {
    CASE_BEGIN(); session_begin();
    const int k = bg_entered(); gate_hold(k);
    struct rel r = {k, 60}; pthread_t t = release_after(&r);
    const double ms = run_frame(1, F_CLEAR, TRI, 1);
    pthread_join(t, NULL);
    CHECK(g_gdraws == 1 && g_bad_draw == 0);
    CHECK(ms >= 55);
    session_end(); CASE_END("首帧目标：不跳，等到建好再画");
}
// 3) 绑了存储缓冲（可能写 storage）：目标虽然满足清过 + 近两帧画过，也不可跳，等到建好才画。
static void c_ssbo_waits(void) {
    CASE_BEGIN(); session_begin(); steady_target();
    const int k = bg_entered(); gate_hold(k);
    struct rel r = {k, 60}; pthread_t t = release_after(&r);
    const int pts1[] = {0};
    const double ms = run_frame(3, F_CLEAR | F_SSBO, pts1, 1);
    pthread_join(t, NULL);
    CHECK(g_gdraws == 3 && g_bad_draw == 0);
    CHECK(ms >= 55);
    session_end(); CASE_END("绑了 SSBO：不跳，等到建好再画");
}
// 4) 开着变换反馈：不能算成「首用跳过」。新层整笔按未接 transform_feedback_active 具名拒画（在取管线之前），不进后台建、不计首用跳过。
static void c_tf_not_fu_skip(void) {
    CASE_BEGIN(); session_begin(); steady_target();
    const int k = bg_entered(); gate_hold(k);
    const uint64_t tf0 = nvn_unimpl_count("draw", "transform_feedback_active");
    const int pts1[] = {0};
    const uint64_t to0 = demand_timeouts();
    run_frame(3, F_CLEAR | F_TF, pts1, 1);
    CHECK(g_gdraws == 2 && nvn_unimpl_count("draw", "transform_feedback_active") == tf0 + 1);
    CHECK(bg_entered() == k && demand_timeouts() == to0);        // 没交后台建，也没按首用等（一次等待超时都没有）
    { stream e = {0}; p_tf_state *tt = put(&e, OP_TF_STATE, sizeof *tt); tt->what = 1; end(&e); submit1(&e); fake_complete(NVN_GPU_DONE_OK); }
    session_end(); CASE_END("开着 TF：按未接具名拒画，不算首用跳过、不交后台建");
}
// 5) 帧预算按单调钟扣：同一帧里 5 条不同的新管线都可跳；单项上限 item，预算 frame。
//    期望：这一帧等待合计不超过帧预算（加一个时钟粒度的余量），5 笔都跳；下一帧预算重置，没打项标（预算裁短的）那条又能等满单项上限。
static void c_frame_budget(void) {
    CASE_BEGIN(); session_begin(); steady_target();
    { const int b = bg_entered(); for (int k = b; k < b + 8; k++) gate_hold(k); }
    const int five[] = {0, 1, 3, 5, 6};
    const uint64_t to0 = demand_timeouts();
    const double ms = run_frame(3, F_CLEAR, five, 5);
    CHECK(g_gdraws == 2);
    CHECK(ms >= g_frame_ms - 3);                                  // 5 笔各可等 item、合计超过预算：预算一定用满（下界）
    // 预算 frame = 100、单项 item = 30：至多前 4 笔真等（30 + 30 + 30 + 剩下的 10），第 5 笔没预算不等；预算失效时 5 笔都等 = 5 次。
    //   负载高时单笔等得更久、预算更早用完，超时只会更少，所以判「≤ 4」
    CHECK(demand_timeouts() - to0 <= 4);
    const int last[] = {6};
    const uint64_t to1 = demand_timeouts();
    const double ms2 = run_frame(4, F_CLEAR, last, 1);           // 第 5 条在上一帧是「预算用完」跳的，不打 late：新一帧照常等满单项上限
    CHECK(g_gdraws == 2 && ms2 >= g_item_ms - 2 && demand_timeouts() == to1 + 1);
    session_end(); CASE_END("帧预算：单调钟扣、用完即跳、下一帧重置");
}
// 6) 不可跳的笔按 unsafe 上限等，等满就跳并打 stuck；同管线再来一笔（同样不可跳）立即跳；放闸建好后下一帧画出来。
static void c_stuck_cap(void) {
    CASE_BEGIN(); session_begin();
    const int k = bg_entered(); gate_hold(k);
    const int tri2[] = {4, 4};
    const uint64_t to0 = demand_timeouts();
    const double ms = run_frame(1, F_CLEAR, tri2, 2);
    CHECK(g_gdraws == 0);
    CHECK(ms >= g_unsafe_ms - 3);                                 // 第一笔等满上限（下界）
    CHECK(demand_timeouts() == to0 + 1);                          // 第二笔 stuck、不再等：只有第一笔那一次超时
    CHECK(open_and_wait_published(k));
    run_frame(2, F_CLEAR, TRI, 1);
    CHECK(g_gdraws == 1 && g_bad_draw == 0);
    session_end(); CASE_END("不可跳的笔：等满 unsafe 上限后跳过、stuck 后同管线直接跳、建好后照画");
}
// 7) 停局时在途构建超出有界等待：旧 worker 保持归属，不能启动下一局 worker；旧线程退出后才允许重启。
static void c_stop_discards(void) {
    CASE_BEGIN(); session_begin();
    const int k0 = bg_entered(); gate_hold(k0);
    run_frame(1, F_CLEAR, TRI, 1);
    CHECK(g_gdraws == 0);
    nvn_vk_pipe_demand_stop();
    CHECK(!nvn_vk_pipe_demand_quiescent());                        // 超时仍保留旧的可 join worker
    CHECK(nvn_vk_pipe_demand_worker_count() == 1);
    nvn_vk_pipe_demand_start();
    CHECK(nvn_vk_pipe_demand_worker_count() == 1);                  // 不创建重叠 worker
    CHECK(bg_entered() == k0 + 1);
    gate_open(k0);
    while (!nvn_vk_pipe_demand_quiescent()) sleep_ms(1);            // 按事件等旧 worker 退出，不设墙钟上限
    CHECK(nvn_vk_pipe_demand_worker_count() == 0);
    pass_fresh(); g_gdraws = 0; g_bad_draw = 0; g_last_set = NULL;
    pthread_mutex_lock(&g_bmu); g_session++; pthread_mutex_unlock(&g_bmu);
    nvn_vk_pipe_demand_start();
    run_frame(1, F_CLEAR, TRI, 1);
    CHECK(g_gdraws == 1 && g_bad_draw == 0);
    CHECK(bg_entered() == k0 + 2);                                 // 旧 worker 退出后才构建新一代
    session_end(); CASE_END("停局：旧 worker 未退出前不重启，回收后下一局再建");
}
// 8)（unbounded 组：fu_unsafe_ms = 0 = 不设限）不可跳的笔一直等到建好再画，不按某个分片超时跳过。
static void c_unbounded(void) {
    CASE_BEGIN(); session_begin();
    const int k = bg_entered(); gate_hold(k);
    struct rel r = {k, 400}; pthread_t t = release_after(&r);
    const double ms = run_frame(1, F_CLEAR, TRI, 1);
    pthread_join(t, NULL);
    CHECK(g_gdraws == 1 && g_bad_draw == 0);
    CHECK(ms >= 395);
    session_end(); CASE_END("unsafe 上限 0（不设限）：一直等到建好再画");
}

// A published program is reused across submissions. The new submission changes
// only topology. Both PSOs are cold, and diagnostic mode must leave their
// creation until replay reaches the corresponding draw.
static void c_preview_window(void) {
    session_begin();
    stream seed = {0};
    q_env(&seed);
    g_fprog.identity[0] = 0x5a;
    q_draw(&seed);
    end(&seed);
    nvn_be_set_frame(1);
    nvn_be_sub_begin();
    nvn_be_exec(seed.b);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_present_set_surface(&g_fake_surf, 60);
    nvn_be_present(&g_qrt, 1.0 / 60, NULL);

    stream list = {0};
    const int normal[] = {0, 1, 0}, diagnostic[] = {0, 0, 1, 3};
    const int *prims = g_preview_ledger ? diagnostic : normal;
    const int count = g_preview_ledger ? 4 : g_preview_mode == 2 ? 3 : 2;
    const int parallel = g_preview_mode == 2 && !g_pipe_serial;
    for (int i = 0; i < count; ++i) {
        p_draw *draw = put(&list, OP_DRAW, sizeof *draw);
        draw->prim = (uint32_t)prims[i];
        draw->count = (uint32_t)prim_count(prims[i]);
        draw->instances = 1;
    }
    end(&list);
    uint64_t handle = (uintptr_t)list.b;
    nvn_be_set_frame(2);
    nvn_be_sub_begin();
    const int before = bg_entered();
    struct nvn_pipe_demand_stats prior, scanned;
    nvn_vk_pipe_demand_stats(&prior);
    if (parallel) {
        gate_hold(before);
        gate_hold(before + 1);
    }
    nvn_be_sub_index(&handle, 1);
    nvn_vk_pipe_demand_stats(&scanned);
    CHECK(g_gdraws == 1);
    if (parallel) {
        // Both distinct builds must enter while their gates are held and before real replay.
        // The duplicate point draw must join the pending request.
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 2;
        pthread_mutex_lock(&g_bmu);
        while (g_bg_entered < before + 2) {
            if (pthread_cond_timedwait(&g_bcv, &g_bmu, &deadline)) break;
        }
        int entered = g_bg_entered - before;
        int finished = g_bg_builds - before;
        pthread_mutex_unlock(&g_bmu);
        printf("preview overlap: distinct entered=%d finished=%d enqueued=%llu\n",
               entered, finished, (unsigned long long)(scanned.kicked - prior.kicked));
        CHECK(entered == 2 && finished == 0 && scanned.kicked == prior.kicked + 2);
        gate_open(before + 1);
        gate_open(before);
    } else CHECK(scanned.kicked == prior.kicked && before == bg_entered());
    nvn_be_exec(list.b);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    CHECK(g_bad_draw == 0 && g_gdraws == count + 1 && g_bg_builds == (g_preview_ledger ? 4 : 3) && g_fg_builds == 0);

    CHECK(g_preview_lines == 0);
    sleep_ms(5010);  // Public present diagnostics flush in five-second windows.
    nvn_be_present(&g_qrt, 1.0 / 60, NULL);
    printf("pipe-lookahead mode=%d builds=%d draws=%d summary=%s\n",
           g_preview_mode, g_bg_builds, g_gdraws, g_preview_summary);
    if (g_preview_ledger) {
        CHECK(g_preview_lines == 1 && strstr(g_preview_summary, "matched=2 ") &&
              strstr(g_preview_summary, "wrong=1 ") && strstr(g_preview_summary, "missed=1 "));
        CHECK(strstr(g_preview_summary, "submit=") && strstr(g_preview_summary, "draw=3 ") &&
              strstr(g_preview_summary, "key=") && strstr(g_preview_summary, "identity="));
        CHECK(strstr(g_preview_summary, "unpub=1"));
    } else if (g_preview_mode) {
        CHECK(g_preview_lines == 1 && strstr(g_preview_summary, count == 2 ? "matched=2 " : "matched=3 ") &&
              strstr(g_preview_summary, "wrong=0 "));
    } else CHECK(g_preview_lines == 0);
    rp_present_set_surface(NULL, 0);
    session_end();
}

// Each list owns its compact SetRenderTargets snapshots until replay finishes.
// The preview sees every list before the first real draw.
static void c_preview_attachments(void) {
    session_begin();
    stream seed = {0};
    q_env(&seed);
    g_fprog.identity[0] = 0x5a;
    // Seed a published CS with a writable SSBO. Only actual replay may bind it.
    prog_t cs = {.magic = MAGIC('P','R','O','G'), .serial = 913, .nstage = 1};
    g_snap_prog = &cs;
    g_snap_ok = 1;
    memset(g_snap_stage, 0xff, sizeof g_snap_stage);
    g_snap_stage[0] = 5;
    g_snap_keys[0][0] = 0xa7;
    p_bind_program_id *cs_bind = put(&seed, OP_BIND_PROGRAM, sizeof *cs_bind);
    *cs_bind = (p_bind_program_id){.prog = &cs, .serial = cs.serial, .stages = 1u << 5};
    g_cprog = (struct rp_prog){.is_compute = 1};
    g_cprog.sh[0] = &g_fsh[0];
    g_cprog.identity[0] = 0xa7;
    g_cprog.nent[0] = 1;
    g_cprog.ent[0][0] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_SSBO, .src_kind = NVN_RB_SBUFP,
        .access = NVN_GPU_ACC_RW, .count = 1};
    nvn_be_pool_add(g_pmem, sizeof g_pmem);
    q_draw(&seed); end(&seed);
    nvn_be_set_frame(1); nvn_be_sub_begin(); nvn_be_exec(seed.b); nvn_be_sub_commit();
    CHECK(rp_S.cser == cs.serial && (rp_S.skey_ok & (1u << 5)) && rp_S.skey[5][0] == 0xa7);
    fake_complete(NVN_GPU_DONE_OK);
    rp_present_set_surface(&g_fake_surf, 60);
    nvn_be_present(&g_qrt, 1.0 / 60, NULL);

    tex_t color = mk_tex(92, 0x40000, NVN_FORMAT_RGBA16F, 64, 36, 1, 0);
    tex_t ds = mk_tex(93, 0x80000, NVN_FORMAT_DEPTH24_STENCIL8, 64, 36, 1, 0);
    const tex_t *mrt[] = {&g_qrt, NULL, &color};
    enum { MRT_DS, MASKED, DEPTH_ONLY, IDLE_DS, DEFERRED, SCAN_STOP, COUNT };
    NVNbufferRange deferred_range = {0};
    stream lists[COUNT] = {0};
    // An unknown record ends its list in real replay. The following handle still
    // draws, but the preview must not predict across the unknown state change.
    stream unknown = {0};
    put(&unknown, OP_NVN2_END_ + 1u, 0);
    end(&unknown);
    uint64_t handles[COUNT + 1];
    for (int i = 0; i < COUNT; ++i) {
        stream *list = &lists[i];
        if (i == MRT_DS) {
            p_bind_buf *storage = put(list, OP_BIND_SSBO, sizeof *storage);
            *storage = (p_bind_buf){.stage = 5, .addr = (uintptr_t)g_pmem + PG, .size = 128};
            p_dispatch *dp = put(list, OP_DISPATCH, sizeof *dp);
            *dp = (p_dispatch){.x = 2, .y = 1, .z = 1};
            dp = put(list, OP_DISPATCH, sizeof *dp);
            *dp = (p_dispatch){.ind = (uintptr_t)g_pmem + 2 * PG};
            uint32_t *barrier = put(list, OP_BARRIER, sizeof *barrier);
            *barrier = NVN_BARRIER_ORDER_PRIMITIVES_BIT;
            p_depth_range *range = put(list, OP_DEPTH_RANGE, sizeof *range);
            *range = (p_depth_range){.n = 0.125f, .f = 0.875f};
            uint64_t *counter = put(list, OP_RESET_COUNTER, sizeof *counter);
            *counter = NVN_COUNTER_TYPE_SAMPLES_PASSED;
        }
        if (i == DEFERRED) {
            p_bind_buf *ssbo = put(list, OP_BIND_SSBO, sizeof *ssbo);
            *ssbo = (p_bind_buf){.stage = BIND_BUF_DEFER, .addr = (uintptr_t)&deferred_range};
        }
        if (i == DEPTH_ONLY) put_set_rt(list, NULL, &ds);
        else put_set_rt_n(list, mrt, 3, &ds);
        p_bind_state *binding = put(list, OP_BIND_STATE, sizeof *binding);
        binding->kind = 5;
        ds_st depth = {.dt = i != IDLE_DS, .df = NVN_DEPTH_FUNC_ALWAYS};
        memcpy(binding->bytes, &depth, sizeof depth);
        binding = put(list, OP_BIND_STATE, sizeof *binding);
        binding->kind = 2;
        chmask_st writes = {.mask = i == MASKED ? 0xf00 : 0xf0f};
        memcpy(binding->bytes, &writes, sizeof writes);
        q_draw(list); end(list);
        if (i == SCAN_STOP) handles[i] = (uintptr_t)unknown.b;
        handles[i + (i == SCAN_STOP)] = (uintptr_t)list->b;
    }
    nvn_be_set_frame(2); nvn_be_sub_begin();
    struct nvn_pipe_demand_stats before, after;
    nvn_vk_pipe_demand_stats(&before);
    const int dispatches = g_ndisp, resolves = g_cresolves;
    nvn_be_sub_index(handles, COUNT + 1);
    CHECK(g_ndisp == dispatches && g_cresolves == resolves);

    nvn_vk_pipe_demand_stats(&after);
    CHECK(after.kicked - before.kicked == (g_preview_mode == 2 ? 3u : 0u));
    for (int i = 0; i < COUNT; ++i) {
        if (i == SCAN_STOP) nvn_be_exec(unknown.b);
        nvn_be_exec(lists[i].b);
        CHECK(g_gdraws == i + 2 && !g_bad_draw && g_last_set);
        if (!g_last_set) continue;
        const nvn_gpu_pipe_desc *d = &g_last_set->d;
        CHECK(d->dfmt == NVN_FORMAT_DEPTH24_STENCIL8 && d->sfmt == NVN_FORMAT_DEPTH24_STENCIL8);
        CHECK(d->cfmt[0] == (i == DEPTH_ONLY || i == MASKED ? 0u : NVN_FORMAT_RGBA8) &&
              !d->cfmt[1] && d->cfmt[2] == (i == DEPTH_ONLY ? 0u : NVN_FORMAT_RGBA16F));
    }
    CHECK(g_ndisp == dispatches + 2 && g_disp_ind && g_disp_off == 2 * PG);
    CHECK(g_ncb == 1 && g_cb[0].cls == NVN_GPU_RES_SSBO &&
          g_cb[0].u.b.off == PG && g_cb[0].u.b.len == 128);
    nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);
    sleep_ms(5010);
    nvn_be_present(&g_qrt, 1.0 / 60, NULL);
    printf("attachment preview: %s\n", g_preview_summary);
    CHECK(g_preview_lines == 1 && strstr(g_preview_summary, "keys=3 matched=3 wrong=0 missed=3 "));
    CHECK(strstr(g_preview_summary, "depth=1") && strstr(g_preview_summary, "dyn_state=1") && strstr(g_preview_summary, "scan_stop=1"));
    char unknown_op[64];
    snprintf(unknown_op, sizeof unknown_op, "first_stop_op=%u(OP_?)", OP_NVN2_END_ + 1u);
    CHECK(strstr(g_preview_summary, "scanned_draws=5 top_stop_reason=command stop_submits=1") &&
          strstr(g_preview_summary, unknown_op));
    rp_present_set_surface(NULL, 0);
    stream truncated = {0};
    put(&truncated, OP_DISPATCH, 0);
    q_draw(&truncated); end(&truncated);
    uint64_t handle = (uintptr_t)truncated.b;
    nvn_be_set_frame(3); nvn_be_sub_begin();
    nvn_be_sub_index(&handle, 1);
    char summary[256];
    rp_pipe_scan_summary(summary, sizeof summary);
    CHECK(strstr(summary, "scanned_draws=0 top_stop_reason=record stop_submits=1"));
    nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);
    nvn_be_pool_del(g_pmem);
    g_snap_prog = NULL;
    session_end();
}

static int await_entries(int count) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 2;
    pthread_mutex_lock(&g_bmu);
    while (g_bg_entered < count && !pthread_cond_timedwait(&g_bcv, &g_bmu, &until)) {}
    int observed = g_bg_entered;
    pthread_mutex_unlock(&g_bmu);
    return observed;
}

static void c_preview_queue(void) {
    nvn_gpu_pipe_desc recipes[7] = {0};
    nvn_gpu_pipe pipe = NULL;
    session_begin();
    g_fprog.identity[0] = 0x28;
    g_fprog.sh[0] = &g_fsh[0];
    for (int i = 0; i < 7; ++i) {
        recipes[i].prim = i;
        recipes[i].st[0].sh = &g_fsh[0];
    }
    gate_hold(0);
    gate_hold(1);
    nvn_vk_pipe_demand_preview(&recipes[0], g_fprog.identity);
    nvn_vk_pipe_demand_preview(&recipes[1], g_fprog.identity);
    CHECK(await_entries(2) == 2);
    // Queue three predictions, then one new demand and one demand for a queued key.
    for (int i = 3; i <= 5; ++i) nvn_vk_pipe_demand_preview(&recipes[i], g_fprog.identity);
    CHECK(nvn_vk_pipe_demand_kick(&recipes[6], g_fprog.identity, &pipe) == NVK_DEMAND_PENDING);
    CHECK(nvn_vk_pipe_demand_kick(&recipes[5], g_fprog.identity, &pipe) == NVK_DEMAND_PENDING);
    gate_open(0);
    CHECK(await_entries(6) == 6);
    pthread_mutex_lock(&g_bmu);
    CHECK(g_entered_prim[2] == 6 && g_entered_prim[3] == 5 &&
          g_entered_prim[4] == 3 && g_entered_prim[5] == 4);
    pthread_mutex_unlock(&g_bmu);
    gate_open(1);
    session_end();

    session_begin();
    gate_hold(0);
    gate_hold(1);
    for (int i = 0; i < 3; ++i) nvn_vk_pipe_demand_preview(&recipes[i], g_fprog.identity);
    CHECK(await_entries(2) == 2);
    nvn_vk_pipe_demand_stop();
    gate_open(0);
    const uint64_t deadline = now_ns() + 2000000000ull;
    while (nvn_vk_pipe_demand_worker_count() == 2 && now_ns() < deadline) sleep_ms(1);
    CHECK(nvn_vk_pipe_demand_worker_count() == 1 && !nvn_vk_pipe_demand_quiescent());
    nvn_vk_pipe_demand_start();
    CHECK(nvn_vk_pipe_demand_worker_count() == 1);
    CHECK(nvn_vk_pipe_demand_kick(&recipes[6], g_fprog.identity, &pipe) == NVK_DEMAND_NONE);
    gate_open(1);
    session_end();
    CHECK(demand_published() == 0 && bg_entered() == 2 && g_borrows == g_returns);
    session_begin();
    CHECK(nvn_vk_pipe_demand_kick(&recipes[6], g_fprog.identity, &pipe) == NVK_DEMAND_PENDING);
    CHECK(nvn_vk_pipe_demand_wait(&recipes[6], g_fprog.identity, 2000, &pipe, NULL, 0) == 0 && pipe);
    session_end();
}

int main(int argc, char **argv) {
    g_main = pthread_self();
    const char *mode = argc > 1 ? argv[1] : "main";
    if (!strcmp(mode, "preview-attachments") || !strcmp(mode, "preview-attachments-build")) {
        g_preview_mode = !strcmp(mode, "preview-attachments") ? 1 : 2;
        g_preview_attachments = 1;
        c_preview_attachments();
    } else if (!strcmp(mode, "preview-queue")) {
        g_preview_mode = 2;
        c_preview_queue();
    } else if (!strcmp(mode, "preview-ledger")) {
        g_preview_mode = g_preview_ledger = 1;
        c_preview_window();
    } else if (!strcmp(mode, "preview-off") || !strcmp(mode, "preview-diag") ||
        !strcmp(mode, "preview-build") || !strcmp(mode, "preview-serial")) {
        g_pipe_serial = !strcmp(mode, "preview-serial");
        g_preview_mode = g_pipe_serial || !strcmp(mode, "preview-build") ? 2 : !strcmp(mode, "preview-diag");
        c_preview_window();
    } else if (!strcmp(mode, "unbounded")) { g_item_ms = 20; g_frame_ms = 100; g_unsafe_ms = 0; c_unbounded(); }
    else {
        g_item_ms = 30; g_frame_ms = 100; g_unsafe_ms = 300;
        c_steady_skip(); c_first_frame_waits(); c_ssbo_waits(); c_tf_not_fu_skip(); c_frame_budget(); c_stuck_cap(); c_stop_discards();
    }
    CHECK(g_borrows == g_returns);
    printf("nvk_pipe_async_draw（%s）：%d 项检查，%d 项红，%d 个用例红\n", mode, g_checks, g_fail, g_case_fail);
    return g_fail ? 1 : 0;
}
