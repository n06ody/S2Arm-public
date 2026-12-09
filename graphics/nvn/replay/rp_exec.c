// 回放主循环与提交（对齐 nvn_mtl.m：nvn_be_exec @14491、nvn_be_sub_begin @1171、nvn_be_sub_commit @2210、nvn_xqueue.inc xq_piece @106）。
// 一次游戏提交 = 一段后端命令 = 一个栅栏值；绘制攒在段里，不逐笔提交，CPU 不等完成。
// 「GPU 完成后才可见」的 CPU 副作用（事件值、计数器）挂在本段的完成回调里做。
#include "rp_exec.h"
#include "rp_res.h"
#include "rp_state.h"
#include "rp_res.h"
#include "nvn_unimpl.h"
#include "nvn_plat.h"
#include "nvk_sync_lag.h"   // nvk_sync_lag 的缺省只在这一处
#include "nvn_backend.h"
#include "nvn_mtl.h"   // 上沿声明（nvn_be_* 与 NVN_EV_WAIT；文件名是历史名，内容与 Metal 无关）
#include "rp_gpu_time.h"   // 逐帧 GPU 时间：各交段处经 rp_gt_commit 记帧号，完成回调的时长累计到那一帧（nvn_be_gpu_ms）
#include "rp_split.h"   // 并行回放切 chunk 规划（nvk_par_chunks 开关，缺省关）
#include "rp_rec.h"   // 录制上下文（并行录制每个 worker 一份）
#include <limits.h>
#include <stdatomic.h>
#include <stdint.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void nvn_hle_queue_enter(void *q);   // hle_nvn.c
void nvn_hle_piece_begun(void);
int s2a_guest_tick_from_host_ns(uint64_t host_ns, uint64_t *out);
#include "rp_frame_gap.h"
uint64_t s2a_guest_tick_hz(void);
uint64_t s2a_guest_tick(void);       // 运行时：游戏的系统计数器（与游戏自己读到的同一个钟）

#define OPN(x) [x] = #x
static const char *const k_op_name[OP_NVN2_END_] = {
    OPN(OP_END), OPN(OP_JUMP), OPN(OP_BEGIN), OPN(OP_CALL), OPN(OP_SIGNAL_EVENT), OPN(OP_REPORT_COUNTER), OPN(OP_COPY_B2B), OPN(OP_UPDATE_UB),
    OPN(OP_SET_RT), OPN(OP_CLEAR_COLOR), OPN(OP_CLEAR_DS), OPN(OP_VIEWPORTS), OPN(OP_SCISSOR), OPN(OP_DEPTH_RANGE),
    OPN(OP_BIND_PROGRAM), OPN(OP_BIND_STATE), OPN(OP_BIND_VATTR), OPN(OP_BIND_VSTREAM), OPN(OP_BIND_VBUF),
    OPN(OP_BIND_UBO), OPN(OP_BIND_SSBO), OPN(OP_BIND_TEX), OPN(OP_BIND_SAMP),
    OPN(OP_STENCIL), OPN(OP_POLY_OFFSET), OPN(OP_DRAW), OPN(OP_DRAW_IDX), OPN(OP_DISPATCH), OPN(OP_BARRIER),
    OPN(OP_SET_TEX_POOL), OPN(OP_SET_SAMP_POOL), OPN(OP_COPY_B2T), OPN(OP_BLEND_COLOR), OPN(OP_COPY_T2B), OPN(OP_BIND_IMG), OPN(OP_COPY_T2T),
    OPN(OP_RESET_COUNTER), OPN(OP_CLEAR_TEX), OPN(OP_CLEAR_BUF), OPN(OP_DEPTH_CLAMP), OPN(OP_RENDER_COND), OPN(OP_FENCE_SYNC),
    OPN(OP_TF_BIND), OPN(OP_TF_STATE), OPN(OP_RAST_DISCARD), OPN(OP_VP_SWIZZLE), OPN(OP_BIND_TEX1), OPN(OP_PRIM_RESTART), OPN(OP_SET_PATCH_SIZE),
    OPN(OP_DRAW_TEX), OPN(OP_WAIT_SYNC), OPN(OP_ALPHA_REF),
    OPN(OP_PUSH_CONST), OPN(OP_DLSS), OPN(OP_PUSH_CONST_PTR), OPN(OP_MULTI_DRAW),
};
#undef OPN
// 加了新命令这里就红：名字表、接线表（docs/直连_Vulkan回放接线表.tsv）、nvn_be_exec 三处同批补。
_Static_assert(OP_COUNT_ == 52 && OP_NVN2_END_ == 56, "录制命令个数变了：补 k_op_name、接线表和 nvn_be_exec");
const char *rp_op_name(uint32_t op) { return op < OP_NVN2_END_ && k_op_name[op] ? k_op_name[op] : "OP_?"; }

// ---------- 提交 ----------
// 固定地址的段属结果：mid 回调不能碰仍会 realloc 的 post 表。最后一段回调后统一回收。
struct ts_segment { struct ts_segment *next; uint32_t count; nvn_gpu_timestamp_result values[NVN_GPU_TIMESTAMP_SLOTS]; };
struct post { volatile uint32_t *val; uint32_t mode, v; uint64_t report; uint32_t type; struct ts_segment *ts; uint32_t slot; uint8_t dev, tracked; };   // dev：ts 里是设备钟（报告时刻真先后）。完成后写事件值（mode 0 写 / 1 加）；report 非 0 = 计数器报告的写回地址
struct occ_ev { uint32_t pos; uint32_t report; uint64_t addr; };   // 遮挡计数的事件：发生时本段已经开过 pos 个槽；report 0 = 复位、1 = 报告（写回 addr）
struct gw_ev { uint64_t pool_key, id, readback_plus_one; };   // 本段里 GPU 写进池的一段（rp_buf_gpu_write_note 的登记）
struct sub { struct ts_segment *ts_head, *ts_current; uint32_t refs; /* 录制者/末段回调持一引用，每个 mid 回调另持一引用。 */
             struct post *p; int n, cap, nfx; /* nfx：p 里时间戳报告以外的条数 */ uint64_t t_commit, frame; struct occ_ev *oe; int noe, oecap; uint64_t fence; struct gw_ev *gw; int ngw, gwcap; uint64_t readback_bytes;
    unsigned idle_cuts;   // 本次客体提交已用的空闲早交次数，随 sub 分配清零
    uint64_t *oc; uint32_t noc, occ_base; int gw_incomplete;   // oc：中途交过段的提交，各段的遮挡槽结果按整次提交的槽号攒在这里（没拆过为 NULL）；occ_base：最后一段的第一个槽号
    struct sub_cb { void (*fn)(void *arg, int ok); void *arg; } *cb; int ncb, cbcap; int cb_ok; };   // cb：整次提交做完后要跑的回调（rp_sub_defer）；cb_ok：提交成功（sub_done 记）
