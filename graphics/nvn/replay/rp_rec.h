// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 回放录制上下文：一次提交录制期间私有、跨提交不延续的状态。
//
// 边界（与 t_rp_state 一起构成不变量）：
//   · 跨提交长期状态（rp_S 绑定与参数、提交 / 段序号、通道上下文 P、影子附件、待折清除表、绘制计数）
//     仍是全局——游戏可以用两个队列、两个线程交替提交，状态必须延续；
//   · 跨提交累计量（本帧首用等待总账 g_fu_budget、首用跳过计数 g_fu_skip、hazard 归因 g_sp_hz）也不进这里：
//     一帧跨多次提交、计数一直累加供日志读，每个 worker 一份会把帧预算拆碎、计数清零。
//     并行时多线程写的计数放单独的统计结构、用原子量（rp_draw.c g_fu_skip）；
//   · 本文件里的东西只在「这一次提交的录制」期间有意义：换线程接手续提交时从零开始是对的，
//     并行录制时每个 worker 各持一份也是对的。
// 缺省上下文 g_rec_def 供串行路径用：所有没装上下文的线程共用这一份（原来 __thread 的 skip_defer、sp_* 也由
// 「每线程一份」改成了「缺省共享」；产品里提交在提交锁下串行，眼下没有行为差别）。
// 只该由 worker 设的量（skip_defer）在缺省实例上设会直接终止（rp_exec.c rec_worker_only），免得漏给主线程。
// 定义在 rp_draw.c（只链 rp_draw.c 的 Vulkan 夹具也要有它）。
#ifndef S2A_RP_REC_H
#define S2A_RP_REC_H
#include <stdint.h>
#include <stdatomic.h>
#include "nvn_backend.h"
#include "rp_shader.h"        // struct rp_prog / RP_PROG_STAGES / RP_PROG_ENT_MAX
#include "rp_split.h"
#include "rp_submit_thread.h"   // rp_on_submit_thread：提交线程读普通全局的上下文指针

struct sub;   // 完成后副作用表（rp_exec.c 内部类型）

// 一个阶段的「绑定沿用」表项（rp_draw.c）：段号 + 程序 + 逐项落地句柄；
//   以下四项随同步版（S2Harmony）绑定部分沿用 nvk_bind_part 加入：ub_*：常量缓冲项上次按哪段地址 / 长度、走的是不是暂存；
//   cpu：逐项暂存片的 CPU 地址（nvk_bind_part=2 逐项比对内容用）
struct rp_lb {
    nvn_gpu_cmd c;
    uint64_t seg, gen, reg_gen;
    const struct rp_prog *pg;
    uint32_t base_instance, n;
    int ok;
    uint16_t bof[RP_PROG_ENT_MAX];
    nvn_gpu_binding b[RP_PROG_ENT_MAX];
    uint64_t ub_a[RP_PROG_ENT_MAX], ub_s[RP_PROG_ENT_MAX];
    uint8_t ub_staged[RP_PROG_ENT_MAX];
    const uint8_t *cpu[RP_PROG_ENT_MAX];
};
enum { RP_SBO_MAX = 48 };   // 一次绘制里最多记多少个存储缓冲的写范围

struct rp_rec {
    // ---- 段与提交（rp_exec.c）----
    nvn_gpu_cmd cmd;       // 当前段（NULL = 后端没给出段：本次提交只走状态，不编码）
    nvn_gpu_cmd pre;       // 前置段：本次提交里资源同步用的传输，先于 cmd 提交
    struct sub *sub;       // 当前段挂着的完成后副作用
    uint32_t mid;          // 这次提交已经用掉几个中间值
    uint64_t split_base;   // 上次中途交段时的累计绘制笔数
    int ret_n;             // OP_CALL 嵌套深度
    int pass_cuts;         // 这次提交里已在通道中途切过几次
    int skip_defer;        // 并行录制者模式：defer 类的 CPU 侧已由前缀走做过
    // ---- 预扫临时（每次提交重算）----
    rp_split_bound sp_b[RP_SPLIT_MAX_BOUNDS];
    unsigned sp_nb, sp_passes, sp_steps, sp_last_bound, sp_depth;
    int sp_stop, sp_defer;
    uint64_t sp_seen;
    rp_split_plan sp_plan;
    unsigned sp_plan_n;
    // ---- 每笔绘制 / 每段（rp_draw.c）----
    const struct rp_prog *prog;   // 这一笔用的程序
    nvn_gpu_pipe pipe;            // 这一笔的管线（NULL = 还没建）
    nvn_gpu_cmd pipe_cmd;         // 管线建在哪个段上
    uint64_t pipe_seg;            // 段号：段换了这个管线要重建
    uint32_t prim; int quads, raster;   // 原始图元 / 索引展开方式 / 光栅化开关
    int ms_off;                   // 多重采样目标上关了多重采样
    uint64_t sbo_lo[RP_SBO_MAX], sbo_hi[RP_SBO_MAX];
    uint8_t sbo_w[RP_SBO_MAX];
    int sbo_n, sbo_wany;
    struct rp_lb lb[RP_PROG_STAGES];
    int bind_keep[RP_PROG_STAGES], pipe_set;
    uint8_t ind_drv_ok[RP_PROG_STAGES];
    nvn_gpu_slice spill; uint64_t spill_len;   // 本次派发的共享内存溢出缓冲
};

// 当前线程的录制上下文（缺省 = 串行路径的缺省实例）。
// 提交线程（持提交锁回放）的那份地址在提交入口装进普通全局（rp_rec_tls_claim），回放里读它、不再解析 TLS 描述符；
// 别的线程 / 提交外仍读本线程的 TLS。
extern __thread struct rp_rec *rp_rec_cur_tls;
extern _Atomic(struct rp_rec *) g_rec_sub;
void rp_rec_tls_claim(void);
static inline struct rp_rec *rp_rec_cur_get(void) {
    if (rp_on_submit_thread()) {
        struct rp_rec *const r = atomic_load_explicit(&g_rec_sub, memory_order_relaxed);
        if (r) return r;   // 指针没装好就退回本线程那份，绝不返回空
    }
    return rp_rec_cur_tls;
}
#define rp_rec_cur (rp_rec_cur_get())
// 把上下文置成「刚开始一次录制」的初值（并行执行器在 worker 起跑前调；缺省实例已按此初始化）。
void rp_rec_init(struct rp_rec *r);
struct rp_rec *rp_rec_current(void);
// 换上下文：返回原来的，传 NULL 表示回到缺省。并行执行器在 worker 入口 install、退出前还原。
struct rp_rec *rp_rec_install(struct rp_rec *r);
// 当前线程还在缺省实例上（没装自己那份）。
int rp_rec_on_default(void);
#endif
