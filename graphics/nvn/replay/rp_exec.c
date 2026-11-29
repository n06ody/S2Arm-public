// 回放主循环与提交（对齐 nvn_mtl.m：nvn_be_exec @14491、nvn_be_sub_begin @1171、nvn_be_sub_commit @2210、nvn_xqueue.inc xq_piece @106）。
// 一次游戏提交 = 一段后端命令 = 一个栅栏值；绘制攒在段里，不逐笔提交，CPU 不等完成。
// 「GPU 完成后才可见」的 CPU 副作用（事件值、计数器）挂在本段的完成回调里做。
#include "rp_exec.h"
#include "rp_state.h"
#include "rp_shader.h"
#include "rp_res.h"
#include "nvn_unimpl.h"
#include "nvn_plat.h"
#include "nvn_backend.h"
#include "nvn_wait_trace.h"
#include "nvn_mtl.h"   // 上沿声明（nvn_be_* 与 NVN_EV_WAIT；文件名是历史名，内容与 Metal 无关）
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void nvn_hle_queue_enter(void *q);   // hle_nvn.c
void nvn_hle_piece_begun(void);
// 弱链接[replay]：rp_pass_discard_hint
#pragma weak rp_pass_discard_hint
int s2a_guest_tick_from_host_ns(uint64_t host_ns, uint64_t *out);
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
    OPN(OP_PUSH_CONST), OPN(OP_DLSS), OPN(OP_PUSH_CONST_PTR), OPN(OP_MULTI_DRAW), OPN(OP_SET_PROVOKING_VERTEX), OPN(OP_SAMPLE_MASK), OPN(OP_DISCARD_COLOR), OPN(OP_DISCARD_DS),
};
#undef OPN
// 加了新命令这里就红：名字表、接线表（docs/直连_Vulkan回放接线表.tsv）、nvn_be_exec 三处同批补。
_Static_assert(OP_COUNT_ == 52 && OP_NVN2_END_ == 60, "录制命令个数变了：补 k_op_name、接线表和 nvn_be_exec");
const char *rp_op_name(uint32_t op) { return op < OP_NVN2_END_ && k_op_name[op] ? k_op_name[op] : "OP_?"; }

static uint64_t g_lookahead_stops[RP_LOOKAHEAD_STOP_COUNT][OP_NVN2_END_ + 1];
// Submission writes and present drains one observation per scan (not per missed draw).
static pthread_mutex_t pipe_scan_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint64_t draws, stops[RP_LOOKAHEAD_STOP_COUNT];
    uint32_t first_op, reason_op[RP_LOOKAHEAD_STOP_COUNT];
    int has_stop;
} pipe_window;


// ---------- 提交 ----------
// 固定地址的段属结果：mid 回调不能碰仍会 realloc 的 post 表。最后一段回调后统一回收。
struct ts_segment { struct ts_segment *next; uint32_t count; nvn_gpu_timestamp_result values[NVN_GPU_TIMESTAMP_SLOTS]; };
struct post { volatile uint32_t *val; uint32_t mode, v; uint64_t report; uint32_t type; struct ts_segment *ts; uint32_t slot; };   // 完成后写事件值（mode 0 写 / 1 加）；report 非 0 = 计数器报告的写回地址
struct occ_ev { uint32_t pos; uint32_t report; uint64_t addr; };   // 遮挡计数的事件：发生时本段已经开过 pos 个槽；report 0 = 复位、1 = 报告（写回 addr）
struct gw_ev {
    uint64_t pool_key, id;
    uint64_t readback_plus_one[RP_GPU_WRITE_COPY_MAX];   // 0 = 这一片从镜像回写
};
struct sub { struct ts_segment *ts_head, *ts_current; uint32_t refs; /* 录制者/末段回调持一引用，每个 mid 回调另持一引用。 */
             struct post *p; int n, cap, nfx; /* nfx：p 里时间戳报告以外的条数 */ uint64_t t_commit; struct occ_ev *oe; int noe, oecap; uint64_t fence; struct gw_ev *gw; int ngw, gwcap; uint64_t readback_bytes;
    uint64_t *oc; uint32_t noc, occ_base; };   // oc：中途交过段的提交，各段的遮挡槽结果按整次提交的槽号攒在这里（没拆过为 NULL）；occ_base：最后一段的第一个槽号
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
static uint64_t g_pf[RP_PERF_N];
void rp_perf_take(uint64_t out[RP_PERF_N]) {
    for (int i = 0; i < RP_PERF_N; i++) out[i] = __atomic_exchange_n(&g_pf[i], 0, __ATOMIC_ACQ_REL);
    for (int i = RP_PERF_BI_EMPTY; i <= RP_PERF_BI_OFF; i++) out[RP_PERF_BINST_CUT] += out[i];
    // 在窗口边界加回分因，保留原有回退总数，每次同步只记一个计数。
    out[RP_PERF_MIRROR_FALLBACK] += out[RP_PERF_MIRROR_FB_GW] + out[RP_PERF_MIRROR_FB_LAND] +
        out[RP_PERF_MIRROR_FB_OVERFLOW] + out[RP_PERF_MIRROR_FB_UNKNOWN] + out[RP_PERF_MIRROR_FB_OTHER];
    for (int i = RP_PERF_DC_FIRST_COLD; i <= RP_PERF_DC_FIRST_RECORD; i++) out[RP_PERF_DC_FIRST_ENCODE] += out[i];
    for (int i = RP_PERF_DC_VTX_STREAM; i <= RP_PERF_DC_FIRST_ENCODE; i++) out[RP_PERF_DC_SCOPE] += out[i];
    for (int i = RP_PERF_DC_NEXT_BIND_PROGRAM; i <= RP_PERF_DC_NEXT_OTHER; i++) out[RP_PERF_DC_NEXT] += out[i];
}
static void pf_add(int i, uint64_t v) { __atomic_fetch_add(&g_pf[i], v, __ATOMIC_RELAXED); }

// ---------- 逐帧分项账（长帧归因，开关 nvk_hitch_log） ----------
// 5 秒窗口的 g_pf 混了多帧，回答不了「这一帧的 227 毫秒花在哪」。这里另起一组只在帧边界由 [上屏] 取走的计数器，
// 累计点就是 rp_perf_add 的同一批（见 fr_slot_of：取程序 / 开通道 / 取管线 / 绑定 / 后端绘制 / 收尾）。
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
        case RP_PERF_D_PASS: return RP_FR_PASS;   // 开通道
        case RP_PERF_D_PIPE: return RP_FR_PIPE;   // 取管线（后端取与设 / 管线缓存写盘嵌套在里面）
        case RP_PERF_D_PGET: return RP_FR_PGET;   //   其中后端取管线 + 设管线：只细分显示，不进合计
        case RP_PERF_D_BIND: return RP_FR_BIND;   // 绑定
        case RP_PERF_D_DRAW: return RP_FR_DRAW;   // 后端绘制
        case RP_PERF_D_TAIL: return RP_FR_TAIL;   // 收尾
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
void nvn_vk_frame_log_fence_wait(uint64_t wait_ns) __attribute__((weak));
static void fl_fence(uint64_t ns) { if (nvn_vk_frame_log_fence_wait) nvn_vk_frame_log_fence_wait(ns); }
void rp_perf_add(int i, uint64_t v) { pf_add(i, v); fr_perf_project(i, v); }   // 5 秒窗口 + 帧级分项（后者只在 nvk_hitch_log 打开时记）
// GPU 忙时估算：每段完成时按完成顺序累计「显卡真正在跑」的区间（判 GPU 到底忙多久、是不是墙）。
// busy += done_i - max(commit_i, done_{i-1})（第一段：done_0 - commit_0）。commit 在提交前取，done 在完成回调里取；
// 完成回调线程与提交线程都碰 g_busy_last_done，用一把锁串起来（每段一次，量级可忽略）。
static pthread_mutex_t g_busy_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_busy_last_done;   // 上一段的完成时刻（按完成顺序；只在 g_busy_mu 里动）
static void busy_done(uint64_t commit, uint64_t done) {
    if (!commit || done <= commit) return;   // 没记到提交时刻 / 时钟异常：这一段不计
    pthread_mutex_lock(&g_busy_mu);
    uint64_t start = commit > g_busy_last_done ? commit : g_busy_last_done, busy = done > start ? done - start : 0;
    if (done > g_busy_last_done) g_busy_last_done = done;
    pthread_mutex_unlock(&g_busy_mu);
    if (busy) pf_add(RP_PERF_GPU_BUSY_NS, busy);
}
// 前置段的提交时刻：提交前分配，由完成回调 pre_done 带上、在回调里释放（失败段也恰好回调一次，见 nvn_backend.h 的提交契约）。
struct pre_note { uint64_t t_commit; };
static struct pre_note *pre_note_make(void) { struct pre_note *p = malloc(sizeof *p); if (p) p->t_commit = now_ns(); return p; }
static uint64_t g_bad_readback_fence;   // 后端违背借用契约时，不发布这段或之后的副作用。
static uint64_t g_done_fence;  // 已完成的最大围栏值（完成回调写，提交线程读）
static uint64_t g_occ_acc;     // 遮挡计数：自上次复位以来已完成的各槽之和（只在完成回调里动）
int s2a_nvn_render_cond(void);  // 宿主：这一款的条件渲染开没开（每款参数 render_cond）
static struct sub *g_sub;      // 当前段挂着的完成后副作用
static nvn_gpu_cmd g_cmd;      // 当前段（NULL = 后端没给出段：本次提交只走状态，不编码）
static nvn_gpu_cmd g_pre;      // 前置段：本次提交里资源同步用的传输（池镜像、贴图上传），先于 g_cmd 提交。用到才开
static uint64_t g_sub_serial;  // 第几次提交（资源按它判断「本次提交里已经用过」）
uint64_t rp_sub_serial(void) { return g_sub_serial; }
static uint64_t g_seg_serial;  // 第几个后端段（一次提交中途交过段就不止一个）。段里的暂存内容随段回收，按它判能不能复用
uint64_t rp_seg_serial(void) { return g_seg_serial; }
static int g_xfer_diag = -1;
static uint64_t g_xfer_boundary;
// 弱链接[replay]：nvn_vk_replay_xfer_tag
void nvn_vk_replay_xfer_tag(nvn_gpu_cmd, uint64_t, int) __attribute__((weak));
int rp_xfer_diag_enabled(void) { return g_xfer_diag > 0; }
void rp_xfer_boundary_drop(uint64_t boundary, const char *reason) {
    if (!boundary) return;
    char line[160];
    snprintf(line, sizeof line, "xfer-boundary id=%llu event=no-resume reason=%s",
             (unsigned long long)boundary, reason);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "replay", line);
}
static uint64_t g_fence;       // 最近一次提交的栅栏值
static uint64_t g_wait_effect_fence;   // SyncWait：包括时间戳在内，所有完成回调对游戏内存的写。
static uint64_t g_effect_fence, g_finish_prev;   // 见 nvn_be_finish_publish
// 最近 32 次带回写的提交：栅栏值（SUB_STEP 的整数倍，低 6 位空着）或上回写类别位（1 时间戳、2 事件 / 别的计数器 / 遮挡、4 显卡写缓冲）。
// 提交线程写、等待线程读，只给 nvn_be_wait 归类真等用（诊断读数，不改放行判定）。
enum { EFX_RING = 32, EFX_TS = 1, EFX_FX = 2, EFX_GW = 4 };
static uint64_t g_efx_ring[EFX_RING]; static uint32_t g_efx_head;
enum { SUB_STEP = 64 };       // 一次提交在时间线上占 64 个值：最后一段（带回写）取 g_fence + 64，它前面的前置段 / 中途先交的段依次取 +1、+2…
static uint32_t g_mid;         // 这次提交已经用掉几个中间值
static uint64_t g_split_base;  // 上次中途交段时的累计绘制笔数
static int g_ret_n;            // OP_CALL 嵌套深度
static int g_list_has_next;    // 当前顶层列表之后还有本次提交的句柄，仅用于拒因记账
int nvn_cmd_call_resolve(uint64_t h, uint64_t *to);   // hle_nvn.c：CALL 目标解析（0 照执行，2 跳到同设备地址的新录制，1 隔离中，-1 块已复用）