// 分时读数（上屏那边每 5 秒取走一次清零）：一次队列提交里回放花的、交给后端花的、游戏等围栏花的、段从提交到完成隔了多久
// 回放层只从这里取时刻。宿主单测（android/tests/replay_exec_time_test.c）把本文件整个编进测试 TU 时先定义
// S2A_RP_EXEC_TEST_CLOCK，换成测试可控的虚拟钟（否则「一帧回放花了多久」没有手算得出的期望值）；
// 生产构建不带这个宏，走的就是下面那行 CLOCK_MONOTONIC，行为与开销都不变。
#ifdef S2A_RP_EXEC_TEST_CLOCK
uint64_t s2a_rp_test_clock_ns(void);   // 测试提供
static uint64_t now_ns(void) { return s2a_rp_test_clock_ns(); }
#else
static uint64_t now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
#endif
// 三条时间线（每帧：游戏线程 CPU / GPU 执行 / 谁等谁）用：本线程 CPU 时间
static uint64_t thr_cpu_ns(void) { struct timespec ts; return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) ? 0 : (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static _Atomic long g_sub_tid;   // 最近一次提交所在线程（上屏处比对是不是同一条线程）
long rp_sub_tid(void) { return atomic_load_explicit(&g_sub_tid, memory_order_relaxed); }
static uint64_t g_pf[RP_PERF_N];
// 回放主线程省两样（开关 nvk_hot_cheap，缺省 0，每 4096 次重读，可局内切；真机取样 f2c-prof5 回放线程：rp_perf_add 自身 4.4–5.5%、
//   线程局部变量经 TLS 描述符解析约 2%）：主线程 = 第一个进 exec_list 的线程，认定后不再换；只有它走下面两条近路，别的线程照旧。
//   ① 分时计数：主线程记进单写者的累计数组 g_pf_own（读加写，不用原子加；只有它写，不丢），取数时按差值并进去。
//   ② 池查找备忘（rp_entry.c）：主线程用一份普通全局的备忘，不经 _Thread_local（动态装载的库里每次取址都要调 TLS 描述符解析函数）。
static uint64_t g_pf_own[RP_PERF_N], g_pf_own_last[RP_PERF_N];   // 主线程累计（只增不清）/ 上次取数时读到的值（只在取数线程上动）
static pthread_t g_hot_owner; static int g_hot_state;     // 0 没认定 / 1 正在认定 / 2 已认定
static int g_hot_mode = -1; static unsigned g_hot_k;
// 每 4096 次重读一次开关。抽样计数用普通读写、不用原子加：rp_perf_add / 取视图计数每次都先过这里，多条线程抢一条原子加，
//   鸿蒙剖析里这一条指令约占回放线程 4.4%（f2c-prof7）。丢几次计数只让重读早晚几次，不影响对错。
static int hot_mode(void) {
    const unsigned k = __atomic_load_n(&g_hot_k, __ATOMIC_RELAXED); __atomic_store_n(&g_hot_k, k + 1, __ATOMIC_RELAXED);
    if (g_hot_mode < 0 || !(k & 4095)) g_hot_mode = nvn_plat_flag("nvk_hot_cheap", 0) != 0;
    return g_hot_mode;
}
void rp_hot_test_reset(void) { g_hot_mode = -1; }   // 用例：换档后立刻重读
static void hot_claim(void);
void rp_hot_test_claim(void) { hot_claim(); }      // 用例：认定当前线程为主线程（生产里由 exec_list 认定）
int rp_hot_own(void) { return hot_mode() && __atomic_load_n(&g_hot_state, __ATOMIC_ACQUIRE) == 2 && pthread_equal(pthread_self(), g_hot_owner); }
static void hot_claim(void) {
    int z = 0;
    if (__atomic_load_n(&g_hot_state, __ATOMIC_RELAXED) || !hot_mode() || !__atomic_compare_exchange_n(&g_hot_state, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    g_hot_owner = pthread_self(); __atomic_store_n(&g_hot_state, 2, __ATOMIC_RELEASE);
}
void rp_perf_take(uint64_t out[RP_PERF_N]) {
    for (int i = 0; i < RP_PERF_N; i++) {
        const uint64_t own = __atomic_load_n(&g_pf_own[i], __ATOMIC_RELAXED);
        out[i] = __atomic_exchange_n(&g_pf[i], 0, __ATOMIC_ACQ_REL) + (own - g_pf_own_last[i]); g_pf_own_last[i] = own;
    }
}
static void pf_add(int i, uint64_t v) {
    if (rp_hot_own()) __atomic_store_n(&g_pf_own[i], __atomic_load_n(&g_pf_own[i], __ATOMIC_RELAXED) + v, __ATOMIC_RELAXED);   // 单写者：读加写不丢
    else __atomic_fetch_add(&g_pf[i], v, __ATOMIC_RELAXED);
}

// ---------- 逐帧分项账（长帧归因，开关 nvk_hitch_log） ----------
// 5 秒窗口的 g_pf 混了多帧，回答不了「这一帧的 227 毫秒花在哪」。这里另起一组只在帧边界由 [上屏] 取走的计数器，
// 累计点就是 rp_perf_add 的同一批（见 fr_slot_of：绘制的九步 + 派发）。
// 只投影「每笔绘制的每一步已经各记一次」的那几项，不在 OP_CALL 递归 / 通道 / 收尾这些嵌套层再做汇总——
// 子步骤的时间已经记在各自的项里，再汇总一次就是重复统计（与 W1 帧级回放耗时同一条规矩）。
// 开关是 nvk_hitch_log（与长帧行同一个值，进程内缓存一次）：关着时每次 rp_perf_add 只多一次缓存判断，
// 不取时刻、不分配、不写。
static uint64_t g_fr_perf[RP_FR_N];
static int g_fr_perf_state = -1;   // -1 = 开关还没读；0 = 关；1 = 开
static int fr_perf_on(void) {
    if (g_fr_perf_state < 0) g_fr_perf_state = nvn_plat_flag("nvk_hitch_log", 0) != 0;
    return g_fr_perf_state;
}
int rp_fr_perf_on(void) { return fr_perf_on(); }
void rp_fr_perf_take(uint64_t out[RP_FR_N]) {
    for (int i = 0; i < RP_FR_N; i++) out[i] = __atomic_exchange_n(&g_fr_perf[i], 0, __ATOMIC_RELAXED);
}
// RP_PERF_* → 帧级分项：只挑长帧行要的几项；返回 -1 = 这一项不进逐帧账。
static int fr_slot_of(int i) {
    switch (i) {
        case RP_PERF_D_PROG: return RP_FR_PROG;   // 取程序
        case RP_PERF_D_PROG_N: return RP_FR_PROG_N;   // 取程序步进过的笔数
        case RP_PERF_TEX_DESW_NS: return RP_FR_TEX_DESW_NS;   // CPU 解排
        case RP_PERF_D_PREP: return RP_FR_PREP;   // 顶点流与索引
        case RP_PERF_D_TEX: return RP_FR_TEX;     // 取贴图视图
        case RP_PERF_D_PASS: return RP_FR_PASS;   // 开通道
        case RP_PERF_D_PIPE: return RP_FR_PIPE;   // 取管线（后端取与设 / 管线缓存写盘嵌套在里面）
        case RP_PERF_D_PGET: return RP_FR_PGET;   //   其中后端取管线 + 设管线：只细分显示，不进合计
        case RP_PERF_D_DYN: return RP_FR_DYN;     // 动态状态与顶点缓冲
        case RP_PERF_D_BIND: return RP_FR_BIND;   // 绑定
        case RP_PERF_D_DRAW: return RP_FR_DRAW;   // 后端绘制
        case RP_PERF_D_TAIL: return RP_FR_TAIL;   // 收尾
        case RP_PERF_DISP_TOT_NS: return RP_FR_DISP;   // 一次计算派发的整段（不在绘制各步里）
        default: return -1;
    }
}
// 逐帧分项的唯一投影点：rp_perf_add 的累计点本来就是「每笔绘制的每一步各记一次」，
// 这里不取时刻、不做任何汇总，只把同一个数抄进帧级槽；
// 嵌套层（OP_CALL / 通道 / 收尾）不在这里重算——子步骤已经各记一次，再汇总就是重复统计。
static void fr_perf_project(int i, uint64_t v) {
    if (!fr_perf_on()) return;   // 开关关着：一次缓存判断，之后什么也不做
    int k = fr_slot_of(i);
    if (k >= 0) __atomic_fetch_add(&g_fr_perf[k], v, __ATOMIC_RELAXED);
}
// 逐帧帧日志的 fence 字段（nvn_vk_frame_log.c，#1501 D①）：每次同步等待 / Finish 等待记一次，口径同 RP_PERF_WAIT_N + RP_PERF_WAIT_FIN_N
//   （含「进等待时已完成」与放行的那几次）。弱引用：宿主单测 / 鸿蒙不链帧日志。开关关着时函数里只判一次缓存标志。
// 弱链接[replay]：nvn_vk_frame_log_fence_wait
// 弱链接[replay]：nvn_plat_safepoint_quiesce
// 弱链接[replay]：s2a_trace_begin
// 弱链接[replay]：s2a_trace_end
// 弱链接[replay]：s2a_trace_count
void nvn_vk_frame_log_fence_wait(uint64_t wait_ns) __attribute__((weak));
static void fl_fence(uint64_t ns) { if (nvn_vk_frame_log_fence_wait) nvn_vk_frame_log_fence_wait(ns); }
void rp_perf_add(int i, uint64_t v) { pf_add(i, v); fr_perf_project(i, v); }   // 5 秒窗口 + 帧级分项（后者只在 nvk_hitch_log 打开时记）
// GPU 忙时估算：每段完成时按完成顺序累计「显卡真正在跑」的区间（判 GPU 到底忙多久、是不是墙）。
// busy += done_i - max(commit_i, done_{i-1})（第一段：done_0 - commit_0）。commit 在提交前取，done 在完成回调里取；
// 完成回调线程与提交线程都碰 g_busy_last_done，用一把锁串起来（每段一次，量级可忽略）。
static pthread_mutex_t g_busy_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_busy_last_done;   // 上一段的完成时刻（按完成顺序；只在 g_busy_mu 里动）
static uint64_t g_busy_total, g_busy_pre_total;   // 同口径的累计值，不清零（rp_gpu_busy_total_ns）：提交自己的段 / 前置段
static void busy_done(uint64_t commit, uint64_t done, int pre) {   // pre：前置段（资源同步的传输），另记一份
    if (!commit || done <= commit) return;   // 没记到提交时刻 / 时钟异常：这一段不计
    pthread_mutex_lock(&g_busy_mu);
    uint64_t start = commit > g_busy_last_done ? commit : g_busy_last_done, busy = done > start ? done - start : 0;
    if (done > g_busy_last_done) g_busy_last_done = done;
    pthread_mutex_unlock(&g_busy_mu);
    if (busy) { pf_add(RP_PERF_GPU_BUSY_NS, busy); __atomic_fetch_add(pre ? &g_busy_pre_total : &g_busy_total, busy, __ATOMIC_RELAXED); }
}
// 从进程开始累计、不随 5 秒窗口清零（帧回放逐遍读差值）：*pre = 前置段（池镜像 / 贴图上传等传输），返回值 = 本次提交自己的段（主段 + 中途段）
uint64_t rp_gpu_busy_total_ns(uint64_t *pre) { if (pre) *pre = __atomic_load_n(&g_busy_pre_total, __ATOMIC_ACQUIRE); return __atomic_load_n(&g_busy_total, __ATOMIC_ACQUIRE); }
// 前置段的提交时刻：提交前分配，由完成回调 pre_done 带上、在回调里释放（失败段也恰好回调一次，见 nvn_backend.h 的提交契约）。
struct pre_note { uint64_t t_commit, frame; };
static struct rp_gap g_gap;   // 完成回调独占（完成线程按提交次序逐个调，同线程写、同线程读）
static struct pre_note *pre_note_make(void) { struct pre_note *p = malloc(sizeof *p); if (p) { p->t_commit = now_ns(); p->frame = rp_frame(); } return p; }
static void gap_done(uint64_t frame, const nvn_gpu_done *d) { if (d->time_kind == NVN_GPU_TIME_DEVICE) rp_gap_add(&g_gap, frame, d->gpu_t0, d->gpu_t1); }
static uint64_t g_bad_readback_fence;   // 后端违背借用契约时，不发布这段或之后的副作用。
static uint64_t g_done_fence;  // 已完成的最大围栏值（完成回调写，提交线程读）
static uint64_t g_occ_acc;     // 遮挡计数：自上次复位以来已完成的各槽之和（只在完成回调里动）
int s2a_nvn_render_cond(void);  // 宿主：这一款的条件渲染开没开（每款参数 render_cond）
// 录制上下文（并行录制时每个 worker 一份；缺省 = 串行路径）。边界见 rp_rec.h，定义在 rp_draw.c。
// 宏基于函数开头取的局部 `struct rp_rec *const R = rp_rec_cur;`（每个函数只解一次 __thread 指针，同 rp_draw.c）
#define g_sub      (R->sub)
#define g_cmd      (R->cmd)
#define g_pre      (R->pre)
#define g_mid      (R->mid)
#define g_split_base (R->split_base)
#define g_ret_n    (R->ret_n)
#define g_pass_cuts (R->pass_cuts)
#define g_exec_skip_defer (R->skip_defer)
static uint64_t g_sub_serial;  // 第几次提交（资源按它判断「本次提交里已经用过」）
uint64_t rp_sub_serial(void) { return g_sub_serial; }
static uint64_t g_seg_serial;  // 第几个后端段（一次提交中途交过段就不止一个）。段里的暂存内容随段回收，按它判能不能复用
uint64_t rp_seg_serial(void) { return g_seg_serial; }
static uint64_t g_fence;       // 最近一次提交的栅栏值
static uint64_t g_wait_effect_fence;   // SyncWait：包括时间戳在内，所有完成回调对游戏内存的写。
static uint64_t g_effect_fence, g_finish_prev;   // 见 nvn_be_finish_publish
// 最近 32 次带回写的提交：栅栏值（SUB_STEP 的整数倍，低 6 位空着）或上回写类别位（1 时间戳、2 事件 / 别的计数器 / 遮挡、4 显卡写缓冲）。
// 提交线程写、等待线程读：nvn_be_wait 归类真等（读数），以及本帧中间放行（mid_only_ts）证明所等区间里只有时间戳回写。
enum { EFX_RING = 32, EFX_TS = 1, EFX_FX = 2, EFX_GW = 4 };
static uint64_t g_efx_ring[EFX_RING]; static uint32_t g_efx_head;
enum { SUB_STEP = 64 };       // 一次提交在时间线上占 64 个值：最后一段（带回写）取 g_fence + 64，它前面的前置段 / 中途先交的段依次取 +1、+2…
// 只该由并行录制 worker 设的量：没先 rp_rec_install 自己那份就设，会落进缺省实例、漏给主线程（串行路径）。
// 违约直接终止（调用方是执行器自己的代码，不是玩家输入；漏出去是静默画错）。
static void rec_worker_only(const char *who) {
    if (!rp_rec_on_default()) return;
    char b[200];
    snprintf(b, sizeof b, "%s：当前线程没装录制上下文（只该由 worker 在 rp_rec_install 之后设）", who);
    nvn_plat_log(NVN_PLAT_LOG_RED, "replay", b);
    abort();
}
void rp_exec_set_skip_defer(int on) { struct rp_rec *const R = rp_rec_cur; rec_worker_only("rp_exec_set_skip_defer"); g_exec_skip_defer = on; }
int rp_exec_skip_defer(void) { struct rp_rec *const R = rp_rec_cur; return g_exec_skip_defer; }
static uint64_t g_call_stack[65];   // 当前 CALL 链上的目标（环路保护用）
static const uint8_t *g_exec_at;          // 回放循环正在处理的这一条命令（攒批的绘制在它之前刷出，见 rp_occl_live）
static const uint8_t *g_ret_cont[65];     // 各层 OP_CALL 返回后接着执行的位置（往后看遮挡计数用）
int nvn_cmd_call_resolve(uint64_t h, uint64_t *to);
int nvn_cmd_call_resolve_rec(const void *a, uint32_t size, uint64_t *to);   // hle_nvn.c：按整条 CALL 记录解析（#1783）   // hle_nvn.c：CALL 目标解析（0 照执行，2 跳到同设备地址的新录制，1 隔离中，-1 块已复用）

// 缓冲 512：最长的中文前缀约 150 字节 + 原因串最多 191 字节；256 时 gcc -O2 -Werror=format-truncation 在 Linux 容器编译红
static void red(const char *fmt, const char *why) { char b[512]; snprintf(b, sizeof b, fmt, why); nvn_plat_log(NVN_PLAT_LOG_RED, "replay", b); }
// 显卡是不是空着：本文件交出去的段数和已完成的段数（段按提交顺序完成；失败段也恰好回调一次）。交段只在回放线程上，完成数在回调线程上加。
// 显卡是不是空着：最近交出去的段的栅栏值 vs 已完成（含失败）的最大栅栏值。交段只在回放线程上，完成在回调线程上记。
// 用栅栏值而不是计数：丢掉未完成段的用例（只清待完成表、不回调）之后，下一段做完就自然恢复。
static uint64_t g_commit_sig, g_done_sig, g_last_done_ns, g_sub_begin_ns;   // g_last_done_ns：最近一段完成的时刻；g_sub_begin_ns：这次提交开始回放的时刻
static inline void seg_commit_note(uint64_t sig) { g_commit_sig = sig; }
static inline void seg_done_note(const nvn_gpu_done *d) {
    __atomic_store_n(&g_last_done_ns, now_ns(), __ATOMIC_RELAXED);
    if (d && d->signal > __atomic_load_n(&g_done_sig, __ATOMIC_RELAXED)) __atomic_store_n(&g_done_sig, d->signal, __ATOMIC_RELEASE);
}
static inline int gpu_idle(void) { return __atomic_load_n(&g_done_sig, __ATOMIC_ACQUIRE) >= g_commit_sig; }
// 交段时显卡空着：从它空下来（上一段完成）到这一段交完，按原因分账。空下来早于这次提交开始回放的部分算「等游戏」，
// 之后到调用交后端算「等回放」，交后端本身（清空录制队列 + vkQueueSubmit）算「交后端」。完成回调的唤醒延迟算进这三项里，是估计值。
static void idle_account(int was_idle, uint64_t t_call) {
    if (!was_idle) return;
    uint64_t t = now_ns(), s = __atomic_load_n(&g_last_done_ns, __ATOMIC_ACQUIRE);
    if (!s || s >= t) return;
    if (s < g_sub_begin_ns) { pf_add(RP_PERF_IDLE_GAME_NS, g_sub_begin_ns - s); s = g_sub_begin_ns; }
    if (t_call > s) { pf_add(RP_PERF_IDLE_REPLAY_NS, t_call - s); s = t_call; }
    if (t > s) pf_add(RP_PERF_IDLE_SUBMIT_NS, t - s);
}
// 弱链接[replay]：rp_res_byte_upload_failed
#pragma weak rp_res_byte_upload_failed
static void pre_done(void *user, const nvn_gpu_done *d) {
    seg_done_note(d);
    struct pre_note *p = user;
    if (p) gap_done(p->frame, d);
    if (d->status == NVN_GPU_DONE_FAILED) {
        if (rp_res_byte_upload_failed) rp_res_byte_upload_failed();
        red("前置段失败：%s", d->why ? d->why : "?");
    }
    else if (p) busy_done(p->t_commit, now_ns(), 1);
    free(p);
}

// 资源同步该录进哪一段。传输不能出现在渲染通道里，所以同步一律录进前置段，它在 GPU 上先于本次提交的全部通道执行。
// 前提是「同步的内容对本次提交里每个使用点都成立」：回放发生在游戏提交之后，游戏对池内存的写在提交前已经做完，这个前提成立；
// 例外是同一资源在本次提交里已经同步过又变了（命令流里按序的写、别的线程正在写下一帧）：那一次必须排在已录的绘制之后，
// 于是结束当前通道、录进主段（通道在下一笔绘制时重开）。last_sub：该资源上次同步所在的提交序号，由调用方持有。
nvn_gpu_cmd rp_xfer_cmd(uint64_t *last_sub) {
    struct rp_rec *const R = rp_rec_cur;
    if (!g_cmd) return NULL;
    if (*last_sub == g_sub_serial) { if (rp_pass_is_open()) pf_add(RP_PERF_P_CUT_XFER, 1); rp_pass_end(g_cmd); rp_gpu_wr_gen++; return g_cmd; }
    *last_sub = g_sub_serial;
    if (!g_pre) { nvn_gpu_err err = {0}; nvn_gpu_cmd_desc d = {0, "nvn submit pre"};
        if (!nvn_gpu_ok(nvn_gpu_cmd_begin(&d, &g_pre, &err))) { g_pre = NULL; rp_pass_end(g_cmd); rp_gpu_wr_gen++; return g_cmd; } }
    return g_pre;
}

// 资源层同步落回（rp_res.c gland_sync）：前置段本来就排在本段之前执行，提前交只是让它早开工；之后再录的传输另开一个前置段，
//   同样在本段之前交（submit_pre 在 seg_cut / sub_commit_body 里先于本段），已录命令的先后次序不变
nvn_gpu_cmd rp_pre_cmd(void) {
    struct rp_rec *const R = rp_rec_cur;
    if (!g_cmd || !g_sub) return NULL;
    if (!g_pre) { nvn_gpu_err err = {0}; nvn_gpu_cmd_desc d = {0, "nvn submit pre"}; if (!nvn_gpu_ok(nvn_gpu_cmd_begin(&d, &g_pre, &err))) g_pre = NULL; }
    return g_pre;
}
static void submit_pre(nvn_gpu_err *err);
uint64_t rp_pre_flush(void) {
    struct rp_rec *const R = rp_rec_cur;
    if (!g_pre || !g_cmd || !g_sub) return 0;
    if (g_mid >= SUB_STEP - 4) {
        pf_add(RP_PERF_SUB_MID_EXHAUSTED, 1);
        return 0;
    }
    nvn_gpu_err err = {0};
    submit_pre(&err);
    return nvn_gpu_ok(err.rc) ? g_fence + g_mid : 0;
}

static uint64_t g_ts_fallbacks;
// 没有校准扩展的设备上报告时刻的真先后（开关 nvk_ts_true；环境变量 DEBUG_S2A_NVK_TS_TRUE=1 / 0）。代码缺省 1（#336 起：游戏按原机规则拿真实 GPU 时间定动态分辨率）；
//   鸿蒙缺省 0（ohos_flag_defaults.h）：#336 合入后鸿蒙 PC 画面明显变软，游戏按真实 GPU 时间把分辨率降到约 1024×576（Leo 12-04 反馈），先回到固定分辨率。
//   关 = #336 之前的做法：不在报告位置录设备钟，整次提交的报告都在完成回调里同一刻写（相减约 0，游戏不降分辨率）。读到 0 先等写回（nvn_be_report_settle）两种都有。
//   开时的做法：原先一次提交的全部报告都在完成回调里同一刻写，
//   游戏拿两条相减得到约 0（真机上是这两条之间显卡真做了多久）。现在：每条报告各写一个设备钟，这次提交的最后一条时刻不变
//   （完成回调 − 帧内段间空），前面的往前推「它到最后一条之间显卡真做活的时间」（段间空不算，rp_gap_active）。
//   取不到设备钟（查询没就绪、槽满、段重叠、回绕）的条照旧；有校准扩展的设备不走这条。
static uint64_t g_ts_true_n[2];   // 往前推了的 / 取不到照旧的
void rp_ts_true_stats(uint64_t w[2]) { for (int i = 0; i < 2; i++) w[i] = __atomic_load_n(&g_ts_true_n[i], __ATOMIC_RELAXED); }
uint64_t rp_timestamp_fallback_take(void) { return __atomic_exchange_n(&g_ts_fallbacks, 0, __ATOMIC_RELAXED); }
static void ts_capture(struct ts_segment *t, const nvn_gpu_done *d) {
    if (!t || d->status == NVN_GPU_DONE_FAILED || !d->timestamps) return;
    for (uint32_t i = 0; i < t->count && i < d->ntimestamps; i++) t->values[i] = d->timestamps[i];
}
static void ts_free(struct sub *s) { struct ts_segment *t = s->ts_head;
    while (t) { struct ts_segment *next = t->next; free(t); t = next; }
}

// 弱链接[replay]：nvn_gpu_readback_enabled
int nvn_gpu_readback_enabled(void) __attribute__((weak));
// 弱链接[replay]：nvn_gpu_readback_cmd_enabled
int nvn_gpu_readback_cmd_enabled(nvn_gpu_cmd c) __attribute__((weak));
// 弱链接[replay]：nvn_gpu_readback_record
uint64_t nvn_gpu_readback_record(nvn_gpu_cmd c, nvn_gpu_readback_span *spans, uint32_t count) __attribute__((weak));
// 弱链接[replay]：nvn_vk_diag_hooks
// 弱链接[replay]：rp_buf_gpu_write_snapshot_diag
void rp_buf_gpu_write_snapshot_diag(const struct rp_gpu_write_ref *, uint32_t, nvn_gpu_readback_span *, uint8_t *) __attribute__((weak));
// 弱链接[replay]：rp_buf_gpu_write_note_source
uint64_t rp_buf_gpu_write_note_source(uint64_t, uint64_t, uint64_t, uint64_t *, int *, unsigned) __attribute__((weak));
// 弱链接[replay]：nvn_gpu_readback_dirty_take
// 弱链接[replay]：nvn_gpu_readback_dirty_put
// 弱链接[replay]：rp_buf_gpu_write_land_masked
// 弱链接[replay]：rp_buf_gpu_write_note_ssbo
#pragma weak nvn_gpu_readback_dirty_take
#pragma weak nvn_gpu_readback_dirty_put
#pragma weak rp_buf_gpu_write_land_masked
#pragma weak rp_buf_gpu_write_note_ssbo

static int compare_write_ref(const void *a, const void *b) {
    const struct rp_gpu_write_ref *x = a, *y = b;
    if (x->pool_key != y->pool_key) return x->pool_key < y->pool_key ? -1 : 1;
    return (x->id > y->id) - (x->id < y->id);
}
static void sub_record_readback(struct sub *s, nvn_gpu_cmd c) {
    if (!s || !s->ngw || !nvn_gpu_readback_record) return;
    if (nvn_gpu_readback_cmd_enabled ? !nvn_gpu_readback_cmd_enabled(c) :
        (!nvn_gpu_readback_enabled || !nvn_gpu_readback_enabled())) return;
    const uint32_t count = (uint32_t)s->ngw;
    struct rp_gpu_write_ref local_refs[16];
    nvn_gpu_readback_span local_spans[16] = {0};
    struct rp_gpu_write_ref *refs = count <= 16 ? local_refs : calloc(count, sizeof *refs);
    nvn_gpu_readback_span *spans = count <= 16 ? local_spans : calloc(count, sizeof *spans);
    if (!refs || !spans) red("%s", "回写暂存：复制表分配失败，使用镜像回写");
    else {
        uint8_t local_sources[16], *sources = NULL;
        if (&nvn_vk_diag_hooks && nvn_vk_diag_hooks.land_span && rp_buf_gpu_write_snapshot_diag) {
            sources = count <= 16 ? local_sources : malloc(count * sizeof *sources);
            if (sources) memset(sources, 0, count * sizeof *sources);
        }
        for (uint32_t i = 0; i < count; i++)
            refs[i] = (struct rp_gpu_write_ref){s->gw[i].pool_key, s->gw[i].id, i};
        qsort(refs, count, sizeof *refs, compare_write_ref);
        if (sources) rp_buf_gpu_write_snapshot_diag(refs, count, spans, sources);
        else rp_buf_gpu_write_snapshot(refs, count, spans);
        // Copy / IMAGE_TBUF 等可能先录写再登记。漏掉任一 writer 后，已有登记
        // 与该 writer 相交的干净页也要按原范围落地。该标记随客体提交跨中切。
        if (s->gw_incomplete)
            for (uint32_t i = 0; i < count; i++) spans[i].compute_writes_only = 0;
        s->readback_bytes = nvn_gpu_readback_record(c, spans, count);
        if (s->readback_bytes)
            for (uint32_t i = 0; i < count; i++)
                if (spans[i].src && spans[i].readback_offset != UINT64_MAX) {
                    s->gw[i].readback_plus_one = spans[i].readback_offset + 1;
                    if (sources) nvn_vk_diag_hooks.land_span(c, sources[i], spans[i].bytes);
                }
        if (sources && sources != local_sources) free(sources);
    }
    if (spans != local_spans) free(spans);
    if (refs != local_refs) free(refs);
}

static void rpend_done(uint64_t addr);   // 见 nvn_be_report_settle
static void sub_release(struct sub *s);
static long g_tr_inflight;   // 时间线打点：已交、还没做完的主段数（DEBUG_S2A_HITRACE）
static void lrw_land(uint64_t fence);   // 回写读时等（nvk_lwb_readwait）：这次提交的回写落地前解除它的陷阱，定义在 nvn_be_wait 上面
static int lag6_late_note(uint64_t fence, int ngw, int nrep, int nocc);   // 定义在 nvn_be_wait 上面；返回这次提交是不是晚落地
static void sub_done(void *user, const nvn_gpu_done *d) {
    seg_done_note(d);
    RP_TC("s2a.inflight", __atomic_sub_fetch(&g_tr_inflight, 1, __ATOMIC_RELAXED));
    if (d->status == NVN_GPU_DONE_FAILED && rp_res_byte_upload_failed) rp_res_byte_upload_failed();
    struct sub *s = user;
    if (!s) return;
    nvn_gpu_done failure;
    const int prior_violation = __atomic_load_n(&g_bad_readback_fence, __ATOMIC_ACQUIRE) != 0;
    const int backend_failed = d->status == NVN_GPU_DONE_FAILED;
    if (!backend_failed &&
        (prior_violation ||
         (s->readback_bytes && (!d->readback || d->readback_bytes < s->readback_bytes)))) {
        if (!prior_violation)
            __atomic_store_n(&g_bad_readback_fence, s->fence, __ATOMIC_RELEASE);
        failure = (nvn_gpu_done){.status = NVN_GPU_DONE_FAILED, .why = "回写暂存缺少完整的 CPU 可见数据"};
        d = &failure;
    }
    gap_done(s->frame, d);
    ts_capture(s->ts_current, d);
    uint64_t t_done = now_ns();
    if (s->t_commit) { pf_add(RP_PERF_DONE_NS, t_done - s->t_commit); pf_add(RP_PERF_DONE_N, 1); }
    if (d->status != NVN_GPU_DONE_FAILED) busy_done(s->t_commit, t_done, 0);   // 失败段没执行：不算显卡忙
    const int late = lag6_late_note(s->fence, s->ngw, s->n, s->noe);
    if (s->ngw) lrw_land(s->fence);   // 回写读时等：先解除陷阱，再落 GPU 写，最后发布完成序号（在缺页里等的游戏线程看完成序号）
    // 先落 GPU 写，再发布事件和完成序号：等待事件的 CPU 不能先看见旧内存。
    const int executed = d->status != NVN_GPU_DONE_FAILED;
    for (int i = 0; i < s->ngw; i++) {
        const struct gw_ev *w = &s->gw[i];
        const uint8_t *staged = executed && w->readback_plus_one ? d->readback + (w->readback_plus_one - 1) : NULL;
        if (executed && d->readback_masks && (uint32_t)i < d->nreadback_masks &&
            d->readback_masks[i].bits && rp_buf_gpu_write_land_masked)
            rp_buf_gpu_write_land_masked(w->pool_key, w->id, 1, staged, &d->readback_masks[i]);
        else rp_buf_gpu_write_land_ex2(w->pool_key, w->id, executed, staged, late);
    }
    const uint64_t gap_ns = d->time_kind == NVN_GPU_TIME_DEVICE ? rp_gap_idle(&g_gap, s->frame) : 0;   // 这一帧到此为止各段之间显卡空等了多久
    // 报告时刻真先后：这次提交最后一条时间戳报告的设备钟，前面各条按到它为止的真活往前推（最后一条的时刻不变）。没有 = 整次提交照旧
    uint64_t ts_last = 0; int ts_last_i = -1;
    if (d->status == NVN_GPU_DONE_OK && d->time_kind == NVN_GPU_TIME_DEVICE)
        for (int i = s->n - 1; i >= 0 && ts_last_i < 0; i--)
            if (s->p[i].report && (s->p[i].type == NVN_COUNTER_TYPE_TIMESTAMP || s->p[i].type == NVN_COUNTER_TYPE_TIMESTAMP_TOP)) {
                if (!s->p[i].dev || !s->p[i].ts || !s->p[i].ts->values[s->p[i].slot].dev_valid) break;
                ts_last = s->p[i].ts->values[s->p[i].slot].dev_ns; ts_last_i = i;
            }
    if (d->status != NVN_GPU_DONE_FAILED)   // 没执行的段不做任何成功回写
        for (int i = 0; i < s->n; i++) {
            if (s->p[i].report) {   // 计数器记录 = {计数值, 时间}（各 8 字节）。时间戳类优先取报告位置的校准 GPU 时刻；
                // 其余管线统计类计数值写 0（同 nvn_mtl.m 提交完成回调里的写法）。无时间戳能力或槽满时明确回落既有 guest tick。
                // 条件渲染开着时时间戳类的计数值也写 0，同真机（游戏拿两条报告的计数值做条件，见 rc_value）
                uint64_t t;
                const int timestamp = s->p[i].type == NVN_COUNTER_TYPE_TIMESTAMP || s->p[i].type == NVN_COUNTER_TYPE_TIMESTAMP_TOP;
                if (timestamp && d->status == NVN_GPU_DONE_FAULT) {
                    nvn_unimpl("timestamp", "fault", NULL); t = s2a_guest_tick();
                } else if (s->p[i].slot == UINT32_MAX) {
                    nvn_unimpl("timestamp", "slot_oom", NULL); t = s2a_guest_tick();
                } else if (s->p[i].ts && !s->p[i].dev) {
                    const nvn_gpu_timestamp_result *v = &s->p[i].ts->values[s->p[i].slot];
                    if (!v->valid || !s2a_guest_tick_from_host_ns(v->host_ns, &t)) {
                        nvn_unimpl("timestamp", "result_unavailable", NULL); t = s2a_guest_tick();
                    }
                } else t = s2a_guest_tick(); // 无能力 / 超额：明确计数的既有回落
                if (gap_ns && timestamp) t = rp_gap_report_tick(t, gap_ns, s2a_guest_tick_hz());   // 帧内段间空不算进游戏量的显卡时间；开头（TIMESTAMP_TOP）与结束两条同减：本来就是同一时刻，差不变（不给游戏负的差）
                if (timestamp && ts_last_i >= 0 && i < ts_last_i) {
                    const nvn_gpu_timestamp_result *v = s->p[i].dev ? &s->p[i].ts->values[s->p[i].slot] : NULL; uint64_t act = 0;
                    const int ok = v && v->dev_valid && rp_gap_active(&g_gap, s->frame, v->dev_ns, ts_last, &act);
                    if (ok) t = rp_gap_report_tick(t, act, s2a_guest_tick_hz());
                    __atomic_fetch_add(&g_ts_true_n[ok ? 0 : 1], 1, __ATOMIC_RELAXED);
                }
                uint64_t rec[2] = {(s->p[i].type == NVN_COUNTER_TYPE_TIMESTAMP || s->p[i].type == NVN_COUNTER_TYPE_TIMESTAMP_TOP) && !s2a_nvn_render_cond() ? t : 0, t};
                memcpy((void *)(uintptr_t)s->p[i].report, rec, sizeof rec);
                if (s->p[i].tracked) { s->p[i].tracked = 0; rpend_done(s->p[i].report); }
                continue;
            }
            if (s->p[i].mode & 1) __atomic_fetch_add((uint32_t *)s->p[i].val, s->p[i].v, __ATOMIC_SEQ_CST);
            else __atomic_store_n((uint32_t *)s->p[i].val, s->p[i].v, __ATOMIC_SEQ_CST);
        }
    else if (backend_failed || !prior_violation)
        red("提交段失败，本段的事件 / 计数器不回写：%s", d->why ? d->why : "?");
    // 遮挡计数：自上次复位以来通过的样本数是队列上的累计值。按槽号顺序把本段各槽加进累计；复位 / 报告事件落在「它发生时已经开过的槽」之后。
    // 段按提交顺序完成，累计值只在这里（完成回调）动。失败的段：槽值当 0，报告不写。
    { uint64_t acc = g_occ_acc; uint32_t n = d->status != NVN_GPU_DONE_FAILED && d->occlusion ? d->nocclusion : 0; int e = 0;
      const uint64_t *occ = d->occlusion;
      if (s->oc && d->status != NVN_GPU_DONE_FAILED) {   // 拆过的提交：把最后一段的结果并进去，按整次提交的槽号走
          for (uint32_t i = 0; i < n && s->occ_base + i < 2048; i++) s->oc[s->occ_base + i] = d->occlusion[i];
          if (s->occ_base + n > s->noc) s->noc = s->occ_base + n < 2048 ? s->occ_base + n : 2048;
          occ = s->oc; n = s->noc; }
      for (uint32_t i = 0; i <= n || e < s->noe; i++) {
          for (; e < s->noe && s->oe[e].pos <= i; e++) {
              if (!s->oe[e].report) acc = 0;
              else if (d->status != NVN_GPU_DONE_FAILED) { uint64_t rec[2] = {acc, s2a_guest_tick()}; memcpy((void *)(uintptr_t)s->oe[e].addr, rec, sizeof rec); }
          }
          if (i < n) acc += occ[i];
          if (i >= n && e >= s->noe) break;
      }
      g_occ_acc = acc; }
    if (s->fence) { uint64_t f = __atomic_load_n(&g_done_fence, __ATOMIC_RELAXED); if (s->fence > f) __atomic_store_n(&g_done_fence, s->fence, __ATOMIC_RELEASE); }
    s->cb_ok = !backend_failed;   // 后端真执行了（回写暂存不全只作废回写，不影响 rp_sub_defer 的回调各自的缓冲）
    sub_release(s);
}
// 最后一段没交成的提交（开段失败）：它的回写、事件、计数器都不做（同「提交段失败」），登记过的 GPU 写按失败落地。
// 中途回调与录制者各持引用，原子减到零者释放，避免 orphan 发布后再读已释放内存。
static void sub_release(struct sub *s) {
    if (__atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL)) return;
    for (int i = 0; i < s->n; i++) if (s->p[i].tracked) rpend_done(s->p[i].report);   // 没执行的提交不写回：等它的不许白等
    for (int i = 0; i < s->ncb; i++) s->cb[i].fn(s->cb[i].arg, s->cb_ok);   // 失败 / 没交成的提交也跑（ok = 0）：回调自己放资源
    ts_free(s); free(s->gw); free(s->oe); free(s->p); free(s->oc); free(s->cb); free(s);
}
// 当前提交做完后（完成回调里、所有段都做完之后）调 fn(arg, ok)。没有当前提交返回 0（调用方自己收尾）
int rp_sub_defer(void (*fn)(void *arg, int ok), void *arg) {
    struct rp_rec *const R = rp_rec_cur;
    struct sub *s = g_sub;
    if (!s || !fn) return 0;
    if (s->ncb == s->cbcap) { int cap = s->cbcap ? 2 * s->cbcap : 8; struct sub_cb *n = realloc(s->cb, (size_t)cap * sizeof *n); if (!n) return 0; s->cb = n; s->cbcap = cap; }
    s->cb[s->ncb++] = (struct sub_cb){fn, arg};
    return 1;
}
static void light_done(void *user, const nvn_gpu_done *d) { (void)user; seg_done_note(d); }   // 补点亮栅栏的空段：没有副作用要写回
static void sub_orphan(struct sub *s) {
    for (int i = 0; i < s->ngw; i++) rp_buf_gpu_write_land(s->gw[i].pool_key, s->gw[i].id, 0);
    sub_release(s);
}

// ---------- 遮挡计数（NVN_COUNTER_TYPE_SAMPLES_PASSED；nvn_mtl.m @950 一带） ----------
// NVN 语义：通过的样本数是队列上的累计值——ResetCounter 清零，之后每笔绘制往上加，ReportCounter 在 GPU 做到那里时把当时的累计值写出去。
// 做法同 iOS：计数期间每个通道用一个新槽（不指望跨通道累加），报告之后换新槽；各槽的值在段完成时按顺序加起来（sub_done）。
// 游戏第一次碰这个计数器的那一段没有声明槽（开段时还不知道）：复位时就地交段，后半段带槽，复位之后的绘制照计（occ_first_reset_cut）。
enum { OCC_SLOTS = 2048 };
static int g_occ_used, g_occ_counting, g_occ_seg, g_occ_cur = -1, g_occ_pass; static uint32_t g_occ_next, g_occ_base;   // g_occ_base：当前这一段的第一个槽号（中途交段之后不是 0）
static void occ_event(int report, uint64_t addr) {
    struct rp_rec *const R = rp_rec_cur;
    struct sub *s = g_sub; if (!s) return;
    if (s->noe == s->oecap) { int cap = s->oecap ? s->oecap * 2 : 16; struct occ_ev *n = realloc(s->oe, (size_t)cap * sizeof *n); if (!n) { red("%s", "遮挡计数：事件表扩不了，这条复位 / 报告丢了"); return; } s->oe = n; s->oecap = cap; }
    s->oe[s->noe++] = (struct occ_ev){g_occ_next, (uint32_t)report, addr};
}
static void occ_stop(nvn_gpu_cmd c) { if (g_occ_cur >= 0 && c && rp_pass_is_open()) nvn_gpu_occlusion(c, -1); g_occ_cur = -1; }
int rp_occl_active(void) { return g_occ_counting; }
int rp_occl_want(void) { return g_occ_counting && g_occ_seg; }                       // 开通道时：这个通道要不要声明遮挡计数
// 正在计遮挡、且这次计数复位之前有人读（同苹果端 nvn_mtl.m zskip_vis_dead）：从正在处理的命令起按回放顺序往后看，
//   先碰到通过样本数的复位 = 这段计数没人读，跳过这笔无妨（返回 0）；先碰到报告、碰到 OP_CALL、最外层列表结束看不到后面、
//   记录坏或走了 20 万条还没分晓 = 算有人读（返回 1，宁可多等）。子列表结束接着看父列表 OP_CALL 之后的部分。
//   攒批的绘制在下一条非绘制命令（或列表结束）处才刷出，那条命令本身在这批绘制之后，所以从它看起（它是复位 / 报告也算）。
static int rec_bad(op_hdr h);
int rp_occl_live(void) {
    struct rp_rec *const R = rp_rec_cur;
    if (!rp_occl_want()) return 0;
    const uint8_t *p = g_exec_at; int depth = g_ret_n;
    if (!p) return 1;
    for (int guard = 0; guard < 200000; guard++) {
        op_hdr h; memcpy(&h, p, sizeof h); const void *a = p + 8;
        if (rec_bad(h)) return 1;
        if (h.op == OP_JUMP) { memcpy(&p, a, 8); continue; }
        if (h.op == OP_END) { if (depth <= 0 || !g_ret_cont[depth - 1]) return 1; p = g_ret_cont[--depth]; continue; }
        if (h.op == OP_CALL) return 1;
        if (h.op == OP_RESET_COUNTER || h.op == OP_REPORT_COUNTER) { uint64_t t; memcpy(&t, a, 8); if (t == NVN_COUNTER_TYPE_SAMPLES_PASSED) return h.op == OP_REPORT_COUNTER; }
        p += h.size;
    }
    return 1;
}
void rp_occl_pass_opened(int declared) { g_occ_pass = declared; g_occ_cur = -1; }
void rp_occl_pass_closed(void) { g_occ_pass = 0; g_occ_cur = -1; }                   // 后端在通道结束时自己收掉开着的槽
void rp_occl_pause(nvn_gpu_cmd c) { occ_stop(c); }                                   // 通道里按矩形清之前：清除不是绘制，不计进去
void rp_occl_draw(nvn_gpu_cmd c) {                                                   // 每笔绘制之前
    if (g_occ_cur >= 0 || !g_occ_pass || !g_occ_counting) return;
    if (g_occ_next >= OCC_SLOTS) { nvn_unimpl("occl", "slots_exhausted", NULL); return; }
    g_occ_cur = (int)g_occ_next++; nvn_gpu_occlusion(c, g_occ_cur - (int)g_occ_base);
}
static void seg_cut(int next_occ);
static void sub_split_pass(void);
// 第一次复位落在没声明槽的段里（开段时还不知道游戏用这个计数器）：就地交段，后半段开成带槽的新段，复位之后的绘制照计
// （同 iOS nvn_mtl.m 第一次复位就地拆通道）。前半段没有槽，不进 mids。中间值用完交不了时具名记账，这一段复位后不计。
static nvn_gpu_cmd occ_first_reset_cut(nvn_gpu_cmd c) {
    struct rp_rec *const R = rp_rec_cur;
    if (g_occ_seg || !g_sub || !c || c != g_cmd) return c;
    if (g_mid >= SUB_STEP - 4) {
        pf_add(RP_PERF_SUB_MID_EXHAUSTED, 1);
        nvn_unimpl("occl", "first_reset_not_counted", NULL); return c;
    }
    rp_pass_flush(c);
    pf_add(RP_PERF_SEG_CUT_OCC, 1);
    seg_cut(1);
    return g_cmd;
}
static void occ_reset(nvn_gpu_cmd c) { g_occ_used = 1; c = occ_first_reset_cut(c); occ_stop(c); g_occ_counting = 1; occ_event(0, 0); }
// 从没复位过就报告（真机计数器开机起一直累加，游戏可以只报告、取两次报告之差；#2486 01007820196A6000 从不复位，只等复位才计时每次报告都是 0、
//   游戏当整片区域被挡住、不生成镇民和任务联系人）：第一次报告当一次复位开始计数（同 iOS nvn_mtl.m vis_count_begin），这次报告 0，之后的报告都是从这里起的累计
static void occ_report(nvn_gpu_cmd c, uint64_t addr) {
    struct rp_rec *const R = rp_rec_cur;
    if (!g_occ_counting) { int main_ = c == g_cmd; occ_reset(c); if (main_) c = g_cmd; }   // 第一次复位可能就地交段：之后用新段的命令
    g_occ_used = 1; occ_stop(c); occ_event(1, addr);
}

// ---------- 条件渲染（nvn_mtl.m @893–@945 rc_*） ----------
// 游戏拿两条计数器报告的计数值做条件（相等 / 不等才画）。回放时这些报告还没被 GPU 做到，内存里是旧值：
// 时间戳类的计数值真机上是 0（本次提交里录到的、已提交还没完成的，都按 0 算）；别的计数器（遮挡查询等）写过的地址当「不知道」，照画——
// 遮挡剔除只是省工作量。判成不画的那一段里，绘制和清除都丢掉。两张表都不许丢项（丢了条件会读到 CPU 写的旧值）。
static int g_rc_skip, g_rc_active;
static uint64_t *g_rc_pend; static uint32_t g_rc_npend, g_rc_pcap;
typedef struct { uint64_t addr, fence; } rc_sub;
static rc_sub *g_rc_sub; static uint32_t g_rc_nsub, g_rc_scap;
static uint64_t *g_rc_occ; static uint32_t g_rc_ocap, g_rc_on;
int rp_rc_skip(void) { return g_rc_skip; }
static void rc_retire(void) { uint64_t done = __atomic_load_n(&g_done_fence, __ATOMIC_ACQUIRE); uint32_t n = 0; for (uint32_t i = 0; i < g_rc_nsub; i++) if (g_rc_sub[i].fence > done) g_rc_sub[n++] = g_rc_sub[i]; g_rc_nsub = n; }
static void rc_commit(uint64_t fence) {
    rc_retire();
    uint32_t need = g_rc_nsub + g_rc_npend;
    if (need > g_rc_scap) { uint32_t cap = g_rc_scap ? g_rc_scap : 256; while (cap < need) cap *= 2; rc_sub *p = realloc(g_rc_sub, (size_t)cap * sizeof *p); if (!p) { red("%s", "条件渲染：已提交的时间戳报告表扩不了"); return; } g_rc_sub = p; g_rc_scap = cap; }
    for (uint32_t i = 0; i < g_rc_npend; i++) g_rc_sub[g_rc_nsub++] = (rc_sub){g_rc_pend[i], fence};
}
static int rc_occ_has(uint64_t a) { if (!g_rc_ocap) return 0; for (uint32_t i = (uint32_t)(a >> 4) & (g_rc_ocap - 1);; i = (i + 1) & (g_rc_ocap - 1)) { if (g_rc_occ[i] == a) return 1; if (!g_rc_occ[i]) return 0; } }
static void rc_occ_add(uint64_t a) {
    if (!a || rc_occ_has(a)) return;
    if ((g_rc_on + 1) * 2 > g_rc_ocap) { uint32_t oc = g_rc_ocap, nc = oc ? oc * 2 : 4096; uint64_t *old = g_rc_occ, *t = calloc(nc, 8); if (!t) { red("%s", "条件渲染：查询地址表扩不了"); return; }
        for (uint32_t k = 0; k < oc; k++) if (old[k]) { uint32_t i = (uint32_t)(old[k] >> 4) & (nc - 1); while (t[i]) i = (i + 1) & (nc - 1); t[i] = old[k]; }
        g_rc_occ = t; g_rc_ocap = nc; free(old); }
    uint32_t i = (uint32_t)(a >> 4) & (g_rc_ocap - 1); while (g_rc_occ[i]) i = (i + 1) & (g_rc_ocap - 1);
    g_rc_occ[i] = a; g_rc_on++;
}
static void rc_note(uint64_t a, int timestamp) {
    if (!timestamp) { rc_occ_add(a); return; }
    for (uint32_t i = 0; i < g_rc_npend; i++) if (g_rc_pend[i] == a) return;
    if (g_rc_npend == g_rc_pcap) { uint32_t nc = g_rc_pcap ? g_rc_pcap * 2 : 256; uint64_t *t = realloc(g_rc_pend, (size_t)nc * 8); if (!t) { red("%s", "条件渲染：时间戳报告表扩不了"); return; } g_rc_pend = t; g_rc_pcap = nc; }
    g_rc_pend[g_rc_npend++] = a;
}
static int rc_value(uint64_t a, uint64_t *v) {   // 0 = 回放这一刻不知道
    if (rc_occ_has(a)) return 0;
    for (uint32_t i = g_rc_npend; i-- > 0;) if (g_rc_pend[i] == a) { *v = 0; return 1; }
    for (uint32_t i = g_rc_nsub; i-- > 0;) if (g_rc_sub[i].addr == a) { if (g_rc_sub[i].fence > __atomic_load_n(&g_done_fence, __ATOMIC_ACQUIRE)) { *v = 0; return 1; } break; }   // 已完成：之后 CPU 写的算数
    memcpy(v, (const void *)(uintptr_t)a, 8); return 1;
}
static void rc_cond(const p_render_cond *rc) {
    g_rc_active = rc->mode != 2;
    if (rc->mode >= 2) { g_rc_skip = rc->mode == 3; return; }
    uint64_t x = 0, y = 0; int known = rc_value(rc->addr, &x) & rc_value(rc->addr + 16, &y);
    g_rc_skip = known && (rc->mode ? x == y : x != y);
}

// Called only inside the replay submission lock. The returned pre segment
// is recorded before the current main segment is sent to the same queue.
int rp_cold_submit_scope(nvn_gpu_cmd cmd, nvn_gpu_cmd *pre) {
    struct rp_rec *const R = rp_rec_cur;
    if (!g_sub || !cmd || cmd != g_cmd || g_rc_active || g_occ_counting || g_occ_seg) return 0;
    *pre = g_pre;
    return 1;
}

void rp_exec_reset(void) {   // 会话收尾：遮挡计数与条件渲染的账清掉
    __atomic_store_n(&g_bad_readback_fence, 0, __ATOMIC_RELEASE);
    g_occ_used = g_occ_counting = g_occ_seg = g_occ_pass = 0; g_occ_cur = -1; g_occ_next = 0; g_occ_acc = 0;
    g_rc_skip = g_rc_active = 0; g_rc_npend = g_rc_nsub = 0; if (g_rc_occ) memset(g_rc_occ, 0, (size_t)g_rc_ocap * 8); g_rc_on = 0;
}

extern int rp_split_pass_draws;   // 下面 pass_split 一节
static int g_split_pass_thr;       // 开关 nvk_split_pass：开提交时读一次（每笔绘制都要看，见 rp_pass_flags_refresh）
void nvn_be_sub_begin(void) {
    struct rp_rec *const R = rp_rec_cur;
    g_sub_begin_ns = now_ns();
    rp_tex_hold_begin();   // 同下一行：别的线程销毁贴图 / 池不当场放后端贴图（rp_res.c tex_handle_release）
    rp_buf_hold_begin();   // 回放窗口开：到 nvn_be_sub_commit 收尾之前，别的线程销毁池不当场放镜像缓冲（rp_buf.c）
    g_sub = calloc(1, sizeof *g_sub);
    if (g_sub) g_sub->refs = 1;
    rc_retire(); g_rc_npend = 0; g_rc_skip = g_rc_active = 0;
    g_occ_seg = g_occ_used; g_occ_next = 0; g_occ_base = 0; g_occ_cur = -1; g_occ_pass = 0;
    nvn_gpu_err err = {0}; nvn_gpu_cmd_desc d = {g_occ_seg ? OCC_SLOTS : 0, "nvn submit"};
    g_cmd = NULL; g_pre = NULL; g_sub_serial++; g_seg_serial++; g_mid = 0; g_pass_cuts = 0; { uint64_t nd = 0, ns = 0; rp_draw_stats(&nd, &ns); g_split_base = nd; }
    if (!nvn_gpu_ok(nvn_gpu_cmd_begin(&d, &g_cmd, &err))) { g_cmd = NULL; static int said; if (!said++) red("开提交段失败（之后同样的失败不再逐条报）：%s", err.why); }
    g_split_pass_thr = nvn_plat_flag("nvk_split_pass", rp_split_pass_draws); rp_pass_flags_refresh();
    rp_dirty_all();   // 新段：已发给后端的状态全部重发；rp_S / rp_R 不动
}

struct mid { struct ts_segment *ts; struct sub *s; uint32_t base; uint8_t counted; uint64_t t_commit, frame; };   // counted：这次中途段持 s 的引用（完成回调里释放）；t_commit：提交时刻（算 GPU 忙）
static void mid_done(void *user, const nvn_gpu_done *d) {   // 中途交的段完成：遮挡槽的结果先攒进所属提交（它的最后一段还没完成：段按提交顺序完成）
    seg_done_note(d);
    struct mid *m = user;
    if (m) gap_done(m->frame, d);
    if (m) ts_capture(m->ts, d);
    if (d->status == NVN_GPU_DONE_FAILED) {
        if (rp_res_byte_upload_failed) rp_res_byte_upload_failed();
        red("中途交的段失败：%s", d->why ? d->why : "?");
    }
    else { if (m) busy_done(m->t_commit, now_ns(), 0);
        if (m && m->s->oc && d->occlusion) { for (uint32_t i = 0; i < d->nocclusion && m->base + i < 2048; i++) m->s->oc[m->base + i] = d->occlusion[i];
            uint32_t end = m->base + d->nocclusion < 2048 ? m->base + d->nocclusion : 2048; if (end > m->s->noc) m->s->noc = end; } }
    if (m && m->counted) sub_release(m->s);
    free(m);
}
// 中途先交一段：这次提交回放到这里为止录下的命令先交给 GPU 去做，回放接着往下录进新的一段。
// 一整次提交回放完才交的话，CPU 回放时 GPU 闲着、GPU 做的时候游戏线程（多半接着就等这次提交做完）闲着，两头串着干。
// 只在通道外、换渲染目标之后交；用了遮挡计数的提交不拆（查询池按段建）。回写、事件、同步对象都挂在最后一段上，语义不变。
// 什么时候交：换渲染目标时，自上次交段起画够了 SPLIT_DRAWS 笔。
// 做法来自安卓模拟器 Vulkan 后端的自动提交（compat/tree/src/Ryujinx.Graphics.Vulkan/AutoFlushCounter.cs：换帧缓冲时按时间与笔数交）。
// 它的阈值（10 笔、1 毫秒，以及「快交模式」下通道中间也交）照搬过来在真机上不行：这边交一段要把状态全部重发、另开一段，
// 固定成本比它高，标题画面每帧交到 10–15 段、回放一度每帧 178 毫秒，进了「快交模式」每帧一百多段。
// 按笔数、只在换渲染目标处交，是真机上量过有效的形态（3D 那款场景每帧约 2000 笔、交 7 段：12.6 → 20–23 帧）。
// 调试开关 nvk_split 改每段的笔数，0 = 不交（整次提交只交一段）。
int rp_split_draws = NVK_SPLIT_DRAWS_DEFAULT;   // 每段的笔数（用例改小了测）
static void sub_split(void) {
    struct rp_rec *const R = rp_rec_cur;
    int thr = nvn_plat_flag("nvk_split", rp_split_draws);
    if (thr <= 0 || !g_cmd || !g_sub || rp_pass_is_open()) return;
    uint64_t nd = 0, ns = 0; rp_draw_stats(&nd, &ns);
    const int early = nd - g_split_base < (uint64_t)thr;
    if (early) {
        // 未达常规笔数时，只有显式启用空闲早交且显卡空闲才会交段。
        static int idle_thr = -1; if (idle_thr < 0) idle_thr = nvn_plat_flag("nvk_split_idle", NVK_SPLIT_IDLE_DEFAULT);
        if (idle_thr <= 0 || nd - g_split_base < (uint64_t)idle_thr || !gpu_idle()) return;
    }
    // 常规切段和空闲早交都先交待发的前置段。两段各占一个值，最后 16 个留给落回和遮挡复位（各平台都生效）。
    if (g_mid + (g_pre != NULL) >= SUB_STEP - 16) {
        pf_add(RP_PERF_SPLIT_RESERVED, 1);
        return;
    }
    if (early) {
        if (g_sub->idle_cuts >= 8) return;
        ++g_sub->idle_cuts;
    }
    if (early) pf_add(RP_PERF_SPLIT_IDLE, 1);
    g_split_base = nd;
    pf_add(RP_PERF_SEG_CUT_DRAWS, 1);
    seg_cut(g_occ_seg);
}
// 显卡空闲时通道中间交段（本地；开关改名 nvk_split_idle_pass 笔，缺省 64；0 = 关。原名 nvk_split_pass 让给上游的 pass_split：按笔数切超长通道）：Pura X 塞尔达 8.6 → 13.4 帧。长局里林克间歇发红是游戏低血量（半颗心）的闪烁，关着时同样有（连拍对照）。显卡空着、回放还在一个长通道里录（换目标处才能交，长通道录完之前显卡一直空等）时，
// 收掉这个通道交段，下一笔在新段里按同一组目标重开通道（附件一律 STORE / LOAD，清除已在前半个通道落地）。
// 只在绘制之间、没有攒着的多笔间接绘制组时调；做法同第一次遮挡复位的就地交段（occ_first_reset_cut）。
int rp_split_idle_pass_draws = -1;   // 用例改它；-1 = 读开关 nvk_split_idle_pass（缺省 64）。整次提交只交一段（rp_split_draws / nvk_split 为 0）时也不在通道中间交
static void sub_split_pass(void) {
    struct rp_rec *const R = rp_rec_cur;
    static int thr_flag = -1; if (thr_flag < 0) thr_flag = nvn_plat_flag("nvk_split_idle_pass", NVK_SPLIT_IDLE_PASS_DEFAULT);
    const int thr = rp_split_idle_pass_draws >= 0 ? rp_split_idle_pass_draws : thr_flag;
    if (thr <= 0 || rp_split_draws <= 0 || !g_cmd || !g_sub || g_mid >= SUB_STEP - 4 || !rp_pass_is_open()) return;
    uint64_t nd = 0, ns = 0; rp_draw_stats(&nd, &ns);
    if (nd - g_split_base < (uint64_t)thr || !gpu_idle()) return;
    if (!nvn_gpu_cmd_pass_cut_ok(g_cmd)) { pf_add(RP_PERF_SPLIT_PASS_FB, 1); return; }   // 反馈快照沿用中：等它作废（屏障）再交
    g_split_base = nd; pf_add(RP_PERF_SPLIT_PASS, 1);
    rp_pass_end(g_cmd);   // 只收通道，挂起的清除照旧留着折进之后的通道（同换目标处交段：sub_split）
    seg_cut(g_occ_seg);
}
// 超长通道中途先交（开关 nvk_split_pass = 每段笔数，0 = 关）：上面只在通道外交，一个通道上千笔（3D 场景的 G-buffer 通道一个就三千多笔）
// 要等整个通道录完 GPU 才开工。这里在两笔绘制之间：本通道自开（或上次在这里切）以来已画满 N 笔，就结束通道、交出这一段，
// 下一笔绘制照常开通道——附件都是 LOAD（通道一开就把待折清除、刚建清零吃掉了，续开时没有清除负载），存储一律 STORE，内容接得上。
// 阈值按笔数、不按录制时长：同行两家一家按笔数（每通道 600 笔，一台骁龙 8 至尊版上 GPU 时间不增加：20.2–20.5 对 20.8–21.0 毫秒，
// 录完到 GPU 做完 10–33 → 6–10 毫秒），一家按时长（翻译超过 3 毫秒，那款 3D 游戏 25.5 → 30.0 帧，按它的翻译速度约合千笔）。
// 时长受首用管线编译这类停顿左右：几笔很慢的绘制也会被切，GPU 那头却没多少活，白付一次切段成本；笔数稳定、可复现。
// 切一段的固定成本（状态全部重发、附件多存 / 载一遍）见 sub_split 的说明，所以只对超长通道生效，且每次提交最多切 rp_split_pass_max 次。
// 不切的形态（rp_pass_split_ok 与下面）：用了遮挡计数的会话（槽按段声明、通道内的槽是连续计的）、影子附件（切一次要多拷回 / 拷进一整张）、
// 多重采样目标（多重采样附件存 / 载的带宽是单采样的数倍）、当前目标还挂着待折清除、诊断开关把载入或存储换成了 DONTCARE。
int rp_split_pass_draws = 600;   // 每段笔数（用例改小了测）
int rp_split_pass_max = 8;       // 每次提交里通道中途最多切几次（防退化）
static void pass_split(void) {
    struct rp_rec *const R = rp_rec_cur;
    if (!g_cmd || !g_sub || g_mid >= SUB_STEP - 4 || g_pass_cuts >= rp_split_pass_max || g_occ_used || g_occ_seg) return;
    const int thr = g_split_pass_thr;
    if (thr <= 0 || rp_pass_draws() < thr || !rp_pass_split_ok()) return;
    rp_pass_end(g_cmd);
    pf_add(RP_PERF_P_CUT_LONG, 1); g_pass_cuts++;
    { uint64_t nd = 0, ns = 0; rp_draw_stats(&nd, &ns); g_split_base = nd; }
    pf_add(RP_PERF_SEG_CUT_PASS, 1);
    seg_cut(0);
}
static void submit_pre(nvn_gpu_err *err) {
    struct rp_rec *const R = rp_rec_cur;
    if (!g_pre) return;
    nvn_gpu_cmd pc = g_pre;
    g_pre = NULL;
    pf_add(RP_PERF_SEG_PRE, 1);
    seg_commit_note(g_fence + g_mid + 1);
    if (!nvn_gpu_ok(rp_gt_commit(pc, g_fence + ++g_mid, pre_done, pre_note_make(), rp_frame(), err))) {
        rp_res_xfer_aborted(g_sub_serial);
        red("前置段提交失败：%s", err->why);
    }
}

// 中途交段本体（sub_split、pass_split 与第一次遮挡复位共用）：先交当前段，再开新段。交出去的这一段进不进 mids 看它自己声明没声明槽（g_occ_seg），
// next_occ 是新段要不要声明槽。调用方保证 g_cmd / g_sub 在、通道已收、中间值没用完。
static void seg_cut(int next_occ) {
    struct rp_rec *const R = rp_rec_cur;
    struct mid *m = calloc(1, sizeof *m);
    if (!m) { nvn_unimpl("timestamp", "segment_context_oom", NULL); return; } // 保留当前段，不丢捕获入口
    nvn_gpu_err err = {0};
    if (rp_tex_clear_active) rp_pass_land_tex_clear(g_cmd, RP_TF_FALL_BOUNDARY);
    const int was_idle = gpu_idle(); const uint64_t t_call = now_ns();
    submit_pre(&err);
    nvn_gpu_cmd c = g_cmd; g_cmd = NULL;
    struct nvn_gpu_dirty_submit *dirty = nvn_gpu_readback_dirty_take && nvn_gpu_readback_dirty_put
                                       ? nvn_gpu_readback_dirty_take(c) : NULL;
    if (m) { m->s = g_sub; m->ts = g_sub->ts_current; m->base = g_occ_base; m->t_commit = now_ns(); m->frame = rp_frame(); }
    if (g_occ_seg && !g_sub->oc) g_sub->oc = calloc(2048, sizeof *g_sub->oc);
    __atomic_add_fetch(&g_sub->refs, 1, __ATOMIC_ACQ_REL); m->counted = 1;
    g_sub->ts_current = NULL;
    seg_commit_note(g_fence + g_mid + 1); if (!nvn_gpu_ok(rp_gt_commit(c, g_fence + ++g_mid, mid_done, m, rp_frame(), &err))) red("中途交段失败：%s", err.why);
    idle_account(was_idle, t_call);
    pf_add(RP_PERF_SUBS, 1);
    g_occ_base = g_occ_next; g_occ_cur = -1; g_seg_serial++;
    g_occ_seg = next_occ;
    nvn_gpu_cmd_desc d = {g_occ_seg ? OCC_SLOTS : 0, "nvn submit"};
    if (!nvn_gpu_ok(nvn_gpu_cmd_begin(&d, &g_cmd, &err))) { g_cmd = NULL; red("中途交段后开新段失败：%s", err.why); }
    if (dirty) nvn_gpu_readback_dirty_put(g_cmd, dirty);
    rp_dirty_all();
}

static uint64_t sub_commit_body(void);
uint64_t nvn_be_sub_commit(void) {
    const uint64_t f = sub_commit_body();
    rp_tex_hold_end();
    rp_buf_hold_end();   // 回放窗口关（各条返回路径都经过这里）：窗口里别的线程销毁池延后的镜像缓冲此刻才放，命令已 cmd_ref 的由后端保活
    return f;
}
// 弱链接[replay]：rp_pass_flush_submit
void rp_pass_flush_submit(nvn_gpu_cmd c) __attribute__((weak));
static uint64_t sub_commit_body(void) {
    struct rp_rec *const R = rp_rec_cur;
    struct sub *s = g_sub;   // g_sub 留到线性回写登记之后再清（下面）
    if (rp_pass_flush_submit) rp_pass_flush_submit(g_cmd); else rp_pass_flush(g_cmd);   // 打开的通道与待折清除不跨提交（落地按「提交收尾」计数；单编本文件、通道换替身的宿主用例没有它）
    rp_tex_flush_linear_writes(g_cmd);   // 线性小渲染目标回写：拷进池镜像、登记 GPU 写（登记要 g_sub），做完由缓冲落地写回游戏内存
    rp_tex_gland_flush(g_cmd);   // 这次提交的 GPU 写都录完了：要落回游戏内存的贴图各级拷进暂存，做完的回调挂在本次提交上（rp_sub_defer）
    g_sub = NULL;
    if (!g_cmd) {   // 没有段（开段失败，或中途交段之后开新段失败）：副作用无处挂，按失败丢弃（不写假成功）
        if (s) sub_orphan(s);
        if (g_pre) {
            nvn_gpu_cmd_abort(g_pre);
            g_pre = NULL;
            rp_res_xfer_aborted(g_sub_serial);
        }
        // 时间线照样往前走一格：这次提交里的同步对象已经按 g_fence + SUB_STEP 发布（OP_FENCE_SYNC），中途交出去的段也已经用掉了这一格里的中间值。
        // 不走的话，下一次提交会把同一批值再用一遍（后端要求严格递增）。
        // 这一格还要有人点亮（审计 P1-174）：再开一个空段、以这一格的值提交，做完时完成值推到这一格，等它的游戏线程不必等下一次提交；
        //   游戏若先等这一格再发下一次提交，不点亮就互等。空段也开不出来时后端已在失败 / 关闭 / 内存耗尽，这一格按后端的失败口径处理，只报一次红。
        const uint64_t f = g_fence + SUB_STEP;
        nvn_gpu_err err = {0}; nvn_gpu_cmd_desc d = {0, "nvn submit (light fence)"}; nvn_gpu_cmd ec = NULL;
        if (!nvn_gpu_ok(nvn_gpu_cmd_begin(&d, &ec, &err)) || !ec) { static int said; if (!said++) red("开段失败后补点亮栅栏的空段也开不出来（之后同样的失败不再逐条报）：%s", err.why); }
        else if ((seg_commit_note(f), 0) || !nvn_gpu_ok(rp_gt_commit(ec, f, light_done, NULL, rp_frame(), &err))) red("补点亮栅栏的空段提交失败：%s", err.why);
        else pf_add(RP_PERF_SEG_LIGHT, 1);
        g_fence = f;
        return g_fence;
    }
    nvn_gpu_err err = {0}; uint64_t f = g_fence + SUB_STEP;
    const int was_idle = gpu_idle(); const uint64_t t_call = now_ns();
    submit_pre(&err);
    nvn_gpu_cmd c = g_cmd; g_cmd = NULL;
    // 契约：无论成败 done 恰好调一次（失败以 FAILED 调），所以 s 一定由 sub_done 释放
    uint64_t t0 = now_ns(); if (s) { s->t_commit = t0; s->frame = rp_frame(); s->fence = f; s->occ_base = g_occ_base; }
    if (s && (s->n || s->noe || s->ngw)) {
        const uint64_t m = (s->n > s->nfx ? EFX_TS : 0) | (s->nfx || s->noe ? EFX_FX : 0) | (s->ngw ? EFX_GW : 0);
        __atomic_store_n(&g_efx_ring[g_efx_head++ % EFX_RING], f | m, __ATOMIC_RELEASE);
        __atomic_store_n(&g_wait_effect_fence, f, __ATOMIC_RELEASE);
    }
    if (s && (s->nfx || s->noe || s->ngw)) g_effect_fence = f;   // 这次提交做完时有东西要写回游戏内存（事件、时间戳以外的计数器报告、遮挡结果、GPU 写的缓冲）
    if (s && (s->n || s->noe || s->ngw)) { pf_add(RP_PERF_FX_SUBS, 1); pf_add(RP_PERF_FX_OCC, (uint64_t)s->noe); pf_add(RP_PERF_FX_GW, (uint64_t)s->ngw); }   // 这次提交做完时有东西要写回游戏内存（事件、计数器报告、遮挡结果、GPU 写的缓冲）
    rc_commit(f);
    sub_record_readback(s, c);
    seg_commit_note(f); RP_TC("s2a.inflight", __atomic_add_fetch(&g_tr_inflight, 1, __ATOMIC_RELAXED)); if (!nvn_gpu_ok(rp_gt_commit(c, f, sub_done, s, rp_frame(), &err))) red("提交失败：%s", err.why);
    pf_add(RP_PERF_SEG_MAIN, 1);
    idle_account(was_idle, t_call);
    pf_add(RP_PERF_COMMIT_NS, now_ns() - t0); pf_add(RP_PERF_SUBS, 1);
    __atomic_store_n(&g_fence, f, __ATOMIC_RELEASE);   // 发布在回写环之后：等待线程按获取读到 f 时，这次提交的回写类别已经在环里（mid_only_ts）
    rp_debug_dump_poll(&g_fence);   // 调试开关 nvk_dump：有登记才做事
    return f;
}

// nvk_sync_lag=3：每帧只放行一次同步等待的额度。上屏时补一次，之后第一次 SyncWait 不真等，其余照旧。
// 用意：让下一帧的 CPU 回放与这一帧的显卡收尾重叠，同时保住帧内的新鲜度（帧内那几次等待仍然真等，
// 游戏的遮挡计数/条件判定拿到的是本帧已做完的结果），比「一律不等」轻得多。
static int g_lag_budget;
void rp_sync_lag_present(void) { static int on = -1; if (on < 0) on = nvk_sync_lag() == 3; if (on) __atomic_store_n(&g_lag_budget, 1, __ATOMIC_RELEASE); }
uint64_t nvn_be_last_fence(void) { return g_fence; }
// ---------- 提交之外的旁路段（ReadTexels 读 GPU 内容，rp_entry.c） ----------
// 开段 / 交段是 [提交] 角色、时间线要严格递增：调用方持提交锁（hle_nvn.c nvn_hle_submit_lock），且不在某次提交的回放里（rp_in_submit）。
// 栅栏值照常从 g_fence 往后取一格（SUB_STEP），之后的提交接着往后取；不碰遮挡、条件渲染、中途段、回写的账（旁路段没有这些）。
// 完成回调与 sub_done 同口径推进 g_done_fence。失败（含粘滞错误）照后端口径让时间线进失败终态：调用方必须在开段前挡住不能拷的参数。
static _Thread_local int g_in_submit;   // 本线程正在 nvn_be_submit 里（持着提交锁）
int rp_in_submit(void) { return g_in_submit; }
static void side_done(void *user, const nvn_gpu_done *d) {
    const uint64_t f = (uint64_t)(uintptr_t)user;
    if (d->status == NVN_GPU_DONE_FAILED) { red("旁路段失败：%s", d->why ? d->why : "?"); return; }
    uint64_t done = __atomic_load_n(&g_done_fence, __ATOMIC_RELAXED); if (f > done) __atomic_store_n(&g_done_fence, f, __ATOMIC_RELEASE);
}
nvn_gpu_cmd rp_side_begin(const char *label) {
    struct rp_rec *const R = rp_rec_cur;
    if (g_in_submit || g_sub || g_cmd) { nvn_unimpl("be", "side_segment_inside_submit", NULL); return NULL; }
    nvn_gpu_err err = {0}; nvn_gpu_cmd_desc d = {0, label}; nvn_gpu_cmd c = NULL;
    if (!nvn_gpu_ok(nvn_gpu_cmd_begin(&d, &c, &err)) || !c) { static int said; if (!said++) red("开旁路段失败（之后同样的失败不再逐条报）：%s", err.why); return NULL; }
    return c;   // 旁路段只放通道外的拷贝；下一次提交开段时状态照常全重发（nvn_be_sub_begin）
}
uint64_t rp_side_commit(nvn_gpu_cmd c) {
    if (!c) return 0;
    const uint64_t f = g_fence + SUB_STEP;
    nvn_gpu_err err = {0};
    g_fence = f;   // 先推进：提交失败时后端也已按这个值记了失败段，下一次提交必须取更大的值
    if (!nvn_gpu_ok(rp_gt_commit(c, f, side_done, (void *)(uintptr_t)f, rp_frame(), &err))) { red("旁路段提交失败：%s", err.why); return 0; }
    pf_add(RP_PERF_SEG_SIDE, 1);
    return f;
}
// 第 f 帧在 GPU 上的时间（毫秒，rp_gpu_time.h）；这一帧还有段没完成、有段没给时长、或没交段时 -1。rp_entry.c 的 nvn_be_gpu_ms 调
double rp_gpu_frame_ms(uint64_t f) { return rp_gt_frame_ms(f); }
uint64_t rp_sub_fence(void) { return g_fence + SUB_STEP; }   // 正在回放的这次提交最后一段的栅栏值（它中途先交的段取的值都比这个小）
int rp_fence_done(uint64_t f) { return __atomic_load_n(&g_done_fence, __ATOMIC_ACQUIRE) >= f; }
// 游戏调 QueueFinish 时要等到哪个栅栏值（前端在提交锁里取值，出了锁再等）。
// 真机上 Finish 等的是「显卡把已提交的都做完」。游戏能观察到的只有两样：做完时写回它内存的东西，和它之后再提交的活排在后面。
// 有的游戏每帧呈现前都调一次：回放完一帧之后在这里再等显卡把这一帧做完，显卡这一帧的活和下一帧的回放完全串着。
// 开关 nvk_finish_lag（缺省 1；0 = 照旧等到最后一次提交）：
//   缺省开的依据：一款每帧都调 Finish 的 3D 游戏真机同局对照，稳定场景 28.2 → 29.2–29.6 帧，画面一致、别的回写一样不少；
//   项目定的顺序是先把目标帧率做到、再压能耗。哪一款因为时间戳晚一帧出问题，用这个开关关掉来确认。
//   1 = 只等到「上一次 Finish 时的最后一次提交」和「最近一次有东西要写回的提交」里靠后的那个，显卡上最多压着一帧的活，
//       下一帧的回放与这一帧的显卡工作重叠。「有东西要写回」不算时间戳报告：它是测量值，游戏 Finish 之后读到的是上一帧的时间戳
//       （用它调动态分辨率的游戏晚一帧得到反馈）；事件、遮挡结果、别的计数器、显卡写的缓冲照等，一样不少；
//   2 = 诊断档：什么回写都不等。回写照常在提交做完时落地，游戏最多晚一帧看到。只用来量上限，不是产品行为。
// 配套在 rp_buf.c：每次这样放行一帧，池镜像换到另一份（rp_buf_frame_flip），这一帧直接写的那份显卡已经不读了。
void rp_buf_frame_flip(void);
uint64_t nvn_be_finish_publish(void) {
    uint64_t last = g_fence; int lag = nvn_plat_flag("nvk_finish_lag", 1);
    if (!lag) { g_finish_prev = last; return last; }
    uint64_t t = lag == 2 || g_finish_prev > g_effect_fence ? g_finish_prev : g_effect_fence;
    g_finish_prev = last;
    if (t < last) { rp_buf_frame_flip(); pf_add(RP_PERF_FIN_SKIP, (last - t) / SUB_STEP); }   // 有提交没等：它可能还在读当前这份镜像
    return t;
}
// Finish 的等待单独记账：WAIT_* 记的是游戏主动等同步对象（nvnSyncWait 等），FINISH 记 QueueFinish。
// 分开才知道每帧 27–38 毫秒的等围栏里各占多少——两条路的根治法不一样（见 nvn_be_finish_publish 的开关说明）。
void nvn_be_finish_wait(uint64_t fence) {
    if (!fence) return;
    uint64_t t0 = now_ns(), c0 = thr_cpu_ns();
    RP_TB("s2a:finishwait"); nvn_gpu_rc r = nvn_gpu_fence_wait(fence, 5000000000ull, NULL); RP_TE();
    { uint64_t w = now_ns() - t0; pf_add(RP_PERF_WAIT_FIN_N, 1); pf_add(RP_PERF_WAIT_FIN_NS, w); fl_fence(w); }
    { uint64_t c1 = thr_cpu_ns(); if (c0 && c1 >= c0) pf_add(RP_PERF_WAIT_CPU_NS, c1 - c0); }
    (void)r;   // 时间线已失败时这里也等不到：失败本身已在 sub_done 报红，Finish 不因此卡游戏线程
}

// WAIT_* 记的是游戏主动等同步对象的次数 / 耗时。入口先看这段活是不是早就做完（rp_fence_done）：是的话不必再下去等，
// 但仍照旧记一次 WAIT_N / WAIT_NS（耗时只含这次判定），另记一个 WAIT_ALREADY_N——它不为 0 说明我们把已完成的等待也当成了阻塞在等。
static int g_wrote_since_wait;   // 本轮等待之后有没有「显卡写游戏缓冲」的活（定义在 rp_post_gpu_write_rows 上面）
// 诊断（debug.s2a.nvk_wait_log，缺省 0）：游戏真等同步对象时，记下等的是哪一帧的活、前面还有几次提交没完成、是不是因为有待落地的写才不能放行，
// 每 5 秒一行汇总。上屏时 rp_present 记下当时的最新栅栏（g_rp_present_fence），比它新的就是「本帧的活」。
uint64_t g_rp_present_fence;
// 跨帧重叠原型（nvk_sync_lag=6，缺省不是它）：游戏上屏后等「刚交的这一帧」时，改成只等到「上一帧」做完——显卡上最多压一帧，
//   CPU 回放下一帧和显卡做这一帧重叠。和诊断档 5（一律不等）的区别：有界（一帧）、每帧只换一次池镜像、按类数出「晚落地」的回写。
//   晚落地 = 等待被放行之后才写回游戏内存的 GPU 结果（显卡写的缓冲 / 计数器报告 / 遮挡结果），游戏最多晚一帧看到；
//   风险是游戏在放行后改了同一处内存、又被晚到的回写盖掉。这里先数出来（判据：同锚截图 + 负对照），不改落地行为。
uint64_t g_rp_present_prev_fence;
static uint64_t g_lag6_release_fence, g_lag6_flip_fence;
static uint64_t g_lag6_n, g_lag6_real_n, g_lag6_late_gw, g_lag6_late_rep, g_lag6_late_occ, g_lag6_late_subs;
static int lag6_late_note(uint64_t fence, int ngw, int nrep, int nocc) {   // 完成回调里：这次提交的回写是不是晚落地
    if (!fence || fence > __atomic_load_n(&g_lag6_release_fence, __ATOMIC_ACQUIRE)) return 0;
    if (!(ngw || nrep || nocc)) return 1;
    __atomic_fetch_add(&g_lag6_late_subs, 1, __ATOMIC_RELAXED); __atomic_fetch_add(&g_lag6_late_gw, (uint64_t)ngw, __ATOMIC_RELAXED); __atomic_fetch_add(&g_lag6_late_rep, (uint64_t)nrep, __ATOMIC_RELAXED); __atomic_fetch_add(&g_lag6_late_occ, (uint64_t)nocc, __ATOMIC_RELAXED);
    return 1;
}
// 本帧中间放行（开关 nvk_sync_mid，缺省 1；只在 nvk_sync_lag=6 下生效）：游戏等本帧中间的栅栏时，回放已经录完那次提交、
//   所等区间 (已完成, 栅栏] 里没有事件 / 别的计数器 / 遮挡 / 显卡写缓冲回写（只有时间戳或什么都没有），就不等显卡做完。
// 为什么数据上安全：
//   · 回放录一次提交时，用到的池页要么直写进镜像、要么拷进暂存录成 GPU 拷贝（rp_buf.c sync_write）——录完之后显卡只读镜像 / 暂存，
//     不再读游戏内存；游戏放行后改写自己的内存，影响不到在飞的活。之后再直写镜像前先看这份镜像上一次用它的提交做完没有
//     （rp_buf.c rp_fence_done(m->prev_fence)），没做完就录成 GPU 上有序的拷贝，不会写进显卡正在读的内容。
//   · 游戏等完能读到的显卡结果只剩时间戳：晚一次提交落地，读到的是旧测量值；与 ADR-015 跨帧重叠同一类风险，按 g_lag6_release_fence 照样数晚落地。
//   · GPU 写贴图的落回走读时同步（游戏读到时在缺页里等那次提交），不经这里。
//   · 前提：池一律走镜像，后端不导入游戏内存给 GPU 直读（nvn_gpu_buf_wrap 回 UNSUPPORTED）。哪天接了零拷贝池后备，这里必须改成真等。
// 有界：上屏后等刚交的那一帧仍按 lag6 只放行到上一帧做完；本帧中间放行只让游戏在本帧之内领先显卡。
static int sync_mid_on(void) { static int v = -1; if (v < 0) v = nvn_plat_flag("nvk_sync_mid", 1) != 0; return v; }
static uint64_t g_mid_n;   // 本帧中间放行次数（读数，进跨帧重叠那一行）
static int mid_only_ts(uint64_t done, uint64_t fence) {   // (done, fence] 里的回写只有时间戳；环转过 done 之后证明不了就回 0
    uint64_t in = 0, oldest = UINT64_MAX;
    for (int i = 0; i < EFX_RING; i++) {
        const uint64_t e = __atomic_load_n(&g_efx_ring[i], __ATOMIC_ACQUIRE), ef = e & ~(uint64_t)(SUB_STEP - 1);
        if (!e) continue;
        if (ef < oldest) oldest = ef;
        if (ef > done && ef <= fence) in |= e & (SUB_STEP - 1);
    }
    if (__atomic_load_n(&g_efx_head, __ATOMIC_RELAXED) >= EFX_RING && oldest > done) return 0;   // 区间里可能有被覆盖掉的项
    return !(in & (EFX_FX | EFX_GW));
}
static int wait_log_on(void) { static int v = -1; if (v < 0) v = nvn_plat_flag("nvk_wait_log", 0); return v; }
static void wait_log(uint64_t fence, uint64_t ns, int effect) {
    static uint64_t t_last, n, ns_all, n_cur, ns_cur, n_prev, ns_prev, n_eff, age_sum, ahead_sum, max_ns;
    const uint64_t done = __atomic_load_n(&g_done_fence, __ATOMIC_ACQUIRE), pres = __atomic_load_n(&g_rp_present_fence, __ATOMIC_RELAXED);
    const int cur = fence > pres;
    n++; ns_all += ns; if (ns > max_ns) max_ns = ns; n_eff += effect != 0;
    if (cur) { n_cur++; ns_cur += ns; } else { n_prev++; ns_prev += ns; }
    age_sum += g_fence > fence ? (g_fence - fence) / SUB_STEP : 0; ahead_sum += fence > done ? (fence - done + SUB_STEP - 1) / SUB_STEP : 0;
    const uint64_t now = now_ns(); if (!t_last) t_last = now;
    if (now - t_last >= 5000000000ull) {
        char b[400]; snprintf(b, sizeof b, "同步等待（真等，5 秒）：%llu 次共 %.1f 毫秒、最长 %.1f；等本帧的活 %llu 次 %.1f 毫秒、等上一帧及更早 %llu 次 %.1f 毫秒；"
            "被待落地的写挡住放行 %llu 次；等的栅栏平均比最新提交早 %.1f 次、等时前面还有 %.1f 次提交没完成",
            (unsigned long long)n, ns_all / 1e6, max_ns / 1e6, (unsigned long long)n_cur, ns_cur / 1e6, (unsigned long long)n_prev, ns_prev / 1e6,
            (unsigned long long)n_eff, n ? (double)age_sum / n : 0.0, n ? (double)ahead_sum / n : 0.0);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
        t_last = now; n = ns_all = n_cur = ns_cur = n_prev = ns_prev = n_eff = age_sum = ahead_sum = max_ns = 0;
    }
}
// ---- 回写读时等（开关 nvk_lwb_readwait = 目标长度上限字节，缺省 0 关；建议 128）----
// 跨帧重叠（nvk_sync_lag=6）放行游戏的同步等待时，那次提交里贴图拷进游戏内存的线性回写往往还没落地：游戏若马上读，读到的是上一次的值。
//   01007EF00011E000 湖面白块就是这样：游戏代码读一块 128 字节的贴图回读，读到晚一帧的值就把湖面算成白的；只对 ≤128 字节的目标这样做，湖面就不白。
// 做法：放行时，所放行区间里还没落地、长度不超过上限的线性回写目标，所在页交给 nvn_dirty 加读保护；游戏代码真读到时在缺页里等那次提交落地
//   （上限 100 毫秒）再重执行，宿主代码碰到只解除不等；提交落地前先解除。不读就不等，所以平时几乎不花时间。
// 持续性：同一块目标连续回写超过 nvk_lwb_readwait_m 次（缺省 100）就不再保护（稳态每帧都回写的，游戏晚一帧看到也照旧），
//   空过 nvk_lwb_readwait_idle 帧（缺省 60）没回写就从头数。
// nvn_dirty 的入口按弱符号声明：只链回放核心的宿主用例里没有 nvn_dirty.c，开关缺省关时不会调用。
// 弱链接[replay]：nvn_dirty_rw_enable（nvn_dirty.c，宿主用例不链）
// 弱链接[replay]：nvn_dirty_rw_arm（同上）
// 弱链接[replay]：nvn_dirty_rw_land（同上）
// 弱链接[replay]：nvn_dirty_rw_stats（同上）
void nvn_dirty_rw_enable(int (*)(uint64_t)) __attribute__((weak)); int nvn_dirty_rw_arm(const void *, size_t, uint64_t) __attribute__((weak));
void nvn_dirty_rw_land(uint64_t) __attribute__((weak)); void nvn_dirty_rw_stats(uint64_t *) __attribute__((weak));
enum { LRW_N = 256, LRW_T = 128 };
static struct { uint64_t addr, len, fence; uint8_t skip, landed; } g_lrw[LRW_N];   // landed 用 __atomic 读写   // 提交线程写，放行（游戏线程）与落地（完成线程）读
static uint32_t g_lrw_n;
static struct { uint64_t addr, len, frame; uint32_t n; } g_lrw_t[LRW_T];   // 持续性计数，只在提交线程里动
static int lrw_cap(void) {
    static int v = -1;
    if (v < 0) { const int c = nvn_plat_flag("nvk_lwb_readwait", 0); v = c > 0 && nvn_dirty_rw_enable && nvn_dirty_rw_arm && nvn_dirty_rw_land ? c : 0; if (v) nvn_dirty_rw_enable(rp_fence_done); }
    return v;
}
static int lrw_persist_pass(uint64_t addr, uint64_t len) {   // 1 = 这块已连续回写太多次，不再保护
    static int m = -1, idle = -1;
    if (m < 0) { m = nvn_plat_flag("nvk_lwb_readwait_m", 100); idle = nvn_plat_flag("nvk_lwb_readwait_idle", 60); }
    const uint64_t f = rp_frame(); int slot = -1, old = 0;
    for (int i = 0; i < LRW_T; i++) {
        if (g_lrw_t[i].len == len && g_lrw_t[i].addr == addr) { slot = i; break; }
        if (!g_lrw_t[i].len) { slot = i; g_lrw_t[i].addr = addr; g_lrw_t[i].len = len; g_lrw_t[i].n = 0; g_lrw_t[i].frame = f; break; }
        if (g_lrw_t[i].frame < g_lrw_t[old].frame) old = i;
    }
    if (slot < 0) { slot = old; g_lrw_t[slot].addr = addr; g_lrw_t[slot].len = len; g_lrw_t[slot].n = 0; g_lrw_t[slot].frame = f; }
    if (f - g_lrw_t[slot].frame > (uint64_t)idle) g_lrw_t[slot].n = 0;
    g_lrw_t[slot].frame = f;
    return ++g_lrw_t[slot].n > (uint32_t)m;
}
void rp_lrw_note(uint64_t addr, uint64_t len) {   // 线性回写已编进这次提交（提交线程，rp_res.c）
    const int cap = lrw_cap();
    if (!cap || !len || len > (uint64_t)cap) return;
    const uint32_t i = g_lrw_n++ % LRW_N;
    __atomic_store_n(&g_lrw[i].landed, 1, __ATOMIC_RELEASE);   // 先作废旧项，再改内容
    g_lrw[i].addr = addr; g_lrw[i].len = len; g_lrw[i].fence = rp_sub_fence(); g_lrw[i].skip = (uint8_t)lrw_persist_pass(addr, len);
    __atomic_store_n(&g_lrw[i].landed, 0, __ATOMIC_RELEASE);
}
static void lrw_release(uint64_t prev, uint64_t fence) {   // 游戏线程，跨帧重叠放行时
    if (!lrw_cap()) return;
    for (int i = 0; i < LRW_N; i++)
        if (!__atomic_load_n(&g_lrw[i].landed, __ATOMIC_ACQUIRE) && g_lrw[i].fence > prev && g_lrw[i].fence <= fence && !g_lrw[i].skip && !rp_fence_done(g_lrw[i].fence))
            (void)nvn_dirty_rw_arm((const void *)(uintptr_t)g_lrw[i].addr, (size_t)g_lrw[i].len, g_lrw[i].fence);
}
static void lrw_land(uint64_t fence) {   // 完成线程，这次提交的回写落地前
    if (!lrw_cap()) return;
    for (int i = 0; i < LRW_N; i++) if (g_lrw[i].fence == fence) __atomic_store_n(&g_lrw[i].landed, 1, __ATOMIC_RELEASE);
    nvn_dirty_rw_land(fence);
}
void rp_lrw_present(void) {   // 上屏线程：每 600 帧一行读数
    if (!lrw_cap() || !nvn_dirty_rw_stats) return;
    static uint64_t n; if (++n % 600) return;
    uint64_t v[8]; nvn_dirty_rw_stats(v);
    char b[260]; snprintf(b, sizeof b, "回写读时等（nvk_lwb_readwait=%d，累计）：武装 %llu、没武装成 %llu；游戏代码真等 %llu 次共 %.1f 毫秒、最长 %.1f 毫秒、超时 %llu；宿主代码只解除 %llu；过期缺页重执行 %llu",
        lrw_cap(), (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2], (double)v[3] / 1e3, (double)v[4] / 1e3, (unsigned long long)v[5], (unsigned long long)v[6], (unsigned long long)v[7]);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
}
int nvn_be_wait(uint64_t fence, uint64_t timeout_ns) {
    if (!fence) return 1;
    if (fence >= g_fence) pf_add(RP_PERF_WAIT_LATEST_N, 1);   // 异步回放估算：等的是最近一次提交的栅栏，异步后这一等要把回放队列整条跑空
    uint64_t t0 = now_ns();
    if (rp_fence_done(fence)) {
        uint64_t w = now_ns() - t0; pf_add(RP_PERF_WAIT_NS, w); pf_add(RP_PERF_WAIT_N, 1); pf_add(RP_PERF_WAIT_ALREADY_N, 1); fl_fence(w);
        if (&nvn_vk_diag_hooks && nvn_vk_diag_hooks.guest_fast) nvn_vk_diag_hooks.guest_fast(fence, t0, w, 0);
        return 1;
    }
    {   // 开关 debug.s2a.nvk_sync_lag（缺省 0 = 旧行为：真等）：
        //   1 = 允许「最多一次提交还在显卡上飞」：等的时候若这一栅栏只领先已完成值一格就不真等（返回已满足），
        //       下一次提交前换一份池镜像（照 nvk_finish_lag 的做法，见 rp_buf_frame_flip），让 CPU 回放与显卡执行重叠。
        //       代价：游戏在这之后读 GPU 回写的内存最多晚一次提交看到。两份镜像决定了这里只能放行一格。
        //   2 = 诊断档：一律不等（量重叠上限；池镜像只有两份，可能读错内容，不用于出货）。
        // 缺省 1 只允许没有待落地副作用的提交重叠。不能以“只晚一帧”为由放行缓冲写：
        // CPU 在等待成功后复用池时，完成回调仍会把旧镜像写回这个地址（见坑记录 SyncWait 回写覆盖）。
        static int lag = -1; if (lag < 0) lag = nvk_sync_lag();   /* 缺省 NVK_SYNC_LAG_DEFAULT（6，有界跨帧重叠）；1 = 原来的行为 */
        if (lag == 6) {
            { extern int s2a_hle_cmdshadow_quar_frames; if (!s2a_hle_cmdshadow_quar_frames) s2a_hle_cmdshadow_quar_frames = 6; }   // 游戏领先一帧：被覆盖的录制多留几帧
            const uint64_t prev = __atomic_load_n(&g_rp_present_prev_fence, __ATOMIC_ACQUIRE), cur = __atomic_load_n(&g_rp_present_fence, __ATOMIC_ACQUIRE);
            if (prev && fence > prev && fence <= cur) {   // 等的是刚上屏的这一帧：只等到上一帧做完
                if (!rp_fence_done(prev)) { __atomic_fetch_add(&g_lag6_real_n, 1, __ATOMIC_RELAXED); (void)nvn_gpu_fence_wait(prev, timeout_ns, NULL); __atomic_store_n(&g_wrote_since_wait, 0, __ATOMIC_RELEASE); }
                if (__atomic_load_n(&g_lag6_release_fence, __ATOMIC_ACQUIRE) < fence) __atomic_store_n(&g_lag6_release_fence, fence, __ATOMIC_RELEASE);
                if (g_lag6_flip_fence != cur) { g_lag6_flip_fence = cur; rp_buf_frame_flip(); }   // 每帧只换一次镜像
                const uint64_t k = __atomic_add_fetch(&g_lag6_n, 1, __ATOMIC_RELAXED);
                if (!(k % 600)) { char b[340]; snprintf(b, sizeof b, "跨帧重叠（nvk_sync_lag=6）：近 600 次放行里真等上一帧 %llu 次；同期本帧中间放行 %llu 次；晚落地的提交 %llu 次（显卡写的缓冲 %llu 段、计数器 / 事件 %llu 条、遮挡 %llu 条）",
                        (unsigned long long)__atomic_exchange_n(&g_lag6_real_n, 0, __ATOMIC_RELAXED), (unsigned long long)__atomic_exchange_n(&g_mid_n, 0, __ATOMIC_RELAXED), (unsigned long long)__atomic_exchange_n(&g_lag6_late_subs, 0, __ATOMIC_RELAXED), (unsigned long long)__atomic_exchange_n(&g_lag6_late_gw, 0, __ATOMIC_RELAXED),
                        (unsigned long long)__atomic_exchange_n(&g_lag6_late_rep, 0, __ATOMIC_RELAXED), (unsigned long long)__atomic_exchange_n(&g_lag6_late_occ, 0, __ATOMIC_RELAXED)); nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b); }
                lrw_release(prev, fence);   // 回写读时等：所放行区间里还没落地的小块回写目标加读保护（开关关时直接返回）
                uint64_t w = now_ns() - t0; pf_add(RP_PERF_WAIT_NS, w); pf_add(RP_PERF_WAIT_N, 1); pf_add(RP_PERF_WAIT_FAKED_N, 1); fl_fence(w); return 1;
            }
            const uint64_t done = __atomic_load_n(&g_done_fence, __ATOMIC_ACQUIRE);
            if (sync_mid_on() && fence > cur && fence <= __atomic_load_n(&g_fence, __ATOMIC_ACQUIRE) && mid_only_ts(done, fence)) {   // 本帧中间的等待（见 sync_mid_on）
                if (__atomic_load_n(&g_lag6_release_fence, __ATOMIC_ACQUIRE) < fence) __atomic_store_n(&g_lag6_release_fence, fence, __ATOMIC_RELEASE);   // 之后落地的时间戳按晚落地数
                __atomic_fetch_add(&g_mid_n, 1, __ATOMIC_RELAXED);
                lrw_release(done, fence);
                uint64_t w = now_ns() - t0; pf_add(RP_PERF_WAIT_NS, w); pf_add(RP_PERF_WAIT_N, 1); pf_add(RP_PERF_WAIT_FAKED_N, 1); fl_fence(w); return 1;
            }
        } else if (lag > 0) {
            uint64_t done = __atomic_load_n(&g_done_fence, __ATOMIC_ACQUIRE);
            uint64_t ahead = fence > done ? (fence - done + SUB_STEP - 1) / SUB_STEP : 0;
            int allow = (uint64_t)lag >= ahead || lag >= 2;
            if (lag == 3) {   // 每帧一次：从上屏之后补的额度里扣，扣完就真等
                if (__atomic_load_n(&g_lag_budget, __ATOMIC_ACQUIRE) > 0 && __atomic_sub_fetch(&g_lag_budget, 1, __ATOMIC_ACQ_REL) >= 0) allow = 1;
                else allow = 0;
            }
            if (lag == 4) {   // 数据相关：显卡这一栅栏之前有没有写过游戏缓冲
                allow = (ahead == 0) || !__atomic_load_n(&g_wrote_since_wait, __ATOMIC_ACQUIRE);
            }
            // 等待成功之后游戏可以立刻复用池内存。尚未落地的 GPU 写、事件或遮挡结果
            // 不能放行：双镜像只保护 GPU 读，不会阻止完成回调覆盖新的 CPU 写。
            // 时间戳同样会覆盖游戏内存，SyncWait 不能像 Finish 一样排除它；只读提交仍保留重叠。
            if (lag != 5 && __atomic_load_n(&g_wait_effect_fence, __ATOMIC_ACQUIRE) > done) {   // 5 = 诊断档：连待落地的写也不管，一律不等（量跨帧重叠的上限；可能读到旧数据、画面不对，不用于出货）
                if (allow) {   // 只因回写改成真等：按所等区间 (done, fence] 里待落地的回写类别记账
                    uint64_t in = 0;
                    for (int i = 0; i < EFX_RING; i++) { const uint64_t e = __atomic_load_n(&g_efx_ring[i], __ATOMIC_ACQUIRE), ef = e & ~(uint64_t)(SUB_STEP - 1); if (ef > done && ef <= fence) in |= e & (SUB_STEP - 1); }
                    if (in & EFX_TS) pf_add(RP_PERF_WAIT_EFX_TS, 1);
                    if (in & EFX_FX) pf_add(RP_PERF_WAIT_EFX_FX, 1);
                    if (in & EFX_GW) pf_add(RP_PERF_WAIT_EFX_GW, 1);
                    if (!in) pf_add(RP_PERF_WAIT_EFX_LATER, 1);
                }
                allow = 0;
            }
            if (allow) {
                RP_TC("s2a.wait_skipped", 1); RP_TC("s2a.wait_skipped", 0);
                rp_buf_frame_flip();
                uint64_t w = now_ns() - t0; pf_add(RP_PERF_WAIT_NS, w); pf_add(RP_PERF_WAIT_N, 1); pf_add(RP_PERF_WAIT_FAKED_N, 1); fl_fence(w);
                if (&nvn_vk_diag_hooks && nvn_vk_diag_hooks.guest_fast) nvn_vk_diag_hooks.guest_fast(fence, t0, w, 1);
                return 1;
            }
        } }
    const int eff_blocked = __atomic_load_n(&g_wait_effect_fence, __ATOMIC_ACQUIRE) > __atomic_load_n(&g_done_fence, __ATOMIC_ACQUIRE);
    const uint64_t tw0 = wait_log_on() ? now_ns() : 0;
    const uint64_t c0 = thr_cpu_ns();
    RP_TB(eff_blocked ? "s2a:syncwait-effect" : "s2a:syncwait");
    nvn_gpu_rc r = nvn_gpu_fence_wait(fence, timeout_ns, NULL);
    RP_TE();
    { uint64_t c1 = thr_cpu_ns(); if (c0 && c1 >= c0) pf_add(RP_PERF_WAIT_CPU_NS, c1 - c0); }
    __atomic_store_n(&g_wrote_since_wait, 0, __ATOMIC_RELEASE);   // 真等过：显卡写的缓冲已经落地
    if (tw0) wait_log(fence, now_ns() - tw0, eff_blocked);
    { uint64_t w = now_ns() - t0; pf_add(RP_PERF_WAIT_NS, w); pf_add(RP_PERF_WAIT_N, 1); fl_fence(w); }
    // 时间线已失败：再等也不会完成。按「已结束」放行，让游戏线程不死等；失败本身已在 sub_done 报红
    return nvn_gpu_ok(r) || r.code == NVN_GPU_E_FAILED || r.code == NVN_GPU_E_DEVICE;
}

static uint64_t g_fx_types;
uint64_t rp_fx_report_types(void) { return __atomic_exchange_n(&g_fx_types, 0, __ATOMIC_RELAXED); }
static void post_event(volatile uint32_t *val, uint32_t mode, uint32_t v) {
    struct rp_rec *const R = rp_rec_cur;
    struct sub *s = g_sub; if (!s || !val) return;
    if (s->n == s->cap) { int cap = s->cap ? s->cap * 2 : 8; struct post *np = realloc(s->p, (size_t)cap * sizeof *np); if (!np) { red("%s", "回写表扩不了，这条事件 / 计数器回写丢了"); return; } s->p = np; s->cap = cap; }
    s->p[s->n++] = (struct post){.val=val, .mode=mode, .v=v}; s->nfx++; pf_add(RP_PERF_FX_EVENT, 1);
}
// 一笔读回可有多行与多个层：先全登记，再交给后端；失败撤销本笔全部登记。
// 仅登记真正写到的行，不把行间 / 片间填充覆盖回游戏内存。
// 数据相关重叠（nvk_sync_lag=4）：这一栅栏之后是否有「显卡会写游戏缓冲」的活。有 → 真等（游戏接下来要读它）；
// 没有（只画不写）→ 放行，让 CPU 回放与显卡执行重叠。计算派发写存储缓冲 / 存储图像时走 rp_post_gpu_write* 登记，这里就是信号源。
#ifdef S2A_GPU_LAND_TEST
int s2a_test_fail_gw_alloc;
#endif
// 弱链接[replay]：rp_rec_gw
void rp_rec_gw(uint64_t addr, uint64_t bytes, uint64_t row, uint32_t rows, uint32_t images) __attribute__((weak));   // 逐帧记录（rp_draw.c）：只编回放核一部分的单测不链它
static int post_gpu_write_rows(uint64_t addr, uint64_t bytes, uint64_t copy_bytes, uint64_t row, uint64_t image,
                               uint32_t rows, uint32_t images, unsigned source, nvn_gpu_buf mirror, uint64_t mirror_off) {
    struct rp_rec *const R = rp_rec_cur;
    __atomic_store_n(&g_wrote_since_wait, 1, __ATOMIC_RELEASE);
    if (rp_rec_gw) rp_rec_gw(addr, bytes, row, rows, images);
    struct sub *s = g_sub; uint64_t count = (uint64_t)rows * images;
    if (!s) return 0;
    if (!bytes || !count || count > (uint64_t)(INT_MAX - s->ngw)) goto incomplete;
    int start = s->ngw, need = start + (int)count;
    if (need > s->gwcap) {
        int cap = s->gwcap ? s->gwcap : 4;
        while (cap < need && cap <= INT_MAX / 2) cap *= 2;
        if (cap < need) cap = need;
        if ((size_t)cap > SIZE_MAX / sizeof *s->gw) goto incomplete;
#ifdef S2A_GPU_LAND_TEST
        struct gw_ev *n = s2a_test_fail_gw_alloc ? NULL : realloc(s->gw, (size_t)cap * sizeof *n);
        s2a_test_fail_gw_alloc = 0;
#else
        struct gw_ev *n = realloc(s->gw, (size_t)cap * sizeof *n);
#endif
        if (!n) goto incomplete;
        s->gw = n; s->gwcap = cap;
    }
    // 只有单笔（存储缓冲写）才允许并进本次提交里已有的登记：多行的失败回滚只能撤掉「这一次新记的」，已有那条被扩大后缩不回去
    // （扩出去的字节从没被显卡写过，落地会拿镜像里可能偏旧的内容盖掉游戏内存）。
    const int tag_source = &nvn_vk_diag_hooks && nvn_vk_diag_hooks.land_span && rp_buf_gpu_write_note_source;
    for (uint32_t z = 0; z < images; z++) for (uint32_t y = 0; y < rows; y++) {
        int merged = 0;
        uint64_t key = 0, at = addr + (uint64_t)z * image + (uint64_t)y * row;
        int *merge = count == 1 ? &merged : NULL;
        uint64_t id = mirror && rp_buf_gpu_write_note_ssbo
            ? rp_buf_gpu_write_note_ssbo(at, bytes, copy_bytes, &key, merge, mirror, mirror_off)
            : tag_source ? rp_buf_gpu_write_note_source(at, bytes, copy_bytes, &key, merge, source)
                         : rp_buf_gpu_write_note_prefix(at, bytes, copy_bytes, &key, merge);
        if (!id) {
            while (s->ngw > start) { struct gw_ev v = s->gw[--s->ngw]; rp_buf_gpu_write_land(v.pool_key, v.id, 0); }
            goto incomplete;
        }
        if (merged) continue;   // 并进了本次提交已记的一条，它的落地项已在本次提交的表里
        s->gw[s->ngw++] = (struct gw_ev){.pool_key = key, .id = id};
    }
    return 1;
incomplete:
    s->gw_incomplete = 1;
    return 0;
}
int rp_post_gpu_write_rows(uint64_t addr, uint64_t bytes, uint64_t row, uint64_t image, uint32_t rows, uint32_t images) {
    return post_gpu_write_rows(addr, bytes, bytes, row, image, rows, images, NVN_GPU_LAND_IMAGE, NULL, 0);
}
int rp_post_gpu_write_prefix(uint64_t addr, uint64_t len, uint64_t copy_len) {
    return post_gpu_write_rows(addr, len, copy_len, len, len, 1, 1, NVN_GPU_LAND_CS_PREFIX, NULL, 0);
}
int rp_post_gpu_write_source(uint64_t addr, uint64_t len, unsigned source) {
    return post_gpu_write_rows(addr, len, len, len, len, 1, 1, source, NULL, 0);
}
int rp_post_gpu_write_ssbo(uint64_t addr, uint64_t len, uint64_t copy_len, nvn_gpu_buf mirror, uint64_t mirror_off) {
    return post_gpu_write_rows(addr, len, copy_len, len, len, 1, 1, 0, mirror, mirror_off);
}
int rp_post_gpu_write(uint64_t addr, uint64_t len) { return rp_post_gpu_write_source(addr, len, NVN_GPU_LAND_COPY); }

// 还没写回的时间戳报告（每条都记）：记录地址 → 在途条数。游戏线程读到 0 时等这条写回（nvn_be_report_settle）。
//   不等的后果（真机，洞里静止）：引擎测时对象每帧读完就把记录清零再登记，偶尔我们还没写回它就来读，读到 0，拿它和另一条相减得到天文数字，
//   动态分辨率就此误降。等上限 REPORT_SETTLE_NS：失败 / 丢掉的提交也会减账，所以正常不会等满，等满就照旧返回 0。
enum { REPORT_PEND_N = 512 }; 
#define REPORT_SETTLE_NS 60000000ull
static struct { uint64_t addr; uint32_t n; } g_rpend[REPORT_PEND_N]; static pthread_mutex_t g_rpend_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_rpend_cv = PTHREAD_COND_INITIALIZER;
static uint64_t g_rpend_n[3];   // 等到了 / 等满没等到 / 读到 0 但没有在途的（游戏自己的 0）
static uint64_t g_rpend_cap_ns = REPORT_SETTLE_NS; static int g_rpend_waiting;   // 等待上限（单测可改）/ 正在条件变量上等的线程数（持锁读写）
void rp_report_settle_stats(uint64_t w[3]) { for (int i = 0; i < 3; i++) w[i] = __atomic_load_n(&g_rpend_n[i], __ATOMIC_RELAXED); }
// 单测用：换等待上限（返回旧值）；读正在等的线程数——确认等的人已进入等待再发完成，不靠睡眠抢时间
uint64_t rp_report_settle_cap(uint64_t ns) { pthread_mutex_lock(&g_rpend_mu); const uint64_t o = g_rpend_cap_ns; g_rpend_cap_ns = ns; pthread_mutex_unlock(&g_rpend_mu); return o; }
int rp_report_settle_waiting(void) { pthread_mutex_lock(&g_rpend_mu); const int n = g_rpend_waiting; pthread_mutex_unlock(&g_rpend_mu); return n; }
static int rpend_find(uint64_t addr, int make) {   // 持锁
    const uint32_t h = (uint32_t)((addr >> 4) * 0x9E3779B97F4A7C15ull >> 55);
    int empty = -1;
    for (uint32_t q = 0; q < REPORT_PEND_N; q++) { const int i = (int)((h + q) & (REPORT_PEND_N - 1)); if (g_rpend[i].n && g_rpend[i].addr == addr) return i; if (!g_rpend[i].n && empty < 0) empty = i; }
    return make ? empty : -1;
}
static int rpend_add(uint64_t addr) { pthread_mutex_lock(&g_rpend_mu); const int i = rpend_find(addr, 1); if (i >= 0) { g_rpend[i].addr = addr; g_rpend[i].n++; } pthread_mutex_unlock(&g_rpend_mu); return i >= 0; }
static void rpend_done(uint64_t addr) { pthread_mutex_lock(&g_rpend_mu); const int i = rpend_find(addr, 0); if (i >= 0) g_rpend[i].n--; pthread_cond_broadcast(&g_rpend_cv); pthread_mutex_unlock(&g_rpend_mu); }
void nvn_be_report_settle(const void *rec);
void nvn_be_report_settle(const void *rec) {
    const uint64_t a = (uint64_t)(uintptr_t)rec;
    pthread_mutex_lock(&g_rpend_mu);
    if (rpend_find(a, 0) < 0) { __atomic_fetch_add(&g_rpend_n[2], 1, __ATOMIC_RELAXED); pthread_mutex_unlock(&g_rpend_mu); return; }
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); const uint64_t t = (uint64_t)ts.tv_nsec + g_rpend_cap_ns; ts.tv_sec += (time_t)(t / 1000000000ull); ts.tv_nsec = (long)(t % 1000000000ull);
    int ok = 0;
    g_rpend_waiting++;
    while (!(ok = rpend_find(a, 0) < 0) && pthread_cond_timedwait(&g_rpend_cv, &g_rpend_mu, &ts) != ETIMEDOUT) { }
    g_rpend_waiting--;
    if (!ok) ok = rpend_find(a, 0) < 0;
    __atomic_fetch_add(&g_rpend_n[ok ? 0 : 1], 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_rpend_mu);
}
static void post_report(uint64_t addr, uint32_t type) {
    struct rp_rec *const R = rp_rec_cur;
    struct sub *s = g_sub; if (!s || !addr) return;
    if (s->n == s->cap) { int cap = s->cap ? s->cap * 2 : 8; struct post *np = realloc(s->p, (size_t)cap * sizeof *np); if (!np) { red("%s", "回写表扩不了，这条事件 / 计数器回写丢了"); return; } s->p = np; s->cap = cap; }
    struct post p = {.report = addr, .type = type};
    if (type == NVN_COUNTER_TYPE_TIMESTAMP || type == NVN_COUNTER_TYPE_TIMESTAMP_TOP) {
        nvn_gpu_caps caps; nvn_gpu_caps_get(&caps);
        p.tracked = (uint8_t)rpend_add(addr);
        const int dev = !(caps.caps & NVN_GPU_CAP_REPORT_TIMESTAMP) && (caps.caps & NVN_GPU_CAP_REPORT_TS_DEVICE)
                        && nvn_plat_flag("nvk_ts_true", 1);   // 关：不录设备钟，走无能力回落（完成回调同一刻写），见 g_ts_true_n 上的注释
        if (g_cmd && ((caps.caps & NVN_GPU_CAP_REPORT_TIMESTAMP) || dev)) {
            if (!s->ts_current) {
#ifdef S2A_TEST_TS_ALLOC
                extern int s2a_test_fail_ts_alloc;
                struct ts_segment *t = s2a_test_fail_ts_alloc ? NULL : calloc(1, sizeof *t);
#else
                struct ts_segment *t = calloc(1, sizeof *t);
#endif
                if (t) { t->next = s->ts_head; s->ts_head = s->ts_current = t; }
                else { p.slot = UINT32_MAX; }
            }
            if (s->ts_current && s->ts_current->count < NVN_GPU_TIMESTAMP_SLOTS) {
                p.ts = s->ts_current; p.slot = p.ts->count++; p.dev = (uint8_t)dev;
                if (!dev) rp_pass_flush(g_cmd); // 延后折叠的清除须先于这个报告；不跨报告位置重排。设备钟那条不收：它只用来拉开先后，折叠着的清除挪到这条之后差不到一次清除的时间，
                                                // 收了每帧多拆 14–23 个通道（真机平原 / 洞里两局：187.9 → 211.1、125.4 → 139.3），洞里静止周期 +5.8%
                nvn_gpu_timestamp(g_cmd, p.slot, type);
            }
        }
        if (!p.ts && p.slot != UINT32_MAX) __atomic_fetch_add(&g_ts_fallbacks, 1, __ATOMIC_RELAXED);
    }
    s->p[s->n++] = p; if (type != NVN_COUNTER_TYPE_TIMESTAMP && type != NVN_COUNTER_TYPE_TIMESTAMP_TOP) s->nfx++; pf_add(RP_PERF_FX_REPORT, 1); __atomic_fetch_or(&g_fx_types, 1ull << (type & 63), __ATOMIC_RELAXED);
}

void nvn_be_sub_index(const uint64_t *h, int n) { (void)h; (void)n; }     // 存储前瞻索引：通道规划接上时再建
// 本次提交还没回放的命令列表（nvn_be_submit 每回放一条之前给出它后面的那些；提交做完给 NULL）。首遇推演（rp_draw.c rp_peek.inc）接着当前列表往后看用
static const uint64_t *g_rest_h; static int g_rest_n;
void nvn_be_exec_rest(const uint64_t *h, int n) { g_rest_h = h; g_rest_n = n; }
// 首遇推演往后看命令流的起点：命令循环此刻的这一条（*at）、各层 OP_CALL 返回后接着执行的位置（(*conts)[0 .. 返回值 - 1]，
//   最里层在最后）、本次提交剩下的命令列表。只在回放线程上、回放过程中调（一次提交回放完 *at 就过期了）
int rp_exec_cursor(const uint8_t **at, const uint8_t *const **conts, const uint64_t **rest, int *nrest) {
    struct rp_rec *const R = rp_rec_cur;   // S2Arm：录制上下文（全局量经 R 宏访问）
    *at = g_exec_at; *conts = g_ret_cont; *rest = g_rest_h; *nrest = g_rest_n;
    return g_ret_n;
}

// ---------- 主循环 ----------
static int rec_bad(op_hdr h) { return h.size < 8 || (h.size & 7) || h.op >= OP_NVN2_END_ || h.op == OP_BEGIN; }