// 缓冲 512：最长的中文前缀约 150 字节 + 原因串最多 191 字节；256 时 gcc -O2 -Werror=format-truncation 在 Linux 容器编译红
static void red(const char *fmt, const char *why) { char b[512]; snprintf(b, sizeof b, fmt, why); nvn_plat_log(NVN_PLAT_LOG_RED, "replay", b); }
// 弱链接[replay]：rp_res_byte_upload_failed
#pragma weak rp_res_byte_upload_failed
// 弱链接[replay]：rp_tex_upload_diag_enabled
// 弱链接[replay]：rp_tex_upload_diag_submit
// 弱链接[replay]：rp_tex_upload_diag_done
#pragma weak rp_tex_upload_diag_enabled
#pragma weak rp_tex_upload_diag_submit
#pragma weak rp_tex_upload_diag_done
static inline int tex_upload_diag_enabled(void) {
    return &rp_tex_upload_diag_enabled && __atomic_load_n(&rp_tex_upload_diag_enabled, __ATOMIC_RELAXED);
}
static void pre_done(void *user, const nvn_gpu_done *d) {
    if (tex_upload_diag_enabled() && rp_tex_upload_diag_done) rp_tex_upload_diag_done(d);
    struct pre_note *p = user;
    if (d->status == NVN_GPU_DONE_FAILED) {
        if (rp_res_byte_upload_failed) rp_res_byte_upload_failed();
        red("前置段失败：%s", d->why ? d->why : "?");
    }
    else if (p) busy_done(p->t_commit, now_ns());
    free(p);
}

// 弱链接[replay]：nvn_vk_load_dc_cmd_scope
void nvn_vk_load_dc_cmd_scope(nvn_gpu_cmd, uint64_t, uint64_t, int) __attribute__((weak));

nvn_gpu_cmd rp_xfer_cmd_pre_only(void) {
    if (!g_cmd) return NULL;
    if (!g_pre) {
        nvn_gpu_err err = {0};
        nvn_gpu_cmd_desc desc = {0, "nvn submit pre"};
        if (!nvn_gpu_ok(nvn_gpu_cmd_begin(&desc, &g_pre, &err))) g_pre = NULL;
        if (g_pre && nvn_vk_load_dc_cmd_scope) nvn_vk_load_dc_cmd_scope(g_pre, g_sub_serial, g_seg_serial, 1);
    }
    return g_pre;
}
int rp_xfer_cmd_is_pre(nvn_gpu_cmd c) { return c && c == g_pre; }

// 资源同步优先录进前置段。已经在本提交读过的资源必须在主段有序更新。
// 弱链接[replay]：rp_pass_end_xfer
#pragma weak rp_pass_end_xfer
// 弱链接[replay]：rp_pass_end_xfer_tagged
#pragma weak rp_pass_end_xfer_tagged
nvn_gpu_cmd rp_xfer_cmd_tagged(uint64_t *last_sub, const struct rp_xfer_note *note) {
    if (!g_cmd) return NULL;
    int pre_failed = 0;
    if (*last_sub != g_sub_serial) {
        *last_sub = g_sub_serial;
        nvn_gpu_cmd pre = rp_xfer_cmd_pre_only();
        if (pre) return pre;
        pre_failed = 1;
    } else if (rp_pass_is_open()) {
        pf_add(RP_PERF_P_CUT_XFER, 1);
    }
    uint64_t boundary = 0;
    if (g_xfer_diag > 0 && rp_pass_is_open()) {
        boundary = ++g_xfer_boundary;
        const struct rp_xfer_note empty = {0};
        if (!note) note = &empty;
        char line[512];
        snprintf(line, sizeof line,
                 "xfer-boundary id=%llu event=cut frame=%llu sub=%llu seg=%llu reason=%s buffer=%p range=%llu-%llu conflict=%llu-%llu ordered=0x%x"
                 " pool_epoch=%llu mapping_epoch=%llu producer_sub=%llu",
                 (unsigned long long)boundary, (unsigned long long)rp_frame(),
                 (unsigned long long)g_sub_serial, (unsigned long long)g_seg_serial,
                 pre_failed ? "pre-unavailable" : note->reason ? note->reason : "ordered-transfer",
                 (void *)note->buffer, (unsigned long long)note->begin, (unsigned long long)note->end,
                 (unsigned long long)note->conflict_begin, (unsigned long long)note->conflict_end, note->ordered,
                 (unsigned long long)note->pool_epoch, (unsigned long long)note->mapping_epoch,
                 (unsigned long long)note->producer_sub);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "replay", line);
        if (nvn_vk_replay_xfer_tag) nvn_vk_replay_xfer_tag(g_cmd, boundary, 0);
    }
    if (boundary && rp_pass_end_xfer_tagged) rp_pass_end_xfer_tagged(g_cmd, boundary);
    else if (rp_pass_end_xfer) rp_pass_end_xfer(g_cmd);
    else rp_pass_end(g_cmd);
    rp_gpu_wr_gen++;
    return g_cmd;
}
nvn_gpu_cmd rp_xfer_cmd(uint64_t *last_sub) { return rp_xfer_cmd_tagged(last_sub, NULL); }

static uint64_t g_ts_fallbacks;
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
// 弱链接[replay]：nvn_gpu_mirror_visibility_enabled
int nvn_gpu_mirror_visibility_enabled(void) __attribute__((weak));
// 弱链接[replay]：nvn_gpu_mirror_visibility_record
void nvn_gpu_mirror_visibility_record(nvn_gpu_cmd c, const nvn_gpu_readback_span *spans, uint32_t count) __attribute__((weak));

static int compare_write_ref(const void *a, const void *b) {
    const struct rp_gpu_write_ref *x = a, *y = b;
    if (x->pool_key != y->pool_key) return x->pool_key < y->pool_key ? -1 : 1;
    return (x->id > y->id) - (x->id < y->id);
}
// 弱链接[replay]：rp_buf_land_guard_active
// 弱链接[replay]：rp_buf_land_seal
// 弱链接[replay]：rp_buf_gpu_write_note_tagged
int rp_buf_land_guard_active(void) __attribute__((weak));
void rp_buf_land_seal(const struct rp_gpu_write_ref *, uint32_t, uint64_t) __attribute__((weak));
// 弱链接[replay]：rp_buf_record_rot_on
int rp_buf_record_rot_on(void) __attribute__((weak));
// 弱链接[replay]：rp_buf_record_rot_submitted
void rp_buf_record_rot_submitted(uint64_t, uint64_t) __attribute__((weak));
uint64_t rp_buf_gpu_write_note_tagged(uint64_t, uint64_t, uint64_t, uint64_t *, int *,
                                     enum rp_land_origin, unsigned) __attribute__((weak));

static void sub_record_readback(struct sub *s, nvn_gpu_cmd c) {
    if (!s || !s->ngw) return;
    const int visibility = nvn_gpu_mirror_visibility_record && nvn_gpu_mirror_visibility_enabled &&
                           nvn_gpu_mirror_visibility_enabled();
    const int staging = nvn_gpu_readback_record && (nvn_gpu_readback_cmd_enabled ?
                        nvn_gpu_readback_cmd_enabled(c) : nvn_gpu_readback_enabled && nvn_gpu_readback_enabled());
    const int guard = rp_buf_land_guard_active && rp_buf_land_seal && rp_buf_land_guard_active();
    if (!visibility && !staging && !guard) return;
    const uint32_t count = (uint32_t)s->ngw;
    if (count > UINT32_MAX / RP_GPU_WRITE_COPY_MAX) {
        if (visibility) nvn_gpu_mirror_visibility_record(c, NULL, count);
        return;
    }
    const uint32_t slots = count * RP_GPU_WRITE_COPY_MAX;
    struct rp_gpu_write_ref local_refs[16];
    nvn_gpu_readback_span local_spans[16 * RP_GPU_WRITE_COPY_MAX] = {0};
    struct rp_gpu_write_ref *refs = count <= 16 ? local_refs : calloc(count, sizeof *refs);
    nvn_gpu_readback_span *spans = !visibility && !staging ? NULL : count <= 16 ? local_spans : calloc(slots, sizeof *spans);
    if (!refs || ((visibility || staging) && !spans)) {
        if (visibility) nvn_gpu_mirror_visibility_record(c, NULL, count);
        else red("%s", "回写暂存：复制表分配失败，使用镜像回写");
    }
    else {
        for (uint32_t i = 0; i < count; i++)
            refs[i] = (struct rp_gpu_write_ref){s->gw[i].pool_key, s->gw[i].id, i};
        qsort(refs, count, sizeof *refs, compare_write_ref);
        if (guard) rp_buf_land_seal(refs, count, s->fence);
        if (spans) rp_buf_gpu_write_snapshot(refs, count, spans);
        if (visibility) nvn_gpu_mirror_visibility_record(c, spans, slots);
        if (staging) s->readback_bytes = nvn_gpu_readback_record(c, spans, slots);
        if (s->readback_bytes)
            for (uint32_t i = 0; i < count; i++) {
                const nvn_gpu_readback_span *group = spans + i * RP_GPU_WRITE_COPY_MAX;
                for (unsigned j = 0; j < RP_GPU_WRITE_COPY_MAX && group[j].src; j++)
                    if (group[j].readback_offset != UINT64_MAX)
                        s->gw[i].readback_plus_one[j] = group[j].readback_offset + 1;
            }
    }
    if (spans != local_spans) free(spans);
    if (refs != local_refs) free(refs);
}