// 逐命令类型的耗时（开关 nvk_exec_tm 打开时才记）：窗口末尾由 rp_exec_dump_ops 取前几名，看「其余」那部分到底是哪些命令占的。
static uint64_t g_op_ns[64];
void rp_exec_dump_ops(char *b, size_t n) {
    if (!n || !b) return;
    size_t o = 0; b[0] = 0;
    for (int r = 0; r < 6; r++) {
        int best = -1;
        for (int i = 0; i < 64; i++) if (g_op_ns[i] && (best < 0 || g_op_ns[i] > g_op_ns[best])) best = i;
        if (best < 0) break;
        o += (size_t)snprintf(b + o, n - o, "%s%s %.1f 毫秒", r ? "、" : "", rp_op_name((uint32_t)best), (double)g_op_ns[best] / 1e6);
        g_op_ns[best] = 0;
        if (o >= n) break;
    }
}
// 帧级账（给「长帧」日志用）：本帧回放花了多久、画了多少笔、提交几次。上屏那边发现帧间隔异常时取走打印。
// 三个量是进程累计（只增，回放侧照旧 fetch_add）；「取走本帧」= 与上次取时的累计相减（只有 [上屏] 一处取）。
// 这样池统计（rp_present.c，开关 pool_stats）能直接读累计做跨帧读数，回放热路径不为它多加一条指令。
static uint64_t g_fr_exec_ns, g_fr_draws, g_fr_subs;
void rp_frame_take(uint64_t *exec_ns, uint64_t *draws, uint64_t *subs) {
    static uint64_t last_ns, last_dr, last_sb;
    const uint64_t ns = __atomic_load_n(&g_fr_exec_ns, __ATOMIC_RELAXED), dr = __atomic_load_n(&g_fr_draws, __ATOMIC_RELAXED), sb = __atomic_load_n(&g_fr_subs, __ATOMIC_RELAXED);
    *exec_ns = ns - last_ns; *draws = dr - last_dr; *subs = sb - last_sb;
    last_ns = ns; last_dr = dr; last_sb = sb;
}
uint64_t rp_present_draw_count(void) { return __atomic_load_n(&g_fr_draws, __ATOMIC_RELAXED); }
void rp_exec_totals(uint64_t *exec_ns, uint64_t *subs) { *exec_ns = __atomic_load_n(&g_fr_exec_ns, __ATOMIC_RELAXED); *subs = __atomic_load_n(&g_fr_subs, __ATOMIC_RELAXED); }
// 长帧行：既有格式一字不动，末尾追一句「本帧」分项（只在 nvk_hitch_log 打开且帧间隔超阈值时由 [上屏] 调）。
// gap_ns：这一帧的帧间隔；exec_ns / draws / subs：上一帧的回放账（rp_frame_take）；fr：上一帧的分项（rp_fr_perf_take）。
// 合计 = 取程序 + 顶点流 + 取贴图 + 开通道 + 取管线 + 动态状态 + 绑定 + 后端绘制 + 收尾（九项按顺序占一笔绘制的整段）+ 派发；
// 「后端取与设」「管线缓存写盘」嵌套在取管线里，只作细分，不再加进合计（加了就是重复计）。
// 其余 = 回放 - 合计：回放里还没归因的部分（命令循环本身、传输 / 清除 / 换目标 / 状态等命令，以及中途跳过的绘制没记完的那一步）。
// 线程：[上屏]。不取时刻、不分配；返回 snprintf 的返回值（截断时调用方可按它判）。
int rp_hitch_line(char *b, size_t n, uint64_t gap_ns, uint64_t exec_ns, uint64_t draws, uint64_t subs, const uint64_t fr[RP_FR_N]) {
    if (!b || !n) return 0;
    const uint64_t sum = fr[RP_FR_PROG] + fr[RP_FR_PREP] + fr[RP_FR_TEX] + fr[RP_FR_PASS] + fr[RP_FR_PIPE] + fr[RP_FR_DYN] + fr[RP_FR_BIND] + fr[RP_FR_DRAW] + fr[RP_FR_TAIL] + fr[RP_FR_DISP];
    return snprintf(b, n,
        "长帧 %.1f 毫秒（上一帧：回放 %.1f 毫秒、绘制 %llu 笔、提交 %llu 次）；本帧 取程序 %.2f（%llu 笔）、顶点流 %.2f、取贴图 %.2f、开通道 %.2f、取管线 %.2f（后端取设 %.2f、管线缓存写盘 %.2f）、动态状态 %.2f、绑定 %.2f、后端绘制 %.2f、收尾 %.2f、派发 %.2f 毫秒；合计 %.2f 毫秒（回放里其余 %.2f 毫秒）",
        (double)gap_ns / 1e6, (double)exec_ns / 1e6, (unsigned long long)draws, (unsigned long long)subs,
        (double)fr[RP_FR_PROG] / 1e6, (unsigned long long)fr[RP_FR_PROG_N],
        (double)fr[RP_FR_PREP] / 1e6, (double)fr[RP_FR_TEX] / 1e6, (double)fr[RP_FR_PASS] / 1e6, (double)fr[RP_FR_PIPE] / 1e6,
        (double)fr[RP_FR_PGET] / 1e6, (double)fr[RP_FR_PLC] / 1e6,
        (double)fr[RP_FR_DYN] / 1e6, (double)fr[RP_FR_BIND] / 1e6, (double)fr[RP_FR_DRAW] / 1e6, (double)fr[RP_FR_TAIL] / 1e6, (double)fr[RP_FR_DISP] / 1e6,
        (double)sum / 1e6, (double)exec_ns / 1e6 - (double)sum / 1e6);
}

// 长帧第二行：贴图建 / 暂存拆账 / demand 等管线 / 缺页（nvk_hitch_log；fr 的扩展槽由 rp_present.c 填）。
int rp_hitch_detail_line(char *b, size_t n, const uint64_t fr[RP_FR_N]) {
    if (!b || !n) return 0;
    return snprintf(b, n,
        "长帧拆账：贴图建 %llu 张 %.2fms（视图 %.2f、CPU解排 %.2f）；暂存 新%llu块 %.1fMB 分配%.2f 映射%.2f 拷贝%.2f 录制%.2f 命中%llu 未中%llu 淘汰%llu；缺页%llu；等管线 %.2fms/%llu 次 队列%llu worker核0x%llx 编译%.2fms/%llu 次 最大%.2f",
        (unsigned long long)fr[RP_FR_IMG_N], (double)fr[RP_FR_IMG_NS] / 1e6, (double)fr[RP_FR_VIEW_NS] / 1e6, (double)fr[RP_FR_TEX_DESW_NS] / 1e6,
        (unsigned long long)fr[RP_FR_STG_NEW_N], (double)fr[RP_FR_STG_NEW_B] / 1048576.0,
        (double)fr[RP_FR_BUF_ALLOC_NS] / 1e6, (double)fr[RP_FR_BUF_MAP_NS] / 1e6,
        (double)fr[RP_FR_STG_CP_NS] / 1e6, (double)fr[RP_FR_STG_REC_NS] / 1e6,
        (unsigned long long)fr[RP_FR_STG_HIT], (unsigned long long)fr[RP_FR_STG_MISS], (unsigned long long)fr[RP_FR_STG_EVICT],
        (unsigned long long)fr[RP_FR_MINFLT],
        (double)fr[RP_FR_DEM_WAIT_NS] / 1e6, (unsigned long long)fr[RP_FR_DEM_WAIT_N], (unsigned long long)fr[RP_FR_DEM_QMAX],
        (unsigned long long)fr[RP_FR_DEM_CPU], (double)fr[RP_FR_DEM_CMP_NS] / 1e6, (unsigned long long)fr[RP_FR_DEM_CMP_N],
        (double)fr[RP_FR_DEM_CMP_MAX] / 1e6);
}
// 回放一条命令列表；返回这次调用花的时间（纳秒：只有 nvk_exec_tm 打开时才有值，给父层的 OP_CALL 账扣子列表用）。
// 语义：帧级回放耗时（长帧日志的「回放 xx 毫秒」）只在最外层（g_ret_n == 0，即 nvn_be_submit 直接调进来的那一次）
//   取一次时刻、在唯一出口（下面 out:）累加一次：OP_END 与坏记录（rec_bad）都走同一个出口，不会每层各加一次
//   （N 层放大 N 倍），也不会像修前 rec_bad 那条路漏计。里层的 OP_CALL 子列表不动帧级账——它的时间已经包括在
//   最外层的墙钟里。iOS 蓝本 nvn_mtl.m 的 nvn_be_exec 用显式返回栈（g_cstk_ret）逐条走，天然没有「每层各记一段」
//   的形态；这里把同一条口径做成结构：最外层取时刻 + 单点退出累加。
// 线程：[提交]（回放线程）；OP_CALL 的递归也在同一条线程上，嵌套深度记在 g_ret_n。
// 生命周期：无（只读命令流，写帧级账 / 逐命令账两个全局计数器）。
// 出错：没有失败路径；坏记录与深度超限按未接登记后照常结束本列表（不返回假成功）。
// #658：仅保存正式解码后的第一条及标量元数据，不读取 GPU 参数/count 内容。
struct rp_count_group { p_draw dr; p_draw_idx di; const void *rec; uint32_t n; int indexed; uint64_t stride; };
// 攒批只在当前 exec_list 同步执行，沿用它已取出的录制上下文。
static void count_flush(struct rp_rec *R, struct rp_count_group *g, int tm) {
    if (!g->n) return;
    uint64_t t = tm ? now_ns() : 0;
    rp_draw_count_batch(g_cmd, g->indexed ? NULL : &g->dr, g->indexed ? &g->di : NULL, g->rec, g->n, g->stride);
    if (tm) pf_add(RP_PERF_EXEC_DRAW_NS, now_ns() - t);
    g->n = 0;
}
static void count_feed(struct rp_rec *R, struct rp_count_group *g, const p_draw *dr, const p_draw_idx *di, const void *rec, int tm) {
    (void)tm;
    int ix = di != NULL;
    uint64_t cnt = ix ? di->mdi_cnt : dr->mdi_cnt, ind = ix ? di->ind : dr->ind;
    int32_t seq = ix ? di->mdi_i : dr->mdi_i;
    uint64_t first = g->indexed ? g->di.ind : g->dr.ind;
    uint64_t oldcnt = g->indexed ? g->di.mdi_cnt : g->dr.mdi_cnt;
    int same = g->n && g->n < 1024 && ix == g->indexed && cnt == oldcnt && seq == (int32_t)g->n;
    if (same) same = ix ? di->prim == g->di.prim && di->itype == g->di.itype && di->ibuf == g->di.ibuf : dr->prim == g->dr.prim && dr->tfc == g->dr.tfc;
    uint64_t stride = g->stride;
    if (same && g->n == 1) { if (ind <= first) same = 0; else stride = ind - first; }
    if (same && (stride < (ix ? 20u : 16u) || (stride & 3) || stride > UINT32_MAX)) same = 0;
    if (same && ((uint64_t)g->n > (UINT64_MAX - first) / stride || ind != first + g->n * stride)) same = 0;
    if (same) { g->n++; g->stride = stride; if (g->n == 1024) count_flush(R, g, 0); return; }
    count_flush(R, g, 0);   // 调用处 t_cmd 已覆盖本次绘制，避免重复计时。
    if (!cnt || seq != 0) { rp_draw(g_cmd, dr, di, rec); return; }
    g->indexed = ix; g->rec = rec; g->n = 1; g->stride = ix ? 20 : 16;
    if (ix) g->di = *di; else g->dr = *dr;
}
#ifdef S2A_RP_EXEC_TEST_COUNT_EXIT
void s2a_rp_test_count_exit(uint32_t pending);
#endif
// 回放循环的安全点。交给录制线程的常量缓冲拷贝（rp_draw.c alloc_fill → nvn_gpu_arena_fill）在提交返回前才保证拷完，
//   回放线程在命令之间停驻时它们可能还在别的线程上读游戏内存；停世界只等客体线程，不等录制线程。所以真要停驻时先把它们
//   收回（rp_ub_fill_fence 覆盖整个地址空间：还没开始的由本线程代拷，正在拷的等它拷完），再停驻。平台没有带收尾的安全点时退回原样。
// 待折清除持有本段保活的宿主视图、清除值与纹理描述副本，恢复后按命令顺序兑现。
void nvn_plat_safepoint_quiesce(void (*quiesce)(void)) __attribute__((weak));
static void replay_quiesce(void) { rp_ub_fill_fence(0, UINT64_MAX); }
static void replay_safepoint(void) { if (nvn_plat_safepoint_quiesce) nvn_plat_safepoint_quiesce(replay_quiesce); else nvn_plat_safepoint(); }