static void sub_release(struct sub *s);
static void sub_done(void *user, const nvn_gpu_done *d) {
    if (tex_upload_diag_enabled() && rp_tex_upload_diag_done) rp_tex_upload_diag_done(d);
    if (d->status == NVN_GPU_DONE_FAILED && rp_res_byte_upload_failed) rp_res_byte_upload_failed();
    struct sub *s = user;
    if (!s) return;
    struct nvn_wait_trace_sub trace = {.begin=nvn_wait_trace_stamp()};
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
    ts_capture(s->ts_current, d);
    uint64_t t_done = now_ns();
    if (s->t_commit) { pf_add(RP_PERF_DONE_NS, t_done - s->t_commit); pf_add(RP_PERF_DONE_N, 1); }
    if (d->status != NVN_GPU_DONE_FAILED) busy_done(s->t_commit, t_done);   // 失败段没执行：不算显卡忙
    // 先落 GPU 写，再发布事件和完成序号：等待事件的 CPU 不能先看见旧内存。
    if (trace.begin) trace.land_begin = nvn_wait_trace_stamp();
    for (int i = 0; i < s->ngw; i++) {
        const struct gw_ev *w = &s->gw[i];
        rp_buf_gpu_write_land_from(w->pool_key, w->id, d->status, d->readback, w->readback_plus_one);
    }
    if (trace.begin) trace.land_end = nvn_wait_trace_stamp();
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
                } else if (s->p[i].ts) {
                    const nvn_gpu_timestamp_result *v = &s->p[i].ts->values[s->p[i].slot];
                    if (!v->valid || !s2a_guest_tick_from_host_ns(v->host_ns, &t)) {
                        nvn_unimpl("timestamp", "result_unavailable", NULL); t = s2a_guest_tick();
                    }
                } else t = s2a_guest_tick(); // 无能力 / 超额：明确计数的既有回落
                uint64_t rec[2] = {(s->p[i].type == NVN_COUNTER_TYPE_TIMESTAMP || s->p[i].type == NVN_COUNTER_TYPE_TIMESTAMP_TOP) && !s2a_nvn_render_cond() ? t : 0, t};
                memcpy((void *)(uintptr_t)s->p[i].report, rec, sizeof rec);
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
    if (trace.begin) trace.effects_end = nvn_wait_trace_stamp();
    if (s->fence) { uint64_t f = __atomic_load_n(&g_done_fence, __ATOMIC_RELAXED); if (s->fence > f) __atomic_store_n(&g_done_fence, s->fence, __ATOMIC_RELEASE); }
    if (trace.begin) trace.replay_publish = nvn_wait_trace_stamp();
    sub_release(s);
    if (trace.begin) {
        trace.end = nvn_wait_trace_stamp();
        nvn_wait_trace_emit_sub(&trace);
    }
}
// 最后一段没交成的提交（开段失败）：它的回写、事件、计数器都不做（同「提交段失败」），登记过的 GPU 写按失败落地。
// 中途回调与录制者各持引用，原子减到零者释放，避免 orphan 发布后再读已释放内存。
static void sub_release(struct sub *s) {
    if (__atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL)) return;
    ts_free(s); free(s->gw); free(s->oe); free(s->p); free(s->oc); free(s);
}
static void light_done(void *user, const nvn_gpu_done *d) { (void)user; (void)d; }   // 补点亮栅栏的空段：没有副作用要写回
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
    struct sub *s = g_sub; if (!s) return;
    if (s->noe == s->oecap) { int cap = s->oecap ? s->oecap * 2 : 16; struct occ_ev *n = realloc(s->oe, (size_t)cap * sizeof *n); if (!n) { red("%s", "遮挡计数：事件表扩不了，这条复位 / 报告丢了"); return; } s->oe = n; s->oecap = cap; }
    s->oe[s->noe++] = (struct occ_ev){g_occ_next, (uint32_t)report, addr};
}
static void occ_stop(nvn_gpu_cmd c) { if (g_occ_cur >= 0 && c && rp_pass_is_open()) nvn_gpu_occlusion(c, -1); g_occ_cur = -1; }
int rp_occl_want(void) { return g_occ_counting && g_occ_seg; }                       // 开通道时：这个通道要不要声明遮挡计数
void rp_occl_pass_opened(int declared) { g_occ_pass = declared; g_occ_cur = -1; }
void rp_occl_pass_closed(void) { g_occ_pass = 0; g_occ_cur = -1; }                   // 后端在通道结束时自己收掉开着的槽
void rp_occl_pause(nvn_gpu_cmd c) { occ_stop(c); }                                   // 通道里按矩形清之前：清除不是绘制，不计进去
void rp_occl_draw(nvn_gpu_cmd c) {                                                   // 每笔绘制之前
    if (g_occ_cur >= 0 || !g_occ_pass || !g_occ_counting) return;
    if (g_occ_next >= OCC_SLOTS) { nvn_unimpl("occl", "slots_exhausted", NULL); return; }
    g_occ_cur = (int)g_occ_next++; nvn_gpu_occlusion(c, g_occ_cur - (int)g_occ_base);
}
static void seg_cut(int next_occ);
static int g_pass_cuts;   // 这次提交里已在通道中途切过几次（pass_split）
// 第一次复位落在没声明槽的段里（开段时还不知道游戏用这个计数器）：就地交段，后半段开成带槽的新段，复位之后的绘制照计
// （同 iOS nvn_mtl.m 第一次复位就地拆通道）。前半段没有槽，不进 mids。中间值用完交不了时具名记账，这一段复位后不计。
static nvn_gpu_cmd occ_first_reset_cut(nvn_gpu_cmd c) {
    if (g_occ_seg || !g_sub || !c || c != g_cmd) return c;
    if (g_mid >= SUB_STEP - 4) { nvn_unimpl("occl", "first_reset_not_counted", NULL); return c; }
    rp_pass_flush(c);
    seg_cut(1);
    return g_cmd;
}
static void occ_reset(nvn_gpu_cmd c) { g_occ_used = 1; c = occ_first_reset_cut(c); occ_stop(c); g_occ_counting = 1; occ_event(0, 0); }
static void occ_report(nvn_gpu_cmd c, uint64_t addr) { g_occ_used = 1; occ_stop(c); occ_event(1, addr); }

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
    if (!g_sub || !cmd || cmd != g_cmd || g_rc_active || g_occ_counting || g_occ_seg) return 0;
    *pre = g_pre;
    return 1;
}

int rp_discard_submit_reject(nvn_gpu_cmd cmd) {
    if (!g_sub || !cmd || cmd != g_cmd) return RP_PERF_DC_NON_PRIMARY;
    if (g_rc_active || g_occ_counting || g_occ_seg) return RP_PERF_DC_COND_QUERY;
    return 0;
}

void rp_exec_reset(void) {   // 会话收尾：遮挡计数与条件渲染的账清掉
    g_xfer_diag = -1;
    __atomic_store_n(&g_bad_readback_fence, 0, __ATOMIC_RELEASE);
    g_occ_used = g_occ_counting = g_occ_seg = g_occ_pass = 0; g_occ_cur = -1; g_occ_next = 0; g_occ_acc = 0;
    g_rc_skip = g_rc_active = 0; g_rc_npend = g_rc_nsub = 0; if (g_rc_occ) memset(g_rc_occ, 0, (size_t)g_rc_ocap * 8); g_rc_on = 0;
    memset(g_lookahead_stops, 0, sizeof g_lookahead_stops);
    pthread_mutex_lock(&pipe_scan_mu);
    memset(&pipe_window, 0, sizeof pipe_window);
    pthread_mutex_unlock(&pipe_scan_mu);
}

void nvn_be_sub_begin(void) {
    g_list_has_next = 0;
    if (g_xfer_diag < 0) g_xfer_diag = nvn_plat_flag("nvk_xfer_boundary_diag", 0) != 0;
    rp_buf_hold_begin();   // 回放窗口开：到 nvn_be_sub_commit 收尾之前，别的线程销毁池不当场放镜像缓冲（rp_buf.c）
    g_sub = calloc(1, sizeof *g_sub);
    if (g_sub) g_sub->refs = 1;
    rc_retire(); g_rc_npend = 0; g_rc_skip = g_rc_active = 0;
    g_occ_seg = g_occ_used; g_occ_next = 0; g_occ_base = 0; g_occ_cur = -1; g_occ_pass = 0;
    nvn_gpu_err err = {0}; nvn_gpu_cmd_desc d = {g_occ_seg ? OCC_SLOTS : 0, "nvn submit"};
    g_cmd = NULL; g_pre = NULL; g_sub_serial++; g_seg_serial++; g_mid = 0; g_pass_cuts = 0; { uint64_t nd = 0, ns = 0; rp_draw_stats(&nd, &ns); g_split_base = nd; }
    if (!nvn_gpu_ok(nvn_gpu_cmd_begin(&d, &g_cmd, &err))) { g_cmd = NULL; static int said; if (!said++) red("开提交段失败（之后同样的失败不再逐条报）：%s", err.why); }
    if (g_cmd && nvn_vk_load_dc_cmd_scope) nvn_vk_load_dc_cmd_scope(g_cmd, g_sub_serial, g_seg_serial, 0);
    rp_dirty_all();   // 新段：已发给后端的状态全部重发；rp_S / rp_R 不动
}