// 未列出的命令可能观察先前写入，先兑现待清。
static int tex_clear_can_cross(uint32_t op) {
    switch (op) {
        case OP_DRAW_TEX: return nvn_plat_flag("nvk_clear_tex_delay", 1) != 0;
        case OP_SET_RT: case OP_SCISSOR: case OP_VIEWPORTS: case OP_DEPTH_RANGE:
        case OP_DEPTH_CLAMP: case OP_VP_SWIZZLE: case OP_BIND_PROGRAM: case OP_BIND_STATE:
        case OP_BIND_VATTR: case OP_BIND_VSTREAM: case OP_BIND_VBUF: case OP_BIND_UBO: case OP_BIND_SSBO:
        case OP_BIND_TEX: case OP_BIND_TEX1: case OP_BIND_SAMP: case OP_BIND_IMG:
        case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: case OP_STENCIL: case OP_POLY_OFFSET:
        case OP_BLEND_COLOR: case OP_RAST_DISCARD: case OP_PRIM_RESTART: case OP_SET_PATCH_SIZE:
        case OP_ALPHA_REF: case OP_PUSH_CONST: case OP_DRAW: case OP_DRAW_IDX: case OP_CLEAR_TEX:
        case OP_BARRIER: case OP_CLEAR_COLOR: case OP_CLEAR_DS:
        case OP_COPY_T2T: case OP_COPY_B2T: case OP_COPY_T2B:
            return 1;
        default:
            return 0;
    }
}