struct mid { struct ts_segment *ts; struct sub *s; uint32_t base; uint8_t counted; uint64_t t_commit; };   // counted：这次中途段持 s 的引用（完成回调里释放）；t_commit：提交时刻（算 GPU 忙）
static void mid_done(void *user, const nvn_gpu_done *d) {   // 中途交的段完成：遮挡槽的结果先攒进所属提交（它的最后一段还没完成：段按提交顺序完成）
    if (tex_upload_diag_enabled() && rp_tex_upload_diag_done) rp_tex_upload_diag_done(d);
    struct mid *m = user;
    if (m) ts_capture(m->ts, d);
    if (d->status == NVN_GPU_DONE_FAILED) {
        if (rp_res_byte_upload_failed) rp_res_byte_upload_failed();
        red("中途交的段失败：%s", d->why ? d->why : "?");
    }
    else { if (m) busy_done(m->t_commit, now_ns());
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
int rp_split_draws = 300;   // 每段的笔数（用例改小了测）
static void sub_split(void) {
    int thr = nvn_plat_flag("nvk_split", rp_split_draws);
    if (thr <= 0 || !g_cmd || !g_sub || g_mid >= SUB_STEP - 4 || rp_pass_is_open()) return;
    uint64_t nd = 0, ns = 0; rp_draw_stats(&nd, &ns);
    if (nd - g_split_base < (uint64_t)thr) return;
    g_split_base = nd;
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
    if (!g_cmd || !g_sub || g_mid >= SUB_STEP - 4 || g_pass_cuts >= rp_split_pass_max || g_occ_used || g_occ_seg) return;
    int thr = nvn_plat_flag("nvk_split_pass", rp_split_pass_draws);
    if (thr <= 0 || rp_pass_draws() < thr || !rp_pass_split_ok()) return;
    rp_pass_end_tag(g_cmd, "long-pass-submit");
    pf_add(RP_PERF_P_CUT_LONG, 1); g_pass_cuts++;
    { uint64_t nd = 0, ns = 0; rp_draw_stats(&nd, &ns); g_split_base = nd; }
    seg_cut(0);
}
// 弱链接[replay]：rp_buf_record_rot_segment_failed
void rp_buf_record_rot_segment_failed(uint64_t sub) __attribute__((weak));

static void submit_pre(nvn_gpu_err *err) {
    if (!g_pre) return;
    nvn_gpu_cmd pc = g_pre;
    g_pre = NULL;
    const uint64_t f = g_fence + ++g_mid;
    if (tex_upload_diag_enabled() && rp_tex_upload_diag_submit) rp_tex_upload_diag_submit(pc, f);
    if (!nvn_gpu_ok(nvn_gpu_cmd_commit(pc, f, pre_done, pre_note_make(), err))) {
        rp_res_xfer_aborted(g_sub_serial);
        if (rp_buf_record_rot_segment_failed) rp_buf_record_rot_segment_failed(g_sub_serial);
        red("前置段提交失败：%s", err->why);
    }
}

// 中途交段本体（sub_split、pass_split 与第一次遮挡复位共用）：先交当前段，再开新段。交出去的这一段进不进 mids 看它自己声明没声明槽（g_occ_seg），
// next_occ 是新段要不要声明槽。调用方保证 g_cmd / g_sub 在、通道已收、中间值没用完。
static void seg_cut(int next_occ) {
    struct mid *m = calloc(1, sizeof *m);
    if (!m) { nvn_unimpl("timestamp", "segment_context_oom", NULL); return; } // 保留当前段，不丢捕获入口
    nvn_gpu_err err = {0};
    submit_pre(&err);
    nvn_gpu_cmd c = g_cmd; g_cmd = NULL;
    if (m) { m->s = g_sub; m->ts = g_sub->ts_current; m->base = g_occ_base; m->t_commit = now_ns(); }
    if (g_occ_seg && !g_sub->oc) g_sub->oc = calloc(2048, sizeof *g_sub->oc);
    __atomic_add_fetch(&g_sub->refs, 1, __ATOMIC_ACQ_REL); m->counted = 1;
    g_sub->ts_current = NULL;
    const uint64_t f = g_fence + ++g_mid;
    if (tex_upload_diag_enabled() && rp_tex_upload_diag_submit) rp_tex_upload_diag_submit(c, f);
    if (!nvn_gpu_ok(nvn_gpu_cmd_commit(c, f, mid_done, m, &err))) {
        if (rp_buf_record_rot_segment_failed) rp_buf_record_rot_segment_failed(g_sub_serial);
        red("中途交段失败：%s", err.why);
    }
    pf_add(RP_PERF_SUBS, 1);
    g_occ_base = g_occ_next; g_occ_cur = -1; g_seg_serial++;
    g_occ_seg = next_occ;
    nvn_gpu_cmd_desc d = {g_occ_seg ? OCC_SLOTS : 0, "nvn submit"};
    if (!nvn_gpu_ok(nvn_gpu_cmd_begin(&d, &g_cmd, &err))) { g_cmd = NULL; red("中途交段后开新段失败：%s", err.why); }
    if (g_cmd && nvn_vk_load_dc_cmd_scope) nvn_vk_load_dc_cmd_scope(g_cmd, g_sub_serial, g_seg_serial, 0);
    rp_dirty_all();
}

// 慢路径先把读回拷贝录在当前段，通过回放器自己的段和栅栏提交。返回新段，不再用旧命令。
int rp_mdi_checkpoint(nvn_gpu_cmd *cmd) {
    if (!cmd || !g_cmd || *cmd != g_cmd || !g_sub || rp_pass_is_open() ||
        g_mid + 1 + (g_pre != NULL) >= SUB_STEP) return 0;
    const uint64_t before = g_seg_serial;
    seg_cut(g_occ_seg);
    *cmd = g_cmd;
    nvn_gpu_err err = {0};
    return g_seg_serial != before && g_cmd &&
        nvn_gpu_ok(nvn_gpu_fence_wait(g_fence + g_mid, 5000000000ull, &err));
}

static uint64_t sub_commit_body(void);
uint64_t nvn_be_sub_commit(void) {
    const uint64_t f = sub_commit_body();
    rp_buf_hold_end();   // 回放窗口关（各条返回路径都经过这里）：窗口里别的线程销毁池延后的镜像缓冲此刻才放，命令已 cmd_ref 的由后端保活
    return f;
}
static uint64_t sub_commit_body(void) {
    struct sub *s = g_sub; g_sub = NULL;
    rp_pass_flush_tag(g_cmd, "submit");   // 打开的通道与待折清除不跨提交
    if (!g_cmd) {   // 没有段（开段失败，或中途交段之后开新段失败）：副作用无处挂，按失败丢弃（不写假成功）
        if (s) sub_orphan(s);
        if (g_pre) {
            if (tex_upload_diag_enabled() && rp_tex_upload_diag_submit) rp_tex_upload_diag_submit(g_pre, 0);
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
        else if (!nvn_gpu_ok(nvn_gpu_cmd_commit(ec, f, light_done, NULL, &err))) red("补点亮栅栏的空段提交失败：%s", err.why);
        g_fence = f;
        return g_fence;
    }
    nvn_gpu_err err = {0}; uint64_t f = g_fence + SUB_STEP;
    submit_pre(&err);
    nvn_gpu_cmd c = g_cmd; g_cmd = NULL;
    // 契约：无论成败 done 恰好调一次（失败以 FAILED 调），所以 s 一定由 sub_done 释放
    uint64_t t0 = now_ns(); if (s) { s->t_commit = t0; s->fence = f; s->occ_base = g_occ_base; }
    if (s && (s->n || s->noe || s->ngw)) {
        const uint64_t m = (s->n > s->nfx ? EFX_TS : 0) | (s->nfx || s->noe ? EFX_FX : 0) | (s->ngw ? EFX_GW : 0);
        __atomic_store_n(&g_efx_ring[g_efx_head++ % EFX_RING], f | m, __ATOMIC_RELEASE);
        __atomic_store_n(&g_wait_effect_fence, f, __ATOMIC_RELEASE);
    }
    if (s && (s->nfx || s->noe || s->ngw)) g_effect_fence = f;   // 这次提交做完时有东西要写回游戏内存（事件、时间戳以外的计数器报告、遮挡结果、GPU 写的缓冲）
    if (s && (s->n || s->noe || s->ngw)) { pf_add(RP_PERF_FX_SUBS, 1); pf_add(RP_PERF_FX_OCC, (uint64_t)s->noe); pf_add(RP_PERF_FX_GW, (uint64_t)s->ngw); }   // 这次提交做完时有东西要写回游戏内存（事件、计数器报告、遮挡结果、GPU 写的缓冲）
    rc_commit(f);
    sub_record_readback(s, c);
    if (tex_upload_diag_enabled() && rp_tex_upload_diag_submit) rp_tex_upload_diag_submit(c, f);
    const int rot_note = s && s->ngw && rp_buf_record_rot_on && rp_buf_record_rot_submitted && rp_buf_record_rot_on();
    if (!nvn_gpu_ok(nvn_gpu_cmd_commit(c, f, sub_done, s, &err))) red("提交失败：%s", err.why);
    else if (rot_note) rp_buf_record_rot_submitted(g_sub_serial, f);
    pf_add(RP_PERF_COMMIT_NS, now_ns() - t0); pf_add(RP_PERF_SUBS, 1);
    g_fence = f;
    rp_debug_dump_poll(&g_fence);   // 调试开关 nvk_dump：有登记才做事
    return f;
}

// nvk_sync_lag=3：每帧只放行一次同步等待的额度。上屏时补一次，之后第一次 SyncWait 不真等，其余照旧。
// 用意：让下一帧的 CPU 回放与这一帧的显卡收尾重叠，同时保住帧内的新鲜度（帧内那几次等待仍然真等，
// 游戏的遮挡计数/条件判定拿到的是本帧已做完的结果），比「一律不等」轻得多。
static int g_lag_budget;
void rp_sync_lag_present(void) { static int on = -1; if (on < 0) on = nvn_plat_flag("nvk_sync_lag", 0) == 3; if (on) __atomic_store_n(&g_lag_budget, 1, __ATOMIC_RELEASE); }
uint64_t nvn_be_last_fence(void) { return g_fence; }
// ---------- 提交之外的旁路段（ReadTexels 读 GPU 内容，rp_entry.c） ----------
// 开段 / 交段是 [提交] 角色、时间线要严格递增：调用方持提交锁（hle_nvn.c nvn_hle_submit_lock），且不在某次提交的回放里（rp_in_submit）。
// 栅栏值照常从 g_fence 往后取一格（SUB_STEP），之后的提交接着往后取；不碰遮挡、条件渲染、中途段、回写的账（旁路段没有这些）。
// 完成回调与 sub_done 同口径推进 g_done_fence。失败（含粘滞错误）照后端口径让时间线进失败终态：调用方必须在开段前挡住不能拷的参数。
static _Thread_local int g_in_submit;   // 本线程正在 nvn_be_submit 里（持着提交锁）
int rp_in_submit(void) { return g_in_submit; }
static void side_done(void *user, const nvn_gpu_done *d) {
    if (tex_upload_diag_enabled() && rp_tex_upload_diag_done) rp_tex_upload_diag_done(d);
    const uint64_t f = (uint64_t)(uintptr_t)user;
    if (d->status == NVN_GPU_DONE_FAILED) { red("旁路段失败：%s", d->why ? d->why : "?"); return; }
    uint64_t done = __atomic_load_n(&g_done_fence, __ATOMIC_RELAXED); if (f > done) __atomic_store_n(&g_done_fence, f, __ATOMIC_RELEASE);
}
nvn_gpu_cmd rp_side_begin(const char *label) {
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
    if (tex_upload_diag_enabled() && rp_tex_upload_diag_submit) rp_tex_upload_diag_submit(c, f);
    if (!nvn_gpu_ok(nvn_gpu_cmd_commit(c, f, side_done, (void *)(uintptr_t)f, &err))) { red("旁路段提交失败：%s", err.why); return 0; }
    return f;
}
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
    uint64_t t0 = now_ns();
    nvn_gpu_rc r = nvn_gpu_fence_wait(fence, 5000000000ull, NULL);
    { uint64_t w = now_ns() - t0; pf_add(RP_PERF_WAIT_FIN_N, 1); pf_add(RP_PERF_WAIT_FIN_NS, w); fl_fence(w); }
    (void)r;   // 时间线已失败时这里也等不到：失败本身已在 sub_done 报红，Finish 不因此卡游戏线程
}

// WAIT_* 记的是游戏主动等同步对象的次数 / 耗时。入口先看这段活是不是早就做完（rp_fence_done）：是的话不必再下去等，
// 但仍照旧记一次 WAIT_N / WAIT_NS（耗时只含这次判定），另记一个 WAIT_ALREADY_N——它不为 0 说明我们把已完成的等待也当成了阻塞在等。
static int g_wrote_since_wait;   // 本轮等待之后有没有「显卡写游戏缓冲」的活（定义在 rp_post_gpu_write_rows 上面）
static inline void trace_wait_fast(uint64_t fence, uint64_t timeout, int allowed) {
#if defined(__ANDROID__) || defined(S2A_WAIT_TRACE_TEST)
    if (s2a_nvk_wait_trace_fast)
        s2a_nvk_wait_trace_fast(fence, __atomic_load_n(&g_done_fence, __ATOMIC_ACQUIRE), timeout,
                               allowed ? NVN_WAIT_TRACE_ALLOWED : NVN_WAIT_TRACE_READY);
#else
    (void)fence; (void)timeout; (void)allowed;
#endif
}
int nvn_be_wait(uint64_t fence, uint64_t timeout_ns) {
    if (!fence) return 1;
    uint64_t t0 = now_ns();
    if (rp_fence_done(fence)) { uint64_t w = now_ns() - t0; pf_add(RP_PERF_WAIT_NS, w); pf_add(RP_PERF_WAIT_N, 1); pf_add(RP_PERF_WAIT_ALREADY_N, 1); fl_fence(w); trace_wait_fast(fence, timeout_ns, 0); return 1; }
    {   // 开关 debug.s2a.nvk_sync_lag（缺省 0 = 旧行为：真等）：
        //   1 = 允许「最多一次提交还在显卡上飞」：等的时候若这一栅栏只领先已完成值一格就不真等（返回已满足），
        //       下一次提交前换一份池镜像（照 nvk_finish_lag 的做法，见 rp_buf_frame_flip），让 CPU 回放与显卡执行重叠。
        //       代价：游戏在这之后读 GPU 回写的内存最多晚一次提交看到。两份镜像决定了这里只能放行一格。
        //   2 = 诊断档：一律不等（量重叠上限；池镜像只有两份，可能读错内容，不用于出货）。
        // 缺省 1 只允许没有待落地副作用的提交重叠。不能以“只晚一帧”为由放行缓冲写：
        // CPU 在等待成功后复用池时，完成回调仍会把旧镜像写回这个地址（见坑记录 SyncWait 回写覆盖）。
        static int lag = -1; if (lag < 0) lag = nvn_plat_flag("nvk_sync_lag", 1);
        if (lag > 0) {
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
            if (__atomic_load_n(&g_wait_effect_fence, __ATOMIC_ACQUIRE) > done) {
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
            if (allow) { rp_buf_frame_flip(); uint64_t w = now_ns() - t0; pf_add(RP_PERF_WAIT_NS, w); pf_add(RP_PERF_WAIT_N, 1); pf_add(RP_PERF_WAIT_FAKED_N, 1); fl_fence(w); trace_wait_fast(fence, timeout_ns, 1); return 1; }
        } }
    nvn_gpu_rc r = nvn_gpu_fence_wait(fence, timeout_ns, NULL);
    __atomic_store_n(&g_wrote_since_wait, 0, __ATOMIC_RELEASE);   // 真等过：显卡写的缓冲已经落地
    { uint64_t w = now_ns() - t0; pf_add(RP_PERF_WAIT_NS, w); pf_add(RP_PERF_WAIT_N, 1); fl_fence(w); }
    // 时间线已失败：再等也不会完成。按「已结束」放行，让游戏线程不死等；失败本身已在 sub_done 报红
    return nvn_gpu_ok(r) || r.code == NVN_GPU_E_FAILED || r.code == NVN_GPU_E_DEVICE;
}

static uint64_t g_fx_types;
uint64_t rp_fx_report_types(void) { return __atomic_exchange_n(&g_fx_types, 0, __ATOMIC_RELAXED); }
static void post_event(volatile uint32_t *val, uint32_t mode, uint32_t v) {
    struct sub *s = g_sub; if (!s || !val) return;
    if (s->n == s->cap) { int cap = s->cap ? s->cap * 2 : 8; struct post *np = realloc(s->p, (size_t)cap * sizeof *np); if (!np) { red("%s", "回写表扩不了，这条事件 / 计数器回写丢了"); return; } s->p = np; s->cap = cap; }
    s->p[s->n++] = (struct post){.val=val, .mode=mode, .v=v}; s->nfx++; pf_add(RP_PERF_FX_EVENT, 1);
}
// 一笔读回可有多行与多个层：先全登记，再交给后端；失败撤销本笔全部登记。
// 仅登记真正写到的行，不把行间 / 片间填充覆盖回游戏内存。
// 数据相关重叠（nvk_sync_lag=4）：这一栅栏之后是否有「显卡会写游戏缓冲」的活。有 → 真等（游戏接下来要读它）；
// 没有（只画不写）→ 放行，让 CPU 回放与显卡执行重叠。计算派发写存储缓冲 / 存储图像时走 rp_post_gpu_write* 登记，这里就是信号源。
int rp_post_gpu_write_tagged(uint64_t addr, uint64_t bytes, uint64_t copy_bytes, uint64_t row, uint64_t image,
                             uint32_t rows, uint32_t images, enum rp_land_origin origin, unsigned stage) {
    __atomic_store_n(&g_wrote_since_wait, 1, __ATOMIC_RELEASE);
    struct sub *s = g_sub; uint64_t count = (uint64_t)rows * images;
    if (!s || !bytes || !count || count > (uint64_t)(INT_MAX - s->ngw)) return 0;
    int start = s->ngw, need = start + (int)count;
    if (need > s->gwcap) {
        int cap = s->gwcap ? s->gwcap : 4;
        while (cap < need && cap <= INT_MAX / 2) cap *= 2;
        if (cap < need) cap = need;
        if ((size_t)cap > SIZE_MAX / sizeof *s->gw) return 0;
        struct gw_ev *n = realloc(s->gw, (size_t)cap * sizeof *n);
        if (!n) return 0;
        s->gw = n; s->gwcap = cap;
    }
    // 只有单笔（存储缓冲写）才允许并进本次提交里已有的登记：多行的失败回滚只能撤掉「这一次新记的」，已有那条被扩大后缩不回去
    // （扩出去的字节从没被显卡写过，落地会拿镜像里可能偏旧的内容盖掉游戏内存）。
    for (uint32_t z = 0; z < images; z++) for (uint32_t y = 0; y < rows; y++) {
        int merged = 0;
        uint64_t key = 0, start_addr = addr + (uint64_t)z * image + (uint64_t)y * row;
        int *may_merge = count == 1 ? &merged : NULL;
        uint64_t id = rp_buf_gpu_write_note_tagged ?
            rp_buf_gpu_write_note_tagged(start_addr, bytes, copy_bytes, &key, may_merge, origin, stage) :
            rp_buf_gpu_write_note_prefix(start_addr, bytes, copy_bytes, &key, may_merge);
        if (!id) {
            while (s->ngw > start) { struct gw_ev v = s->gw[--s->ngw]; rp_buf_gpu_write_land(v.pool_key, v.id, 0); }
            return 0;
        }
        if (merged) continue;   // 并进了本次提交已记的一条，它的落地项已在本次提交的表里
        s->gw[s->ngw++] = (struct gw_ev){.pool_key = key, .id = id};
    }
    return 1;
}
int rp_post_gpu_write_rows(uint64_t addr, uint64_t bytes, uint64_t row, uint64_t image, uint32_t rows, uint32_t images) {
    return rp_post_gpu_write_tagged(addr, bytes, bytes, row, image, rows, images, RP_LAND_UNKNOWN, 0);
}
int rp_post_gpu_write_prefix(uint64_t addr, uint64_t len, uint64_t copy_len) {
    return rp_post_gpu_write_tagged(addr, len, copy_len, len, len, 1, 1, RP_LAND_UNKNOWN, 0);
}
int rp_post_gpu_write(uint64_t addr, uint64_t len) { return rp_post_gpu_write_rows(addr, len, len, len, 1, 1); }

static void post_report(uint64_t addr, uint32_t type) {
    struct sub *s = g_sub; if (!s || !addr) return;
    if (s->n == s->cap) { int cap = s->cap ? s->cap * 2 : 8; struct post *np = realloc(s->p, (size_t)cap * sizeof *np); if (!np) { red("%s", "回写表扩不了，这条事件 / 计数器回写丢了"); return; } s->p = np; s->cap = cap; }
    struct post p = {.report = addr, .type = type};
    if (type == NVN_COUNTER_TYPE_TIMESTAMP || type == NVN_COUNTER_TYPE_TIMESTAMP_TOP) {
        nvn_gpu_caps caps; nvn_gpu_caps_get(&caps);
        if (g_cmd && (caps.caps & NVN_GPU_CAP_REPORT_TIMESTAMP)) {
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
                p.ts = s->ts_current; p.slot = p.ts->count++;
                rp_pass_flush(g_cmd); // 延后折叠的清除须先于这个报告；不跨报告位置重排
                nvn_gpu_timestamp(g_cmd, p.slot, type);
            }
        }
        if (!p.ts && p.slot != UINT32_MAX) __atomic_fetch_add(&g_ts_fallbacks, 1, __ATOMIC_RELAXED);
    }
    s->p[s->n++] = p; if (type != NVN_COUNTER_TYPE_TIMESTAMP && type != NVN_COUNTER_TYPE_TIMESTAMP_TOP) s->nfx++; pf_add(RP_PERF_FX_REPORT, 1); __atomic_fetch_or(&g_fx_types, 1ull << (type & 63), __ATOMIC_RELAXED);
}

void nvn_be_exec_rest(const uint64_t *h, int n) {
    (void)h;
    g_list_has_next = n > 0;
}

int rp_discard_next_end(void) {
    if (g_ret_n) return RP_PERF_DC_NEXT_END_CALL;
    return g_list_has_next ? RP_PERF_DC_NEXT_END_HANDLE : RP_PERF_DC_NEXT_END_SUBMIT;
}

// ---------- 主循环 ----------
static int rec_bad(op_hdr h) { return h.size < 8 || (h.size & 7) || h.op >= OP_NVN2_END_ || h.op == OP_BEGIN; }

// 弱链接[replay]：rp_shader_lookahead_budget
#pragma weak rp_shader_lookahead_budget
// 弱链接[replay]：rp_shader_lookahead
#pragma weak rp_shader_lookahead
// 弱链接[replay]：rp_shader_lookahead_end
#pragma weak rp_shader_lookahead_end

static const char *const lookahead_reasons[RP_LOOKAHEAD_STOP_COUNT] = {
        [RP_LOOKAHEAD_COMMAND] = "command", [RP_LOOKAHEAD_RECORD] = "record",
        [RP_LOOKAHEAD_SCAN_LIMIT] = "scan_limit", [RP_LOOKAHEAD_SUBMIT_STATE] = "submit_state",
        [RP_LOOKAHEAD_JUMP_CYCLE] = "jump_cycle",
        [RP_LOOKAHEAD_DEFERRED_BINDING] = "deferred_binding",
        [RP_LOOKAHEAD_TARGET] = "target", [RP_LOOKAHEAD_DRAW] = "draw",
        [RP_LOOKAHEAD_TEX_POOL] = "tex_pool", [RP_LOOKAHEAD_PROGRAM] = "program",
        [RP_LOOKAHEAD_DYNAMIC_UBO] = "dynamic_ubo", [RP_LOOKAHEAD_RESOURCE] = "resource",
        [RP_LOOKAHEAD_CONTEXT] = "context", [RP_LOOKAHEAD_IDENTITY] = "identity",
        [RP_LOOKAHEAD_DESCRIPTOR_CHANGED] = "descriptor_changed", [RP_LOOKAHEAD_SNAPSHOT] = "snapshot",
        [RP_LOOKAHEAD_REQUEST] = "request", [RP_LOOKAHEAD_QUEUE] = "queue",
    };

size_t rp_pipe_scan_summary(char *out, size_t size) {
    pthread_mutex_lock(&pipe_scan_mu);
    unsigned top = 0;
    for (unsigned i = 1; i < RP_LOOKAHEAD_STOP_COUNT; ++i)
        if (pipe_window.stops[i] > pipe_window.stops[top]) top = i;
    uint64_t draws = pipe_window.draws, count = pipe_window.stops[top];
    uint32_t first = pipe_window.has_stop ? pipe_window.first_op : UINT32_MAX;
    uint32_t op = count ? pipe_window.reason_op[top] : UINT32_MAX;
    memset(&pipe_window, 0, sizeof pipe_window);
    pthread_mutex_unlock(&pipe_scan_mu);
    int n = snprintf(out, size, " scanned_draws=%llu top_stop_reason=%s stop_submits=%llu top_first_op=%u(%s) first_stop_op=%u(%s)",
                     (unsigned long long)draws, count ? lookahead_reasons[top] : "none", (unsigned long long)count,
                     op, op == UINT32_MAX ? "none" : rp_op_name(op), first, first == UINT32_MAX ? "none" : rp_op_name(first));
    return n < 0 ? size : (size_t)n;
}

static void lookahead_note(enum rp_lookahead_stop reason, uint32_t op, int terminal) {
    const uint32_t bucket = op < OP_NVN2_END_ ? op : OP_NVN2_END_;
    const uint64_t count = ++g_lookahead_stops[reason][bucket];
    // 每笔提交只记首个略过候选与首退；同类首笔立刻可见，重复时在 2 的幂次打印累计值。
    if (count & (count - 1)) return;
    char line[160];
    snprintf(line, sizeof line, "前瞻%s reason=%s opcode=%s op=%u count=%llu",
             terminal ? "首退" : "候选略过", lookahead_reasons[reason],
             op == UINT32_MAX ? "none" : rp_op_name(op), (unsigned)op, (unsigned long long)count);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "shader", line);
}

// Decode only the draw fields that reach shader selection. Indirect counts and
// index/vertex data belong to real execution, including the multi-draw count.
static int lookahead_draw_prim(const struct rp_state *state, uint32_t op, const void *payload,
                               uint32_t size, uint32_t *shader_prim) {
    const size_t bytes = size - sizeof(op_hdr);
    uint32_t prim;
    int indexed, itype = -1, indirect;
    if (op == OP_DRAW) {
        p_draw tmp;
        if (bytes != offsetof(p_draw, ind) && bytes != sizeof(p_draw)) return -1;
        const p_draw *d = draw_rec(payload, size, &tmp);
        if (d->tfc || (!d->ind && d->count <= 0)) return 0;
        prim = (uint32_t)d->prim;
        indexed = 0;
        indirect = d->ind != 0;
    } else if (op == OP_DRAW_IDX) {
        p_draw_idx tmp;
        if (bytes != sizeof(p_draw_idx_single) && bytes != offsetof(p_draw_idx, ind) &&
            bytes != sizeof(p_draw_idx)) return -1;
        const p_draw_idx *d = draw_idx_rec(payload, size, &tmp);
        if (!d->ind && d->count <= 0) return 0;
        prim = (uint32_t)d->prim;
        indexed = 1;
        itype = d->itype;
        indirect = d->ind != 0;
    } else {
        if (bytes < sizeof(p_multi_draw)) return -1;
        const p_multi_draw *d = payload;
        if (!d->ind || d->max <= 0 || d->stride <= 0) return 0;
        prim = (uint32_t)d->prim;
        indexed = d->itype >= 0;
        itype = d->itype;
        indirect = 1;
    }
    const int gs = state->bser[2] != 0;
    if (state->tf_on || prim > NVN_DRAW_PRIMITIVE_PATCHES ||
        (indexed && (itype < 0 || itype > 2))) return 0;
    *shader_prim = rp_draw_shader_prim(prim, gs, indexed && state->restart.on, indirect);
    return 1;
}

static struct rp_pipe_scan preview_scan;
static void scan_submit(const uint64_t *handles, int n, unsigned left, int pipeline) {
    unsigned ordinal = 0;
    if (!left) return;
    enum rp_lookahead_stop stopped = RP_LOOKAHEAD_SUBMIT_STATE;
    uint32_t op = UINT32_MAX;
    if (!g_cmd) goto stop;
    struct rp_state state = rp_S;
    struct rp_lookahead_unknown unknown = {0};
    const p_set_rt *targets = rp_pass_target();
    p_set_rt captured;
    if (targets) { captured = *targets; targets = &captured; }
    enum { LOOKAHEAD_RECORDS = 512, LOOKAHEAD_CALLS = 64 };
    unsigned records = LOOKAHEAD_RECORDS;
    int skip_draw = pipeline && g_rc_skip, noted_candidate = 0;
    for (int i = 0; i < n; i++) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)handles[i];
        op = UINT32_MAX;
        if (!p || (uintptr_t)p % 8) goto bad_record;
        const uint8_t *visited[LOOKAHEAD_RECORDS];
        struct { const uint8_t *next; unsigned visited; } calls[LOOKAHEAD_CALLS];
        unsigned nvisited = 0, depth = 0;
        for (;;) {
            if (!left) {
                if (!pipeline) return;
                stopped = RP_LOOKAHEAD_SCAN_LIMIT;
                op = UINT32_MAX;
                goto stop;
            }
            if (!records--) { stopped = RP_LOOKAHEAD_SCAN_LIMIT; op = UINT32_MAX; goto stop; }
            visited[nvisited++] = p;
            op_hdr h;
            memcpy(&h, p, sizeof h);
            op = h.op;
            if (pipeline && h.op >= OP_NVN2_END_) goto unsafe_op;
            if (rec_bad(h) || (uintptr_t)p > UINTPTR_MAX - h.size) goto bad_record;
            const void *payload = p + sizeof h;
            p += h.size;
            const size_t bytes = h.size - sizeof h;
            const p_dispatch *dispatch;
            struct rp_shader_req q = {0};
            int accepted;
            if (pipeline) {
                // The scanner below checks record sizes and updates its private snapshot.
                // Stream layout and binding facts must go through it even when buffer
                // *contents* are irrelevant. Indirect guest bindings remain unknown.
                switch (op) {
                case OP_END: case OP_CALL: case OP_JUMP: case OP_DRAW: case OP_DRAW_IDX:
                case OP_SET_RT: case OP_BIND_STATE: case OP_BIND_PROGRAM: case OP_BIND_VATTR:
                case OP_BIND_VSTREAM: case OP_BIND_VBUF: case OP_BIND_TEX: case OP_BIND_TEX1:
                case OP_BIND_SAMP: case OP_BIND_IMG: case OP_BIND_UBO: case OP_BIND_SSBO:
                case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: case OP_PRIM_RESTART:
                case OP_ALPHA_REF: case OP_TF_STATE:
                    break;
                // Dynamic values, attachment contents, query bookkeeping and texture
                // copies do not change format/layout. Debug markers have no record.
                case OP_VIEWPORTS: case OP_SCISSOR: case OP_DEPTH_RANGE: case OP_POLY_OFFSET:
                case OP_BLEND_COLOR: case OP_PUSH_CONST: case OP_PUSH_CONST_PTR: case OP_TF_BIND:
                case OP_CLEAR_COLOR: case OP_CLEAR_DS: case OP_CLEAR_TEX: case OP_DRAW_TEX:
                case OP_DISCARD_COLOR: case OP_DISCARD_DS: case OP_COPY_T2T: case OP_COPY_B2T:
                case OP_RESET_COUNTER: case OP_REPORT_COUNTER: case OP_FENCE_SYNC: case OP_BARRIER:
                case OP_SIGNAL_EVENT:
                    break;
                case OP_DISPATCH:
                    if (bytes < sizeof(p_dispatch)) goto bad_record;
                    // Direct and indirect dispatch can change resource contents, not
                    // recorded graphics state. Draw preview declines deferred bindings
                    // and uses neither buffer contents nor indirect group counts.
                    continue;
                case OP_STENCIL:
                    if (bytes < sizeof(p_stencil)) goto bad_record;
                    if ((unsigned)((const p_stencil *)payload)->which > 2) goto unsafe_op;
                    break;
                case OP_RENDER_COND:
                    if (bytes < sizeof(p_render_cond)) goto bad_record;
                    if (((const p_render_cond *)payload)->mode < 2) goto unsafe_op;
                    break;
                default:
                    // Includes guest-memory writes with untracked aliases (buffer
                    // copy/update/clear/readback, external waits), and unmodelled
                    // key changes such as viewport swizzle, clamp and sample mask.
                    goto unsafe_op;
                }
            }
            switch (h.op) {
            case OP_END:
                if (bytes) goto bad_record;
                if (!depth) goto next_handle;
                depth--;
                p = calls[depth].next;
                nvisited = calls[depth].visited;
                continue;
            case OP_JUMP: case OP_CALL: {
                uint64_t dest;
                if (bytes != sizeof dest) goto bad_record;
                memcpy(&dest, payload, sizeof dest);
                if (op == OP_CALL) {
                    if (depth == LOOKAHEAD_CALLS) { stopped = RP_LOOKAHEAD_SCAN_LIMIT; goto stop; }
                    if (nvn_cmd_call_resolve(dest, &dest) < 0) goto bad_record;
                }
                if (!dest || dest % 8) goto bad_record;
                const uint8_t *target = (const uint8_t *)(uintptr_t)dest;
                for (unsigned j = 0; j < nvisited; j++)
                    if (visited[j] == target) { stopped = RP_LOOKAHEAD_JUMP_CYCLE; goto stop; }
                if (op == OP_CALL) {
                    calls[depth].next = p;
                    calls[depth].visited = nvisited;
                    depth++;
                }
                p = target;
                continue;
            }
            case OP_REPORT_COUNTER:
                if (bytes < 2 * sizeof(uint64_t)) goto bad_record;
                continue;
            case OP_RESET_COUNTER: case OP_FENCE_SYNC: case OP_WAIT_SYNC:
                if (bytes < sizeof(uint64_t)) goto bad_record;
                continue;
            case OP_SIGNAL_EVENT:
                if (bytes < sizeof(uint64_t) + 2 * sizeof(uint32_t)) goto bad_record;
                if (pipeline) {
                    uint32_t mode;
                    memcpy(&mode, (const uint8_t *)payload + sizeof(uint64_t), sizeof mode);
                    if (mode > 1) goto unsafe_op;  // Unknown event mode or cross-queue wait.
                }
                continue;
            case OP_RENDER_COND: {
                if (bytes < sizeof(p_render_cond)) goto bad_record;
                const int mode = ((const p_render_cond *)payload)->mode;
                if (mode < 0 || mode > 3) goto bad_record;
                skip_draw = mode == 3;   // 动态条件可以绘制，前瞻不读计数器
                continue;
            }
            case OP_SET_RT: {
                const p_set_rt_c *head = payload;
                if (bytes < sizeof *head || head->n > 8 || bytes < set_rt_payload(head)) goto bad_record;
                targets = set_rt_rec(payload, h.size, &captured);
                continue;
            }
            case OP_DISCARD_COLOR:
                if (bytes != sizeof(p_discard_color)) goto bad_record;
                continue;
            case OP_DISCARD_DS:
                if (bytes != 0) goto bad_record;
                continue;
            case OP_COPY_B2B:
                if (bytes < 3 * sizeof(uint64_t)) goto bad_record;
                continue;
            case OP_UPDATE_UB: {
                uint64_t count;
                if (bytes < 2 * sizeof(uint64_t)) goto bad_record;
                memcpy(&count, (const uint8_t *)payload + sizeof(uint64_t), sizeof count);
                if (count > bytes - 2 * sizeof(uint64_t)) goto bad_record;
                continue;
            }
            case OP_COPY_T2B: case OP_COPY_B2T:
                if (bytes < sizeof(p_copy_b2t)) goto bad_record;
                continue;
            case OP_COPY_T2T:   // 含 Downsample/Resolve，仍是同一载荷
                if (bytes < sizeof(p_copy_t2t)) goto bad_record;
                continue;
            case OP_CLEAR_TEX:
                if (bytes < sizeof(p_clear_tex)) goto bad_record;
                continue;
            case OP_CLEAR_BUF:
                if (bytes < sizeof(p_clear_buf)) goto bad_record;
                continue;
            case OP_DLSS:
                if (bytes < sizeof(p_dlss)) goto bad_record;
                continue;
            case OP_DRAW_TEX:   // 后端固定着色器
                if (bytes < sizeof(p_draw_tex)) goto bad_record;
                continue;
            case OP_DISPATCH:   // 直接与间接共用一条记录，组数不参与请求
                if (bytes < sizeof(p_dispatch)) goto bad_record;
                dispatch = payload;
                if (!dispatch->ind && (dispatch->x <= 0 || dispatch->y <= 0 || dispatch->z <= 0)) continue;
                accepted = rp_state_lookahead_dynamic(&state, &unknown, 1) ? -RP_LOOKAHEAD_DEFERRED_BINDING :
                    rp_shader_lookahead(&state, NULL, NULL);
                break;
            case OP_DRAW: case OP_DRAW_IDX: case OP_MULTI_DRAW: {
                ++ordinal;
                if (pipeline) preview_scan.draws = ordinal;
                const int wanted = lookahead_draw_prim(&state, op, payload, h.size, &q.prim);
                if (wanted < 0) goto bad_record;
                if (!wanted || skip_draw) continue;
                if (!targets || targets->n < 0 || targets->n > 8) {
                    accepted = -RP_LOOKAHEAD_TARGET;
                    break;
                }
                q.rt_count = targets->n;
                for (int j = 0; j < targets->n; j++) {
                    if (targets->color[j])
                        q.rt_format[j] = (uint32_t)(targets->has_cview[j] && targets->cview[j].set_format
                                                  ? targets->cview[j].format : targets->color[j]->d.format);
                }
                if (pipeline) {
                    rp_pipe_preview_draw(&state, &q, targets, p - h.size, ordinal,
                                         rp_state_lookahead_dynamic(&state, &unknown, 0));
                    --left;
                    continue;
                }
                accepted = rp_state_lookahead_dynamic(&state, &unknown, 0) ? -RP_LOOKAHEAD_DEFERRED_BINDING :
                    rp_shader_lookahead(&state, &q, targets);
                break;
            }
            default:
                if (!rp_state_lookahead(&state, &unknown, h.op, payload, h.size)) goto bad_record;
                continue;
            }
            if (accepted < 0) {
                if (!pipeline && !noted_candidate) lookahead_note(-accepted, op, 0);
                noted_candidate = 1;
            } else left -= (unsigned)accepted;
        }
next_handle:;
    }
    if (pipeline) {
        pthread_mutex_lock(&pipe_scan_mu);
        pipe_window.draws += ordinal;
        pthread_mutex_unlock(&pipe_scan_mu);
    }
    return;