static uint64_t exec_list(const uint8_t *p) {
    struct rp_rec *const R = rp_rec_cur;
    hot_claim();
    static int inited; if (!inited) { inited = 1; rp_state_reset(); }
    struct rp_count_group count_group = {0};
    if (!p) {
#ifdef S2A_RP_EXEC_TEST_COUNT_EXIT
        s2a_rp_test_count_exit(count_group.n);
#endif
        return 0;   // 没有列表：不取时刻、不计时（上沿允许 nvn_be_exec(NULL)）
    }
    // 回放耗时按命令类别分（开关 debug.s2a.nvk_exec_tm，缺省 0）：绘制类 vs 其余（传输 / 整屏清除 / 派发 / 状态），
    // 用来判「回放总时长里有多少不在 rp_draw 的各步上」。取时刻本身有开销，只在量的时候开。
    static int tm = -1;
    if (tm < 0) tm = nvn_plat_flag("nvk_exec_tm", 0) != 0;
    const int outer = g_ret_n == 0;   // 最外层：帧级账只在这里记
    // 最外层为帧级账取时刻；里层只在逐命令计时打开时取，用来自报本层耗时（父层 OP_CALL 要扣掉子列表）。
    const int timed = outer || tm;
    const uint64_t t0 = timed ? now_ns() : 0;
    for (;;) {
        replay_safepoint();   // 一次提交可连续回放数秒：让平台的停世界事务在命令之间越过本线程（nvn_plat.h）
        op_hdr h; memcpy(&h, p, sizeof h);
        if (rec_bad(h)) {
            count_flush(R, &count_group, tm);
            if (rp_tex_clear_active) rp_pass_land_tex_clear(g_cmd, RP_TF_FALL_BOUNDARY);
            nvn_unimpl("rec", "bad_record", p);
            break;   // 按这条列表的 END 处理：走下面唯一的出口
        }
        g_exec_at = p;   // 下面刷出攒批绘制时往后看遮挡计数从这里起（rp_occl_live）
        if ((h.op != OP_DRAW && h.op != OP_DRAW_IDX && h.op != OP_JUMP) || g_rc_skip) count_flush(R, &count_group, tm);
        else if (h.op != OP_JUMP && !count_group.n && !g_rc_skip) sub_split_pass();
        if (rp_tex_clear_active && !tex_clear_can_cross(h.op)) {
            enum rp_tex_fold_result reason = RP_TF_FALL_BOUNDARY;
            if (h.op == OP_END) reason = RP_TF_FALL_END;
            rp_pass_land_tex_clear(g_cmd, reason);
        }
        uint64_t t_cmd = tm ? now_ns() : 0;
        const void *a = p + 8;
        switch (h.op) {
            case OP_END: goto out;   // 唯一出口：帧级账在那边按「是否最外层」累加一次
            case OP_JUMP: { const uint8_t *t; memcpy(&t, a, 8); p = t; continue; }
            case OP_CALL: { uint64_t t; memcpy(&t, a, 8);
                if (g_ret_n >= 64) { nvn_unimpl("rec", "call_depth_over_64", p); break; }
                {   // #768338 安全阀（同 nvn_mtl.m OP_CALL，判据在 hle_nvn.c nvn_cmd_call_target）：目标落在命令记录区却不是任何录制的句柄
                    //   （它的录制被覆盖、块已被别的录制复用）→ 记红、跳过这次调用，不执行不相干的内容；还在隔离区的旧录制照常执行
                    uint64_t to; int ck = nvn_cmd_call_resolve_rec(a, h.size, &to); if (ck == 2) { t = to; ck = 0; }   // 同一设备地址上有新录制：跳到它（同真机，#768338 根修）
                    if (ck < 0) { static unsigned n; if (n++ < 8) { char m[200]; snprintf(m, sizeof m, "command-list call into reused host blocks: target %#llx is no recording's handle, call skipped (depth %d)", (unsigned long long)t, g_ret_n);
                        nvn_plat_log(NVN_PLAT_LOG_RED, "replay", m); } break; }
                }
                {   // 环路保护：目标已经在调用栈上（列表直接或间接调自己）就跳过。正常录制不会成环；跨帧重叠下出现过
                    //   「旧句柄被解析到同地址的新录制、而新录制正是调用者」→ 无限递归、整帧卡死（11-23 play-def）
                    int cyc = 0; for (int ci = 0; ci < g_ret_n && !cyc; ci++) cyc = g_call_stack[ci] == t;
                    if (cyc) { nvn_unimpl("rec", "call_cycle_skipped", p); break; }
                }
                g_call_stack[g_ret_n] = t; g_ret_cont[g_ret_n] = p + h.size;
                g_ret_n++; uint64_t sub = exec_list((const uint8_t *)(uintptr_t)t); g_ret_n--; g_ret_cont[g_ret_n] = NULL;
                // 逐命令账：OP_CALL 只记这个记录自身的递归开销（取参数、压 / 弹一层），子列表里每条命令已经在子层各自记过；
                // 记整段会把同一批命令算两遍（与帧级账那条是同一个毛病的两半）。t_cmd 在子列表开始前取、now 在它返回后取，
                // 单调钟下 now - t_cmd 一定大于 sub，不会回绕。
                if (tm) { uint64_t dns = now_ns() - t_cmd - sub;
                    pf_add(RP_PERF_EXEC_OTHER_NS, dns); if (h.op < 64) __atomic_fetch_add(&g_op_ns[h.op], dns, __ATOMIC_RELAXED); }
                break; }
            case OP_SIGNAL_EVENT: { volatile uint32_t *val; uint32_t m, v; memcpy(&val, a, 8); memcpy(&m, (const uint8_t *)a + 8, 4); memcpy(&v, (const uint8_t *)a + 12, 4);
                if (g_exec_skip_defer) break;   // 并行录制者：事件回写登记已由前缀走按流序做过
                if (m & NVN_EV_WAIT) nvn_unimpl("op", "OP_SIGNAL_EVENT+WAIT", p);   // GPU 侧等事件：跨队列顺序接上时做
                else post_event(val, m, v);
                break; }
            case OP_REPORT_COUNTER: { uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, (const uint8_t *)a + 8, 8);
                if (!g_exec_skip_defer && s2a_nvn_render_cond()) rc_note(ad, t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP);   // 条件渲染注记归前缀走
                if (t == NVN_COUNTER_TYPE_SAMPLES_PASSED) occ_report(g_cmd, ad);
                else post_report(ad, (uint32_t)t);
                break; }
            case OP_RESET_COUNTER: { uint64_t t; memcpy(&t, a, 8); if (t == NVN_COUNTER_TYPE_SAMPLES_PASSED) occ_reset(g_cmd); break; }   // 其余计数器的报告值本来就写 0，复位无事可做
            case OP_RENDER_COND: rc_cond(a); break;
            case OP_DRAW: {
                if (g_rc_skip) break;
                if (!count_group.n) { const uint64_t ps0 = tm ? now_ns() : 0; pass_split(); if (tm) pf_add(RP_PERF_PSPLIT_NS, now_ns() - ps0); }
                p_draw t; const p_draw *dr = draw_rec(a, h.size, &t);
                if (rp_tex_clear_active && (dr->ind || dr->tfc)) rp_pass_land_tex_clear(g_cmd, RP_TF_FALL_READ);
                rp_draw_stream = p; count_feed(R, &count_group, dr, NULL, p, tm); rp_draw_stream = NULL;
                break; }
            case OP_DRAW_IDX: {
                if (g_rc_skip) break;
                if (!count_group.n) { const uint64_t ps0 = tm ? now_ns() : 0; pass_split(); if (tm) pf_add(RP_PERF_PSPLIT_NS, now_ns() - ps0); }
                p_draw_idx t; const p_draw_idx *di = draw_idx_rec(a, h.size, &t);
                if (rp_tex_clear_active && di->ind) rp_pass_land_tex_clear(g_cmd, RP_TF_FALL_READ);
                rp_draw_stream = p; count_feed(R, &count_group, NULL, di, p, tm); rp_draw_stream = NULL;
                break; }
            case OP_MULTI_DRAW: { if (g_rc_skip) break; if (!count_group.n) pass_split(); p_multi_draw m; if (h.size - 8 < sizeof m) { nvn_unimpl("rec", "multi_draw_short", p); break; } memcpy(&m, a, sizeof m); rp_multi_draw(g_cmd, &m, p); break; }
            case OP_SET_RT: { p_set_rt t; rp_pass_set_rt(g_cmd, set_rt_rec(a, h.size, &t)); sub_split(); break; }
            case OP_CLEAR_COLOR: if (!g_rc_skip) rp_pass_clear_color(g_cmd, a, p); break;
            case OP_CLEAR_DS: if (!g_rc_skip) rp_pass_clear_ds(g_cmd, a, p); break;
            case OP_BARRIER: { int32_t bits; memcpy(&bits, a, 4); rp_pass_barrier((uint32_t)bits); if (g_cmd) nvn_gpu_barrier_note(g_cmd, (uint32_t)bits); break; }
            case OP_COPY_T2B: rp_pass_flush_copy(g_cmd); rp_op_copy_t2b(g_cmd, a, p); break;
            case OP_CLEAR_TEX:
                if (!rp_tex_clear_active) rp_pass_flush(g_cmd);
                rp_op_clear_tex(g_cmd, a, p);
                break;
            case OP_DRAW_TEX: { if (g_rc_skip) break; p_draw_tex t; if (h.size - 8 < sizeof t) { nvn_unimpl("rec", "draw_tex_short", p); break; } memcpy(&t, a, sizeof t); rp_op_draw_tex(g_cmd, &t, p); break; }   // 通道内画，不收通道
            case OP_COPY_B2T: rp_pass_flush_copy(g_cmd); rp_op_copy_b2t(g_cmd, a, p); break;   // 传输在通道外
            case OP_COPY_T2T: rp_pass_flush_copy(g_cmd); rp_op_copy_t2t(g_cmd, a, p); break;   // 先落地待折清除：拷贝可能读写那些目标
            case OP_UPDATE_UB: if (!rp_op_update_ub_gpu(g_cmd, a, p)) rp_op_update_ub(a, p); break;   // 碰到还没落地的 GPU 写才走 GPU（#1022）
            case OP_COPY_B2B: if (!rp_op_copy_b2b_gpu(g_cmd, a, p)) rp_op_copy_b2b(a, p); break;
            case OP_CLEAR_BUF: if (!rp_op_clear_buf_gpu(g_cmd, a, p)) rp_op_clear_buf(a, p); break;
            case OP_WAIT_SYNC: {
                const sync_t *s; void *ev; uint64_t v;
                memcpy(&s, a, sizeof s);
                if (g_exec_skip_defer) break;   // 并行录制者：同步校验已由前缀走做过
                if (!s || !sync_published(s, NULL)) nvn_unimpl("sync", "wait_sync_unpublished", p);
                else if (sync_ext(s, &ev, &v)) nvn_unimpl("sync", "wait_sync_external", p);
                // 已发布的 NVN 栅栏在同一后端队列上，之前的工作按提交顺序执行；无需 CPU 等待。
                break;
            }
            case OP_FENCE_SYNC: { sync_t *s; memcpy(&s, a, 8); if (s && !g_exec_skip_defer) sync_publish(s, g_fence + SUB_STEP); break; }   // 本次提交主段的栅栏值；并行录制者由前缀走发布
            case OP_DISPATCH: {
                const p_dispatch *dp = a; static int said;   // 调试开关 nvk_drawlog：头几次把它的输入列出来
                if (said < 6 && nvn_plat_flag("nvk_drawlog", 0)) { said++; char b[700]; int o = snprintf(b, sizeof b, "计算派发 %dx%dx%d 间接 %#llx 着色器键 %02x%02x%02x%02x 有效 %d；", dp->x, dp->y, dp->z, (unsigned long long)dp->ind,
                        rp_S.skey[5][0], rp_S.skey[5][1], rp_S.skey[5][2], rp_S.skey[5][3], rp_S.skey_ok >> 5 & 1);
                    for (int i = 0; i < 16; i++) if (rp_S.ubo[5][i].addr) o += snprintf(b + o, sizeof b - (size_t)o, " 常量%d(%llu)", i, (unsigned long long)rp_S.ubo[5][i].size);
                    for (int i = 0; i < 16; i++) if (rp_S.ssbo[5][i].addr) o += snprintf(b + o, sizeof b - (size_t)o, " 存储%d(%llu)", i, (unsigned long long)rp_S.ssbo[5][i].size);
                    for (int i = 0; i < 32; i++) if (rp_S.img[5][i]) o += snprintf(b + o, sizeof b - (size_t)o, " 图像%d(#%llu)", i, (unsigned long long)(rp_S.img[5][i] & 0xFFFFF));
                    for (int i = 0; i < 32; i++) if (rp_S.tex[5][i]) o += snprintf(b + o, sizeof b - (size_t)o, " 贴图%d(#%llu)", i, (unsigned long long)(rp_S.tex[5][i] & 0xFFFFF));
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "dispatch", b); }
                rp_dispatch(g_cmd, dp, p);
                break; }
            default:
                if (!rp_state_op(h.op, a, h.size)) nvn_unimpl("op", rp_op_name(h.op), p);
                break;
        }
        if (h.op == OP_DRAW || h.op == OP_DRAW_IDX) __atomic_fetch_add(&g_fr_draws, 1, __ATOMIC_RELAXED);   // 帧级账：这一帧画了多少笔
        // OP_CALL 不在这里记：它只记递归自身的开销（见上面的 case），子列表各自记过
        if (tm && h.op != OP_CALL) {
            uint64_t dns = now_ns() - t_cmd;
            if (h.op == OP_DRAW || h.op == OP_DRAW_IDX) pf_add(RP_PERF_EXEC_DRAW_NS, dns); else { pf_add(RP_PERF_EXEC_OTHER_NS, dns); if (h.op < 64) __atomic_fetch_add(&g_op_ns[h.op], dns, __ATOMIC_RELAXED); }
        }
        p += h.size;
    }
out:
#ifdef S2A_RP_EXEC_TEST_COUNT_EXIT
    s2a_rp_test_count_exit(count_group.n);
#endif
    // 到这里组一定已 flush：空指针早返在建组前，bad_record / OP_END 已 flush。
    {
        const uint64_t t1 = timed ? now_ns() : 0;
        // 帧级账只由最外层累加一次：里层的时间已经包括在外层的墙钟里，再记一层就是重复统计。
        if (outer) __atomic_fetch_add(&g_fr_exec_ns, t1 - t0, __ATOMIC_RELAXED);
        return tm ? t1 - t0 : 0;   // 子列表耗时交给父层的 OP_CALL 账
    }
}

// 前端（hle_nvn.c → nvn_be_submit）的唯一入口：每次提交的每条命令列表调一次，g_ret_n 为 0，也就是「最外层」。
// ---------- 并行回放切 chunk 规划（开关 debug.s2a.nvk_par_chunks，缺省 0 = 关；>1 = chunk 数上限）----------
// 预扫本提交（沿 JUMP 链、递归 CALL，与 exec_list 同套解析）：数通道、记顶层关通道边界（指针 + 累计通道数）、
// 记 hazard / defer 归因；再按 rp_split_plan_bounds 规划 chunk。本轮只落规划与覆盖率统计，执行仍串行。
// 前缀走 rp_prefix_walk：把 defer 类命令的 CPU 侧效果（段栅栏发布、事件回写登记、同步校验、条件渲染判定、
//   计数器报告的条件渲染注记）与状态类命令（rp_state_op）在主线程按流序做掉，供后续轮并行录制者以
//   skip_defer 模式从快照起跑；录制侧命令（绘制 / 通道 / 时间戳查询 / 回写表项）一律不碰。
static struct rp_split_stat { uint64_t subs, split, hazard, capped, passes, chunks, defer, calls; } g_spst;
static uint32_t g_sp_hz[64];   // 含该 hazard 命令的提交数（归因用）：跨提交累计，与 g_spst 同属全局，只在提交线程的预扫里写
#define g_sp_b      (R->sp_b)
#define g_sp_nb     (R->sp_nb)
#define g_sp_passes (R->sp_passes)
#define g_sp_steps  (R->sp_steps)
#define g_sp_stop   (R->sp_stop)
#define g_sp_defer  (R->sp_defer)
#define g_sp_seen   (R->sp_seen)
#define g_sp_plan   (R->sp_plan)
#define g_sp_plan_n (R->sp_plan_n)
#define g_sp_last_bound (R->sp_last_bound)   // 上一个边界记到的累计通道数
#define g_sp_depth  (R->sp_depth)            // 当前递归深度（切点只记顶层）
const rp_split_plan *rp_split_current_plan(void) { struct rp_rec *const R = rp_rec_cur; return g_sp_plan_n > 1 ? &g_sp_plan : NULL; }
static void rp_split_bound_at(const uint8_t *next);
static void rp_split_walk(const uint8_t *q, unsigned depth) {
    struct rp_rec *const R = rp_rec_cur;
    g_sp_depth = depth;
    for (;;) {
        if (++g_sp_steps > (1u << 20)) { g_sp_stop = 2; return; }   // 跳转链环保护（exec 本身也会死循环，这里只护预扫）
        op_hdr h;
        memcpy(&h, q, sizeof h);
        if (rec_bad(h)) { g_sp_stop = 1; return; }
        unsigned char pc, hz, df;
        rp_split_classify(h.op, &pc, &hz, &df);
        if (hz && h.op < 64 && !(g_sp_seen >> h.op & 1)) { g_sp_hz[h.op]++; g_sp_seen |= 1ull << h.op; }
        if (df) g_sp_defer = 1;
        if (pc) g_sp_passes++;
        if (h.op == OP_END) { rp_split_bound_at(q + h.size); return; }
        if (h.op == OP_JUMP) { uint64_t t; memcpy(&t, q + 8, 8); q = (const uint8_t *)(uintptr_t)t; rp_split_bound_at(q); continue; }
        if (h.op == OP_CALL) {
            uint64_t t;
            memcpy(&t, q + 8, 8);
            uint64_t to;
            int ck = nvn_cmd_call_resolve_rec(q + 8, h.size, &to);
            if (ck == 2) t = to;
            if (ck >= 0) {
                g_spst.calls++;
                if (depth + 1 >= 64) { g_sp_stop = 1; return; }
                rp_split_walk((const uint8_t *)(uintptr_t)t, depth + 1);
                g_sp_depth = depth;   // 递归返回恢复深度（嵌套层不改切点记录）
                if (g_sp_stop) return;
            }
        }
        q += h.size;
        rp_split_bound_at(q);   // 顶层命令之间：累计通道涨过就记一个切点（通道开闭状态由前缀快照带走，允许切在开着的通道上）
    }
}
// 顶层切点：累计通道数自上一个切点涨过时记；嵌套层不记（切点只落顶层命令之间）。
static void rp_split_bound_at(const uint8_t *next) {
    struct rp_rec *const R = rp_rec_cur;
    if (g_sp_depth != 0) return;
    if (g_sp_passes == g_sp_last_bound) return;
    if (g_sp_nb >= RP_SPLIT_MAX_BOUNDS) { g_sp_stop = 2; return; }
    g_sp_b[g_sp_nb].ptr = (uint64_t)(uintptr_t)next;
    g_sp_b[g_sp_nb].pass_cum = g_sp_passes;
    g_sp_nb++;
    g_sp_last_bound = g_sp_passes;
}

static void rp_split_prescan(const uint8_t *p) {
    struct rp_rec *const R = rp_rec_cur;
    g_sp_plan_n = 0;
    const int k = nvn_plat_flag("nvk_par_chunks", 0);   // 注意：nvk_split 已被「中途交段每段笔数」占用（sub_split），并行 chunk 数另用本开关
    if (k <= 1 || !p) return;
    g_sp_nb = 0;
    g_sp_passes = 0;
    g_sp_last_bound = 0;
    g_sp_steps = 0;
    g_sp_stop = 0;
    g_sp_defer = 0;
    g_sp_seen = 0;
    rp_split_walk(p, 0);
    g_spst.subs++;
    if (g_sp_defer) g_spst.defer++;
    if (g_sp_stop == 2) g_spst.capped++;
    else if (g_sp_stop == 1 || g_sp_seen) g_spst.hazard++;
    rp_split_plan pl;
    unsigned kc = 1;
    if (!g_sp_stop && !g_sp_seen) {
        kc = rp_split_plan_bounds(g_sp_b, g_sp_nb, g_sp_passes, RP_SPLIT_MIN_PASSES, (unsigned)k, &pl);
        if (kc > 1) pl.start_ptr[0] = (uint64_t)(uintptr_t)p;
    } else {
        memset(&pl, 0, sizeof pl);
        pl.n = 1;
        pl.total_passes = g_sp_passes;
        pl.passes[0] = g_sp_passes;
        pl.hazard_seen = g_sp_seen != 0;
        pl.capped = g_sp_stop == 2;
    }
    g_spst.passes += pl.total_passes;
    if (kc > 1) { g_spst.split++; g_spst.chunks += kc; g_sp_plan = pl; g_sp_plan_n = kc; }
    if (!(g_spst.subs & 511)) {
        unsigned t1 = 0, t2 = 0;
        for (unsigned i = 0; i < 64; i++) if (g_sp_hz[i] > (t1 ? g_sp_hz[t1] : 0)) { t2 = t1; t1 = i; } else if (t1 && g_sp_hz[i] > g_sp_hz[t2]) t2 = i;
        char b[280];
        snprintf(b, sizeof b, "split: 提交 %llu 可拆 %llu（hazard %llu、超长/坏 %llu、含延迟项 %llu、嵌套调用 %llu、边界 %llu）、通道合计 %llu、可拆提交平均 chunk %.2f；hazard 归因 top2 %s %u / %s %u",
                 (unsigned long long)g_spst.subs, (unsigned long long)g_spst.split, (unsigned long long)g_spst.hazard, (unsigned long long)g_spst.capped, (unsigned long long)g_spst.defer, (unsigned long long)g_spst.calls, (unsigned long long)g_sp_nb,
                 (unsigned long long)g_spst.passes, g_spst.split ? (double)g_spst.chunks / (double)g_spst.split : 0.0,
                 t1 ? rp_op_name(t1) : "-", t1 ? g_sp_hz[t1] : 0, t2 ? rp_op_name(t2) : "-", t2 ? g_sp_hz[t2] : 0);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "split", b);
    }
}

// 前缀走：只做 defer 类与状态类命令的 CPU 侧（见文件头注释）。与 exec_list 的 JUMP/CALL 解析同套。
void rp_prefix_walk(const uint8_t *q) {
    for (;;) {
        op_hdr h;
        memcpy(&h, q, sizeof h);
        if (rec_bad(h)) return;
        const void *a = q + 8;
        switch (h.op) {
            case OP_END: return;
            case OP_JUMP: { uint64_t t; memcpy(&t, a, 8); q = (const uint8_t *)(uintptr_t)t; continue; }
            case OP_CALL: {
                uint64_t t;
                memcpy(&t, a, 8);
                uint64_t to;
                int ck = nvn_cmd_call_resolve_rec(a, h.size, &to);
                if (ck == 2) t = to;
                if (ck >= 0) rp_prefix_walk((const uint8_t *)(uintptr_t)t);
                break;
            }
            case OP_REPORT_COUNTER: { uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, (const uint8_t *)a + 8, 8);
                if (s2a_nvn_render_cond()) rc_note(ad, t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP);
                break; }
            case OP_RENDER_COND: rc_cond(a); break;
            case OP_SIGNAL_EVENT: { volatile uint32_t *val; uint32_t m, v; memcpy(&val, a, 8); memcpy(&m, (const uint8_t *)a + 8, 4); memcpy(&v, (const uint8_t *)a + 12, 4);
                if (m & NVN_EV_WAIT) nvn_unimpl("op", "OP_SIGNAL_EVENT+WAIT", q);
                else post_event(val, m, v);
                break; }
            case OP_FENCE_SYNC: { sync_t *s; memcpy(&s, a, 8); if (s) sync_publish(s, g_fence + SUB_STEP); break; }
            case OP_WAIT_SYNC: { const sync_t *s; void *ev; uint64_t v; memcpy(&s, a, sizeof s);
                if (!s || !sync_published(s, NULL)) nvn_unimpl("sync", "wait_sync_unpublished", q);
                else if (sync_ext(s, &ev, &v)) nvn_unimpl("sync", "wait_sync_external", q);
                break; }
            default: rp_state_op(h.op, a, h.size); break;   // 状态类处理；非状态类（绘制 / 通道 / 传输）返回 0 跳过
        }
        q += h.size;
    }
}

#ifdef S2A_RP_PREFIX_TEST
void rp_prefix_test_rc(int *skip, int *active, uint32_t *npend, uint32_t *occ_n) { *skip = g_rc_skip; *active = g_rc_active; *npend = g_rc_npend; *occ_n = g_rc_on; }
void rp_prefix_test_sub(int *n, int *noe, int *ngw) { struct rp_rec *const R = rp_rec_cur; *n = g_sub ? (int)g_sub->n : -1; *noe = g_sub ? (int)g_sub->noe : -1; *ngw = g_sub ? (int)g_sub->ngw : -1; }
static const sync_t *g_test_sync_ref;   // 测试经 rp_prefix_test_bind_sync 登记要观察的同步对象（按指针：栅栏值存在对象里）
void rp_prefix_test_bind_sync(void *s) { g_test_sync_ref = (const sync_t *)s; }
void rp_prefix_test_sync(uint64_t *published) { *published = 0; if (g_test_sync_ref) sync_published(g_test_sync_ref, published); }
#endif

void nvn_be_exec(const uint8_t *p) { rp_split_prescan(p); (void)exec_list(p); }

// 异步回放估算（docs/harmony/异步回放设计.md §4.1，只读、不改行为）：回放挪出游戏线程后游戏线程能空出多少。
//   同一线程上一次提交返回 → 这一次提交开始的墙钟记作游戏自己的时间 gap（含游戏线程上的等待；超过 1 秒的当作空闲不计）。
//   1 档（每次提交开始前跑空）：上一次提交的回放能和这段 gap 重叠，可省 min(上一次回放, gap)；
//   2 档上限（只在等待 / 上屏前跑空）：按帧算 min(本帧回放合计, 本帧 gap 合计)，帧号换了才结上一帧。
static _Thread_local uint64_t t_ar_end, t_ar_rep;
static uint64_t g_ar_frame, g_ar_rep, g_ar_gap;
static void ar_note(uint64_t t0, uint64_t t3) {
    const uint64_t rep = t3 - t0, f = rp_frame();
    uint64_t gap = 0;
    if (t_ar_end && t0 > t_ar_end && t0 - t_ar_end < 1000000000ull) {
        gap = t0 - t_ar_end;
        pf_add(RP_PERF_AR_GAP_NS, gap); pf_add(RP_PERF_AR_OVL1_NS, t_ar_rep < gap ? t_ar_rep : gap);
    }
    if (f != g_ar_frame) { pf_add(RP_PERF_AR_OVL2_NS, g_ar_rep < g_ar_gap ? g_ar_rep : g_ar_gap); g_ar_frame = f; g_ar_rep = g_ar_gap = 0; }
    g_ar_rep += rep; g_ar_gap += gap;
    t_ar_end = t3; t_ar_rep = rep;
}

#if defined(__ANDROID__)
int s2a_android_set_thread_nice(int nice_value) __attribute__((weak));
#endif
// 一次 NVN 队列提交（hle_nvn.c nvnQueueSubmitCommands）。跨队列停靠（等别的队列还没回放的信号）未接：见 OP_SIGNAL_EVENT+WAIT。
// 弱链接[replay]：rp_frec_note_submit
// 弱链接[replay]：rp_peek_submit
void rp_peek_submit(const uint64_t *h, int n) __attribute__((weak));   // rp_draw.c（rp_peek.inc）；只编回放核一部分的单测不链 rp_draw.c
void rp_frec_note_submit(void *q, const uint64_t *h, int n) __attribute__((weak));   // 帧录（rp_frec.inc）：录这一帧时记下队列对象与句柄，平时第一行判相位就返回
#if defined(__OHOS__)
void s2a_plat_thread_role(const char *role) __attribute__((weak));   // 放核（ohos/host/thread_place.c）：登记回放线程
#endif
void nvn_be_submit(void *q, const uint64_t *h, int n) {
#if defined(__OHOS__)
    { static _Thread_local int said; if (!said) { said = 1; if (s2a_plat_thread_role) s2a_plat_thread_role("replay"); } }
#endif
#if defined(__ANDROID__)
    static _Thread_local int t_sub_qos_set;
    if (!t_sub_qos_set) { t_sub_qos_set = 1; if (s2a_android_set_thread_nice) s2a_android_set_thread_nice(-4); }
#endif
    __atomic_fetch_add(&g_fr_subs, 1, __ATOMIC_RELAXED);   // 帧级账：这一帧提交了几次
    if (rp_frec_note_submit) rp_frec_note_submit(q, h, n);   // 只编回放核一部分的单测（replay_exec_time）不链帧录
    g_in_submit = 1;
    nvn_hle_queue_enter(q);
    uint64_t t0 = now_ns(); const uint64_t c0 = thr_cpu_ns();
    atomic_store_explicit(&g_sub_tid, (long)(uintptr_t)pthread_self(), memory_order_relaxed);
    // 一次提交拆三段记账（SUBMIT_NS 仍是含三段的整段）：开段（cmd_begin + 状态重发） / 主回放循环 / 收尾交后端
    // （收尾里含 rp_pass_flush、前置段与主段的 nvn_gpu_cmd_commit）。三段加起来与 SUBMIT_NS 的差额是取时刻本身的开销。
    RP_TB("s2a:replay");
    nvn_be_sub_begin(); nvn_hle_piece_begun();
    uint64_t t1 = now_ns();
    nvn_be_sub_index(h, n);
    if (rp_peek_submit) rp_peek_submit(h, n);   // 首遇推演窗口里：这次提交开头先往后推一遍（rp_draw.c rp_peek.inc；窗口外一句返回）
    for (int i = 0; i < n; i++) { nvn_be_exec_rest(h + i + 1, n - i - 1); nvn_be_exec((const uint8_t *)(uintptr_t)h[i]); }
    nvn_be_exec_rest(NULL, 0);
    uint64_t t2 = now_ns();
    RP_TB("s2a:commit"); nvn_be_sub_commit(); RP_TE();
    // 交给录制线程的常量缓冲拷贝在这里收回：还没开始的由本线程代拷，正在拷的等它拷完。提交一返回游戏就可以改这些内存——
    //   段提交也交给录制线程时（nvk_dq_async_submit），commit 不再清空队列，拷贝可能还排着；跨帧重叠（nvk_sync_lag=6）下游戏又不等这次提交做完。
    rp_ub_fill_fence(0, UINT64_MAX);
    uint64_t t3 = now_ns();
    RP_TE();
    pf_add(RP_PERF_SUB_PRE_NS, t1 - t0); pf_add(RP_PERF_SUB_EXEC_NS, t2 - t1); pf_add(RP_PERF_SUB_POST_NS, t3 - t2);
    pf_add(RP_PERF_SUBMIT_NS, t3 - t0);
    { uint64_t c3 = thr_cpu_ns(); if (c0 && c3 >= c0) pf_add(RP_PERF_SUBMIT_CPU_NS, c3 - c0); }
    ar_note(t0, t3);
    g_in_submit = 0;
}