unsafe_op:
    stopped = RP_LOOKAHEAD_COMMAND;
    goto stop;
bad_record:
    stopped = RP_LOOKAHEAD_RECORD;
stop:
    if (pipeline) {
        if (stopped == RP_LOOKAHEAD_SCAN_LIMIT) preview_scan.tail_reason = RP_PERF_MISS_LIMIT;
        pthread_mutex_lock(&pipe_scan_mu);
        pipe_window.draws += ordinal;
        if (!pipe_window.has_stop) { pipe_window.first_op = op; pipe_window.has_stop = 1; }
        if (!pipe_window.stops[stopped]++) pipe_window.reason_op[stopped] = op;
        pthread_mutex_unlock(&pipe_scan_mu);
    }
    if (!pipeline) lookahead_note(stopped, op, 1);
}

// 弱链接[replay]：nvn_vk_pipe_preview_mode
int nvn_vk_pipe_preview_mode(void) __attribute__((weak));
static int pipe_mode = -1;
static unsigned preview_ordinal;
static unsigned preview_current_draw;

void nvn_be_sub_index(const uint64_t *handles, int n) {
    if (pipe_mode < 0) pipe_mode = nvn_vk_pipe_preview_mode ? nvn_vk_pipe_preview_mode() : 0;
    if (pipe_mode == 1 || pipe_mode == 2) {
        const uint64_t start = now_ns();
        preview_ordinal = preview_current_draw = 0;
        preview_scan = (struct rp_pipe_scan){.tail_reason = RP_PERF_MISS_STOP};
        rp_pipe_preview_begin(&g_sub_serial, &preview_current_draw, &preview_scan, pipe_mode);
        scan_submit(handles, n, 16, 1);
        rp_perf_add(RP_PERF_PREVIEW_SUB, 1);
        rp_perf_add(RP_PERF_PREVIEW_NS, now_ns() - start);
    }
    if (rp_shader_lookahead_budget && rp_shader_lookahead) {
        const unsigned budget = rp_shader_lookahead_budget();
        if (budget) scan_submit(handles, n, budget, 0);
    }
}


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
// 合计 = 取程序 + 开通道 + 取管线 + 绑定 + 后端绘制 + 收尾（六项按顺序占一笔绘制的整段）；
// 「后端取与设」「管线缓存写盘」嵌套在取管线里，只作细分，不再加进合计（加了就是重复计）。
// 其余 = 回放 - 合计：回放里还没归因的部分（命令循环本身 / 不在绘制各步上的命令）。
// 线程：[上屏]。不取时刻、不分配；返回 snprintf 的返回值（截断时调用方可按它判）。
int rp_hitch_line(char *b, size_t n, uint64_t gap_ns, uint64_t exec_ns, uint64_t draws, uint64_t subs, const uint64_t fr[RP_FR_N]) {
    if (!b || !n) return 0;
    const uint64_t sum = fr[RP_FR_PROG] + fr[RP_FR_PASS] + fr[RP_FR_PIPE] + fr[RP_FR_BIND] + fr[RP_FR_DRAW] + fr[RP_FR_TAIL];
    return snprintf(b, n,
        "长帧 %.1f 毫秒（上一帧：回放 %.1f 毫秒、绘制 %llu 笔、提交 %llu 次）；本帧 取程序 %.2f、开通道 %.2f、取管线 %.2f（后端取设 %.2f、管线缓存写盘 %.2f）、绑定 %.2f、后端绘制 %.2f、收尾 %.2f 毫秒；合计 %.2f 毫秒（回放里其余 %.2f 毫秒）",
        (double)gap_ns / 1e6, (double)exec_ns / 1e6, (unsigned long long)draws, (unsigned long long)subs,
        (double)fr[RP_FR_PROG] / 1e6, (double)fr[RP_FR_PASS] / 1e6, (double)fr[RP_FR_PIPE] / 1e6,
        (double)fr[RP_FR_PGET] / 1e6, (double)fr[RP_FR_PLC] / 1e6,
        (double)fr[RP_FR_BIND] / 1e6, (double)fr[RP_FR_DRAW] / 1e6, (double)fr[RP_FR_TAIL] / 1e6,
        (double)sum / 1e6, (double)exec_ns / 1e6 - (double)sum / 1e6);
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
struct rp_count_group { p_draw dr; p_draw_idx di; const void *rec; uint32_t n; int indexed; uint64_t stride; unsigned ordinal; };
static void count_flush(struct rp_count_group *g, int tm) {
    if (!g->n) return;
    uint64_t t = tm ? now_ns() : 0;
    unsigned saved = 0;
    if (pipe_mode > 0) { saved = preview_current_draw; preview_current_draw = g->ordinal; }
    rp_draw_count_batch(g_cmd, g->indexed ? NULL : &g->dr, g->indexed ? &g->di : NULL, g->rec, g->n, g->stride);
    if (pipe_mode > 0) preview_current_draw = saved;
    if (tm) pf_add(RP_PERF_EXEC_DRAW_NS, now_ns() - t);
    g->n = 0;
}
static void count_feed(struct rp_count_group *g, const p_draw *dr, const p_draw_idx *di, const void *rec, int tm) {
    (void)tm;
    int ix = di != NULL;
    uint64_t cnt = ix ? di->mdi_cnt : dr->mdi_cnt, ind = ix ? di->ind : dr->ind;
    int32_t seq = ix ? di->mdi_i : dr->mdi_i;
    uint64_t first = g->indexed ? g->di.ind : g->dr.ind;
    uint64_t oldcnt = g->indexed ? g->di.mdi_cnt : g->dr.mdi_cnt;
    int same = g->n && g->n < 1024 && ix == g->indexed && cnt == oldcnt && seq == (int32_t)g->n;
    if (same) same = ix ? di->prim == g->di.prim && di->itype == g->di.itype && di->ibuf == g->di.ibuf : dr->prim == g->dr.prim && dr->tfc == g->dr.tfc;
    uint64_t stride = g->stride;
    if (same && g->n == 1) { if (ind < first) same = 0; else stride = ind - first; }
    if (same && ((stride && (uint64_t)g->n > (UINT64_MAX - first) / stride) || ind != first + g->n * stride)) same = 0;
    if (same) { g->n++; g->stride = stride; if (g->n == 1024) count_flush(g, 0); return; }
    count_flush(g, 0);   // 调用处 t_cmd 已覆盖本次绘制，避免重复计时。
    if (!cnt || seq != 0) { rp_draw(g_cmd, dr, di, rec); return; }
    if (pipe_mode > 0) g->ordinal = preview_current_draw;
    g->indexed = ix; g->rec = rec; g->n = 1; g->stride = ix ? 20 : 16;
    if (ix) g->di = *di; else g->dr = *dr;
}
#ifdef S2A_RP_EXEC_TEST_COUNT_EXIT
void s2a_rp_test_count_exit(uint32_t pending);
#endif
static uint64_t exec_list(const uint8_t *p) {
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
        nvn_plat_safepoint();   // 一次提交可连续回放数秒：让平台的停世界事务在命令之间越过本线程（nvn_plat.h）
        op_hdr h; memcpy(&h, p, sizeof h);
        if (rec_bad(h)) { count_flush(&count_group, tm); nvn_unimpl("rec", "bad_record", p); break; }   // 按这条列表的 END 处理：走下面唯一的出口
        if ((h.op != OP_DRAW && h.op != OP_DRAW_IDX && h.op != OP_JUMP) || g_rc_skip) count_flush(&count_group, tm);
        uint64_t t_cmd = tm ? now_ns() : 0;
        const void *a = p + 8;
        switch (h.op) {
            case OP_END: goto out;   // 唯一出口：帧级账在那边按「是否最外层」累加一次
            case OP_JUMP: { const uint8_t *t; memcpy(&t, a, 8); p = t; continue; }
            case OP_CALL: { uint64_t t; memcpy(&t, a, 8);
                if (g_ret_n >= 64) { nvn_unimpl("rec", "call_depth_over_64", p); break; }
                {   // #768338 安全阀（同 nvn_mtl.m OP_CALL，判据在 hle_nvn.c nvn_cmd_call_target）：目标落在命令记录区却不是任何录制的句柄
                    //   （它的录制被覆盖、块已被别的录制复用）→ 记红、跳过这次调用，不执行不相干的内容；还在隔离区的旧录制照常执行
                    uint64_t to; int ck = nvn_cmd_call_resolve(t, &to); if (ck == 2) { t = to; ck = 0; }   // 同一设备地址上有新录制：跳到它（同真机，#768338 根修）
                    if (ck < 0) { static unsigned n; if (n++ < 8) { char m[200]; snprintf(m, sizeof m, "command-list call into reused host blocks: target %#llx is no recording's handle, call skipped (depth %d)", (unsigned long long)t, g_ret_n);
                        nvn_plat_log(NVN_PLAT_LOG_RED, "replay", m); } break; }
                }
                g_ret_n++; uint64_t sub = exec_list((const uint8_t *)(uintptr_t)t); g_ret_n--;
                // 逐命令账：OP_CALL 只记这个记录自身的递归开销（取参数、压 / 弹一层），子列表里每条命令已经在子层各自记过；
                // 记整段会把同一批命令算两遍（与帧级账那条是同一个毛病的两半）。t_cmd 在子列表开始前取、now 在它返回后取，
                // 单调钟下 now - t_cmd 一定大于 sub，不会回绕。
                if (tm) { uint64_t dns = now_ns() - t_cmd - sub;
                    pf_add(RP_PERF_EXEC_OTHER_NS, dns); if (h.op < 64) __atomic_fetch_add(&g_op_ns[h.op], dns, __ATOMIC_RELAXED); }
                break; }
            case OP_SIGNAL_EVENT: { volatile uint32_t *val; uint32_t m, v; memcpy(&val, a, 8); memcpy(&m, (const uint8_t *)a + 8, 4); memcpy(&v, (const uint8_t *)a + 12, 4);
                if (m & NVN_EV_WAIT) nvn_unimpl("op", "OP_SIGNAL_EVENT+WAIT", p);   // GPU 侧等事件：跨队列顺序接上时做
                else post_event(val, m, v);
                break; }
            case OP_REPORT_COUNTER: { uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, (const uint8_t *)a + 8, 8);
                if (s2a_nvn_render_cond()) rc_note(ad, t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP);
                if (t == NVN_COUNTER_TYPE_SAMPLES_PASSED) occ_report(g_cmd, ad);
                else post_report(ad, (uint32_t)t);
                break; }
            case OP_RESET_COUNTER: { uint64_t t; memcpy(&t, a, 8); if (t == NVN_COUNTER_TYPE_SAMPLES_PASSED) occ_reset(g_cmd); break; }   // 其余计数器的报告值本来就写 0，复位无事可做
            case OP_RENDER_COND: rc_cond(a); break;
            case OP_DRAW: { if (pipe_mode > 0) preview_current_draw = ++preview_ordinal; if (g_rc_skip) break; if (!count_group.n) pass_split(); p_draw t; rp_draw_stream = p; count_feed(&count_group, draw_rec(a, h.size, &t), NULL, p, tm); rp_draw_stream = NULL; break; }
            case OP_DRAW_IDX: { if (pipe_mode > 0) preview_current_draw = ++preview_ordinal; if (g_rc_skip) break; if (!count_group.n) pass_split(); p_draw_idx t; rp_draw_stream = p; count_feed(&count_group, NULL, draw_idx_rec(a, h.size, &t), p, tm); rp_draw_stream = NULL; break; }
            case OP_MULTI_DRAW: { if (pipe_mode > 0) preview_current_draw = ++preview_ordinal; if (g_rc_skip) break; if (!count_group.n) pass_split(); p_multi_draw m; if (h.size - 8 < sizeof m) { nvn_unimpl("rec", "multi_draw_short", p); break; } memcpy(&m, a, sizeof m); rp_multi_draw(g_cmd, &m, p); break; }
            case OP_SET_RT: { p_set_rt t; rp_pass_set_rt(g_cmd, set_rt_rec(a, h.size, &t)); sub_split(); break; }
            case OP_CLEAR_COLOR: if (!g_rc_skip) rp_pass_clear_color(g_cmd, a, p); break;
            case OP_CLEAR_DS: if (!g_rc_skip) rp_pass_clear_ds(g_cmd, a, p); break;
            case OP_DISCARD_COLOR: {
                p_discard_color dc;
                if (h.size != sizeof h + sizeof dc) { nvn_unimpl("rec", "discard_color_size", p); break; }
                memcpy(&dc, a, sizeof dc);
                if ((unsigned)dc.slot >= 8) { nvn_unimpl("pass", "discard_color_slot", p); break; }
                if (!g_rc_skip && rp_pass_discard_hint) rp_pass_discard_hint(dc.slot, p);
                break;
            }
            case OP_DISCARD_DS:
                if (h.size != sizeof h) { nvn_unimpl("rec", "discard_ds_size", p); break; }
                if (!g_rc_skip && rp_pass_discard_hint) rp_pass_discard_hint(-1, p);
                break;
            case OP_BARRIER: { int32_t bits; memcpy(&bits, a, 4); rp_pass_barrier((uint32_t)bits); break; }
            case OP_COPY_T2B: rp_pass_flush_tag(g_cmd, "copy-texture-buffer"); rp_op_copy_t2b(g_cmd, a, p); break;
            case OP_CLEAR_TEX: rp_pass_flush_tag(g_cmd, "clear-texture"); rp_op_clear_tex(g_cmd, a, p); break;
            case OP_DRAW_TEX: { if (g_rc_skip) break; p_draw_tex t; if (h.size - 8 < sizeof t) { nvn_unimpl("rec", "draw_tex_short", p); break; } memcpy(&t, a, sizeof t); rp_op_draw_tex(g_cmd, &t, p); break; }   // 通道内画，不收通道
            case OP_COPY_B2T: rp_pass_flush_tag(g_cmd, "copy-buffer-texture"); rp_op_copy_b2t(g_cmd, a, p); break;   // 传输在通道外
            case OP_COPY_T2T: rp_pass_flush_tag(g_cmd, "copy-texture"); rp_op_copy_t2t(g_cmd, a, p); break;   // 先落地待折清除：拷贝可能读写那些目标
            case OP_UPDATE_UB: if (!rp_op_update_ub_gpu(g_cmd, a, p)) rp_op_update_ub(a, p); break;   // 碰到还没落地的 GPU 写才走 GPU（#1022）
            case OP_COPY_B2B: if (!rp_op_copy_b2b_gpu(g_cmd, a, p)) rp_op_copy_b2b(a, p); break;
            case OP_CLEAR_BUF: if (!rp_op_clear_buf_gpu(g_cmd, a, p)) rp_op_clear_buf(a, p); break;
            case OP_WAIT_SYNC: {
                const sync_t *s; void *ev; uint64_t v;
                memcpy(&s, a, sizeof s);
                if (!s || !sync_published(s, NULL)) nvn_unimpl("sync", "wait_sync_unpublished", p);
                else if (sync_ext(s, &ev, &v)) nvn_unimpl("sync", "wait_sync_external", p);
                // 已发布的 NVN 栅栏在同一后端队列上，之前的工作按提交顺序执行；无需 CPU 等待。
                break;
            }
            case OP_FENCE_SYNC: { sync_t *s; memcpy(&s, a, 8); if (s) sync_publish(s, g_fence + SUB_STEP); break; }   // 本次提交主段的栅栏值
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
void nvn_be_exec(const uint8_t *p) { (void)exec_list(p); }

// 一次 NVN 队列提交（hle_nvn.c nvnQueueSubmitCommands）。跨队列停靠（等别的队列还没回放的信号）未接：见 OP_SIGNAL_EVENT+WAIT。
void nvn_be_submit(void *q, const uint64_t *h, int n) {
    __atomic_fetch_add(&g_fr_subs, 1, __ATOMIC_RELAXED);   // 帧级账：这一帧提交了几次
    g_in_submit = 1;
    nvn_hle_queue_enter(q);
    uint64_t t0 = now_ns();
    // 一次提交拆三段记账（SUBMIT_NS 仍是含三段的整段）：开段（cmd_begin + 状态重发） / 主回放循环 / 收尾交后端
    // （收尾里含 rp_pass_flush、前置段与主段的 nvn_gpu_cmd_commit）。三段加起来与 SUBMIT_NS 的差额是取时刻本身的开销。
    nvn_be_sub_begin(); nvn_hle_piece_begun();
    uint64_t t1 = now_ns();
    nvn_be_sub_index(h, n);
    for (int i = 0; i < n; i++) { nvn_be_exec_rest(h + i + 1, n - i - 1); nvn_be_exec((const uint8_t *)(uintptr_t)h[i]); }
    nvn_be_exec_rest(NULL, 0);
    if (rp_shader_lookahead_end) rp_shader_lookahead_end();
    uint64_t t2 = now_ns();
    nvn_be_sub_commit();
    uint64_t t3 = now_ns();
    pf_add(RP_PERF_SUB_PRE_NS, t1 - t0); pf_add(RP_PERF_SUB_EXEC_NS, t2 - t1); pf_add(RP_PERF_SUB_POST_NS, t3 - t2);
    pf_add(RP_PERF_SUBMIT_NS, t3 - t0);
    g_in_submit = 0;
}
