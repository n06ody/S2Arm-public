// 绘制（对齐 nvn_mtl.m draw / draw_emit @12900 一带与 encode_args_ @9640 的职责）：
// 状态类命令早已落在 rp_S 里，这里在绘制时把它们变成后端的管线、动态状态、顶点流和绑定，再发绘制。
// 没改过的不重发：管线看 rp_pso_dirty，各阶段绑定看 rp_args_dirty[阶段]。
// 四边形图元（NVN 7）没有原生对应：在这里展开成三角形列表的 32 位索引（每个四边形 0,1,2 / 0,2,3，同 nvn_mtl.m fanquad_expand），按带索引的三角形画。
// 另外三种没有原生对应的图元（#710）：四边形带（8）当三角带画（顶点序不变；零头 1 个丢掉；带索引又开着重启时按段展开成三角形列表），
// 多边形（9）当三角扇画，线环（2）展开成线段列表的 32 位索引（每段末尾补一条回到段首的线）。
// 还没接：间接计数多绘、变换反馈、邻接图元与面片、图元重启以外的小状态、存储缓冲与图像绑定、空槽假贴图。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1   // process_vm_readv（逐笔日志经内核读游戏内存）；编译参数已定义的不重复
#endif
#include "rp_exec.h"
#include "rp_cpu_peek.h"
#include "rp_rec.h"
#include "rp_state.h"
#include "rp_res.h"
// 弱链接[replay]：rp_tex_ensure_storage
// 弱链接[replay]：rp_tex_afbc_generation
// 弱链接[replay]：nvn_gpu_xfb_set
#pragma weak rp_tex_ensure_storage
#pragma weak rp_tex_afbc_generation
#pragma weak nvn_gpu_xfb_set
// 弱链接[replay]：nvn_gpu_set_vertex_input
#pragma weak nvn_gpu_set_vertex_input

static uint64_t afbc_generation(void) { return rp_tex_afbc_generation ? rp_tex_afbc_generation() : 0; }

#include "rp_shader.h"
#include "rp_access.h"
#include "rp_rscale.h"
#include "rp_pipe_norm.h"   // 管线键归一（与预热派生变体共用）
#include "rp_vac.h"   // 顶点存储拆分：vb_info / 工作组数 / 顺序索引的纯计算部分
// 内部分辨率（rp_rscale.h）：这些入口在 rp_res.c / rp_pass.c 里；只编回放核一部分的宿主单测不链它们（地址为空），开关关着时也走不到调用
// 弱链接[replay]：rp_rs_live
// 弱链接[replay]：rp_rs_state_id
// 弱链接[replay]：rp_rs_native_id
// 弱链接[replay]：rp_rs_queued
// 弱链接[replay]：rp_rs_flush
// 弱链接[replay]：rp_pass_rscale
// 弱链接[replay]：rp_rs_scale_id
// 弱链接[replay]：rp_rs_exact_note
#pragma weak rp_rs_live
#pragma weak rp_rs_state_id
#pragma weak rp_rs_native_id
#pragma weak rp_rs_queued
#pragma weak rp_rs_flush
#pragma weak rp_pass_rscale
#pragma weak rp_rs_scale_id
#pragma weak rp_rs_exact_note
// 「贴图类型不符」诊断的位置（rp_res.c）：只编回放核一部分、不链 rp_res.c 的宿主单测里地址为空，调用前判
// 弱链接[replay]：rp_decl_where
#pragma weak rp_decl_where
#include "nvn_unimpl.h"
#include "nvn_hmap.h"
#include "nvn_plat.h"
#include "nvn_refl.h"
#include "nvn_fmt_info.h"
#include "nvn_dirty.h"   // 写跟踪：暂存片的逐页写代号（nvk_slc_gen 用）
#include "nvn_first_use.h"   // iOS pso_pend 语义共用件：fresh/seen 历史 / 帧预算 / wait_decide
#include "nvn_longframe.h"
#include "nvn_pso_retry.h"   // iOS 暂时性建管线失败的退避节奏（图形管线失败表用）
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// 弱链接登记（tools/weak_link_decl.py，场合 replay = 回放核心宿主单测）：后端 / 首用模块的可选件，缺实现时地址为空、走不到调用
// 弱链接[replay]：nvk_fu_frame_ms
// 弱链接[replay]：nvk_fu_item_ms
// 弱链接[replay]：nvk_fu_unsafe_ms
// 弱链接[replay]：nvk_pipe_warm_note_prog
// 弱链接[replay]：nvk_shader_cs_lib_note
// 弱链接[replay]：nvn_vk_pipe_demand_kick
// 弱链接[replay]：nvn_vk_pipe_demand_claim
// 弱链接[replay]：nvn_vk_pipe_demand_kick_urgent
// 弱链接[replay]：nvn_vk_pipe_demand_urgent_ups
// 弱链接[replay]：rp_shader_peek
// 弱链接[replay]：rp_shader_peek_fetch
// 弱链接[replay]：rp_shader_peek_fetch_stats
// 弱链接[replay]：nvn_aq_peek
// 弱链接[replay]：nvn_vk_pipe_demand_mark
// 弱链接[replay]：nvn_vk_pipe_demand_marks
// 弱链接[replay]：nvn_vk_pipe_demand_on
// 弱链接[replay]：rp_shader_lib_reject
// 弱链接[replay]：nvn_vk_pipe_demand_wait
// 弱链接[replay]：s2a_fu_budget_left_ms
// 弱链接[replay]：s2a_fu_budget_spend
// 弱链接[replay]：s2a_fu_rt_fresh_now
// 弱链接[replay]：s2a_fu_rt_mark_seen
// 弱链接[replay]：s2a_fu_rt_seen_steady
// 弱链接[replay]：s2a_fu_wait_decide

// 弱链接[replay]：rp_cold_submit_scope
// 弱链接[replay]：rp_pass_slot_planned
// 弱链接[replay]：nvn_gpu_pipe_lookup
// 弱链接[replay]：nvn_vk_pipe_demand_cold_kick
// 弱链接[replay]：nvn_vk_cold_guard_auto
// 弱链接[replay]：nvn_vk_cold_guard_draw
// 弱链接[replay]：nvn_plat_host_block_begin
// 弱链接[replay]：nvn_plat_host_block_end
void nvn_plat_host_block_begin(void) __attribute__((weak));
void nvn_plat_host_block_end(void) __attribute__((weak));
int rp_cold_submit_scope(nvn_gpu_cmd, nvn_gpu_cmd *) __attribute__((weak));
int rp_pass_slot_planned(int) __attribute__((weak));
int nvn_gpu_pipe_lookup(const nvn_gpu_pipe_desc *, nvn_gpu_pipe *) __attribute__((weak));
int nvn_vk_pipe_demand_cold_kick(const nvn_gpu_pipe_desc *, const uint8_t[32], const uint8_t[32],
                                nvn_gpu_pipe *) __attribute__((weak));
int nvn_vk_cold_guard_auto(nvn_gpu_cmd, nvn_gpu_cmd, nvn_gpu_pipe, nvn_gpu_pipe,
                           const nvn_gpu_draw_args *, const struct nvn_gpu_cold_domain *) __attribute__((weak));
int nvn_vk_cold_guard_draw(nvn_gpu_cmd, const nvn_gpu_draw_args *) __attribute__((weak));
// 弱链接[replay]：nvn_vattr_must_cpu_decode
// 弱链接[replay]：nvn_vattr_cpu_decode
// 弱链接[replay]：rp_buf_cpu_read_source
// 弱链接[replay]：rp_buf_cpu_snapshot
int nvn_vattr_must_cpu_decode(uint32_t fmt) __attribute__((weak));
int nvn_vattr_cpu_decode(uint32_t fmt, const uint8_t *src, float out[4]) __attribute__((weak));
int rp_buf_cpu_read_source(uint64_t addr, uint64_t len, const uint8_t **source) __attribute__((weak));
int rp_buf_cpu_snapshot(uint64_t addr, uint64_t len, void *dst) __attribute__((weak));


// SupportBuffer 里现在要填的字段（翻译器产物的布局；其余保持 0）
enum { SB_RENDER_SCALE = 192, SB_S2A_FLAGS = 1392, SB_S2A_POINT = 1408, SB_RENDER_SCALE_Y = 1440, SB_RENDER_SCALE_COUNT = 73 };
// 驱动常量段 c0 的合成布局（着色器从它读存储缓冲描述符表、最大点径、base instance）
enum { DRV0_BYTES = 0xA00 };
static const int k_drv0_base[5] = {0x110, 0x510, 0x410, 0x210, 0x310};   // 各图形阶段的存储缓冲表起点

int rp_pool_find(uint64_t addr, uint64_t len, const uint8_t **mem, uint64_t *size);   // rp_entry.c
extern int s2a_nvn_rast_flip;   // hle_nvn.c：当前提交队列的正面光栅翻转位（建队列时按窗口原点定）
// 管线预热清单（安卓后端件 android/native/nvn/nvn_vk_pipe_warm.c）：真实创建成功后记一条配方，下一局
// 开局由预热线程按同一份配方提前把管线建好，真实 draw 直接命中后端缓存。声明成弱符号：iOS 与宿主单测
// 没有这份实现，缺了就当作「不记清单」（不拦执行、不返回假成功）。程序身份在那边从 rp_prog 取，程序
// 没有身份（失败项 / 还没算出来）就不记。np 是刚取到的后端管线：清单在它上面存一个标签，之后换回同一条
// 管线只加计数（不序列化、不散列、不查表）。
int nvk_pipe_warm_note_prog(const nvn_gpu_pipe_desc *d, const struct rp_prog *p, nvn_gpu_pipe np) __attribute__((weak));
#if defined(__OHOS__)
void nvk_prog_pairs_rt_note(const uint32_t cfmt[8], uint32_t out_mask, uint64_t frame) __attribute__((weak));   // nvn_vk_prog_pairs.h
void nvk_prog_pairs_drawn(uint64_t serial) __attribute__((weak));
#endif
const char *nvk_shader_cs_lib_note(const uint8_t key[8]) __attribute__((weak));   // 计算阶段键没走出包预编库的原因（诊断；苹果侧没有这个符号）

// 句柄放在游戏用户常量缓冲里的贴图（NVN_RB_TEXU；语义照 iOS nvn_mtl.m ubo_read / ubo_handle / ubo_packed / ubo_tex_id / ubo_samp_id / bind_sid）。
// 一个字：常量槽 reg 的字节 off 处，编码这一刻从游戏内存读（同 NVN_RB_CBUF 绑的就是这一刻的内容）；槽没绑、越界、不在登记过的池里读作 0（iOS：空槽）
// 用户常量缓冲的有效长度：NVN 声明为 64 KiB（MAX_UNIFORM_BUFFER_SIZE、Ryujinx ConstantBufferSize），
// 超出按 64 KiB 截短。准备阶段（预解析镜像）与发绑定两处必须用同一个值，否则镜像长度与绑定长度各算各的。
static inline uint64_t cbuf_len(const p_bind_buf *ub) {
    enum { CBUF_SHADER_BYTES = 0x10000 };
    return ub->size < CBUF_SHADER_BYTES ? ub->size : CBUF_SHADER_BYTES;
}

static uint32_t ubo_word(int st, unsigned reg, unsigned off) {
    if (st < 0 || st >= 6 || reg >= 16) return 0;
    const p_bind_buf *u = &rp_S.ubo[st][reg];
    if (!u->addr || (uint64_t)off + 4 > u->size || !rp_pool_find(u->addr + off, 4, NULL, NULL)) return 0;
    uint32_t h; memcpy(&h, (const void *)(uintptr_t)(u->addr + off), 4);
    return h;
}
// 打包句柄（Ryujinx ReadPackedId）：自己这个字（采样器号字左移 20）或上同一句柄另一半的字（pair_sid 时左移 20）
static uint32_t ubo_packed(int st, const struct rp_uword *w) {
    uint32_t h = ubo_word(st, w->reg, w->off);
    if (w->sid) h <<= 20;
    if (w->pair) { uint32_t o = ubo_word(st, w->pair_reg, w->pair_off); h |= w->pair_sid ? o << 20 : o; }
    return h;
}
// 这一项这一笔的纹理号 / 采样器号（宿主登记表里的号）。NULL = 取到；否则是跳过这笔的原因。
//   纹理号 = 打包句柄低 20 位 + 当前贴图池起点（ID 0 是池的第 0 项，同硬件）。
//   采样器：SAMPU = 打包句柄高 12 位 + 采样器池起点；SAMPI = 着色器里的常量号：samp_pool = 0 取原值（离线库的登记号），
//   samp_pool = 1 是立即数采样器池下标（#1594 片 3）、采样器号 = 贴图字高 12 位 | 下标（const_samp_id，同 Ryujinx ReadPackedId），登记号 = 采样器号 + 采样器池起点（同 SAMPU，号 0 取池第 0 项）；
//   SAMP = NVN 采样器槽的句柄高 12 位（没绑过照 NVN_RB_TEX 分离采样器口径跳过）。
//   iOS 把采样器号 0 与「没有采样器半边」绑成假采样器；这里没有假采样器，取采样器池第 0 项（= 号 0 在硬件上的意思）
// 类型 3 句柄（SeparateConstantSamplerHandle）的采样器号：Ryujinx TextureBindingsManager.ReadPackedId 对它 samplerHandle = 立即数、<<= 20、handle |= samplerHandle，
//   采样器号取 handle >> 20，即 贴图字高 12 位 | 立即数池下标。贴图字高 12 位为 0 时就是立即数；c2 分离贴图表的槽与游戏 UBO 里的字两种来源共用这一处。
//   imm 不再掩：合同内 ≤ 4095（解析与库校验都拒更大的），越界的值落到没登记的号（片 6 起绑默认采样器），不折回低位去绑别的采样器。
static inline int const_samp_id(uint32_t tex_word, unsigned imm) { return (int)(((tex_word >> 20) & NVN_GPU_SAMP2_ID_MASK) | imm); }
static const char *usrc_ids(int st, const struct rp_usrc *u, int *tid, int *sid) {
    *tid = (int)(ubo_packed(st, &u->tex) & 0xFFFFF) + rp_S.tex_base;
    if (u->samp_kind == NVN_RB_SAMPU) *sid = (int)(ubo_packed(st, &u->samp) >> 20) + rp_S.samp_base;
    else if (u->samp_kind == NVN_RB_SAMPI) *sid = u->samp_pool ? const_samp_id(ubo_packed(st, &u->tex), u->samp_reg) + rp_S.samp_base : u->samp_reg;
    else if (u->samp_kind == NVN_RB_SAMP) {
        if (u->samp_reg >= 128 || !rp_S.samp_bound[st][u->samp_reg]) return "separate_sampler_unbound";
        *sid = (int)(rp_S.samp[st][u->samp_reg] >> 20);
    } else *sid = rp_S.samp_base;
    return NULL;
}

// 布局项分离采样器来源 src_reg2 的形状（nvn_backend.h）：UINT16_MAX = 无；0..127 = NVN 采样器槽；
//   NVN_GPU_SAMP2_CONST | 12 位池下标 = 着色器里的立即数采样器池下标（#1594，标记位与下标位之外必须为 0）。别的值认不出，调用方具名跳过。
static int samp2_shape_ok(uint16_t r) {
    if (r == UINT16_MAX) return 1;
    if (r & NVN_GPU_SAMP2_CONST) return !(r & ~(NVN_GPU_SAMP2_CONST | NVN_GPU_SAMP2_ID_MASK));
    return r < 128;
}

// 录制上下文（rp_rec.h）的定义放在这里而不是 rp_exec.c：android/tests/vk 下几十个夹具只链 rp_draw.c、不链 rp_exec.c。
static struct rp_rec g_rec_def = { .prim = ~0u, .quads = -1, .raster = -1 };
__thread struct rp_rec *rp_rec_cur = &g_rec_def;
void rp_rec_init(struct rp_rec *r) { if (!r) return; memset(r, 0, sizeof *r); r->prim = ~0u; r->quads = -1; r->raster = -1; }
struct rp_rec *rp_rec_current(void) { return rp_rec_cur; }
struct rp_rec *rp_rec_install(struct rp_rec *r) { struct rp_rec *o = rp_rec_cur; rp_rec_cur = r ? r : &g_rec_def; return o; }
int rp_rec_on_default(void) { return rp_rec_cur == &g_rec_def; }
// 录制上下文里的量（rp_rec.h）：宏基于函数开头取的局部 `struct rp_rec *const R = rp_rec_cur;`——
// rp_rec_cur 是 __thread（安卓动态库走 TLS 描述符），每个函数进来只解一次，不在每笔绘制里反复解。
#define g_prog     (R->prog)
#define g_pipe     (R->pipe)
#define g_pipe_cmd (R->pipe_cmd)
#define g_pipe_seg (R->pipe_seg)
static int g_layer_iter; static uint32_t g_layer_cur;   // 选层折叠逐层画：正在逐层重画 / 当前层（rp_draw）；单笔私有，暂留全局（未进 rp_rec）
static uint64_t g_draws, g_skips, g_dispatches;   // 计数：上屏线程也读，保持全局
#define g_prim   (R->prim)
#define g_quads  (R->quads)
#define g_raster (R->raster)   // g_quads：这笔的索引展开方式（EXP_*）
#define g_ms_off (R->ms_off)   // #1015：当前管线是「多重采样目标上关了多重采样」（游戏 ms.enable = 0、目标样本数 > 1）

// ---- 首用管线异步：后台建 + 可恢复的首次缺画（iOS pso_pend / first_skip_ok 的 Vulkan 新回放版）----
// 弱引用安卓 demand 层与三档上限读数：iOS / 鸿蒙 / 宿主单测没有这份实现 → rp_fu_enabled()=0，行为原样退回 SYNC。
// 状态值必须与 android/native/nvn/nvn_vk_pipe_demand.h 的 NVK_DEMAND_* 一致（那边是强定义，这里只做弱引用）。
enum { RP_FU_DEMAND_NONE = 0, RP_FU_DEMAND_PENDING = 1, RP_FU_DEMAND_READY = 2, RP_FU_DEMAND_FAILED = 3 };
int  nvn_vk_pipe_demand_kick(const nvn_gpu_pipe_desc *, const uint8_t[32], nvn_gpu_pipe *) __attribute__((weak));
int  nvn_vk_pipe_demand_wait(const nvn_gpu_pipe_desc *, const uint8_t[32], uint32_t, nvn_gpu_pipe *, char *, size_t) __attribute__((weak));
int  nvn_vk_pipe_demand_claim(const nvn_gpu_pipe_desc *, const uint8_t[32], nvn_gpu_pipe *, char *, size_t) __attribute__((weak));
int  nvn_vk_pipe_demand_kick_urgent(const nvn_gpu_pipe_desc *, const uint8_t[32], nvn_gpu_pipe *, int *) __attribute__((weak));
int  rp_shader_peek(const struct rp_state *, const struct rp_shader_req *, const struct rp_prog **) __attribute__((weak));
int  rp_shader_peek_fetch(const struct rp_state *, const struct rp_shader_req *, void (*)(void *, const struct rp_prog *), void *) __attribute__((weak));
void rp_shader_peek_fetch_stats(uint64_t *, uint64_t *, uint64_t *) __attribute__((weak));
int  nvn_aq_peek(uint64_t *, int) __attribute__((weak));
uint64_t nvn_vk_pipe_demand_urgent_ups(void) __attribute__((weak));
static void rp_peek_on_claim(void);   // 首遇推演（rp_peek.inc，本文件末尾收进来）
static void rp_peek_note_use(const nvn_gpu_pipe_desc *pd, const uint8_t ident[32]);
static void rp_peek_reset(void);
void rp_peek_submit(const uint64_t *h, int n);
uint64_t rp_peek_count(int c);
int  nvn_vk_pipe_demand_on(void) __attribute__((weak));
int  rp_shader_lib_reject(const struct rp_prog *p) __attribute__((weak));
void nvn_vk_pipe_demand_mark(const nvn_gpu_pipe_desc *, const uint8_t[32], int is_stuck) __attribute__((weak));
int  nvn_vk_pipe_demand_marks(const nvn_gpu_pipe_desc *, const uint8_t[32], int *late, int *stuck) __attribute__((weak));
uint32_t nvk_fu_item_ms(void) __attribute__((weak));
uint32_t nvk_fu_frame_ms(void) __attribute__((weak));
uint32_t nvk_fu_unsafe_ms(void) __attribute__((weak));
// s2a_fu_*（nvn_first_use.c）在只编回放核的孤立宿主门禁里可能没链接；weak 化后缺实现时 rp_fu_enabled() 也为假
// （demand_on 亦弱），根本走不到这些调用，门禁照常链接。生产 NVK 源里 nvn_first_use.c 是强定义，弱引用被强解析。
#pragma weak s2a_fu_rt_fresh_now
#pragma weak s2a_fu_rt_seen_steady
#pragma weak s2a_fu_budget_left_ms
#pragma weak s2a_fu_budget_spend
#pragma weak s2a_fu_wait_decide
#pragma weak s2a_fu_rt_mark_seen

// 弱链接[replay]：rp_occl_want
#pragma weak rp_occl_want
// 弱链接[replay]：rp_occl_active
#pragma weak rp_occl_active
// 弱链接[replay]：nvk_fu_reflect_on
int nvk_fu_reflect_on(void) __attribute__((weak));
// 弱链接[replay]：rp_occl_live
#pragma weak rp_occl_live
// 弱链接[replay]：nvn_vk_ub_opt_on
int nvn_vk_ub_opt_on(void) __attribute__((weak));
static int rp_fu_enabled(void) { return nvn_vk_pipe_demand_on && nvn_vk_pipe_demand_on(); }
static uint64_t rp_fu_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
// 跨提交累计量，不进 rp_rec（rp_rec.h 边界）：一帧跨多次提交，每个 worker 一份会把帧预算拆碎、计数清零。
static struct s2a_fu_budget g_fu_budget;   // 本帧首用等待总账（iOS g_pp_bud_*）；眼下只提交线程碰，并行录制接进来时须串行化
// 首用跳过计数（只供日志读）：并行录制时多个 worker 都会写，用原子量；relaxed 足够（只计数，不发布别的数据）
static struct { _Atomic uint64_t n, budget, late, stuck, occl; } g_fu_skip;   // occl：跳的时候正在计遮挡
static void rp_fu_skip_note(int kind) {
    const uint64_t n = atomic_fetch_add_explicit(&g_fu_skip.n, 1, memory_order_relaxed) + 1;
    if (rp_occl_live && rp_occl_live()) atomic_fetch_add_explicit(&g_fu_skip.occl, 1, memory_order_relaxed);   // 跳了而这段计数复位前有人读：应为 0
    _Atomic uint64_t *k = kind == S2A_FU_T_BUDGET ? &g_fu_skip.budget : kind == S2A_FU_T_STUCK ? &g_fu_skip.stuck : &g_fu_skip.late;
    atomic_fetch_add_explicit(k, 1, memory_order_relaxed);
    if (n == 1 || !(n & (n - 1))) {
        char b[180];
        snprintf(b, sizeof b, "首用跳过累计 %llu 笔（budget %llu / late %llu / stuck %llu；正在计遮挡 %llu）",
                 (unsigned long long)n, (unsigned long long)atomic_load_explicit(&g_fu_skip.budget, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&g_fu_skip.late, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&g_fu_skip.stuck, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&g_fu_skip.occl, memory_order_relaxed));
        nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b);
    }
}
// 本笔会不会写 storage 的保守口径（还没有这笔程序的反射时用）：transform feedback / 绑了 SSBO / 程序声明了存储图像 → 不可丢。
static int rp_fu_storage_bound(void) {
    struct rp_rec *const R = rp_rec_cur;
    if (rp_S.tf_on) return 1;
    for (int st = 0; st < 6; st++)
        for (int i = 0; i < 16; i++)
            if (rp_S.ssbo[st][i].addr) return 1;   // 地址有效、长度 0 的槽也写真实内存（见 sb_len）
    if (g_prog)
        for (int st = 0; st < RP_PROG_STAGES; st++)
            for (uint32_t i = 0; i < g_prog->nent[st]; i++)
                if (rp_prog_ent(g_prog, st)[i].src_kind == NVN_RB_IMG) return 1;
    return 0;
}
// 本笔访问的存储缓冲 / 顶点流地址段，以及前光栅阶段（顶点 / 几何 / 细分）会写哪些段（rp_pass.c rp_pass_sb_hit 的说明）。
//   地址段说不清的前光栅写（全局内存指针、存储图像）记 g_sbo_wany：与本通道已有的任何绘制都算相交。
//   开通道之前取（pass_store_order），开通道之后记账（rp_pass_sb_note）：账在开通道时清空。
#define SBO_MAX RP_SBO_MAX
#define g_sbo_lo   (R->sbo_lo)
#define g_sbo_hi   (R->sbo_hi)
#define g_sbo_w    (R->sbo_w)
#define g_sbo_n    (R->sbo_n)
#define g_sbo_wany (R->sbo_wany)
static uint64_t sb_len(const p_bind_buf *sb, int ssbo);
static void sbo_add(uint64_t lo, uint64_t n, int w) {
    struct rp_rec *const R = rp_rec_cur;
    if (!n) return;
    if (g_sbo_n == SBO_MAX) { if (w) g_sbo_wany = 1; return; }   // 记不下的写按「说不清」算，宁可多拆一次
    g_sbo_lo[g_sbo_n] = lo; g_sbo_hi[g_sbo_n] = lo + n; g_sbo_w[g_sbo_n] = (uint8_t)(w != 0); g_sbo_n++;
}
static void pass_store_order(nvn_gpu_cmd c, uint32_t streams) {
    struct rp_rec *const R = rp_rec_cur;
    g_sbo_n = 0; g_sbo_wany = 0; int any_w = 0;
    for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st] && i < RP_PROG_ENT_MAX; i++) {
        const nvn_gpu_layout_ent *e = &rp_prog_ent(g_prog, st)[i];
        const int pre_w = st != NVN_GPU_SH_FS && (e->access & NVN_GPU_ACC_W);
        if (e->src_kind == NVN_RB_SBUFP) {
            const p_bind_buf *sb = e->src_reg < 16 ? &rp_S.ssbo[st][e->src_reg] : NULL;
            const uint64_t n = sb ? sb_len(sb, 1) : 0;   // 游戏绑的那一段（不是对齐后的宿主窗口：对齐补出来的余数不是这块缓冲的）
            if (!n) continue;   // 没绑真实内存（空缓冲照画，见 sb_unmapped）：不碰游戏内存
            sbo_add(sb->addr, n, pre_w); any_w |= pre_w;
        } else if (pre_w && (e->src_kind == NVN_RB_GMEM || e->src_kind == NVN_RB_IMG || e->src_kind == NVN_RB_IMGU || e->src_kind == NVN_RB_IMGA || e->src_kind == NVN_RB_SBUFQ)) {
            g_sbo_wany = 1;
        }
    }
    for (int i = 0; i < 16; i++) if (streams >> i & 1) sbo_add(nvn_ga2ca(rp_S.vbuf[i].address), rp_S.vbuf[i].size, 0);
    if (!(any_w || g_sbo_wany) || !rp_pass_has_draws()) return;
    int hit = g_sbo_wany;
    for (int k = 0; k < g_sbo_n && !hit; k++) if (g_sbo_w[k]) hit = rp_pass_sb_hit(g_sbo_lo[k], g_sbo_hi[k]);
    if (hit) rp_pass_order_split(c);
}
static void pass_store_note(void) { struct rp_rec *const R = rp_rec_cur; for (int k = 0; k < g_sbo_n; k++) rp_pass_sb_note(g_sbo_lo[k], g_sbo_hi[k]); }
// 程序的着色器会不会写存储缓冲 / 存储图像（布局项的写访问位；同 iOS nvn_mtl.m swrite_note 的判据）。回放层按它记「通道里有着色器写」（rp_pass_note_draw），
// 游戏随后发顺序屏障时据此在下一笔绘制前拆通道（rp_pass.c rp_pass_barrier）。
static int prog_shader_writes(const struct rp_prog *pg) {
    if (!pg) return 0;
    for (int st = 0; st < RP_PROG_STAGES; st++)
        for (uint32_t i = 0; i < pg->nent[st]; i++) {
            const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, st)[i];
            if ((e->access & NVN_GPU_ACC_W) && (e->src_kind == NVN_RB_IMG || e->src_kind == NVN_RB_IMGU || e->src_kind == NVN_RB_IMGA || e->src_kind == NVN_RB_SBUFP || e->src_kind == NVN_RB_GMEM || e->src_kind == NVN_RB_SBUFQ)) return 1;
        }
    return 0;
}
// 有程序反射时：只看着色器真写不写（布局项的写访问位，iOS nvn_mtl.m shader_writes 同判据）。绑着存储缓冲但只读的不算——
//   很多游戏每笔都绑存储缓冲，按「绑了就不可跳」等于一笔都跳不了，首遇管线就把提交线程卡到编完。
static int rp_fu_storage_write(void) { struct rp_rec *const R = rp_rec_cur; return rp_S.tf_on || prog_shader_writes(g_prog); }
// iOS skip_safe：无 storage 写 + 每个颜色/深度目标本帧 fresh + 近两帧 steady。任一不满足就不许跳。
// 出库版程序（lib_sourced）在绑定核对里发现声明与实际绑定不符：身份标坏（rp_shader_lib_reject），按当前状态取现编版。
//   出包预编库按苹果端约定翻译（缺类型答案时一维取数译成二维行读，宿主侧按行绑缓冲贴图，nvn_mtl.m tbuf_as_2d），
//   声明不随这一刻绑的贴图变；现编按此刻的贴图事实翻译，声明与绑定一致。回退只做一次（lib_retry），现编版再不符照旧按原因处理。
//   返回新程序；NULL = 不是出库版 / 已回退过 / 取不到现编版（调用方照原路处理）。
static const struct rp_prog *lib_fallback_graphics(const struct rp_prog *p, int *lib_retry, uint32_t prim, const p_set_rt *rt, int prebind) {
    if (!p->lib_sourced || *lib_retry || !rp_shader_lib_reject || !rp_shader_lib_reject(p)) return NULL;
    struct rp_shader_req q; memset(&q, 0, sizeof q); q.prim = prim; q.rt_count = rt->n;
    for (int k = 0; k < rt->n && k < 8; k++) if (rt->color[k]) q.rt_format[k] = (uint32_t)(rt->has_cview[k] && rt->cview[k].set_format ? rt->cview[k].format : rt->color[k]->d.format);
    const struct rp_prog *np = NULL;
    *lib_retry = 1;
    (void)prebind;
    // 只有换成了现编版才收本笔窗口（调用方随即 goto draw_rebind，在 afbc_draw_rebind 重开）。取不到现编版时窗口保持开着：
    //   调用方照原路画完这一笔、在 draw_done 收窗口。原先 !prebind 先收后取，取失败就多收一次，提前把窗口深度收到 0，
    //   放掉同一线程 / 别的线程还要用的钉住临时视图（12-06 vivo 停帧：「release 之后仍在使用」来源 钉住临时、放于 rp_view_pin_end）。
    if (rp_shader_resolve(&q, &np) || !np) return NULL;
    rp_view_pin_end();
    return np;
}
static const struct rp_prog *lib_fallback_compute(const struct rp_prog *p, int *lib_retry) {
    if (!p->lib_sourced || *lib_retry || !rp_shader_lib_reject || !rp_shader_lib_reject(p)) return NULL;
    const struct rp_prog *np = NULL;
    *lib_retry = 1;
    // 同 lib_fallback_graphics：只在换成现编版时收窗口（调用方 goto cs_rebind 重开）；取不到时调用方走 done 收窗口，这里再收就是多收一次
    if (rp_shader_resolve_compute(&np) || !np || np == p) return NULL;
    rp_view_pin_end();
    return np;
}
// 采样贴图取视图。出库版（还没回退过）带核对：声明目标与此刻绑的贴图桥接不了时返回 NULL、*unbridged = 1（不绑零贴图），
//   调用方换现编版重绑；其余同 rp_view_by_id_decl / rp_view_by_ubo_handle_decl。
static nvn_gpu_view sampled_view(const struct rp_prog *p, int lib_retry, int *unbridged, int ubo, int id, uint8_t dtt, uint8_t dcls, int elem, nvn_gpu_cmd c, tex_t *t_out) {
    const int probe = p->lib_sourced && !lib_retry && dtt;
    if (probe) rp_decl_probe_begin();
    nvn_gpu_view v = ubo ? rp_view_by_ubo_handle_decl(id, dtt, dcls, c, t_out) : rp_view_by_id_decl(id, dtt, dcls, elem, c, t_out);
    *unbridged = probe ? rp_decl_probe_end() : 0;
    return v;
}

// 返回 0 = 可跳；非 0 = 为什么不可跳（下标同 g_fu_no_s）。writes：这笔会不会写 storage（调用方给：有程序反射时按反射的写访问位，
//   没有反射时按实际绑定保守算）。目标没在本帧整张清过：内容跨帧留着（时域历史、贴花、部分更新的阴影图集），跳了会留下补不回的洞；
//   近两帧没画过：本来就不是每帧重画。
//   正在计遮挡的不可跳（同苹果端 fd29da0ed2）：它的像素进游戏要读回的计数，跳了计数偏低，游戏按「被挡住」不画那样东西
//   （远处的山体 / 景物要走近才出来），或一直等这个结果（开局全现编时黑屏）
//   安卓（nvk_fu_reflect_on 有实现，nvk_fu_reflect_safe 缺省开）：按编译器证明的只读阶段判写 storage（pd 各阶段着色器须是本程序的、
//   没开变换反馈、遮挡累计没开），目标只认单级单层 2D；反射关时按实际绑定保守判（rp_fu_storage_bound）。
//   计遮挡：nvk_fu_occl 开（鸿蒙缺省）只挡「复位前有人读」的计数（rp_occl_live）；关（安卓缺省）照安卓 3e1e10b8b3，计数段里一律不跳（rp_occl_want）。
enum { RP_FU_NO_OK = 0, RP_FU_NO_STORAGE, RP_FU_NO_FRESH, RP_FU_NO_STEADY, RP_FU_NO_TARGET, RP_FU_NO_OCCL, RP_FU_NO_N };
static int fu_target_why(const tex_t *t, uint64_t frame, int reflect) {
    // fresh 按序号记账，不能证明同一资源的其它层或 mip。
    if (reflect && (!t->serial || t->d.levels != 1 || t->d.depth != 1 ||
        (t->d.target != NVN_TEXTURE_TARGET_2D && t->d.target != NVN_TEXTURE_TARGET_2D_MULTISAMPLE))) return RP_FU_NO_FRESH;
    uint64_t sk = t->mem ? (uint64_t)(uintptr_t)t->mem : 0;
    if (!s2a_fu_rt_fresh_now(t->serial, frame)) return RP_FU_NO_FRESH;
    if (!s2a_fu_rt_seen_steady(t->serial, sk, (uint64_t)t->d.format, frame)) return RP_FU_NO_STEADY;
    return RP_FU_NO_OK;
}
static int rp_fu_skip_why(const p_set_rt *rt, const nvn_gpu_pipe_desc *pd, int writes) {
    struct rp_rec *const R = rp_rec_cur;
    if (!rt) return RP_FU_NO_TARGET;
    static int occl_on = -1; if (occl_on < 0) occl_on = nvn_plat_flag("nvk_fu_occl", NVK_FU_OCCL_DEFAULT) != 0;
    if (occl_on ? (rp_occl_live && rp_occl_live()) : (rp_occl_want && rp_occl_want())) return RP_FU_NO_OCCL;   // 复位前没人读的计数照跳（rp_exec.c rp_occl_live）
    const int reflect = nvk_fu_reflect_on && nvk_fu_reflect_on();
    if (reflect) {
        if (!rp_occl_active || rp_occl_active()) return RP_FU_NO_OCCL;
        if (!pd || !g_prog || !pd->st[0].sh || rp_S.tf_on) return RP_FU_NO_STORAGE;
        for (unsigned st = 0; st < RP_PROG_STAGES; ++st) {
            if (!pd->st[st].sh) continue;
            const unsigned bit = 1u << st;
            if (pd->st[st].sh != g_prog->sh[st] || (g_prog->fu_storage_stages & bit) ||
                !(g_prog->fu_readonly_stages & bit)) return RP_FU_NO_STORAGE;
        }
    } else if (nvk_fu_reflect_on ? rp_fu_storage_bound() : writes) return RP_FU_NO_STORAGE;
    const uint64_t frame = rp_frame();
    int targets = 0;
    for (int i = 0; i < rt->n && i < 8; i++) {
        const tex_t *t = rt->color[i];
        if (!t) continue;
        targets++;
        const int why = fu_target_why(t, frame, reflect);
        if (why) return why;
    }
    if (rt->depth) {
        targets++;
        const int why = fu_target_why(rt->depth, frame, reflect);
        if (why) return why;
    }
    return targets > 0 ? RP_FU_NO_OK : RP_FU_NO_TARGET;
}
// 读数：首用等待 / 跳过累计（每 2 的幂条等待打一行；提交线程独占）：不可跳的按原因分，等了多久
static uint64_t g_fu_wait_n[RP_FU_NO_N], g_fu_wait_ns[RP_FU_NO_N], g_fu_wait_all;
static const char *const g_fu_no_s[RP_FU_NO_N] = {"可跳", "写 storage", "目标本帧没整张清", "目标近两帧没画", "没有目标", "正在计遮挡"};
static void rp_fu_wait_note(int why, uint64_t ns) {
    g_fu_wait_n[why]++; g_fu_wait_ns[why] += ns;
    const uint64_t n = ++g_fu_wait_all;
    if (n & (n - 1)) return;
    char b[420]; size_t o = (size_t)snprintf(b, sizeof b, "首用等待累计 %llu 笔：", (unsigned long long)n);
    int any = 0;
    for (int k = 0; k < RP_FU_NO_N && o < sizeof b - 60; k++) if (g_fu_wait_n[k]) o += (size_t)snprintf(b + o, sizeof b - o, "%s%s %llu 笔 %.0f 毫秒", any++ ? "；" : "", g_fu_no_s[k], (unsigned long long)g_fu_wait_n[k], (double)g_fu_wait_ns[k] / 1e6);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b);
}
// 单测读数：第 why 类（RP_FU_NO_*，0 = 可跳）等过几笔；越界返回 0
uint64_t rp_fu_wait_count(int why) { return why >= 0 && why < RP_FU_NO_N ? g_fu_wait_n[why] : 0; }
// 不可跳的首遇管线还排在后台建线程队列里：接手当场建（nvk_fu_claim，缺省 1；0 = 改前行为，排在队列里干等）。
//   后台建线程只有一条、先进先出；成批首遇（进新区域 / 走动换景）时，可跳绘制踢进去的项排在前面，不可跳的那笔要等「前面的积压 + 自己」，
//   12-03 f2c-far-pr273 一个 5 秒窗口里首遇建管线 92 条共 4972 毫秒（后台线程几乎全满），提交线程墙钟 1384.8 / CPU 187.7 毫秒。
//   接手后等的上界是自己这一条的建时间；后台正在建的那一条（已出队）照旧等它，不重复建。
#if defined(__OHOS__)
#define NVK_FU_CLAIM_DEFAULT 1
#else
#define NVK_FU_CLAIM_DEFAULT 0   // 安卓侧新增开关缺省关，待安卓真机证据再开（安卓 demand 层还没有 nvn_vk_pipe_demand_claim，弱引用为空时也走不到）
#endif
static int rp_fu_claim_on(void) { return nvn_plat_flag("nvk_fu_claim", NVK_FU_CLAIM_DEFAULT) != 0; }   // 每次现读：只在首遇且不可跳的那一笔上调，局内可切
static uint64_t g_fu_claim_n, g_fu_claim_ns;
static void rp_fu_claim_note(uint64_t ns) {
    g_fu_claim_ns += ns;
    const uint64_t n = ++g_fu_claim_n;
    if (n & (n - 1)) return;
    char b[160]; snprintf(b, sizeof b, "首用接手累计 %llu 笔 %.0f 毫秒（不可跳、还排在后台队列里的首遇管线由提交线程当场建，不排在积压后面等）",
                          (unsigned long long)n, (double)g_fu_claim_ns / 1e6);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b);
}
uint64_t rp_fu_claim_count(void) { return g_fu_claim_n; }   // 单测读数
// 还没有程序反射时也必须保护可能的写入和查询。逐槽检查实际绑定，不借上一笔程序的反射（S2Harmony #288）。
static int rp_live_compile_defer_frame(uint64_t *frame) {
    if (!rp_fu_enabled() || !rp_occl_want || rp_occl_want() ||
        !s2a_fu_rt_fresh_now || !s2a_fu_rt_seen_steady) return 0;
    for (unsigned st = 0; st < sizeof rp_S.img / sizeof rp_S.img[0]; st++)
        for (unsigned slot = 0; slot < sizeof rp_S.img[0] / sizeof rp_S.img[0][0]; slot++)
            if (rp_S.img[st][slot]) return 0;
    if (rp_fu_skip_why(rp_pass_target(), NULL, rp_fu_storage_bound())) return 0;   // 还没有管线描述：反射开时按不可跳（保守）
    *frame = rp_frame();
    return 1;
}
static nvn_gpu_rc rp_fu_ok(void) { nvn_gpu_rc r; r.code = NVN_GPU_OK; return r; }
// ---------- 图形管线失败表 ----------
// 同一条建不出来的图形管线，原先每笔绘制都同步再建一次（真机一款 3D RPG 3 分钟 9.7 万次、7 帧）。口径对齐：
//   iOS nvn_mtl.m g_pso_fail（失败的管线记下、整局不再建）与 g_pso_retry + nvn_pso_retry.h（系统编译服务这类暂时性失败按 30·4^(n-1) 帧退避重试，
//   连续失败 PSO_RETRY_MAX 次才进失败表）；本文件计算管线的 g_cpipe_bad；Ryujinx PipelineState.CreateGraphicsPipelineCore 失败时
//   program.AddGraphicsPipeline(key, null)；Eden vk_pipeline_cache.cpp graphics_cache.try_emplace 先占位、建失败留空项不重建。
// 按后端返回码分三种（rp_pfail_kind）：
//   确定性：COMPILE（驱动编译 / vkCreateGraphicsPipelines 非内存类错误）、UNSUPPORTED（设备能力 / 本段未实现）、LAYOUT、ARG——同一份描述再建结果一样，记进失败表整局不再建；
//   暂时性：OOM（主存 / 显存 / 描述符池不够）——退避重试，等待期间这条管线的绘制跳过，连续 PSO_RETRY_MAX 次失败才进失败表；
//   不记：STOPPED（会话正在关闭）、DEVICE（设备丢失，终态，什么都建不了）及其他——每笔照旧交后端。
// 键是整份管线描述的 128 位摘要（rp_pfail_key）：后端建管线只看这份描述，描述相同 ⇒ 结果相同。会话重置（rp_draw_reset）清空。
// 分类：原因（返回码 + 后端原文里数字归一成 #）+ 粗签名（阶段、拓扑、颜色附件数、采样数、深度、变换反馈、顶点属性数）。
//   每类第一次失败打一行红（带签名与两个程序键），present 每 5 秒的汇总行按类列前 5（rp_pipe_fail_summary）。
enum { RP_PFAIL_NONE = 0, RP_PFAIL_FIXED = 1, RP_PFAIL_TRANSIENT = 2 };
static int rp_pfail_kind(int code) {
    switch (code) {
    case NVN_GPU_E_COMPILE: case NVN_GPU_E_UNSUPPORTED: case NVN_GPU_E_LAYOUT: case NVN_GPU_E_ARG: return RP_PFAIL_FIXED;
    case NVN_GPU_E_OOM: return RP_PFAIL_TRANSIENT;
    default: return RP_PFAIL_NONE;
    }
}
static const char *rp_gpu_code_name(int code) {
    switch (code) {
    case NVN_GPU_E_ARG: return "ARG"; case NVN_GPU_E_UNSUPPORTED: return "UNSUPPORTED"; case NVN_GPU_E_OOM: return "OOM";
    case NVN_GPU_E_DEVICE: return "DEVICE"; case NVN_GPU_E_COMPILE: return "COMPILE"; case NVN_GPU_E_LAYOUT: return "LAYOUT";
    case NVN_GPU_E_STOPPED: return "STOPPED"; default: return "OTHER";
    }
}
typedef struct { uint64_t a, b; } rp_pfail_k;
static inline uint64_t rp_pfail_mix(uint64_t h, uint64_t m, const void *p, size_t n) {
    const uint8_t *s = (const uint8_t *)p;
    for (; n >= 8; s += 8, n -= 8) { uint64_t w; memcpy(&w, s, 8); h = (h ^ w) * m; h ^= h >> 29; }
    if (n) { uint64_t w = 0; memcpy(&w, s, n); h = (h ^ w) * m; h ^= h >> 29; }
    return h;
}
// 着色器句柄 + 前 nspec 条特化常量 + 描述里阶段表之后的全部字节（调用方先把描述整个清零再填，填充位是 0）
static rp_pfail_k rp_pfail_key(const nvn_gpu_pipe_desc *d, int vids) {
    nvn_gpu_pipe_desc key;
    if (vids) {
        key = *d;
        nvn_gpu_pipe_vertex_key_norm(&key);
        d = &key;
    }
    static const uint64_t m[2] = {0xff51afd7ed558ccdull, 0xc4ceb9fe1a85ec53ull}, s0[2] = {0x9e3779b97f4a7c15ull, 0x6a09e667f3bcc909ull};
    uint64_t h[2];
    for (int l = 0; l < 2; l++) {
        h[l] = s0[l];
        for (int i = 0; i < 5; i++) {
            const uintptr_t sh = (uintptr_t)d->st[i].sh; const uint32_t ns = d->st[i].nspec < NVN_GPU_SPEC_MAX ? d->st[i].nspec : NVN_GPU_SPEC_MAX;
            h[l] = rp_pfail_mix(h[l], m[l], &sh, sizeof sh); h[l] = rp_pfail_mix(h[l], m[l], &ns, sizeof ns);
            if (ns) h[l] = rp_pfail_mix(h[l], m[l], d->st[i].spec, (size_t)ns * sizeof d->st[i].spec[0]);
        }
        const size_t off = offsetof(nvn_gpu_pipe_desc, cfmt);
        h[l] = rp_pfail_mix(h[l], m[l], (const uint8_t *)d + off, sizeof *d - off);
        h[l] ^= h[l] >> 33; h[l] *= m[l ^ 1]; h[l] ^= h[l] >> 33;
    }
    rp_pfail_k k = {h[0], h[1]};
    return k;
}
// 诊断开关 nvk_diag_eq2le（缺省关，只用于定因）：开深度测试、不写深度、比较 EQUAL 的绘制改成 LEQUAL——量「第二遍 EQUAL 零星不等」是不是黑点的来源，画面必错
static void diag_eq2le(ds_st *ds) {
    static int on = -1; if (on < 0) on = nvn_plat_flag("nvk_diag_eq2le", 0) != 0;
    if (on && ds->dt && !ds->dw && ds->df == NVN_DEPTH_FUNC_EQUAL) ds->df = NVN_DEPTH_FUNC_LEQUAL;
}
// 粗签名
typedef struct { uint8_t stages, ncolor, depth, tf, nattr, _r[3]; uint32_t prim, samples; } rp_pfail_sig;
static rp_pfail_sig rp_pfail_sig_of(const nvn_gpu_pipe_desc *d) {
    rp_pfail_sig s; memset(&s, 0, sizeof s);
    for (int i = 0; i < 5; i++) if (d->st[i].sh) s.stages |= (uint8_t)(1u << i);
    for (int i = 0; i < 8; i++) if (d->cfmt[i]) s.ncolor++;
    for (int i = 0; i < 16; i++) if (d->attr[i].fmt) s.nattr++;
    s.depth = (uint8_t)(d->dfmt || d->sfmt); s.tf = (uint8_t)(rp_S.tf_on != 0); s.prim = d->prim; s.samples = d->samples;
    return s;
}
static void rp_pfail_sig_str(const rp_pfail_sig *s, char *b, size_t n) {
    static const char *const nm[5] = {"vs", "fs", "gs", "tcs", "tes"};
    char st[24] = ""; for (int i = 0; i < 5; i++) if (s->stages >> i & 1) { if (st[0]) strcat(st, "+"); strcat(st, nm[i]); }
    snprintf(b, n, "阶段 %s、拓扑 %u、颜色附件 %u、采样 %u、深度 %s、变换反馈 %s、顶点属性 %u",
             st[0] ? st : "-", (unsigned)s->prim, (unsigned)s->ncolor, (unsigned)s->samples, s->depth ? "有" : "无", s->tf ? "有" : "无", (unsigned)s->nattr);
}
// 原因：返回码名 + 后端原文，连续的数字（含 0x 十六进制）归一成 #，在 UTF-8 字边界上截断
static void rp_pfail_reason(int code, const char *why, char *b, size_t n) {
    size_t o = (size_t)snprintf(b, n, "%s:", rp_gpu_code_name(code));
    for (const char *p = why ? why : ""; *p && o + 2 < n;) {
        if (*p >= '0' && *p <= '9') {
            b[o++] = '#';
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
            while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) p++;
            continue;
        }
        size_t cl = (unsigned char)*p < 0x80 ? 1 : (unsigned char)*p >= 0xf0 ? 4 : (unsigned char)*p >= 0xe0 ? 3 : 2;
        if (o + cl + 1 > n) break;
        for (size_t i = 0; i < cl && p[i]; i++) b[o++] = p[i];
        p += cl;
    }
    b[o < n ? o : n - 1] = 0;
}
enum { RP_PFAIL_CLS_MAX = 32 };   // 类表上限；满了之后的新类并进最后一格「其它」
struct rp_pfail_cls { char reason[112]; rp_pfail_sig sig; uint64_t fails, cached; };
static struct rp_pfail_cls g_pfail_cls[RP_PFAIL_CLS_MAX + 1];
static unsigned g_pfail_ncls;
static uint64_t g_pfail_win;   // 上次汇总后有没有新的失败 / 挡下（没有就不打汇总行）
static nvn_hmap g_pipe_bad = {.klen = sizeof(rp_pfail_k)};     // 进了失败表的：值 = 类号 + 1
static nvn_hmap g_pipe_retry = {.klen = sizeof(rp_pfail_k)};   // 暂时性失败等重试的：值 = pso_retry_pack(重试帧, 连续失败次数)
static void rp_pfail_reset(void) {
    free(g_pipe_bad.slots); nvn_hm_init(&g_pipe_bad, sizeof(rp_pfail_k));
    free(g_pipe_retry.slots); nvn_hm_init(&g_pipe_retry, sizeof(rp_pfail_k));
    memset(g_pfail_cls, 0, sizeof g_pfail_cls); g_pfail_ncls = 0; g_pfail_win = 0;
}
// 查表：1 = 这条管线在失败表里或还在退避期，本笔跳过不交后端
static int rp_pfail_hit(const rp_pfail_k *k) {
    void *v = nvn_hm_get(&g_pipe_bad, k);
    if (v) { unsigned c = (unsigned)(uintptr_t)v - 1; if (c <= RP_PFAIL_CLS_MAX) g_pfail_cls[c].cached++; g_pfail_win++; return 1; }
    v = nvn_hm_get(&g_pipe_retry, k);
    if (v && pso_retry_frame((uint64_t)(uintptr_t)v) > rp_frame()) { g_pfail_win++; return 1; }
    return 0;
}
// 记一次后端失败。k 按本笔原本的描述算（点 / 线退回填充重试时 d 被改过，键仍记原样：下一笔来的还是原样）；d 只用来出粗签名
static void rp_pfail_note(rp_pfail_k k, const nvn_gpu_pipe_desc *d, int code, const char *why) {
    const int kind = rp_pfail_kind(code);
    if (kind == RP_PFAIL_NONE) return;
    char reason[sizeof g_pfail_cls[0].reason]; rp_pfail_reason(code, why, reason, sizeof reason);
    const rp_pfail_sig sig = rp_pfail_sig_of(d);
    unsigned c = 0;
    while (c < g_pfail_ncls && (strcmp(g_pfail_cls[c].reason, reason) || memcmp(&g_pfail_cls[c].sig, &sig, sizeof sig))) c++;
    if (c == g_pfail_ncls) {
        if (c < RP_PFAIL_CLS_MAX) { snprintf(g_pfail_cls[c].reason, sizeof g_pfail_cls[c].reason, "%s", reason); g_pfail_cls[c].sig = sig; g_pfail_ncls++; }
        else { c = RP_PFAIL_CLS_MAX; if (!g_pfail_cls[c].reason[0]) snprintf(g_pfail_cls[c].reason, sizeof g_pfail_cls[c].reason, "其它（类表满 %d 类后的新类）", RP_PFAIL_CLS_MAX); }
        if (c < RP_PFAIL_CLS_MAX || !g_pfail_cls[c].fails) {   // 每类第一次失败打一行红；总行数 ≤ RP_PFAIL_CLS_MAX + 1
            char sg[160], ks[2][17] = {"-", "-"}, b[640];
            rp_pfail_sig_str(&sig, sg, sizeof sg);
            for (unsigned st = 0; st < 2; st++) { uint8_t key[8]; if (rp_shader_stage_key(st, key)) for (int i = 0; i < 8; i++) snprintf(ks[st] + 2 * i, 3, "%02x", key[i]); }
            snprintf(b, sizeof b, "图形管线建失败 第 %u 类（%s）：原因 %s；%s；程序键 vs %s fs %s；后端原文：%s",
                     c + 1, kind == RP_PFAIL_FIXED ? "确定性，记进失败表不再建" : "暂时性，退避重试", reason, sg, ks[0], ks[1], why ? why : "");
            nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", b);
        }
    }
    g_pfail_cls[c].fails++; g_pfail_win++;
    if (kind == RP_PFAIL_FIXED) { nvn_hm_del(&g_pipe_retry, &k); nvn_hm_put(&g_pipe_bad, &k, (void *)(uintptr_t)(c + 1)); return; }
    void *v = nvn_hm_get(&g_pipe_retry, &k);
    const unsigned fails = (v ? pso_retry_fails((uint64_t)(uintptr_t)v) : 0) + 1;
    const uint64_t at = pso_retry_at(rp_frame(), fails);
    if (!at) { nvn_hm_del(&g_pipe_retry, &k); nvn_hm_put(&g_pipe_bad, &k, (void *)(uintptr_t)(c + 1)); return; }   // 连续 PSO_RETRY_MAX 次：按确定性处理
    nvn_hm_put(&g_pipe_retry, &k, (void *)(uintptr_t)pso_retry_pack(at, fails));
}
static void rp_pfail_ok(const rp_pfail_k *k) { if (g_pipe_retry.n) nvn_hm_del(&g_pipe_retry, k); }   // 暂时性失败后建成了：连续次数清零
// present 汇总：有新失败 / 新挡下时写一行（按「后端失败 + 挡下」排前 5 类），返回 1；没有返回 0
int rp_pipe_fail_summary(char *b, size_t n) {
    if (!g_pfail_win || !n) return 0;
    g_pfail_win = 0;
    unsigned idx[RP_PFAIL_CLS_MAX + 1], m = 0; uint64_t tf = 0, tc = 0;
    for (unsigned c = 0; c <= RP_PFAIL_CLS_MAX; c++) if (g_pfail_cls[c].fails || g_pfail_cls[c].cached) { idx[m++] = c; tf += g_pfail_cls[c].fails; tc += g_pfail_cls[c].cached; }
    for (unsigned i = 1; i < m; i++) for (unsigned j = i; j > 0; j--) {
        const struct rp_pfail_cls *x = &g_pfail_cls[idx[j]], *y = &g_pfail_cls[idx[j - 1]];
        if (x->fails + x->cached <= y->fails + y->cached) break;
        unsigned t = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = t;
    }
    size_t o = (size_t)snprintf(b, n, "图形管线失败（累计）：%u 类，后端建失败 %llu 次、失败表挡下 %llu 笔；前 5 类：", m, (unsigned long long)tf, (unsigned long long)tc);
    for (unsigned i = 0; i < m && i < 5 && o < n; i++) {
        const struct rp_pfail_cls *x = &g_pfail_cls[idx[i]]; char sg[160];
        rp_pfail_sig_str(&x->sig, sg, sizeof sg);
        o += (size_t)snprintf(b + o, n - o, "%s#%u %s [%s] 失败 %llu / 挡下 %llu", i ? "；" : "", idx[i] + 1, x->reason, idx[i] < RP_PFAIL_CLS_MAX ? sg : "-",
                              (unsigned long long)x->fails, (unsigned long long)x->cached);
    }
    return 1;
}
// 单测读数：第 c 类（0 起）的原因、后端失败次数与挡下笔数；c 越界返回 0
int rp_pipe_fail_class(unsigned c, const char **reason, uint64_t *fails, uint64_t *cached) {
    if (c > RP_PFAIL_CLS_MAX || (!g_pfail_cls[c].fails && !g_pfail_cls[c].cached)) return 0;
    if (reason) *reason = g_pfail_cls[c].reason;
    if (fails) *fails = g_pfail_cls[c].fails;
    if (cached) *cached = g_pfail_cls[c].cached;
    return 1;
}

// 回放核心自己的缓存没命中、要交后端现建 / 等后台建管线的那一段（nvn_plat.h 宿主阻塞段）：驱动编一条管线可以几秒，
//   这期间本线程不碰游戏内存，平台的停世界事务不必等它（安卓上那时 2 秒到期即整局中止）。登记前先收回交给录制线程、
//   还在读游戏内存的常量缓冲拷贝（同回放安全点的 quiesce），之后事务改映射时没有宿主线程在读。缓存命中的路径不进来。
static void rp_host_block_begin(void) {
    if (!nvn_plat_host_block_begin) return;
    rp_ub_fill_fence(0, UINT64_MAX);
    nvn_plat_host_block_begin();
}
static void rp_host_block_end(void) { if (nvn_plat_host_block_end) nvn_plat_host_block_end(); }
// 同步取图形管线：后端缓存里已有（查表命中）不登记，没有才按宿主阻塞段交后端现建
static nvn_gpu_rc rp_pipe_get_sync(const nvn_gpu_pipe_desc *pd, nvn_gpu_pipe *out, nvn_gpu_err *err) {
    nvn_gpu_pipe hit = NULL;
    const int build = nvn_plat_host_block_begin && !(nvn_gpu_pipe_lookup && nvn_gpu_pipe_lookup(pd, &hit));
    if (build) rp_host_block_begin();
    nvn_gpu_rc r = nvn_gpu_pipe_get(pd, NVN_GPU_PIPE_SYNC, out, err);
    if (build) rp_host_block_end();
    return r;
}
// 首用取管线：kick→PENDING 时按 iOS pso_pend_take 的判定限时等/跳；可安全丢才跳，否则按 unsafe 上限等一次后标 stuck。
// 返回 rc；*skip 非 0 = 本笔要跳过（此时 *out 为 NULL）。NONE/FAILED/ABSENT 都回退现场 SYNC 建。
static nvn_gpu_rc rp_draw_pipe_async(const nvn_gpu_pipe_desc *pd, const p_set_rt *rt, nvn_gpu_pipe *out, nvn_gpu_err *err, int *skip) {
    struct rp_rec *const R = rp_rec_cur;
    *skip = 0; *out = NULL;
    uint8_t ident[32];
    int have_id = 0;
    if (g_prog) for (int i = 0; i < 32; i++) if (g_prog->identity[i]) { have_id = 1; break; }
    if (!nvn_vk_pipe_demand_kick || !have_id)
        return rp_pipe_get_sync(pd, out, err);   // 无身份 / 无 demand 实现：回退 SYNC
    memcpy(ident, g_prog->identity, 32);
    nvn_gpu_pipe cached = NULL;
    rp_peek_note_use(pd, ident);   // 首遇推演读数：这条是不是推演踢出去的（推演窗口外一句返回）
    // 后端缓存里有就直接用（同 kick 的第一步）；没有才判这笔可不可跳：不可跳的按急活踢（回放线程反正要等它，后台取到时升档）
    if (nvn_gpu_pipe_lookup && nvn_gpu_pipe_lookup(pd, &cached)) { *out = cached; return rp_fu_ok(); }
    const int why_not = rp_fu_skip_why(rt, pd, rp_fu_storage_write());   // S2Arm：带管线描述（反射判只读阶段）；S2Harmony #369：判定提到踢后台之前
    const int may_skip = !why_not;
    int k = !may_skip && nvn_vk_pipe_demand_kick_urgent ? nvn_vk_pipe_demand_kick_urgent(pd, ident, &cached, NULL) : nvn_vk_pipe_demand_kick(pd, ident, &cached);
    if (k == RP_FU_DEMAND_READY) { *out = cached; return rp_fu_ok(); }
    if (k != RP_FU_DEMAND_PENDING)   // NONE / FAILED：回退现场建（拿真实结果/错误，与关闭开关同义）
        return rp_pipe_get_sync(pd, out, err);
    const uint64_t frame = rp_frame();
    if (!may_skip && nvn_vk_pipe_demand_claim && rp_fu_claim_on()) {   // 不可跳：反正要等到结果，还排在队列里就当场建（见 rp_fu_claim_on）
        rp_peek_on_claim();   // 首遇推演：一帧第一次接手当场建，先把这一帧后面要的首遇管线一次踢给后台并行建（rp_peek.inc）
        const uint64_t c0 = rp_fu_now();
        rp_host_block_begin();   // 当场建：驱动编管线（宿主阻塞段）
        const int c = nvn_vk_pipe_demand_claim(pd, ident, out, err ? err->why : NULL, err ? sizeof err->why : 0);
        rp_host_block_end();
        if (c != 1) rp_fu_claim_note(rp_fu_now() - c0);
        if (c == 0) return rp_fu_ok();
        if (c == 2) { *out = NULL; return rp_pipe_get_sync(pd, out, err); }   // 建失败：同等待到失败（w == 2）的处理，现场建拿真实结果 / 错误
    }
    int late = 0, stuck = 0;
    if (nvn_vk_pipe_demand_marks) nvn_vk_pipe_demand_marks(pd, ident, &late, &stuck);
    uint32_t item_ms = nvk_fu_item_ms ? nvk_fu_item_ms() : 2000;
    uint32_t frame_ms = nvk_fu_frame_ms ? nvk_fu_frame_ms() : 100;
    uint32_t unsafe_ms = nvk_fu_unsafe_ms ? nvk_fu_unsafe_ms() : 10000;
    int64_t left = s2a_fu_budget_left_ms(&g_fu_budget, frame, frame_ms);
    struct s2a_fu_verdict v = s2a_fu_wait_decide(0, late, stuck, may_skip, item_ms, frame_ms, left, unsafe_ms);
#if NVN_LONGFRAME_DIAG
    const int measure = nvn_longframe_on();
    const enum nvn_lf_event event = measure ? nvn_longframe_wait_event(v.timeout) : NVN_LF_FU_LATE;
    if (measure && v.action == S2A_FU_SKIP) {
        (void)nvn_longframe_begin(event, 1);
        nvn_longframe_note(event, 0, 1);
    }
    const int traced = measure && v.action == S2A_FU_WAIT ? nvn_longframe_begin(event, 0) : 0;
    uint64_t total_waited = 0;
#endif
    if (v.action == S2A_FU_SKIP) { *skip = v.timeout; return rp_fu_ok(); }
    // wait_ms == 0 = 不设限（nvn_first_use.h；fu_unsafe_ms = 0）：按 250 ms 分片一直等到有结果，分片超时不当终局。
    const uint32_t slice = v.wait_ms ? v.wait_ms : 250;
    int w;
    do {
        uint64_t t0 = rp_fu_now();
        rp_host_block_begin();   // 等后台建好：阻塞在宿主里（宿主阻塞段）
        w = nvn_vk_pipe_demand_wait(pd, ident, slice, out, err ? err->why : NULL, err ? sizeof err->why : 0);
        rp_host_block_end();
        uint64_t waited = rp_fu_now() - t0;
#if NVN_LONGFRAME_DIAG
        if (measure) total_waited += waited;
#endif
        if (may_skip) s2a_fu_budget_spend(&g_fu_budget, frame, waited);
        rp_fu_wait_note(why_not, waited);
    } while (w == 1 && !v.wait_ms);
#if NVN_LONGFRAME_DIAG
    if (measure) {
        nvn_longframe_end(traced);
        nvn_longframe_note(event, total_waited, w == 1);
    }
#endif
    if (w == 0) return rp_fu_ok();
    if (w == 2 || w == 3)   // 后台失败 / 待定项消失：回退现场建（拿真实结果/错误，不丢笔，也不按未实现报红）
        return rp_pipe_get_sync(pd, out, err);
    // w == 1：本片超时。只有 late/stuck 打项标（iOS：BUDGET 不打，预算裁短的超时下一帧还能再等）。
    if (v.timeout == S2A_FU_T_LATE || v.timeout == S2A_FU_T_STUCK) {
        if (nvn_vk_pipe_demand_mark) nvn_vk_pipe_demand_mark(pd, ident, v.timeout == S2A_FU_T_STUCK);
    }
    *skip = v.timeout ? v.timeout : S2A_FU_T_LATE;
    return rp_fu_ok();
}


// 四边形 → 三角形索引。src NULL = 不带索引（顶点自己，0 起；first 由调用方放进 base vertex）；否则是 isz 字节一个的索引。
// rv >= 0：图元重启值，每遇到一个就另起一串四边形，前一串不足一个四边形的零头丢掉。返回写出的索引个数（d 至少要 count / 4 * 6 个）
static uint32_t quad_expand(const uint8_t *src, uint32_t isz, uint32_t count, int64_t rv, uint32_t *d) {
#define IX(i) (!src ? (uint32_t)(i) : isz == 1 ? src[i] : isz == 2 ? (uint32_t)(src[(size_t)(i) * 2] | src[(size_t)(i) * 2 + 1] << 8) : \
               ((uint32_t)src[(size_t)(i) * 4] | (uint32_t)src[(size_t)(i) * 4 + 1] << 8 | (uint32_t)src[(size_t)(i) * 4 + 2] << 16 | (uint32_t)src[(size_t)(i) * 4 + 3] << 24))
    uint32_t o = 0;
    for (uint32_t s = 0; s < count;) {
        uint32_t e = s; if (src && rv >= 0) { while (e < count && IX(e) != (uint32_t)rv) e++; } else e = count;
        for (uint32_t q = s; q + 4 <= e; q += 4) {
            d[o++] = IX(q); d[o++] = IX(q + 1); d[o++] = IX(q + 2);
            d[o++] = IX(q); d[o++] = IX(q + 2); d[o++] = IX(q + 3);
        }
        s = e + 1;
    }
#undef IX
    return o;
}

// 索引展开方式：0 = 不展开；其余见下面三个展开函数
enum { EXP_NONE = 0, EXP_QUADS = 7, EXP_LOOP = 2, EXP_QSTRIP = 8, EXP_GS_TSTRIP = 5, EXP_GS_FAN = 6 };
static uint32_t index_value(const uint8_t *src, uint32_t isz, uint32_t i) {
    if (!src) return i;
    uint32_t value = 0;
    memcpy(&value, src + (size_t)i * isz, isz);
    return value;
}
#define IXR(i) index_value(src, isz, (i))
// 线环 → 线段列表。每段（重启值之间）n 个点：n ≥ 2 时出 n 条线（i,i+1）与收口的（n-1,0）；不足 2 个点的段什么都不画。
// 用线段列表而不是「线带 + 补首点」，是为了不依赖后端的线带重启：各段之间不用插重启值。每条线的首点就是线带里那条线的首点，激发顶点不变。
// d 至少要 count * 2 个
static uint32_t loop_expand(const uint8_t *src, uint32_t isz, uint32_t count, int64_t rv, uint32_t *d) {
    uint32_t o = 0;
    for (uint32_t s = 0; s < count;) {
        uint32_t e = s; if (src && rv >= 0) { while (e < count && IXR(e) != (uint32_t)rv) e++; } else e = count;
        if (e - s >= 2) {
            for (uint32_t i = s; i + 1 < e; i++) { d[o++] = IXR(i); d[o++] = IXR(i + 1); }
            d[o++] = IXR(e - 1); d[o++] = IXR(s);
        }
        s = e + 1;
    }
    return o;
}
// 四边形带 → 三角形列表。每段只装配完整的四边形。GS 要看到
// nvn_geo_assemble 的三角带顺序，固定功能光栅路径保留 Vulkan 的激发顶点。
static uint32_t qstrip_expand(const uint8_t *src, uint32_t isz, uint32_t count, int64_t rv, int gs, uint32_t *d) {
    uint32_t o = 0;
    for (uint32_t s = 0; s < count;) {
        uint32_t e = s;
        if (rv >= 0) { while (e < count && IXR(e) != (uint32_t)rv) e++; } else e = count;
        for (uint32_t q = s; q + 4 <= e; q += 2) {
            d[o++] = IXR(q); d[o++] = IXR(q + 1); d[o++] = IXR(q + 2);
            d[o++] = IXR(q + (gs ? 2 : 1));
            d[o++] = IXR(q + (gs ? 1 : 3));
            d[o++] = IXR(q + (gs ? 3 : 2));
        }
        s = e + 1;
    }
    return o;
}
// 与 nvn_geo_assemble 一样，GS 的每个三角形以扇心为输入 0。
// Vulkan 原生扇以外圈顶点起排，按 gl_in 下标读取会变。
static uint32_t gs_fan_expand(const uint8_t *src, uint32_t isz, uint32_t count, int64_t rv, uint32_t *d) {
    uint32_t o = 0;
    for (uint32_t s = 0; s < count;) {
        uint32_t e = s;
        if (rv >= 0) { while (e < count && IXR(e) != (uint32_t)rv) e++; } else e = count;
        for (uint32_t i = s + 1; i + 1 < e; i++) {
            d[o++] = IXR(s); d[o++] = IXR(i); d[o++] = IXR(i + 1);
        }
        s = e + 1;
    }
    return o;
}
// #977：重启值按索引宽度截断后不是全 1 时，Vulkan 的重启值固定是全 1、对不上。改写成 32 位索引：等于重启值的 → 0xFFFFFFFF（照样重启），
// 其余原样（原来的全 1 在 32 位里不再是重启值，当普通顶点画）。返回写出的个数（= count）。
static uint32_t restart_rewrite(const uint8_t *src, uint32_t isz, uint32_t count, uint32_t rv, uint32_t *d) {
    for (uint32_t i = 0; i < count; i++) { uint32_t v = IXR(i); d[i] = v == rv ? 0xFFFFFFFFu : v; }
    return count;
}
#undef IXR
// 几何着色器输入的三角带（#696，只接不带索引、非间接的）→ 三角形列表，按 GL 的顶点序（GL 4.6 §10.1.6：A、B 两个存储顶点轮换，
// 之后每个顶点与 A、B 组成 (A, B, 当前)）：第 i 个三角形偶 i 为 (i, i+1, i+2)、奇 i 为 (i+1, i, i+2)。GS 的 gl_in[0..2] 就是这三个
// （§11.3.1）。Vulkan 原生三角带的奇三角形是 (i, i+2, i+1)：绕序相同、gl_in[0] 不同，所以 GS 不能直接吃原生三角带。
// 展开后第 i 个列表三角形就是 GL 的第 i 个三角形，gl_PrimitiveIDIn 一致。顶点号从 0 起，首顶点由调用方放进 base vertex。
// 与 iOS 共用头 nvn_geometry.h 的 nvn_geo_assemble 同一条公式（k = i+(i&1), i+1-(i&1), i+2）。d 至少要 (count - 2) * 3 个；count < 3 返回 0
static uint32_t gs_tstrip_expand(uint32_t count, uint32_t *d) {
    uint32_t o = 0;
    for (uint32_t i = 0; i + 2 < count; i++) { d[o++] = i + (i & 1); d[o++] = i + 1 - (i & 1); d[o++] = i + 2; }
    return o;
}
// 带索引的同一展开：顶点号取游戏的索引（编码这一刻读出），开着重启时每段各自从「第 0 个三角形」起算（GL：重启后像新的一次绘制）。
//   d 至少要 (count - 2) * 3 个（重启只会更少）；首顶点由调用方放进 base vertex（索引原值）。
static uint32_t gs_tstrip_expand_ix(const uint8_t *src, uint32_t isz, uint32_t count, int64_t rv, uint32_t *d) {
#define IXG(i) (isz == 1 ? src[i] : isz == 2 ? (uint32_t)(src[(size_t)(i) * 2] | src[(size_t)(i) * 2 + 1] << 8) : \
                ((uint32_t)src[(size_t)(i) * 4] | (uint32_t)src[(size_t)(i) * 4 + 1] << 8 | (uint32_t)src[(size_t)(i) * 4 + 2] << 16 | (uint32_t)src[(size_t)(i) * 4 + 3] << 24))
    uint32_t o = 0;
    for (uint32_t s = 0; s < count;) {
        uint32_t e = s; if (rv >= 0) { while (e < count && IXG(e) != (uint32_t)rv) e++; } else e = count;
        for (uint32_t i = 0; s + i + 2 < e; i++) { const uint32_t k = s + i; d[o++] = IXG(k + (i & 1)); d[o++] = IXG(k + 1 - (i & 1)); d[o++] = IXG(k + 2); }
        s = e + 1;
    }
#undef IXG
    return o;
}

// 贴图数组（着色器按运行时下标取句柄）的各项：每个阶段至多一个数组，至多 RP_TEXARR_MAX 项。
// 数组第 k 项 = 驱动句柄表的第 k 个 8 字节项；贴图槽 s 的句柄在第 4 + s 项，前 4 项与没绑的槽读作池里的第 0 项（同单个贴图槽没绑时的口径）
enum { RP_TEXARR_MAX = 64, RP_HANDLE_TABLE_FIRST_SLOT = 4 };
static nvn_gpu_view g_av[RP_PROG_STAGES][RP_TEXARR_MAX]; static nvn_gpu_samp g_as[RP_PROG_STAGES][RP_TEXARR_MAX];

// 后端能力表在设备生命周期里是不变的，但取一次要拿后端全局锁并整份拷贝：真机上常量缓冲暂存一帧约 3700 次，
// 每次取一遍能力表就是 3700 次加锁（和提交完成线程抢同一把锁）。这里取一次就记住，会话重开（rp_draw_reset）再取。
static nvn_gpu_caps g_caps_c; static int g_caps_ok;
static const nvn_gpu_caps *caps_cached(void) { if (!g_caps_ok) { nvn_gpu_caps_get(&g_caps_c); g_caps_ok = 1; } return &g_caps_c; }
// 存储缓冲的宿主绑定窗口，同 Ryujinx BufferManager.Set*StorageBuffer 与 GlobalToStorage 的 AlignDown(基址, 宿主对齐)：
// 基址不对齐时编译请求带 hasUnalignedStorageBuffer，着色器按「地址 − (基址 & −对齐)」取数，所以窗口从 基址 & −对齐 起、长度补上余数，
// 描述符偏移也就满足 minStorageBufferOffsetAlignment。只对 NVN 存储缓冲槽（SBUFP）这么做：编译事实只看这张表；
// UBOP（计算阶段用户 UBO 槽当存储缓冲）的着色器按基址本身取数，起点不动。
// 长度再夹到 maxStorageBufferRange（着色器用 OpArrayLength 取实际绑定长度判越界，窗口外按越界处理）。返回 1 = 被夹短。
// 存储缓冲槽的有效长度。硬件语义：着色器访问存储缓冲编成 LDG / STG，按 64 位客体地址裸访存，不拿槽里的长度做越界检查；
//   游戏自己判界时读的是常量缓冲里的长度（原样翻译照样生效）。所以「地址有效、长度 0」的槽访问的是真实内存：
//   长度取这段地址所在池剩下的部分（之后按存储缓冲范围上限夹短）。Ryujinx 把它判成没映射，是建宿主缓冲要一个范围的实现限制，不是硬件行为。
//   地址 0、或地址不在任何池里：没有可绑的真实内存，返回 0（调用方绑空缓冲照画，见 sb_unmapped）。只对 NVN 存储缓冲槽（SBUFP）这样补；统一缓冲来源（UBOP）长度 0 照旧算没绑。
static uint64_t sb_len(const p_bind_buf *sb, int sbufp) {
    if (!sb->addr) return 0;
    if (sb->size || !sbufp) return sb->size;
    const uint8_t *pmem = NULL; uint64_t psz = 0;
    if (!rp_pool_find(sb->addr, 1, &pmem, &psz)) return 0;
    return psz - (sb->addr - (uint64_t)(uintptr_t)pmem);
}
static int sb_window(const p_bind_buf *sb, int align_down, uint64_t *wa, uint64_t *wl) {
    const nvn_gpu_caps *cp = caps_cached();
    uint64_t a = sb->addr, l = sb_len(sb, align_down);   // align_down 各调用处都等于「是 SBUFP」
    if (align_down && cp->min_ssbo_align > 1) { const uint64_t r = a & (uint64_t)(cp->min_ssbo_align - 1); a -= r; l += r; }
    int clamped = cp->max_ssbo_range && l > cp->max_ssbo_range;
    if (clamped) l = cp->max_ssbo_range;
    // 游戏绑的长度伸出所在池的池尾（实测：4096 字节的池里偏移 2560 处绑 1872 字节）：真机上着色器只读得到池里有的那一段，
    // 这里把窗口夹到池尾照画（返回值第 2 位），不整笔丢。起点不在任何池里的仍然由解析那一步拒绝。
    //   SBUFP 与计算阶段把统一缓冲当存储读（UBOP）都夹：UBOP 起点不动（上面只对 SBUFP 下取整），只把长度夹到池尾；
    //   UBOP 伸出池尾原先整笔拒（storage_buffer_unresolved，真机每局 1.4 万～17.5 万次整笔派发丢掉）。不拼接紧挨着的下一个池。
    const uint8_t *pm = NULL; uint64_t ps = 0;
    if (l && !rp_pool_find(a, l, NULL, NULL) && rp_pool_find(a, 1, &pm, &ps)) {
        const uint64_t rem = ps - (a - (uint64_t)(uintptr_t)pm);
        if (rem && rem < l) {
            static unsigned said;
            if (said < 4) { said++; char d[160]; snprintf(d, sizeof d, "存储缓冲伸出池尾，夹到池尾：addr=%#llx 绑 %llu，池里只有 %llu；池尾之后%s别的池", (unsigned long long)a, (unsigned long long)l, (unsigned long long)rem, rp_pool_find(a + rem, 1, NULL, NULL) ? "紧挨着" : "没有");
                nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", d); }
            l = rem; clamped |= 2;
        }
    }
    *wa = a; *wl = l; return clamped;
}
// Bounded per-session first-cause detail; bytes do not split one cause into repeated messages.
enum { ARENA_REASON_MAX = 8 };
static struct { int rc; char why[sizeof ((nvn_gpu_err *)0)->why]; } g_arena_reasons[ARENA_REASON_MAX];
static unsigned g_arena_reason_n;
static int g_arena_reason_full;
static void arena_fail_detail(nvn_gpu_rc rc, const nvn_gpu_err *err, uint64_t bytes) {
    const char *why = err->why[0] ? err->why : nvn_gpu_ok(rc) ? "CPU mapping unavailable" : "missing backend detail";
    for (unsigned i = 0; i < g_arena_reason_n; i++)
        if (g_arena_reasons[i].rc == rc.code && !strcmp(g_arena_reasons[i].why, why)) return;
    if (g_arena_reason_n == ARENA_REASON_MAX) {
        if (!g_arena_reason_full) {
            g_arena_reason_full = 1;
            nvn_plat_log(NVN_PLAT_LOG_RED, "draw", "arena_alloc_failed：后续不同原因详情省略（最多8）");
        }
        return;
    }
    g_arena_reasons[g_arena_reason_n].rc = rc.code;
    snprintf(g_arena_reasons[g_arena_reason_n++].why, sizeof g_arena_reasons[0].why, "%s", why);
    char line[256];
    snprintf(line, sizeof line, "arena_alloc_failed rc=%d bytes=%llu why=%.160s", rc.code,
             (unsigned long long)bytes, why);
    nvn_plat_log(NVN_PLAT_LOG_RED, "draw", line);
}

static uint64_t dt_now(void);   // 计时器（定义在文件后部）
static int g_btm;   // 暂存分段计时开关（跟 nvk_bind_tm 一起，见 rp_bind_tm 那边）
static uint64_t g_bt[8];   // 分段计时累加（正式定义在后面，这里先给暂存路径用）
static int alloc_copy(nvn_gpu_cmd c, uint64_t n, const void *src, nvn_gpu_slice *sl) {
    const uint32_t align = caps_cached()->min_ubo_align ? caps_cached()->min_ubo_align : 256;
    nvn_gpu_err err = {0};
    const uint64_t a0 = g_btm ? dt_now() : 0;
    nvn_gpu_rc rc = nvn_gpu_arena_alloc(c, n, align, sl, &err);
    const uint64_t a1 = g_btm ? dt_now() : 0;
    if (!nvn_gpu_ok(rc) || !sl->cpu) { arena_fail_detail(rc, &err, n); return 0; }
    if (src) memcpy(sl->cpu, src, (size_t)n); else memset(sl->cpu, 0, (size_t)n);
    if (a0) { const uint64_t a2 = dt_now(); g_bt[6] += a1 - a0; g_bt[7] += a2 - a1; }
    return 1;
}

// 常量缓冲暂存的拷贝交给后端异步填（照 iOS nvn_rec.h 的常量缓冲拷贝线程；安卓上是两级回放的录制线程按序做，见 nvn_gpu_arena_fill）。
// 一款大型开放世界游戏（01007EF00011E000）的神庙场景每帧约 1.1 万次、44 MB，原先全在回放线程上 memcpy。正确性靠三点：
//   ① GPU 只在段提交之后读上传片，后端保证提交 / 放弃之前填完；
//   ② 回放线程自己改游戏内存（OP_UPDATE_UB / OP_COPY_B2B / OP_CLEAR_BUF）之前调 rp_ub_fill_fence：来源与它相交、还没填完的先让它填完；
//   ③ 一次提交里游戏不改它的缓冲（GPU 在提交之后才读，见段内切片表那段说明）；提交返回之前段已提交，①已经等完。
// 完成回调里的「落地」（GPU 写回游戏内存）和原先编码时就拷一样是另一条线程上的并发写，挪后不改变这一点。
// 只挪大块：小块走队列一条记录的开销比拷贝本身还大。开关 nvk_ub_fill（缺省开；0 = 照旧在回放线程上拷）。
// ② 怎么「让它填完」（开关 nvk_ub_fill_steal，缺省开）：
//   开：相交的每一笔都调 nvn_gpu_arena_fill_take——还没开始就由回放线程自己拷（代拷），录制线程正拷就只等这一笔。不相交的不管。
//       一台骁龙 8 至尊版手机上（洞内走动，每帧）改内存前要等约 260 次，原先每次都等录制线程把这一笔前面排着的绘制记录全录完，
//       游戏线程 15.1% 耗在等待；代拷只付这一笔自己的 memcpy。代拷只保证这一笔，所以要对每一笔相交的都做，不能只管最新那笔。
//   关（0）：原来的做法，等最新一条相交的票号（nvn_gpu_arena_fill_wait 保证更旧的随之做完）。
enum { UBF_MIN = 256, UBF_N = 256, UBF_HOT_N = 128 };
static struct { uint64_t lo, hi, t; } g_ubf[UBF_N];   // 交出去的填充：来源区间与票号，按交出顺序环形存放（票号递增）；代拷 / 等过的那条把区间清空（hi = lo）
static uint32_t g_ubf_w; static uint64_t g_ubf_done, g_ubf_top_t;   // 交出去的条数；已知填完的最大票号；最新一笔入队票号（快退用）
// 热覆写 UBO 页预测表（4 KiB 粒度）：同一页被 OP_UPDATE_UB 撞车代拷/等待 >= 2 次后，后续直接走就地 alloc_copy，
// 消除高频就地改写环形 UBO 造成的无效异步 OP_FILL 入队、自旋锁竞争与录制线程空解包；冷流式 UBO 仍保持全异步卸载。
static struct { uint64_t page; uint8_t hits; } g_ubf_hot[UBF_HOT_N];
static int ubf_opt_on(void) { return nvn_vk_ub_opt_on ? nvn_vk_ub_opt_on() : (nvn_plat_flag("nvk_ub_opt", 1) != 0); }
static uint32_t ubf_hot_slot(uint64_t page) { return (uint32_t)((page * 0x9E3779B97F4A7C15ull) >> 57) & (UBF_HOT_N - 1); }
static void ubf_hot_note(uint64_t addr) {
    const uint64_t page = addr >> 12;
    const uint32_t s = ubf_hot_slot(page);
    if (g_ubf_hot[s].page == page) {
        if (g_ubf_hot[s].hits < 255) g_ubf_hot[s].hits++;
    } else {
        g_ubf_hot[s].page = page;
        g_ubf_hot[s].hits = 1;
    }
}
static int ubf_is_hot(const void *src) {
    if (!ubf_opt_on()) return 0;
    const uint64_t page = (uint64_t)(uintptr_t)src >> 12;
    const uint32_t s = ubf_hot_slot(page);
    return g_ubf_hot[s].page == page && g_ubf_hot[s].hits >= 2;
}
static int ubf_on(void) { static int v = -1; static unsigned k; if (v < 0 || !(++k & 255)) v = nvn_plat_flag("nvk_ub_fill", 1) != 0; return v; }
static int g_ubf_steal = -1; static unsigned g_ubf_steal_k;   // 开关 nvk_ub_fill_steal 的缓存（每 256 次重读；会话重开清掉）
static int ubf_steal_on(void) { if (g_ubf_steal < 0 || !(++g_ubf_steal_k & 255)) g_ubf_steal = nvn_plat_flag("nvk_ub_fill_steal", 1) != 0; return g_ubf_steal; }
static void ubf_take(uint32_t i) {   // 代拷第 i 条（只管它自己），记数
    const int r = nvn_gpu_arena_fill_take(g_ubf[i].t);
    if (r == 1) { rp_perf_add(RP_PERF_UBO_FILL_STEAL_N, 1); rp_perf_add(RP_PERF_UBO_FILL_STEAL_B, g_ubf[i].hi - g_ubf[i].lo); }
    else if (r == 2) rp_perf_add(RP_PERF_UBO_FILL_BUSY_N, 1);
    g_ubf[i].hi = g_ubf[i].lo;   // 已拷完：之后的写不再与它相交
}
void rp_ub_fill_fence(uint64_t addr, uint64_t len) {
    if (!g_ubf_w || !len || g_ubf_top_t <= g_ubf_done) return;
    g_ubf_done = nvn_gpu_arena_fill_wait(0);
    if (g_ubf_top_t <= g_ubf_done) return;
    const uint64_t hi = addr + len;
    const int steal = ubf_steal_on();
    int hit = 0;
    for (uint32_t k = 0; k < UBF_N && k < g_ubf_w; k++) {   // 从新往旧：票号递增，遇到水位以下的，更旧的也都填完了
        const uint32_t i = (g_ubf_w - 1 - k) % UBF_N;
        if (g_ubf[i].t <= g_ubf_done) break;
        if (!(g_ubf[i].lo < hi && addr < g_ubf[i].hi)) continue;
        ubf_hot_note(g_ubf[i].lo);
        if (!steal) { g_ubf_done = nvn_gpu_arena_fill_wait(g_ubf[i].t); rp_perf_add(RP_PERF_UBO_FILL_WAIT_N, 1); return; }   // 等最新一条相交的：更旧的随之填完
        ubf_take(i); hit = 1;   // 代拷：每一笔相交的都要拷完（代拷不带着更旧的）
    }
    if (hit) rp_perf_add(RP_PERF_UBO_FILL_WAIT_N, 1);   // 与关着时同口径：碰上相交、没填完的改内存次数
}
static int alloc_fill(nvn_gpu_cmd c, uint64_t n, const void *src, nvn_gpu_slice *sl) {
    if (n < UBF_MIN || !ubf_on() || ubf_is_hot(src)) return alloc_copy(c, n, src, sl);
    const uint32_t align = caps_cached()->min_ubo_align ? caps_cached()->min_ubo_align : 256;
    nvn_gpu_err err = {0};
    const uint64_t a0 = g_btm ? dt_now() : 0;
    nvn_gpu_rc rc = nvn_gpu_arena_alloc(c, n, align, sl, &err);
    const uint64_t a1 = g_btm ? dt_now() : 0;
    if (!nvn_gpu_ok(rc) || !sl->cpu) { arena_fail_detail(rc, &err, n); return 0; }
    const uint64_t t = nvn_gpu_arena_fill(c, sl, src, n);
    if (t) {
        const uint32_t i = g_ubf_w++ % UBF_N;
        if (g_ubf[i].t > g_ubf_done) {   // 表满：挤掉的那条必须已经填完，否则相交的写就漏等了
            if (ubf_steal_on()) ubf_take(i); else g_ubf_done = nvn_gpu_arena_fill_wait(g_ubf[i].t);
        }
        g_ubf[i].lo = (uint64_t)(uintptr_t)src; g_ubf[i].hi = g_ubf[i].lo + n; g_ubf[i].t = t;
        if (t > g_ubf_top_t) g_ubf_top_t = t;
        rp_perf_add(RP_PERF_UBO_FILL_N, 1);
    }
    if (a0) { const uint64_t a2 = dt_now(); g_bt[6] += a1 - a0; g_bt[7] += a2 - a1; }
    return 1;
}

// 按脏位少发绑定（对照 compat/tree/src/Ryujinx.Graphics.Vulkan/DescriptorSetUpdater.cs：只有变过的那一组才重建）。
// 后端按「缓冲 + 偏移 + 长度」判一组描述符变没变，所以核心要做到：内容没变的块，给后端的就是同一片暂存。两层：
//   ① 段内切片表：同一段里同一个游戏地址区间的常量缓冲、同一个程序的自带常量段，只在暂存区落一份。
//      一次提交里游戏缓冲的内容是定的（真机上 GPU 在提交之后才读，游戏不能在这期间改），例外只有回放时在 CPU 上
//      改缓冲的三个命令，它们改 rp_cpu_write_gen，表按它失效。
//   ② 上一笔的绑定表：这个阶段的绑定状态没变（rp_args_dirty 没立）、程序和 base instance 也没变，非贴图项直接沿用上一笔的。
extern uint64_t rp_cpu_write_gen;   // rp_buf.c
enum { SLC_N = 512 };
static struct {
    nvn_gpu_cmd c; uint64_t seg, gen, k0, k1; nvn_gpu_slice sl;
    // 写入记号（开关 nvk_slc_gen，缺省开）：这份片拷好之后，来源那一段再没被这三个改缓冲的命令写过 → 内容没变，可以直接用回这一片。
    // 全局写代号一被任何一处写入推进，原先这张表就整体作废；真机上常量缓冲一帧暂存 3700 次、共 9.2 MB，
    // 其中大部分（每帧固定的那几块）内容其实没变，靠逐区间判定把它们认回来。
    uint64_t wmark;
} g_slc[SLC_N];
// stable=1：内容与游戏内存无关的片（程序自带的常量段 C1）：同一段内一直有效，不看全局写代号。
// 不看写代号是关键：回放里每改一次游戏缓冲内容全局写代号就加一，原先 C1 片也跟着作废（一帧约 2200 次、
// 每笔每阶段各一份 256 字节）——内容根本不会变，白分配白拷贝。
static int slc_get_x(nvn_gpu_cmd c, uint64_t k0, uint64_t k1, const void *src, nvn_gpu_slice *sl, int stable) {
    uint64_t h = k0 * 0x9E3779B97F4A7C15ull ^ k1; uint32_t i = (uint32_t)(h >> 40) & (SLC_N - 1);
    uint64_t sg = rp_seg_serial();
    static int genv = -1; static unsigned gk;
    if (genv < 0 || !(++gk & 255)) genv = nvn_plat_flag("nvk_slc_gen", 1) != 0;
    const int same = g_slc[i].c == c && g_slc[i].seg == sg && g_slc[i].k0 == k0 && g_slc[i].k1 == k1;
    if (same && (stable ? g_slc[i].gen == UINT64_MAX : g_slc[i].gen == rp_cpu_write_gen)) { *sl = g_slc[i].sl; rp_perf_add(RP_PERF_BIND_SLICE_HIT, 1); return 1; }
    // 写代号被别处推进了不一定真变：按「这一段在拷好之后有没有被改缓冲的命令写过」再判一次
    if (same && !stable && genv && g_slc[i].wmark && src && !rp_write_touched(g_slc[i].wmark, (uint64_t)(uintptr_t)src, (uint32_t)k1)) {
        g_slc[i].gen = rp_cpu_write_gen;   // 内容确认没变：把这份片重新挂到当前代号上
        *sl = g_slc[i].sl; rp_perf_add(RP_PERF_BIND_SLICE_HIT, 1); return 1;
    }
    if (!(stable ? alloc_copy(c, k1 & 0xffffffffu, src, sl) : alloc_fill(c, k1 & 0xffffffffu, src, sl))) return 0;   // 游戏内存里的常量缓冲交后端异步填；程序自带常量段照旧就地拷
    rp_perf_add(RP_PERF_UBO_STAGED_B, k1 & 0xffffffffu);   // 读数：去重之后真落进暂存区的字节（「常量缓冲暂存 … KB」是去重前的上限）
    g_slc[i].c = c; g_slc[i].seg = sg; g_slc[i].gen = stable ? UINT64_MAX : rp_cpu_write_gen; g_slc[i].k0 = k0; g_slc[i].k1 = k1; g_slc[i].sl = *sl;
    g_slc[i].wmark = (!stable && src) ? rp_write_mark() : 0;
    return 1;
}
static int slc_get(nvn_gpu_cmd c, uint64_t k0, uint64_t k1, const void *src, nvn_gpu_slice *sl) { return slc_get_x(c, k0, k1, src, sl, 0); }

// 着色器自带常量段（NVN_RB_C1）常驻 GPU slab：内容恒定，避免每段每帧重复落暂存区
enum { C1_SLAB_BYTES = 4 * 1024 * 1024, C1_MAP_N = 1024 };
static nvn_gpu_buf g_c1_slab;
static uint8_t *g_c1_slab_cpu;
static uint64_t g_c1_slab_off;
static int g_c1_slab_failed;
static struct {
    const struct rp_prog *pg;
    const uint8_t *src;
    uint32_t pi, raw_len, len;
    uint64_t off;
    uint8_t used;
} g_c1_map[C1_MAP_N];
static void c1_slab_reset(void) {
    if (g_c1_slab) { nvn_gpu_buf_release(g_c1_slab, NULL, NULL); g_c1_slab = NULL; }
    g_c1_slab_cpu = NULL; g_c1_slab_off = 0; g_c1_slab_failed = 0;
    memset(g_c1_map, 0, sizeof g_c1_map);
}
static int c1_slab_get(const struct rp_prog *pg, int pi, const uint8_t *src, uint32_t raw_len, uint32_t len, nvn_gpu_slice *sl) {
    if (!src || !raw_len || !len || len < raw_len || len > 256 * 1024 || g_c1_slab_failed) return 0;
    if (!g_c1_slab) {
        nvn_gpu_err err = {0};
        if (!nvn_gpu_ok(nvn_gpu_buf_create(C1_SLAB_BYTES, NVN_GPU_MEM_SHARED, NULL, &g_c1_slab, &err)) || !g_c1_slab) { g_c1_slab_failed = 1; return 0; }
        g_c1_slab_cpu = nvn_gpu_buf_cpu(g_c1_slab);
        if (!g_c1_slab_cpu) { nvn_gpu_buf_release(g_c1_slab, NULL, NULL); g_c1_slab = NULL; g_c1_slab_failed = 1; return 0; }
    }
    uint64_t h = ((uint64_t)(uintptr_t)pg * 11400714819323198485ull) ^ ((uint64_t)(uint32_t)pi << 7) ^ ((uint64_t)(uintptr_t)src >> 4);
    uint32_t idx = (uint32_t)(h & (C1_MAP_N - 1));
    for (uint32_t probe = 0; probe < 16; probe++) {
        uint32_t i = (idx + probe) & (C1_MAP_N - 1);
        if (g_c1_map[i].used) {
            if (g_c1_map[i].pg == pg && g_c1_map[i].pi == (uint32_t)pi && g_c1_map[i].src == src && g_c1_map[i].raw_len == raw_len && g_c1_map[i].len == len) {
                sl->buf = g_c1_slab; sl->off = g_c1_map[i].off; sl->cpu = g_c1_slab_cpu + g_c1_map[i].off; sl->va = 0;
                return 1;
            }
            continue;
        }
        const uint64_t align = caps_cached()->min_ubo_align > 256u ? (uint64_t)caps_cached()->min_ubo_align : 256u;
        const uint64_t off = (g_c1_slab_off + align - 1u) & ~(align - 1u);
        if (off + len > C1_SLAB_BYTES) return 0;
        memcpy(g_c1_slab_cpu + off, src, raw_len);
        if (len > raw_len) memset(g_c1_slab_cpu + off + raw_len, 0, len - raw_len);
        g_c1_slab_off = off + len;
        g_c1_map[i].pg = pg; g_c1_map[i].src = src; g_c1_map[i].pi = (uint32_t)pi;
        g_c1_map[i].raw_len = raw_len; g_c1_map[i].len = len;
        g_c1_map[i].off = off; g_c1_map[i].used = 1;
        sl->buf = g_c1_slab; sl->off = off; sl->cpu = g_c1_slab_cpu + off; sl->va = 0;
        return 1;
    }
    return 0;
}
#define g_lb (R->lb)
// 细粒度沿用（开关 nvk_slc_gen，缺省开）：全局写代号变了不一定真变——上一组绑过的常量缓冲区间在记号之后都没被改缓冲的命令写过，
// 整组照样能沿用。存储缓冲 / 间接寻址 / 镜像常量缓冲 / 区间记满的组（cbuf_r_over）不认。
static int lb_gen_clean(struct rp_rec *const R, int pi) {
    static int on = -1; static unsigned k;
    if (on < 0 || !(++k & 255)) on = nvn_plat_flag("nvk_slc_gen", 1) != 0;
    if (!on || g_lb[pi].cbuf_r_over || !g_lb[pi].wmark) return 0;
    for (uint8_t i = 0; i < g_lb[pi].ncbuf_r; i++)
        if (rp_write_touched(g_lb[pi].wmark, g_lb[pi].cbuf_r[i].addr, g_lb[pi].cbuf_r[i].len)) return 0;
    return 1;
}

// B3：驱动段暂存的按内容缓存。DRV0（2.5 KB）/ DRV2（0.29 KB）的整段内容只由下面这些输入决定，
// 同一段里内容相同就复用同一片 slice，省掉每笔每阶段的 memset + 拷贝。段号（rp_seg_serial）进键：段内暂存随段回收，跨段不能复用。
// 键仍按内容整份存下来逐字节比（碰撞不会错内容）；上面那层 64 位摘要只是先筛一遍，省掉线性扫多格时的大块比较。
typedef struct { nvn_gpu_cmd c; uint64_t seg; uint32_t st, base_instance; uint64_t sb[16][2], ub[16][2]; uint32_t dim[3]; uint8_t has_ub; } drv0_key;
// 驱动句柄表 c2 的全部来源（同 iOS nvn_mtl.m DRV2 的四张表）：组合槽 0..40、图像槽 0..7、分离贴图槽 0..127、分离采样器槽 0..127
typedef struct { nvn_gpu_cmd c; uint64_t seg; uint32_t st; uint64_t h[41], img[8], sep[128], samp[128]; } drv2_key;
// 表按 64 格两路探测；键里再放一个按字段算的 64 位摘要，先比摘要再比整键。
// 真机上每帧 2292 次 DRV0 查询，原先线性扫 8 格 × 552 字节整键比较 ≈ 4.4 KB/次（一帧 10 MB 比较）。
enum { DRV_CACHE_N = 64, DRV_CACHE_WAYS = 2 };
static uint64_t drv_mix(uint64_t h, uint64_t v) { h ^= v; h *= 0x100000001B3ull; return h ^ (h >> 29); }
static uint64_t drv0_hash(const drv0_key *k) {   // 按字段算（不整块读键）：~80 次乘加
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t)(uintptr_t)k->c;
    h = drv_mix(h, k->seg); h = drv_mix(h, (uint64_t)k->st << 32 | k->base_instance); h = drv_mix(h, k->has_ub);
    for (int r = 0; r < 16; r++) { h = drv_mix(h, k->sb[r][0]); h = drv_mix(h, k->sb[r][1]); }
    for (int r = 0; r < 16; r++) { h = drv_mix(h, k->ub[r][0]); h = drv_mix(h, k->ub[r][1]); }
    for (int r = 0; r < 3; r++) h = drv_mix(h, k->dim[r]);
    return h;
}
static uint64_t drv2_hash(const drv2_key *k) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t)(uintptr_t)k->c;
    h = drv_mix(h, k->seg); h = drv_mix(h, k->st);
    for (int r = 0; r < 41; r++) h = drv_mix(h, k->h[r]);
    for (int r = 0; r < 8; r++) h = drv_mix(h, k->img[r]);
    for (int r = 0; r < 128; r++) { h = drv_mix(h, k->sep[r]); h = drv_mix(h, k->samp[r]); }
    return h;
}
static struct { drv0_key k; uint64_t h; uint8_t ok; nvn_gpu_slice sl; } g_drv0c[DRV_CACHE_N]; static int g_drv0c_next;
static struct { drv2_key k; uint64_t h; uint8_t ok; nvn_gpu_slice sl; } g_drv2c[DRV_CACHE_N]; static int g_drv2c_next;
static int drv0_lookup(const drv0_key *k, nvn_gpu_slice *sl) {
    uint64_t h = drv0_hash(k); uint32_t base = (uint32_t)(h % (DRV_CACHE_N / DRV_CACHE_WAYS)) * DRV_CACHE_WAYS;
    for (int w = 0; w < DRV_CACHE_WAYS; w++) {
        const uint32_t i = base + (uint32_t)w;
        if (g_drv0c[i].ok && g_drv0c[i].h == h && !memcmp(&g_drv0c[i].k, k, sizeof *k)) { *sl = g_drv0c[i].sl; return 1; }
    }
    return 0;
}
static void drv0_store(const drv0_key *k, const nvn_gpu_slice *sl) {
    uint64_t h = drv0_hash(k); uint32_t base = (uint32_t)(h % (DRV_CACHE_N / DRV_CACHE_WAYS)) * DRV_CACHE_WAYS;
    for (int w = 0; w < DRV_CACHE_WAYS; w++) if (!g_drv0c[base + w].ok || !memcmp(&g_drv0c[base + w].k, k, sizeof *k)) {
        g_drv0c[base + w].k = *k; g_drv0c[base + w].h = h; g_drv0c[base + w].ok = 1; g_drv0c[base + w].sl = *sl; return; }
    uint32_t i = (uint32_t)(g_drv0c_next++ % DRV_CACHE_N);   // 这一组都占了：轮转替换
    g_drv0c[i].k = *k; g_drv0c[i].h = h; g_drv0c[i].ok = 1; g_drv0c[i].sl = *sl;
}
static int drv2_lookup(const drv2_key *k, nvn_gpu_slice *sl) {
    uint64_t h = drv2_hash(k); uint32_t base = (uint32_t)(h % (DRV_CACHE_N / DRV_CACHE_WAYS)) * DRV_CACHE_WAYS;
    for (int w = 0; w < DRV_CACHE_WAYS; w++) {
        const uint32_t i = base + (uint32_t)w;
        if (g_drv2c[i].ok && g_drv2c[i].h == h && !memcmp(&g_drv2c[i].k, k, sizeof *k)) { *sl = g_drv2c[i].sl; return 1; }
    }
    return 0;
}
static void drv2_store(const drv2_key *k, const nvn_gpu_slice *sl) {
    uint64_t h = drv2_hash(k); uint32_t base = (uint32_t)(h % (DRV_CACHE_N / DRV_CACHE_WAYS)) * DRV_CACHE_WAYS;
    for (int w = 0; w < DRV_CACHE_WAYS; w++) if (!g_drv2c[base + w].ok || !memcmp(&g_drv2c[base + w].k, k, sizeof *k)) {
        g_drv2c[base + w].k = *k; g_drv2c[base + w].h = h; g_drv2c[base + w].ok = 1; g_drv2c[base + w].sl = *sl; return; }
    uint32_t i = (uint32_t)(g_drv2c_next++ % DRV_CACHE_N);
    g_drv2c[i].k = *k; g_drv2c[i].h = h; g_drv2c[i].ok = 1; g_drv2c[i].sl = *sl;
}
// 部分沿用（开关 nvk_bind_part，缺省 0；1 = 开，2 = 照 1 判但每项仍按原路构造一遍、与沿用的逐项比对，不等计数）。每 256 次重读，可局内切换。
//   只换了常量缓冲地址（rp_bind_dirty 立、rp_args_dirty 没立）的阶段：程序、命令段、写代号、登记代号、base instance 都与上一组相同时，
//   只有地址 / 长度变了的常量缓冲项重做，驱动段 / 自带常量段 / 支持块和没变的常量缓冲项沿用上一组的绑定。存储缓冲、贴图、图像照旧每笔重做。
//   等价判据：构造出的 b[] 与整组重做逐项相同（2 量它）。会错的条件：某项的内容由不在上面这些条件里的状态决定。
static int g_bind_part_dirty[RP_PROG_STAGES]; static uint64_t g_bp[4];   // g_bp：沿用项、重做项、比对项、不等项
void rp_bind_part_stats(uint64_t w[4]) { for (int i = 0; i < 4; i++) w[i] = __atomic_load_n(&g_bp[i], __ATOMIC_RELAXED); }
static int bind_part_mode(void) { static int v = -1; static unsigned k; if (v < 0 || !(++k & 255)) v = nvn_plat_flag("nvk_bind_part", 0); return v; }
#define g_bind_keep (R->bind_keep)
#define g_pipe_set  (R->pipe_set)   // 这一笔：阶段的绑定状态没变（rp_draw 在换管线之前取）；这一笔重设过管线
// 读数（随 nvk_diag 的 GPUTIME 位）：整组重建分两块——[0] 含暂存与构造的总时间、[1] 其中交给后端 nvn_gpu_bind 的时间、[2] 重建次数
static uint64_t dt_now(void);   // 计时器（定义在文件后部）
static uint64_t g_bt[8];   // [0] 总 [1] 交后端 [2] 次数 [3] 驱动段 DRV0/DRV2 [4] 常量缓冲 [5] 其它 [6] 暂存申请 [7] 内容拷贝
void rp_bind_tm_take(uint64_t *tot, uint64_t *backend, uint64_t *n) { *tot = g_bt[0]; *backend = g_bt[1]; *n = g_bt[2]; g_bt[0] = g_bt[1] = g_bt[2] = 0; }
void rp_bind_tm_take2(uint64_t *drv, uint64_t *buf, uint64_t *rest) { *drv = g_bt[3]; *buf = g_bt[4]; *rest = g_bt[5]; g_bt[3] = g_bt[4] = g_bt[5] = 0; }
void rp_bind_tm_take3(uint64_t *alloc, uint64_t *copy) { *alloc = g_bt[6]; *copy = g_bt[7]; g_bt[6] = g_bt[7] = 0; }   // 暂存申请 / 内容拷贝（见 alloc_copy）


// 调试读回用的绘制历史（见文件后部 dump_chain）。只有 dump（nvk_dump）或逐笔抓帧（nvk_capture_frame）真开着才记：
// 否则每笔都要在 g_rmu 下按句柄表取整份 tex_t 快照（8E 实测 0.4–0.9 ms/f），而没有任何渲染路径读这份历史。
enum { HIST_N = 4096, HIST_TEX = 12, DUMP_MAX = 48 };
static struct { uint64_t target, tex[HIST_TEX]; } g_hist[HIST_N]; static uint32_t g_hist_n;
static int g_hist_on;   // 调试历史开关：会话开始按 nvk_dump 定，之后 dump 一被请求就置 1（上屏线程写、提交线程读）
static void hist_note(uint64_t target, const uint64_t *tex, int ntex) {
    uint32_t i = g_hist_n++ % HIST_N; g_hist[i].target = target; memset(g_hist[i].tex, 0, sizeof g_hist[i].tex);
    for (int k = 0; k < ntex && k < HIST_TEX; k++) g_hist[i].tex[k] = tex[k];
}
#ifdef S2A_TEST_TREG_SCRUB
uint32_t rp_test_hist_count(void) { return g_hist_n < HIST_N ? g_hist_n : HIST_N; }
uint64_t rp_test_hist_latest_tex(void) { return g_hist_n ? g_hist[(g_hist_n - 1) % HIST_N].tex[0] : 0; }
#endif
// 弱链接[replay]：rp_sample_pin_begin
// 弱链接[replay]：rp_sample_pin_end
#pragma weak rp_sample_pin_begin
#pragma weak rp_sample_pin_end
static struct {
    nvn_gpu_cmd cmd;
    const struct rp_prog *prog;
    struct rp_sample_stamp stamp;
    uint64_t cpu_write;
    int tex_base, samp_base, tex_n, samp_n;
    struct rp_sample_slot slots[RP_PROG_STAGES][RP_PROG_ENT_MAX];
} g_prebind;
static void cap_flush(uint64_t *fence);
static void rec_draw(const p_set_rt *rt, const uint64_t *ts, int nt, const char *geo, int64_t first, uint32_t cnt, int indexed);
static void rec_vcmp(const nvn_gpu_buf *vb, const uint64_t *off, uint32_t streams, int32_t first, uint32_t cnt);   // 逐帧记录：镜像里的顶点与游戏内存逐字节比
int rp_rec_trace(void); void rp_rec_note(const char *line);   // 逐帧记录（触发文件 rec= / vs=，见文件后部）
static void cap_draw(nvn_gpu_cmd c, const p_set_rt *rt, const uint64_t *in, int nin);   // 逐笔抓帧（调试开关 nvk_capture_frame，见文件后部）
static int g_cap_on;   // 上屏线程置位 / 清零，提交线程读
static int g_log_left;   // 逐笔日志还剩几行（调试开关 nvk_drawlog：上屏每 600 帧给下一帧开一次，见 rp_draw_log_arm）
#include "rp_draw_same.inc"
// nvk_misc_fast（缺省 0，#324）：回放线程零碎开销根修（索引解析合批 / 同环境复用、超集自采样判定缓存）。
static int g_misc_fast = -1; static unsigned g_misc_fast_k;
static inline int draw_misc_fast(void) {
    if (g_misc_fast < 0 || !(++g_misc_fast_k & 255)) g_misc_fast = nvn_plat_flag("nvk_misc_fast", 0) != 0;
    return g_misc_fast;
}
static struct { int ok; uint64_t addr, len; nvn_gpu_buf buf; uint64_t off; struct sm_env e; } g_ib_c;
static inline int ib_env_same(const struct sm_env *a, const struct sm_env *b) {
    return a->sub == b->sub && a->ep == b->ep && a->dirty == b->dirty && a->lser == b->lser &&
           a->map == b->map && a->pool == b->pool && !b->lbusy;
}
static int ib_reuse_hit(nvn_gpu_cmd c, uint64_t addr, uint64_t len, nvn_gpu_buf *buf, uint64_t *off) {
    struct rp_rec *const R = rp_rec_cur;   // S2Arm：录制上下文（全局量经 R 宏访问）
    if (!g_ib_c.ok || g_prog->vac || g_layer_iter || __atomic_load_n(&g_cap_on, __ATOMIC_ACQUIRE) ||
        nvn_dirty_tracking_unreliable() || !rp_buf_reuse_ok()) return 0;
    const struct sm_env now = sm_env_now(c);
    if (!ib_env_same(&g_ib_c.e, &now)) return 0;
    const int exact = addr == g_ib_c.addr && len == g_ib_c.len;
    const int sub = !exact && !rp_buf_has_aliases() && addr >= g_ib_c.addr &&
                    addr - g_ib_c.addr <= g_ib_c.len && len <= g_ib_c.len - (addr - g_ib_c.addr);
    if (!exact && !sub) return 0;
    *buf = g_ib_c.buf; *off = g_ib_c.off + (addr - g_ib_c.addr);
    return 1;
}
static void ib_reuse_store(uint64_t addr, uint64_t len, nvn_gpu_buf buf, uint64_t off, const struct sm_env *open_env) {
    struct rp_rec *const R = rp_rec_cur;   // S2Arm：录制上下文（全局量经 R 宏访问）
    if (open_env->lbusy || g_prog->vac || g_layer_iter || __atomic_load_n(&g_cap_on, __ATOMIC_ACQUIRE) ||
        nvn_dirty_tracking_unreliable() || !rp_buf_reuse_ok()) { g_ib_c.ok = 0; return; }
    g_ib_c.ok = 1; g_ib_c.addr = addr; g_ib_c.len = len; g_ib_c.buf = buf; g_ib_c.off = off; g_ib_c.e = *open_env;
}
static struct {
    int ok, res, ne, tex_base; uint8_t ex; const struct rp_prog *pg;
    uint64_t es[8], tex_v[RP_PROG_STAGES], img_v[RP_PROG_STAGES], tex_all, treg_gen, ser_gen;
} g_sup_c;
#ifdef S2A_TEST_SEL_MEMO
static unsigned g_sup_c_hits;
unsigned rp_test_sup_hits(void) { return g_sup_c_hits; }
#endif
static int skip(const char *why, const void *rec) {
    nvn_unimpl("draw", why, rec); g_skips++;
    if (g_log_left) { g_log_left--; char b[96]; snprintf(b, sizeof b, "跳过一笔：%s", why); nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b); }
    return 0;
}
// ---- 变换反馈（后端 v30 nvn_gpu_xfb_set）----
// 捕获目标是游戏池里的缓冲：和存储缓冲一样在开通道之前解析（同步池页可能要结束通道），并登记写回，段完成后结果落回游戏内存。
// 捕获状态（四个槽的绑定、Begin / Pause / Resume）每变一次 rp_S.tf_gen 就换一个号；号、命令段或解析到的缓冲变了才重新交给后端。
// 槽写到的位置（字节）由后端暂停时存进游戏 Begin 给的 32 字节控制缓冲（槽 i 在 +8i，同 NVN 硬件），续写与按捕获量画
// （DrawTransformFeedback 给的计数地址就落在控制缓冲里）都读它；控制缓冲和捕获缓冲一样登记写回。
// 游戏 Begin 或重绑某槽时，那个槽从绑定起点重新写（rp_S.tf_reset）。
static nvn_gpu_cmd g_xfb_c; static uint64_t g_xfb_seg;   // 命令对象地址可被新段复用：同时比段序号（同 g_pipe_seg）
static uint64_t g_xfb_gen;
static nvn_gpu_xfb_desc g_xfb_d;
static int g_xfb_on;
static int xfb_prepare(nvn_gpu_cmd c, const void *rec) {
    if (!rp_S.tf_on) {
        if (g_xfb_on && g_xfb_c == c && g_xfb_seg == rp_seg_serial()) nvn_gpu_xfb_set(c, NULL);   // 换了段的话新段本来就没开捕获
        g_xfb_on = 0;
        return 1;
    }
    nvn_gpu_xfb_desc d; memset(&d, 0, sizeof d);
    if (!rp_S.tf_ctl) { skip("transform_feedback_no_control_buffer", rec); return 0; }
    if (!rp_buf_resolve(c, rp_S.tf_ctl, 32, &d.ctr, &d.ctr_off)) { skip("transform_feedback_control_unresolved", rec); return 0; }
    if (d.ctr_off & 3) { skip("transform_feedback_control_unaligned", rec); return 0; }
    int n = 0;
    for (int i = 0; i < 4; i++) {
        const p_tf_bind *b = &rp_S.tf[i];
        if (!b->addr || !b->size) continue;
        if (!rp_buf_resolve(c, b->addr, b->size, &d.buf[i], &d.off[i])) { skip("transform_feedback_buffer_unresolved", rec); return 0; }
        if (d.off[i] & 3) { skip("transform_feedback_buffer_unaligned", rec); return 0; }
        d.size[i] = b->size; n++;
    }
    if (!n) { skip("transform_feedback_unbound", rec); return 0; }
    d.fresh = rp_S.tf_reset;
    if (g_xfb_on && g_xfb_c == c && g_xfb_seg == rp_seg_serial() && g_xfb_gen == rp_S.tf_gen &&
        d.ctr == g_xfb_d.ctr && d.ctr_off == g_xfb_d.ctr_off &&
        !memcmp(d.buf, g_xfb_d.buf, sizeof d.buf) && !memcmp(d.off, g_xfb_d.off, sizeof d.off)) return 1;
    for (int i = 0; i < 4; i++)
        if (d.buf[i] && !rp_post_gpu_write(rp_S.tf[i].addr, rp_S.tf[i].size)) nvn_unimpl("buf", "transform_feedback_write_registration", rec);
    if (!rp_post_gpu_write(rp_S.tf_ctl, 32)) nvn_unimpl("buf", "transform_feedback_write_registration", rec);
    nvn_gpu_xfb_set(c, &d);
    g_xfb_on = 1; g_xfb_c = c; g_xfb_seg = rp_seg_serial(); g_xfb_gen = rp_S.tf_gen; g_xfb_d = d;
    return 1;
}
void rp_draw_log_arm(int lines) { g_log_left = lines; }
static const char *image_resolve(nvn_gpu_cmd c, const struct rp_prog *pg, int pi, uint32_t i, int stage, nvn_gpu_view *out, tex_t *snapout);
static const char *image_tbuf_resolve(nvn_gpu_cmd c, const struct rp_prog *pg, int pi, uint32_t i, int stage, nvn_gpu_view *out);
// 图形阶段存储图像：这一笔解析出的登记快照（调用方持有；登记表会扩容换地址），画成后按写访问登记 GPU 写
static tex_t g_gimg_snap[RP_PROG_STAGES][RP_PROG_ENT_MAX]; static const tex_t *g_gimg[RP_PROG_STAGES][RP_PROG_ENT_MAX];

// 图形高槽与驱动图像表重叠：与 DRV2 的写入顺序、iOS tex_slot_h 同一来源。
static uint64_t graphics_tex_handle(int st, unsigned reg) {
    if (st < RP_PROG_STAGES && reg >= 32 && reg < 40 && rp_S.img[st][reg - 32])
        return rp_S.img[st][reg - 32];
    return rp_S.tex[st][reg];
}
// 内部分辨率（rp_rscale.h）：单项贴图布局项（组合槽 / 用户常量缓冲里的句柄）现在绑的贴图号。1 = 取到
static int rs_entry_id(const struct rp_prog *pg, int st, uint32_t i, int *id) {
    const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, st)[i];
    if (e->src_kind == NVN_RB_TEXU) {
        int sid = 0;
        return e->count == 1 && e->src_reg2 < pg->nusrc && !usrc_ids(st, &pg->usrc[e->src_reg2], id, &sid);
    }
    if (e->src_kind != NVN_RB_TEX || e->count > 1 || e->src_reg >= RP_NTEX) return 0;
    uint64_t h = graphics_tex_handle(st, e->src_reg);
    *id = h ? (int)(h & 0xFFFFF) : rp_S.tex_base;
    return 1;
}
// 片元阶段的取图倍率（支持缓冲 render_scale[1..] / render_scale_y[1..]）：倍率表精确（rs_norm == 2）的项按所绑贴图的存储比例写，其余照旧 1。
//   mask 的第 k 位 = render_scale[k] 要写 *s（缩放的存储比例都是同一个设定值）。返回 1 = 有要写的
static int rs_tex_scales(const struct rp_prog *pg, int st, uint64_t mask[2], float *s) {
    mask[0] = mask[1] = 0; *s = 1.0f;
    if (st != 1 || rp_rs_on() != RP_RS_SCALE || !rp_rs_live()) return 0;
    for (uint32_t i = 0; i < pg->nent[st]; i++) {
        const unsigned k = pg->rs_si[st][i]; int id = 0;
        if (pg->rs_norm[st][i] != 2 || !k || k >= 128 || !rs_entry_id(pg, st, i, &id)) continue;
        const float v = rp_rs_scale_id(id);
        if (v != 1.0f) { mask[k >> 6] |= 1ull << (k & 63); *s = v; }
    }
    return (mask[0] | mask[1]) != 0;
}

// ---------- 缓冲贴图（NVN target BUFFER）→ 后端缓冲视图 ----------
// 两种用法同一套：采样纹素缓冲（TBUF，NVN_RB_TBUF，着色器 texelFetch）与存储纹素缓冲（IMAGE_TBUF，图像槽里的 imageBuffer，计算读写）。
//   对照：compat Ryujinx TextureBindingsManager 遇 Target.TextureBuffer 不论采样还是图像都走 SetBufferTextureStorage（isImage 只决定描述符种类）；
//   Eden vk_compute_pipeline.cpp 把 texture_buffer / image_buffer 两组都交给 BindComputeTextureBuffer，图像那组的格式取着色器显式声明的格式；
//   iOS nvn_mtl.m 建贴图时 target 10 直接在池缓冲上建 texture buffer 视图（零拷贝），图像槽照普通图像绑那张视图。
// 偏移不满足 minTexelBufferOffsetAlignment：Vulkan 不许原地建视图（VUID-VkBufferViewCreateInfo-offset-02749，Metal 那边会静默读错位）。
//   选对齐副本（compat Ryujinx BufferHolder.CreateView / ArmAlignedTexelWriteback 同一做法，也是 iOS tba_copy 的思路）：开遍前把这段字节在 GPU 上
//   拷进本段暂存区里按对齐起点分的一块，视图建在副本上；存储纹素缓冲写过的副本在派发之后拷回原处（texel_wb_flush）。
//   不选 iOS 的前导元素（tbl_view：视图从向下取整的边界开、着色器取数下标加 lead）：那要改写着色器的取数与尺寸查询，安卓直连编译器没有这道改写。
//   偏移连元素字节都不对齐的不做副本（iOS 同样给空），交给后端照实拒、具名记账。
enum { TV_TOO_MANY, TV_UNALIGNED_GFX_WRITE, TV_UNALIGNED_PARTIAL, TV_SHADOW_FULL, TV_SHADOW_ALLOC, TV_VIEW_FAILED, TV_N };
static const char *const k_tvw[3][TV_N] = {
    {"tbuf_too_many_elements", "tbuf_unaligned_graphics_write", "tbuf_unaligned_partial_word", "tbuf_shadow_table_full", "tbuf_shadow_alloc_failed", "tbuf_view_create_failed"},
    {"compute_image_tbuf_too_many_elements", "compute_image_tbuf_unaligned_graphics_write", "compute_image_tbuf_unaligned_partial_word", "compute_image_tbuf_shadow_table_full", "compute_image_tbuf_shadow_alloc_failed", "compute_image_tbuf_view_create_failed"},
    {"graphics_image_tbuf_too_many_elements", "graphics_image_tbuf_unaligned_graphics_write", "graphics_image_tbuf_unaligned_partial_word", "graphics_image_tbuf_shadow_table_full", "graphics_image_tbuf_shadow_alloc_failed", "graphics_image_tbuf_view_create_failed"}};
// 本笔派发里写过的对齐副本：派发之后拷回原处（texel_wb_flush）。只在一笔派发 / 绘制之内有效
enum { TWB_MAX = 16 };
static struct { nvn_gpu_buf src, sh; uint64_t src_off, sh_off, bytes; } g_twb[TWB_MAX]; static int g_ntwb;
static uint64_t g_tv_shadows, g_tv_view_fails;
// buf / off：池镜像里这段字节；elem：元素字节数；kind：0 TBUF、1 计算 imageBuffer、2 图形 imageBuffer；write：着色器会写。成功返回 NULL、*out 为临时视图
static const char *texel_bind(nvn_gpu_cmd c, nvn_gpu_buf buf, uint64_t off, uint64_t bytes, uint32_t elem, uint32_t fmt, int kind, int write, nvn_gpu_view *out) {
    const char *const *w = k_tvw[kind];
    const nvn_gpu_caps *cp = caps_cached();
    *out = NULL;
    if (cp->max_texel_elems && bytes / elem > cp->max_texel_elems) return w[TV_TOO_MANY];
    const uint64_t al = cp->min_texel_align;
    nvn_gpu_buf vb = buf; uint64_t vo = off; int shadow = 0;
    if (al > 1 && (off % al) && !(off % elem)) {
        if (write && kind == 2) return w[TV_UNALIGNED_GFX_WRITE];   // 绘制在通道里，写完的副本拷不回去：照实记账，不原地硬建
        if (bytes & 3) return w[TV_UNALIGNED_PARTIAL];              // 缓冲拷贝按 4 字节；多拷会把相邻字节一起写回
        if (write && g_ntwb == TWB_MAX) return w[TV_SHADOW_FULL];
        nvn_gpu_slice sl; nvn_gpu_err aerr = {0};
        rp_pass_flush(c);   // 拷贝在通道外
        nvn_gpu_rc arc = nvn_gpu_arena_alloc(c, bytes, (uint32_t)al, &sl, &aerr);
        if (!nvn_gpu_ok(arc)) { arena_fail_detail(arc, &aerr, bytes); return w[TV_SHADOW_ALLOC]; }
        nvn_gpu_copy_buf(c, buf, off, sl.buf, sl.off, bytes);
        vb = sl.buf; vo = sl.off; shadow = 1;
        if (!g_tv_shadows++) { char m[320]; snprintf(m, sizeof m, "缓冲贴图在不对齐的池偏移（镜像偏移 %llu，对齐 %llu）：%s，%llu 字节拷进对齐副本再建视图（首例）",
            (unsigned long long)off, (unsigned long long)al, kind ? "存储纹素缓冲（写完拷回）" : "采样纹素缓冲", (unsigned long long)bytes); nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", m); }
    }
    nvn_gpu_err err = {0}; nvn_gpu_rc rc = nvn_gpu_view_create_buf(vb, vo, bytes, fmt, out, &err);
    if (!nvn_gpu_ok(rc) || !*out) {
        *out = NULL;
        if (g_tv_view_fails++ < 4) { char m[640]; snprintf(m, sizeof m, "%s：格式 %#x 偏移 %llu 字节 %llu（纹素偏移对齐 %llu、元素上限 %u）码 %d：%s",
            w[TV_VIEW_FAILED], fmt, (unsigned long long)vo, (unsigned long long)bytes, (unsigned long long)al, cp->max_texel_elems, rc.code, err.why); nvn_plat_log(NVN_PLAT_LOG_RED, "draw", m); }
        return w[TV_VIEW_FAILED];
    }
    if (shadow && write) { g_twb[g_ntwb].src = buf; g_twb[g_ntwb].src_off = off; g_twb[g_ntwb].sh = vb; g_twb[g_ntwb].sh_off = vo; g_twb[g_ntwb].bytes = bytes; g_ntwb++; }
    return NULL;
}
// 派发之后：写过的对齐副本拷回池镜像原处，再一道屏障让拷回的字节对后面所有阶段可见（缓冲拷贝之前后端自带全屏障，派发的写对拷贝可见）
static void texel_wb_flush(nvn_gpu_cmd c) {
    for (int k = 0; k < g_ntwb; k++) nvn_gpu_copy_buf(c, g_twb[k].sh, g_twb[k].sh_off, g_twb[k].src, g_twb[k].src_off, g_twb[k].bytes);
    if (g_ntwb) nvn_gpu_barrier(c, NVN_BARRIER_INVALIDATE_SHADER_BIT);
    g_ntwb = 0;
}
// 这一项的视图是本笔临时建的缓冲视图（编码完由调用方释放）
static int texel_tmp(const nvn_gpu_layout_ent *e) { return e->src_kind == NVN_RB_TBUF || (e->src_kind == NVN_RB_IMG && e->cls == NVN_GPU_RES_IMAGE_TBUF); }

// Resolve the exact backing bytes before the pass. The view is temporary: the
// backend retains it at bind, and the caller releases it after encoding.
static int tbuf_prepare(nvn_gpu_cmd c, const nvn_gpu_layout_ent *e, int st,
                        uint8_t dtt, uint8_t dcls, nvn_gpu_view *out, const void *rec) {
    *out = NULL;
    if (e->cls != NVN_GPU_RES_TBUF || e->count != 1 || e->src_reg >= RP_NTEX ||
        e->src_reg2 != UINT16_MAX || e->access != NVN_GPU_ACC_R)
        return skip("tbuf_binding_shape", rec);
    uint64_t h = graphics_tex_handle(st, e->src_reg);
    int id = h ? (int)(h & 0xfffff) : rp_S.tex_base;
    tex_t t; view_t v; int hv = 0;
    if (!rp_tex_snap_by_id(id, &t, &v, &hv)) return skip("tbuf_texture_unresolved", rec);
    if (t.d.target != NVN_TEXTURE_TARGET_BUFFER || (hv && v.set_target && v.target != NVN_TEXTURE_TARGET_BUFFER) ||
        !t.mem || !t.pool || !t.d.width || t.d.levels > 1 || t.d.samples > 1 ||
        (hv && v.set_levels && (v.base_level || v.nlevels > 1)) ||
        (hv && v.set_layers && (v.min_layer || v.nlayers > 1))) return skip("tbuf_texture_shape", rec);
    for (int i = 0; i < 4; i++) {
        unsigned sw = hv && v.set_swizzle ? v.swz[i] : t.set_swz ? (t.swz >> (3 * i) & 7) : (unsigned)(2 + i);
        if (sw != (unsigned)(2 + i)) return skip("tbuf_swizzle_unsupported", rec);
    }
    uint32_t fmt = hv && v.set_format ? v.format : (uint32_t)t.d.format;
    nvn_fmt_info base, view;
    if (!nvn_fmt_info_of((uint32_t)t.d.format, &base) || !nvn_fmt_info_of(fmt, &view) ||
        !base.bytes || base.bw != 1 || base.bh != 1 || base.depth || base.stencil ||
        view.bw != 1 || view.bh != 1 || view.bytes != base.bytes || view.depth || view.stencil)
        return skip("tbuf_format_unsupported", rec);
    unsigned cls = view.kind == NVN_FMT_UINT ? 1u : view.kind == NVN_FMT_SINT ? 2u : 0u;
    if (dtt != NVN_TEXTURE_TARGET_BUFFER + 1 || dcls != cls) return skip("tbuf_format_mismatch", rec);
    // SNORM 纹素缓冲按对应 SINT 建视图：翻译器按「宿主不支持 SNORM 纹素缓冲」翻（DirectProfileCompose supportsSnormBufferTextureFormat=false），
    //   着色器把读到的位当有符号整数、自己乘 1/127（16 位 1/32767）规范化（Ryujinx TexturePass.InsertSnormNormalization，六种格式）；
    //   Ryujinx 宿主同一处把视图换成 SINT（TextureCache.GetCreateInfo）。按 SNORM 建，读回 -1..1 的浮点再按整数位解释成十亿量级，
    //   0100A3501946E000 海湾切线缓冲（R8G8B8A8Snorm）因此法线爆掉、风摆把顶点甩飞（几何爆炸）。数值类核对仍按原格式（着色器声明是浮点）
    switch (fmt) {
    case NVN_FORMAT_R8SN: fmt = NVN_FORMAT_R8I; break;
    case NVN_FORMAT_RG8SN: fmt = NVN_FORMAT_RG8I; break;
    case NVN_FORMAT_RGBA8SN: fmt = NVN_FORMAT_RGBA8I; break;
    case NVN_FORMAT_R16SN: fmt = NVN_FORMAT_R16I; break;
    case NVN_FORMAT_RG16SN: fmt = NVN_FORMAT_RG16I; break;
    case NVN_FORMAT_RGBA16SN: fmt = NVN_FORMAT_RGBA16I; break;
    default: break;
    }
    uint64_t bytes = (uint64_t)t.d.width * base.bytes;
    nvn_gpu_buf buf = NULL; uint64_t off = 0;
    if (!rp_buf_resolve(c, (uint64_t)(uintptr_t)t.mem, bytes, &buf, &off)) return skip("tbuf_buffer_unresolved", rec);
    const char *why = texel_bind(c, buf, off, bytes, base.bytes, fmt, 0, 0, out);
    return why ? skip(why, rec) : 1;
}

// 一个阶段的全部绑定。0 = 有取不到的资源（已记账），这笔不画
// pi：程序里的阶段下标（0 顶点 / 计算，1 片元）；st：NVN 阶段号（回放状态按它取：0 顶点、1 片元、5 计算）
static nvn_gpu_buf g_disp_ind; static uint64_t g_disp_ind_off;
// 本笔绘制在开通道之前解析好的图形阶段存储缓冲（[阶段][布局项]）；只在 rp_draw 里填、在同一笔的发绑定里用
static nvn_gpu_buf g_sb_buf[RP_PROG_STAGES][RP_PROG_ENT_MAX]; static uint64_t g_sb_off[RP_PROG_STAGES][RP_PROG_ENT_MAX];
static uint8_t g_sb_ok[RP_PROG_STAGES][RP_PROG_ENT_MAX];
// 常量缓冲的 GPU 待写回镜像：同存储缓冲，开通道之前解析好，发绑定只消费结果（见 rp_draw 的准备阶段）。
static nvn_gpu_buf g_ub_buf[RP_PROG_STAGES][RP_PROG_ENT_MAX]; static uint64_t g_ub_off[RP_PROG_STAGES][RP_PROG_ENT_MAX];
static uint8_t g_ub_ok[RP_PROG_STAGES][RP_PROG_ENT_MAX];
// 本笔绘制在开通道之前解析好的图形阶段 UBOA 存储缓冲（[阶段][布局项]）：同存储缓冲，发绑定只消费结果
static nvn_gpu_buf g_uboa_buf[RP_PROG_STAGES][RP_PROG_ENT_MAX]; static uint64_t g_uboa_off[RP_PROG_STAGES][RP_PROG_ENT_MAX];
static uint64_t g_uboa_len[RP_PROG_STAGES][RP_PROG_ENT_MAX];
static uint8_t g_uboa_ok[RP_PROG_STAGES][RP_PROG_ENT_MAX];
static const char *g_uboa_why[RP_PROG_STAGES][RP_PROG_ENT_MAX];
enum cbuf_source { CBUF_STAGED, CBUF_MIRROR, CBUF_UNPREPARED, CBUF_UNBINDABLE };

// A completion may land the write between draw preparation and binding. Both
// descriptor binding and hazard tracking must choose the current source.
static enum cbuf_source cbuf_mirror(nvn_gpu_cmd c, int st, unsigned entry,
                                    const p_bind_buf *ub, nvn_gpu_binding *binding) {
    const uint64_t len = cbuf_len(ub);
    if (!rp_buf_gpu_pending(ub->addr, len)) return CBUF_STAGED;
    nvn_gpu_buf buf;
    uint64_t off;
    if (st < RP_PROG_STAGES) {
        // Resolving again inside a graphics pass could end it via rp_xfer_cmd.
        if (entry >= RP_PROG_ENT_MAX || !g_ub_ok[st][entry]) return CBUF_UNPREPARED;
        buf = g_ub_buf[st][entry];
        off = g_ub_off[st][entry];
    } else if (!rp_buf_resolve(c, ub->addr, len, &buf, &off)) {
        return CBUF_UNBINDABLE;  // Preserve the compute binding diagnostic.
    }
    const nvn_gpu_caps *caps = caps_cached();
    const uint64_t align = caps->min_ubo_align ? caps->min_ubo_align : 256;
    if (off & (align - 1)) return CBUF_UNBINDABLE;
    binding->u.b.buf = buf;
    binding->u.b.off = off;
    binding->u.b.len = len;
    return CBUF_MIRROR;
}
// 预解析时对这一槽查过的「GPU 待写回」结论（0 = 没查过、1 = 没有、2 = 有），发绑定时直接用，同一笔同一个常量缓冲不再查第二遍
//   （rp_buf_gpu_pending 每次要换算地址、查池、锁 g_bmu、查哈希、扫区间；两次之间这一笔不会登记新的 GPU 写）。
//   图形阶段只有 rp_draw 一处发绑定、且总在预解析之后；计算派发与顶点转计算版（gfx = 0）没有预解析，照旧现查。
static uint8_t g_ub_pq[RP_PROG_STAGES][RP_PROG_ENT_MAX];
static size_t ent_n(const struct rp_prog *p, int st) { return p->nent[st] < RP_PROG_ENT_MAX ? p->nent[st] : RP_PROG_ENT_MAX; }   // 本程序这一阶段用到的布局项数
// 存储缓冲槽「没有可绑的真实内存」：地址 0，或地址不在任何池里（sb_len 返回 0）。绑 64 KiB 空缓冲、这一笔照画（不是整笔跳过）。
//   「地址有效、长度 0」不在此列：按硬件语义绑到真实内存（见 sb_len）。只管 NVN 存储缓冲槽（SBUFP）；
//   计算阶段把统一缓冲当存储读（UBOP）的没绑仍具名跳过。
static int sb_unmapped(const p_bind_buf *sb) { return !sb_len(sb, 1); }
// Per-draw GPU-populated driver slices. Never retained by the binding cache.
static nvn_gpu_slice g_cold_drv;   // 只在本笔：归约预录和片元绑定共用的 CPU DRV0
static nvn_gpu_slice g_ind_drv[RP_PROG_STAGES];
#define g_ind_drv_ok (R->ind_drv_ok)
static void fill_graphics_drv(nvn_gpu_slice *sl, int st, uint32_t base_instance) {
    for (int r = 0; r < 16; r++) { const p_bind_buf *sb = &rp_S.ssbo[st][r]; if (!sb->addr) continue;
        uint64_t a = sb->addr; uint32_t sz = (uint32_t)sb->size;
        memcpy(sl->cpu + k_drv0_base[st] + 16 * r, &a, 8);
        memcpy(sl->cpu + k_drv0_base[st] + 16 * r + 8, &sz, 4);
    }
    float max_point = 2047.0f;
    memcpy(sl->cpu + 0x610, &max_point, 4); memcpy(sl->cpu + 0x644, &base_instance, 4);
}

// ---------- 间接绘制 base instance 的通道级批量拷（开关 debug.s2a.nvk_binst_hoist：0 逐笔拷；1 批量、每段一次拷贝各带全屏障；2 批量、一次多区域拷贝 + 精确屏障（缺省）；会话打开时读定） ----------
// 间接绘制的 firstInstance 在 GPU 侧的间接记录里，读 c0 + 0x644 的阶段要先把它拷进这一笔自己的驱动段切片。Vulkan 渲染通道里不能拷贝，
//   逐笔拷就是每笔先收通道（8E：每帧收通道 381.7 个里 250 个是它，切出的 0–1 笔通道 190.8 个）。
// 这里改成开通道之前前瞻：从这一笔的记录往后扫命令流，到第一条可能写缓冲 / 结束通道的命令为止，把途经的单条间接绘制各拷一份进各自的切片
//   （每笔每阶段一个独立切片，不共用），之后这一遍里的这些笔直接用拷好的切片，不再为拷贝收通道。CPU 侧的驱动段内容照旧在这一笔发绑定前填
//   （0x644 那个字由排在前面的 GPU 拷贝覆盖：CPU 写在提交之前，拷贝在提交之后执行）。
// 正确性边界（任一不成立就照旧逐笔拷）：
//   ① 前瞻只越过纯状态命令、绘制、换目标和跳转；派发、传输、改缓冲（CPU / GPU）、屏障、清除、计数器、事件、调用子列表、列表尾都停。
//      游戏让一笔图形写对后面的间接读可见只能靠屏障，所以停在屏障就排除了通道内的图形生产者；派发 / 传输本来就先结束通道，也停。
//   ② 前移之后主段里录了写镜像的传输（rp_gpu_wr_gen 变）：间接记录可能已被改，整表作废。
//   ③ 段（rp_seg_serial）或命令缓冲换了：切片是那一段的暂存，作废。
//   ④ 按命令流顺序消费：这一笔必须是表里当前位置之后的某一项，记录里的间接地址、绑定时解析出的镜像位置都要和表里一致，阶段要被表里的掩码盖住。
// 阶段掩码：前瞻时不知道后面每笔的程序，按「这一会话里要拷过的阶段」的并集拷（g_hz_mask）；后面某笔要的阶段不在掩码里就照旧逐笔拷。
int rp_pass_is_open(void) __attribute__((weak));   // 只链 rp_draw.c 的隔离用例可以不给：拿不到通道状态就只在要拷的那一笔前移
const void *rp_draw_stream;
uint64_t rp_gpu_wr_gen;
enum { HZ_MAX = 128, HZ_SCAN = 4096 };
struct hz_ent { const void *rec; uint64_t ind; nvn_gpu_buf buf; uint64_t off; uint8_t indexed, mask, used, carried; nvn_gpu_slice sl[RP_PROG_STAGES]; };
struct hz_tab { struct hz_ent e[HZ_MAX]; int n, cur; nvn_gpu_cmd c; uint64_t seg, wgen; };
static struct hz_tab g_hzt[2]; static int g_hzi;   // 当前表 g_hzt[g_hzi]；重建写进另一张再换
static int g_hz_on = -1; static uint8_t g_hz_mask;
static int hz_mode(int v) { return v <= 0 ? 0 : v == 1 ? 1 : 2; }   // 0 逐笔拷；1 批量、每段一次 nvn_gpu_copy_buf（各带全屏障）；2 批量、一次多区域拷贝 + 只到读它的阶段的屏障（缺省）
static int hz_on(void) { if (g_hz_on < 0) g_hz_on = hz_mode(nvn_plat_flag("nvk_binst_hoist", 2)); return g_hz_on; }
static int hz_live(const struct hz_tab *t, nvn_gpu_cmd c) { return t->n && t->c == c && t->seg == rp_seg_serial() && t->wgen == rp_gpu_wr_gen; }
// 前瞻能越过的命令：只改回放状态、不碰缓冲内容、自己不结束通道（换目标可能结束通道，但不写缓冲：越过它只多拷几笔，见 ④）
static int hz_pass_op(uint32_t op) {
    switch (op) {
        case OP_SET_RT: case OP_VIEWPORTS: case OP_SCISSOR: case OP_DEPTH_RANGE: case OP_BIND_PROGRAM: case OP_BIND_STATE: case OP_BIND_VATTR:
        case OP_BIND_VSTREAM: case OP_BIND_VBUF: case OP_BIND_UBO: case OP_BIND_SSBO: case OP_BIND_TEX: case OP_BIND_SAMP: case OP_STENCIL:
        case OP_POLY_OFFSET: case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: case OP_BLEND_COLOR: case OP_BIND_IMG: case OP_DEPTH_CLAMP:
        case OP_VP_SWIZZLE: case OP_BIND_TEX1: case OP_PRIM_RESTART: case OP_SET_PATCH_SIZE: case OP_ALPHA_REF: case OP_RAST_DISCARD:
        case OP_PUSH_CONST: case OP_PUSH_CONST_PTR: return 1;
        default: return 0;
    }
}
// 从 rec（本笔记录头）往后前瞻，建新表：已在旧表里、还有效的项沿用（不再拷），其余解析间接记录、分切片、录拷贝，最后一道屏障。调用方保证通道已收。
static void hz_build(nvn_gpu_cmd c, const void *rec, uint8_t mask) {
    struct hz_tab *o = &g_hzt[g_hzi], *t = &g_hzt[g_hzi ^ 1];
    t->n = 0; t->cur = 0;
    const uint8_t *p = rec;
    for (int k = 0; k < HZ_SCAN && t->n < HZ_MAX; k++) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7)) break;
        if (h.op == OP_JUMP) { const uint8_t *to; memcpy(&to, p + 8, 8); if (!to) break; p = to; continue; }
        if (h.op == OP_DRAW || h.op == OP_DRAW_IDX) {
            const int ix = h.op == OP_DRAW_IDX; uint64_t ind, mc, tfc = 0;
            if (ix) { p_draw_idx tt; const p_draw_idx *d = draw_idx_rec(p + 8, h.size, &tt); ind = d->ind; mc = d->mdi_cnt; }
            else { p_draw tt; const p_draw *d = draw_rec(p + 8, h.size, &tt); ind = d->ind; mc = d->mdi_cnt; tfc = d->tfc; }
            if (ind && !mc && !tfc) {
                struct hz_ent *e = &t->e[t->n++]; memset(e, 0, sizeof *e); e->rec = p; e->ind = ind; e->indexed = (uint8_t)ix;
            }
        } else if (!hz_pass_op(h.op)) break;
        p += h.size;
    }
    // 先把全部间接记录解析完（脏页同步可能录进主段），再判旧表还能不能沿用、再录拷贝：拷贝之后不能再有同步改这些记录
    static uint64_t ra[HZ_MAX], rl[HZ_MAX], ro[HZ_MAX]; static nvn_gpu_buf rb[HZ_MAX]; static unsigned char rok[HZ_MAX];
    for (int i = 0; i < t->n; i++) { ra[i] = t->e[i].ind; rl[i] = t->e[i].indexed ? 20 : 16; }
    if (t->n) rp_buf_resolve_multi(t->n, ra, rl, rb, ro, rok);   // 一次抢锁解析一批（同顶点流）
    int n = 0;
    for (int i = 0; i < t->n; i++) {
        if (!rok[i] || (ro[i] & 3)) continue;   // 解析不了：这一笔到时自己按原路记未接
        t->e[n] = t->e[i]; t->e[n].buf = rb[i]; t->e[n].off = ro[i]; n++;
    }
    t->n = n;
    const int live = hz_live(o, c);
    int j = live ? o->cur : o->n;
    for (int i = 0; i < t->n; i++) {
        struct hz_ent *e = &t->e[i];
        for (int q = j; q < o->n; q++) {
            const struct hz_ent *f = &o->e[q];
            if (f->rec != e->rec) continue;
            if (f->ind == e->ind && f->indexed == e->indexed && f->buf == e->buf && f->off == e->off && (f->mask & mask) == mask) {
                memcpy(e->sl, f->sl, sizeof e->sl); e->mask = f->mask; e->carried = 1; o->e[q].carried = 1;
            }
            j = q + 1; break;
        }
    }
    uint64_t waste = 0;
    for (int q = 0; q < o->n; q++) if (!o->e[q].used && !o->e[q].carried) waste++;
    if (waste) rp_perf_add(RP_PERF_BINST_WASTE, waste);
    static nvn_gpu_buf_copy cv[HZ_MAX * RP_PROG_STAGES]; uint32_t ncv = 0;
    for (int i = 0; i < t->n; i++) {
        struct hz_ent *e = &t->e[i];
        if (e->carried) { e->carried = 0; continue; }
        int ok = 1;
        for (int st = 0; st < RP_PROG_STAGES && ok; st++) if (mask >> st & 1) {
            if (!alloc_copy(c, DRV0_BYTES, NULL, &e->sl[st])) ok = 0;
        }
        if (!ok) { t->n = i; break; }   // 暂存区满：表截在这里，后面的照旧逐笔
        e->mask = mask;
        for (int st = 0; st < RP_PROG_STAGES; st++) if (mask >> st & 1) {
            cv[ncv++] = (nvn_gpu_buf_copy){e->buf, e->off + (e->indexed ? 16 : 12), e->sl[st].buf, e->sl[st].off + 0x644, 4};
        }
    }
    if (ncv && g_hz_on == 2) nvn_gpu_copy_bufs_uniform(c, cv, ncv, mask);   // 一次多区域拷贝，屏障只到读驱动段的这几个阶段（不发全屏障）
    else if (ncv) {   // 开关 1：每段一次拷贝（后端各带一次全屏障），最后一道同逐笔拷的屏障
        for (uint32_t k = 0; k < ncv; k++) nvn_gpu_copy_buf(c, cv[k].src, cv[k].soff, cv[k].dst, cv[k].doff, cv[k].bytes);
        nvn_gpu_barrier(c, NVN_BARRIER_ORDER_INDIRECT_DATA_BIT | NVN_BARRIER_INVALIDATE_SHADER_BIT);   // 同逐笔拷：传输写对驱动段常量读可见
    }
    for (int q = 0; q < o->n; q++) o->e[q].carried = 0;
    o->n = 0;
    t->c = c; t->seg = rp_seg_serial(); t->wgen = rp_gpu_wr_gen;
    g_hzi ^= 1;
    rp_perf_add(RP_PERF_BINST_SCAN, 1);
}
// 表里有这一笔、仍有效、阶段被盖住：返回它（并把消费位置挪到它后面），否则 NULL
static struct hz_ent *hz_take(nvn_gpu_cmd c, const void *rec, uint64_t ind, int indexed, nvn_gpu_buf buf, uint64_t off, uint8_t need) {
    struct hz_tab *t = &g_hzt[g_hzi];
    if (!hz_live(t, c)) return NULL;
    for (int i = t->cur; i < t->n; i++) {
        struct hz_ent *e = &t->e[i];
        if (e->rec != rec) continue;
        if (e->ind != ind || e->indexed != (uint8_t)indexed || e->buf != buf || e->off != off || (e->mask & need) != need) return NULL;
        t->cur = i + 1; e->used = 1;
        return e;
    }
    return NULL;
}
// 计算写的可见性与 CPU 回写账分开：完成回调落地不等于发布给下一笔 GPU 图形读取。
static struct rp_compute_access g_compute_access;
static nvn_gpu_access_span g_dispatch_access[RP_PROG_ENT_MAX];
static size_t g_ndispatch_access;
static int g_compute_access_on = -1;
static int compute_access_on(void) {
    if (g_compute_access_on < 0) g_compute_access_on = nvn_plat_flag("nvk_cgr", 1) != 0;
    return g_compute_access_on;
}
static int compute_read_buf(nvn_gpu_buf b, uint64_t off, uint64_t bytes) {
    nvn_gpu_access_span span;
    if (!b || !bytes) return 0;
    if (!nvn_gpu_buf_access_span(b, off, bytes, &span)) return -1;
    return rp_access_read(&g_compute_access, &span);
}
static int compute_read_view(nvn_gpu_view v) {
    nvn_gpu_access_span span;
    if (!v) return 0;   // 缺资源交给原来的绑定校验具名拒绝
    if (!nvn_gpu_view_access_span(v, &span)) return -1;
    return rp_access_read(&g_compute_access, &span);
}
// 弱链接[replay]：nvn_gpu_pool_access_view
static int compute_read_pool(nvn_gpu_pool_table table) {
    // Sampled image tables cannot alias a buffer-only write. Avoid walking the table in that case.
    size_t w = 0;
    while (w < g_compute_access.n && !g_compute_access.span[w].aspects) w++;
    if (w == g_compute_access.n) return 0;
    if (!table) return -1;
    // Older backends without view enumeration must publish pending image writes before a pool read.
    if (!nvn_gpu_pool_access_view) return 1;
    nvn_gpu_view v;
    for (uint32_t i = 0; (v = nvn_gpu_pool_access_view(table, i)) != NULL; i++) {
        int hit = compute_read_view(v);
        if (hit) return hit;
    }
    return 0;
}
// 弱链接[replay]：nvn_gpu_shader_write_end
// 弱链接[replay]：rp_post_gpu_write_prefix
// Optional backend reflection for the final compute module. Zero means no proven endpoint.
uint64_t nvn_gpu_shader_write_end(nvn_gpu_shader, unsigned, unsigned, unsigned, uint32_t) __attribute__((weak));
int rp_post_gpu_write_prefix(uint64_t, uint64_t, uint64_t) __attribute__((weak));
// 弱链接[replay]：rp_post_gpu_write_source
int rp_post_gpu_write_source(uint64_t, uint64_t, unsigned) __attribute__((weak));
// 弱链接[replay]：rp_post_gpu_write_ssbo
int rp_post_gpu_write_ssbo(uint64_t, uint64_t, uint64_t, nvn_gpu_buf, uint64_t) __attribute__((weak));
// 首个会话直接派发；退出时只清缓存，以便下个会话使用自己的属性值。
static int g_land_bound = -1;
static int land_bound_on(void) {
    if (g_land_bound < 0) g_land_bound = nvn_plat_flag("nvk_land_bound", 1) != 0;
    return g_land_bound;
}
static uint32_t g_disp_dim[3];   // 这次派发的组数（计算阶段的驱动段 c0 里要有）

// 量一下：计算阶段把统一缓冲当存储读（UBOP）的绑定伸出池尾、被整笔拒掉时，前 8 次记下取证要的东西
//   （真机：4096 字节的池里偏移 2560 处绑 1872 字节，伸出 336 字节，每局 1.4 万～17.5 万次）：
//   池尾之后是不是紧挨着别的池、池里还剩多少 / 绑了多少、哪个程序哪一项、着色器反射给得出的上界。
//   反射里没有读的上界（布局项只有 set / binding / 数量，后端只算可写绑定的写末端 nvn_gpu_shader_write_end），
//   所以读的那一侧只能记游戏声明的 UBO 大小；可写的项顺带记写末端（0 = 未知）。
static void ubop_past_end_note(const struct rp_prog *pg, int pi, uint32_t i, const nvn_gpu_layout_ent *e, uint64_t a, uint64_t l) {
    static unsigned said;
    if (said >= 8) return;
    const uint8_t *pm = NULL; uint64_t ps = 0;
    if (!l || !rp_pool_find(a, 1, &pm, &ps)) return;   // 起点不在任何池里：不是这一类
    const uint64_t rem = ps - (a - (uint64_t)(uintptr_t)pm);
    if (rem >= l) return;
    said++;
    uint64_t wend = 0;
    if ((e->access & NVN_GPU_ACC_W) && nvn_gpu_shader_write_end && g_disp_dim[0]) wend = nvn_gpu_shader_write_end(pg->sh[pi], i, e->set, e->binding, g_disp_dim[0]);
    char d[512];
    snprintf(d, sizeof d, "UBOP 伸出池尾（第 %u 次）：addr=%#llx 绑 %llu（游戏声明的 UBO 大小，反射没有读上界），池 %#llx+%llu 里只剩 %llu，伸出 %llu；池尾之后%s别的池；"
             "程序 %02x%02x%02x%02x%02x%02x%02x%02x 阶段 %d 项 %u（set %u binding %u 槽 c%u %s）写末端 %llu",
             said, (unsigned long long)a, (unsigned long long)l, (unsigned long long)(uintptr_t)pm, (unsigned long long)ps, (unsigned long long)rem, (unsigned long long)(l - rem),
             rp_pool_find(a + rem, 1, NULL, NULL) ? "紧挨着" : "没有",
             pg->identity[0], pg->identity[1], pg->identity[2], pg->identity[3], pg->identity[4], pg->identity[5], pg->identity[6], pg->identity[7],
             pi, i, (unsigned)e->set, (unsigned)e->binding, (unsigned)e->src_reg, (e->access & NVN_GPU_ACC_W) ? "可写" : "只读", (unsigned long long)wend);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", d);
}

// 两个省重开关（缺省开；正式包里 nvn_plat_flag 只返回缺省值）：
//   nvk_bind_fast：同一段里同程序 / 同 base_instance / 参数没变时整组沿用上一笔的绑定，不重建；
//   nvk_drv_memo：驱动段（DRV0 / DRV2）暂存按内容命中，不重复落 2.5 KB / 0.29 KB。
// 每 256 次重读一次，照后端 nvk_desc_memo 的读法。
static int flag_read(const char *name) {
    static struct { const char *n; int v; } f[4]; static int nf, k;
    if (!(++k & 255)) { for (int i = 0; i < nf; i++) f[i].v = -1; }
    for (int i = 0; i < nf; i++) if (!strcmp(f[i].n, name)) { if (f[i].v < 0) f[i].v = nvn_plat_flag(name, 1) != 0; return f[i].v; }
    if (nf < 4) { f[nf].n = name; f[nf].v = nvn_plat_flag(name, 1) != 0; return f[nf++].v; }
    return nvn_plat_flag(name, 1) != 0;
}

// B1 快路的前置检查：这个阶段的布局里有没有「每笔都必须在本笔重做」的项。
//   · 可写存储缓冲：每笔要 rp_post_gpu_write 登记 GPU 写回，跳过就不回写了；
//   · 间接寻址存储缓冲（UBOA）：每笔要读 UBO 里的指针、解析目标范围，内容可能刚变；
//   · 取不到的资源：完整构造会按原来的名字记账并跳过这一笔，快路不能把这一笔画出去。
// A graphics CBUF rebind may also select a different program. Only reuse the
// other bindings after resolving that program and ruling out indirect handles,
// writable storage, pool snapshots and other per-draw resources.
static int ubo_patchable(const struct rp_prog *pg, unsigned st) {
    int has_cbuf = 0;
    for (unsigned i = 0; i < pg->nent[st]; ++i) {
        const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, st)[i];
        if (e->count != 1 || (e->access & NVN_GPU_ACC_W)) return 0;
        switch (e->src_kind) {
        case NVN_RB_CBUF:
            if (e->cls != NVN_GPU_RES_UBO || e->src_reg >= 16) return 0;
            has_cbuf = 1;
            break;
        case NVN_RB_TEX:
            if (e->cls != NVN_GPU_RES_TEX_SAMP || e->src_reg2 != UINT16_MAX) return 0;
            break;
        case NVN_RB_C1: case NVN_RB_DRV0: case NVN_RB_DRV2:
            if (e->cls != NVN_GPU_RES_UBO) return 0;
            break;
        default: return 0;
        }
    }
    return has_cbuf;
}

static int fast_items_ok(const struct rp_rec *R, const struct rp_prog *pg, int pi, int st, const nvn_gpu_view *tv, const nvn_gpu_samp *ts) {
    for (uint32_t i = 0; i < pg->nent[pi]; i++) {
        const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, pi)[i];
        switch (e->src_kind) {
        case NVN_RB_SBUFP: case NVN_RB_UBOP:
            if (e->access & NVN_GPU_ACC_W) return 0;
            if (i >= RP_PROG_ENT_MAX || !g_sb_ok[st][i]) return 0;
            break;
        case NVN_RB_UBOA: case NVN_RB_SBUFQ: return 0;   // 每笔重读指针（UBO 里 / 推常量槽里）
        case NVN_RB_TBUF: return 0;  // 临时缓冲视图每笔重新建并绑定
        case NVN_RB_FBC: return 0;   // 高级混合的目标快照：视图跟着这笔的颜色附件，后端每笔按需重拍快照
        case NVN_RB_TEXP: case NVN_RB_SAMPP: return 0;   // 池快照不在 b[] 里，每笔在普通绑定之后重发 pool_bind
        case NVN_RB_SPILL: return 0;   // 每次派发一片新的溢出缓冲
        case NVN_RB_TEX: case NVN_RB_TEXU: {
            // 这一笔刚解析出来的视图 / 采样器必须与上一组里的逐项相同：视图被轮转重建过就交给完整构造重发。
            const uint32_t cnt = e->count > 1 ? e->count : 1;
            if (e->count > RP_TEXARR_MAX || i >= RP_PROG_ENT_MAX) return 0;
            const uint32_t at = g_lb[pi].bof[i];
            if ((uint64_t)at + cnt > g_lb[pi].n || at >= RP_PROG_ENT_MAX) return 0;
            const nvn_gpu_binding *pb = &g_lb[pi].b[at];
            if (e->count > 1) { for (uint32_t k = 0; k < cnt; k++) if (!g_av[pi][k] || !g_as[pi][k] || pb[k].u.ts.view != g_av[pi][k] || pb[k].u.ts.samp != g_as[pi][k]) return 0; }
            else if (!tv[i] || !ts[i] || pb->u.ts.view != tv[i] || pb->u.ts.samp != ts[i]) return 0;
            break; }
        case NVN_RB_IMG: {
            if (e->cls == NVN_GPU_RES_IMAGE_TBUF) return 0;   // 缓冲视图每笔重新建（且要登记写回），同 TBUF
            if (!tv[i] || i >= RP_PROG_ENT_MAX) return 0;
            const uint32_t at = g_lb[pi].bof[i];
            if ((uint64_t)at + 1 > g_lb[pi].n || at >= RP_PROG_ENT_MAX || g_lb[pi].b[at].u.view != tv[i]) return 0;
            break; }
        default: break;
        }
    }
    return 1;
}

// 这一阶段的布局里有没有 NVN_RB_DRV0：只有它让 base_instance 进这个阶段的内容
//（对照 iOS nvn_mtl.m:16567 的 sh->rf.drv_read[0] 判据；不读驱动段的阶段，首实例变不变都与它无关）。
static int prog_stage_reads_drv0(const struct rp_prog *pg, int pi) {
    for (uint32_t i = 0; i < pg->nent[pi]; i++)
        if (rp_prog_ent(pg, pi)[i].src_kind == NVN_RB_DRV0) return 1;
    return 0;
}
// B2：两个程序在某个图形阶段的绑定布局是否等同（后端按各阶段布局的 set / binding / 类别 / 数量合并管线布局）。
// 等同 = 换管线不用把这个阶段的绑定重立脏；程序本身变了由 g_lb[pi].pg 让 keep 失效，照样完整重建。
static int prog_layout_same(const struct rp_prog *a, const struct rp_prog *b, int st) {
    if (!a || !b || a->nent[st] != b->nent[st]) return 0;
    for (uint32_t i = 0; i < a->nent[st]; i++) {
        const nvn_gpu_layout_ent *x = &rp_prog_ent(a, st)[i], *y = &rp_prog_ent(b, st)[i];
        if (x->set != y->set || x->binding != y->binding || x->cls != y->cls || x->count != y->count) return 0;
    }
    return 1;
}
// 整池数组：开通道前取好的池快照（rp_pool_table），bind_stage_at 在普通绑定之后逐项 nvn_gpu_pool_bind。
//   行 = 图形阶段 0..RP_PROG_STAGES-1，最后一行（RP_PROG_STAGES）是计算阶段（硬件阶段 5，见 pool_row）
static nvn_gpu_pool_table g_ptd[RP_PROG_STAGES + 1][RP_PROG_ENT_MAX];
static int pool_row(int st) { return st == 5 ? RP_PROG_STAGES : st >= 0 && st < RP_PROG_STAGES ? st : -1; }
// 取一项整池数组（NVN_RB_TEXP / SAMPP）的池快照，存进 g_ptd[row][i]；绘制与计算派发共用，行为一致。
//   count = 池长 + 1（表尾 dummy），池长须与编译时一致；返回 NULL = 取到了，否则是具名跳过的原因
static const char *pool_table_resolve(nvn_gpu_cmd c, const struct rp_prog *pg, int pi, uint32_t i, int row) {
    const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, pi)[i];
    const int sp = e->src_kind == NVN_RB_SAMPP;
    const uint32_t pn = e->count ? (uint32_t)e->count - 1 : 0;
    if (row < 0 || i >= RP_PROG_ENT_MAX) return "pool_table_unresolved";
    if (pn != (uint32_t)(sp ? rp_S.samp_pool_n : rp_S.tex_pool_n)) return "pool_length_mismatch";
    const char *why = NULL;
    g_ptd[row][i] = rp_pool_table(c, sp, sp ? rp_S.samp_base : rp_S.tex_base, pn, rp_prog_dtt(pg, pi)[i], rp_prog_dcls(pg, pi)[i], &why);
    return g_ptd[row][i] ? NULL : why ? why : "pool_table_unresolved";
}
static const char *uboa_snapshot(const nvn_gpu_layout_ent *e, int st, uint64_t *target) {
    const p_bind_buf *ub = e->src_reg < 16 ? &rp_S.ubo[st][e->src_reg] : NULL;
    if (!ub || !ub->addr || !ub->size) return "uniform_buffer_unbound";
    if ((uint64_t)e->src_off + 8 > ub->size || e->src_off > UINT64_MAX - ub->addr)
        return "uniform_buffer_indirect_offset_outside";
    if (e->access & NVN_GPU_ACC_W) return "compute_storage_indirect_writable_unknown";
    if (!rp_buf_cpu_snapshot) return "uniform_buffer_not_host_readable";
    const int status = rp_buf_cpu_snapshot(ub->addr + e->src_off, sizeof *target, target);
    if (status > 0) return "uniform_buffer_gpu_pending";
    if (status == -1) return "uniform_buffer_unresolved";
    if (status) return "uniform_buffer_not_host_readable";
    *target = nvn_ga2ca(*target);
    return *target ? NULL : "compute_storage_indirect_null";
}
static int bind_stage_at(struct rp_rec *R, nvn_gpu_cmd c, const struct rp_prog *pg, int pi, int st, uint32_t base_instance,
                         const nvn_gpu_view *tv, const nvn_gpu_samp *ts, const uint64_t *uboa, const void *rec);
static int g_bind_vac; static nvn_gpu_binding g_vac_b[3];   // 顶点存储拆分的计算版这一组（定义与说明见 vac_dispatch）
static int vac_dispatch(nvn_gpu_cmd c, const struct rp_prog *gp, const p_draw *dr, const p_draw_idx *di, const void *rec);
#define g_spill     (R->spill)
#define g_spill_len (R->spill_len)   // 本次派发的共享内存溢出缓冲（rp_dispatch 分配，绑定时用；0 = 没有）
static int g_spill_on = -1, g_spill_said;   // 平台开关 nvk_spill（缺省开；关时 spill 程序的派发报名跳过，真机 A/B 用）；会话内前 64 次 spill 派发各记一行
// NVN2 推常量槽里的存储缓冲（NVN_RB_SBUFQ）：槽 src_reg 内 src_off 处 {8 字节地址, 4 字节大小}（地址同 iOS nvn_mtl.m SBUFQ；
//   大小同 NVN 存储描述符 / SBUFP 口径：0 = 地址所在池的剩余长度）。数据在推送时已拷进 rp_S.push，不碰游戏内存、没有 GPU 待写回的问题。
//   可写的要登记 GPU 写回，大小说不清（0 / 槽内放不下）不猜整池，具名跳过
static const char *sbufq_snapshot(const nvn_gpu_layout_ent *e, int st, uint64_t *target, uint64_t *size) {
    const uint8_t *slot = rp_S.push[st == NVN_GPU_SH_CS][e->src_reg & (NVN2_PUSH_SLOTS - 1)];
    if ((uint64_t)e->src_off + 8 > NVN2_PUSH_BYTES) return "push_storage_offset_outside";
    uint64_t a; uint32_t n = 0;
    memcpy(&a, slot + e->src_off, 8);
    if ((uint64_t)e->src_off + 12 <= NVN2_PUSH_BYTES) memcpy(&n, slot + e->src_off + 8, 4);
    if (!a) return "push_storage_null";
    *target = nvn_ga2ca(a); *size = n;
    if ((e->access & NVN_GPU_ACC_W) && !n) return "push_storage_writable_size_unknown";
    return NULL;
}
static int bind_stage_at(struct rp_rec *R, nvn_gpu_cmd c, const struct rp_prog *pg, int pi, int st, uint32_t base_instance,
                         const nvn_gpu_view *tv, const nvn_gpu_samp *ts, const uint64_t *uboa, const void *rec) {
    nvn_gpu_binding b[RP_PROG_ENT_MAX]; uint32_t n = 0;
    // 图形阶段的这一组：顶点存储拆分的计算版（g_bind_vac）状态也取 st = 0 的槽，但绑在计算管线上，不进图形阶段的沿用 / 预解析缓存（那些按图形程序的布局项编号）
    const int gfx = st < RP_PROG_STAGES && !g_bind_vac;
    int has_tbuf = 0, npool = 0;
    // 沿用上一笔：只限图形两个阶段；存储缓冲（要同步镜像、登记 GPU 写）和贴图（视图会轮转）每笔照取
    int keep = 0;
    {   // 逐条判「整组沿用」能不能成立，并记下失败原因（读数：真机上这一条几乎从不成立，要先看清是被哪一项否掉的）
        int why = -1;
        if (gfx && !g_ind_drv_ok[st] && !(st == NVN_GPU_SH_FS && g_cold_drv.buf) && g_bind_keep[pi] && g_lb[pi].ok) {   // #941：本笔用 GPU 写出的 DRV0 的阶段不能沿用
            if (g_lb[pi].c != c) why = RP_PERF_KEEP_F_CMD;
            else if (g_lb[pi].seg != rp_seg_serial()) why = RP_PERF_KEEP_F_SEG;
            else if (g_lb[pi].gen != rp_cpu_write_gen && !lb_gen_clean(R, pi)) why = RP_PERF_KEEP_F_GEN;
            else if (g_lb[pi].reg_gen != rp_tex_reg_gen()) why = RP_PERF_KEEP_F_REG;
            else if (g_lb[pi].pg != pg) why = RP_PERF_KEEP_F_PG;
            else if (prog_stage_reads_drv0(pg, pi) && g_lb[pi].base_instance != base_instance) why = RP_PERF_KEEP_F_BI;
            else {
                if (g_lb[pi].gen != rp_cpu_write_gen) { g_lb[pi].gen = rp_cpu_write_gen; g_lb[pi].wmark = rp_write_mark(); }   // 内容确认没变：挂到当前代号上
                keep = 1;
            }
        }
        if (keep) rp_perf_add(RP_PERF_KEEP_OK, 1); else if (why >= 0) rp_perf_add(why, 1);
    }
    // B1 快路：上一笔交给后端的这一组就是这一笔要的，不重建 b[]（省掉每笔每阶段的驱动段暂存拷贝与整轮贴图视图取用）。
    // 不能沿用的：可写存储缓冲（每笔要登记 GPU 写回）、间接寻址存储缓冲（每笔要读指针重新解析）、取不到的资源（交给完整构造去记账跳过）。
    // 贴图视图由 fast_items_ok 逐项与本笔刚解析的结果比对：视图被轮转重建过就不走快路。
    // 换管线不再挡沿用：同一程序 ⇒ 同一套绑定布局（后面换管线的分支只对「布局真的变了」的阶段立脏），
    // 描述符组在 Vulkan 里也不随管线对象失效，只有布局不兼容才必须重发。真机上一帧 383 次换管线、程序却没变，
    // 全被这条挡掉了（读数见「分时（绑定）」行）。
    const int patch_ubo = keep && rp_args_ubo[st];
    if (keep && !patch_ubo && flag_read("nvk_bind_fast")) {
        if (fast_items_ok(R, pg, pi, st, tv, ts)) { if (g_pipe_set) rp_perf_add(RP_PERF_KEEP_F_PIPESET, 1); rp_perf_add(RP_PERF_BIND_FAST, 1); return 1; }
        rp_perf_add(RP_PERF_KEEP_F_ITEMS, 1);
    }
    // 空阶段：后端手里本来就是零条时，换程序 / 代号 / 首实例都不用再发一次零条。
    //   上一组非空（n != 0）或不可信（!ok）时仍走完整构造，必须发零条把旧绑定清掉（见绘制循环的注释）。
    if (gfx && pg->nent[pi] == 0 && g_lb[pi].ok && g_lb[pi].n == 0 && g_bind_keep[pi] &&
        g_lb[pi].c == c && g_lb[pi].seg == rp_seg_serial()) {
        rp_perf_add(RP_PERF_BIND_SKIP, 1);
        return 1;
    }
    // 部分沿用：只换了常量缓冲地址（绑定脏），或绑定状态没变、只是回放时改写过部分常量缓冲内容（整组沿用被写代号否掉）的阶段。
    //   写代号对得上或 lb_gen_clean 认定全部区间没被写过 = part_clean，常量缓冲项照旧按地址 / 长度沿用；
    //   否则（wmark 有效时）逐项按区间判：被写过的那几项重取，其余沿用。wmark 为 0（区间记满 / 有存储缓冲或镜像常量缓冲）不走部分沿用。
    const int bpm = gfx ? bind_part_mode() : 0;
    const int part_cand = bpm && !keep && (g_bind_part_dirty[pi] || g_bind_keep[pi]) && !g_ind_drv_ok[st] && !(st == NVN_GPU_SH_FS && g_cold_drv.buf) &&
                          g_lb[pi].ok && g_lb[pi].c == c && g_lb[pi].seg == rp_seg_serial() &&
                          g_lb[pi].reg_gen == rp_tex_reg_gen() && g_lb[pi].pg == pg &&
                          (!prog_stage_reads_drv0(pg, pi) || g_lb[pi].base_instance == base_instance);
    const int part_clean = part_cand && (g_lb[pi].gen == rp_cpu_write_gen || lb_gen_clean(R, pi));
    const int part = part_cand && (part_clean || g_lb[pi].wmark != 0);
    static int btm = -1; static unsigned btk; if (btm < 0 || !(++btk & 255)) btm = nvn_plat_flag("nvk_bind_tm", 0) != 0;
    g_btm = btm;
    const uint64_t btm0 = btm ? dt_now() : 0;
    uint8_t ncr = 0, cr_over = 0; struct { uint64_t addr; uint32_t len; } cr[16];   // 这一组绑的暂存常量缓冲区间（lb_gen_clean 用）
#define CR_NOTE(a_, l_) do { if ((a_) && (l_) && (l_) <= UINT32_MAX && ncr < 16) { cr[ncr].addr = (a_); cr[ncr].len = (uint32_t)(l_); ncr++; } else cr_over = 1; } while (0)
    if (gfx) g_lb[pi].ok = 0;
    for (uint32_t i = 0; i < pg->nent[pi]; i++) {
        const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, pi)[i];
        if (gfx) g_lb[pi].bof[i] = (uint16_t)n;   // 上一组的布局项 → b[] 起始下标（B1 快路逐项比对贴图视图用）
        if (e->src_kind == NVN_RB_TEXP || e->src_kind == NVN_RB_SAMPP) {   // 池快照不占 b[]：普通绑定发完再 pool_bind（见函数末尾）
            const int pr = pool_row(st);
            if (pr < 0 || i >= RP_PROG_ENT_MAX || !g_ptd[pr][i]) return skip("pool_table_unresolved", rec);
            npool++; continue;
        }
        nvn_gpu_binding *o = &b[n]; memset(o, 0, sizeof *o); o->ent = (uint16_t)i; o->cls = e->cls;
        nvn_gpu_slice sl;
        if (keep && !(patch_ubo && e->src_kind == NVN_RB_CBUF) && e->src_kind != NVN_RB_SBUFP && e->src_kind != NVN_RB_UBOA && e->src_kind != NVN_RB_SBUFQ &&
            e->src_kind != NVN_RB_UBOP &&
            e->src_kind != NVN_RB_TEX && e->src_kind != NVN_RB_TEXU && e->src_kind != NVN_RB_IMG && e->src_kind != NVN_RB_TBUF) {
            if (e->src_kind == NVN_RB_CBUF) { const p_bind_buf *ub = &rp_S.ubo[st][e->src_reg]; CR_NOTE(ub->addr, cbuf_len(ub)); }
            *o = g_lb[pi].b[n]; n++; continue;
        }
        const nvn_gpu_binding *chk = NULL; nvn_gpu_binding chk_v; const uint8_t *chk_cpu = NULL; sl.cpu = NULL;
        if (part) {
            int can = e->src_kind == NVN_RB_SUPPORT || e->src_kind == NVN_RB_DRV0 || e->src_kind == NVN_RB_DRV2 || e->src_kind == NVN_RB_C1;
            if (e->src_kind == NVN_RB_CBUF && i < RP_PROG_ENT_MAX && e->src_reg < 16) {
                const p_bind_buf *cb = &rp_S.ubo[st][e->src_reg];
                can = g_lb[pi].ub_staged[i] && g_ub_pq[st][i] == 1 && g_lb[pi].ub_a[i] == cb->addr && g_lb[pi].ub_s[i] == cb->size &&
                      (part_clean || !rp_write_touched(g_lb[pi].wmark, cb->addr, (uint32_t)cbuf_len(cb)));
            }
            if (can && n < g_lb[pi].n && g_lb[pi].b[n].ent == (uint16_t)i && g_lb[pi].b[n].cls == e->cls) {
                if (bpm != 2) {
                    if (e->src_kind == NVN_RB_CBUF) { const p_bind_buf *ub = &rp_S.ubo[st][e->src_reg]; CR_NOTE(ub->addr, cbuf_len(ub)); }
                    *o = g_lb[pi].b[n]; n++; __atomic_fetch_add(&g_bp[0], 1, __ATOMIC_RELAXED); continue;
                }
                chk_v = g_lb[pi].b[n]; chk = &chk_v; chk_cpu = g_lb[pi].cpu[i];
            }
        }
        switch (e->src_kind) {
            case NVN_RB_SBUFP: case NVN_RB_UBOP: { cr_over = 1;   // 存储缓冲：取地址、绑池镜像里的那一段；可写的登记一次 GPU 写（完成后回写游戏内存）。两种来源只差在哪张表给地址：
                // SBUFP 按 NVN 存储缓冲槽（rp_S.ssbo）；UBOP 按计算阶段的用户 UBO 槽（rp_S.ubo；反射映射 NVK_STORAGE_UBO_PTR），段的范围就是这个 UBO 绑定的地址与大小
                const p_bind_buf *sb = e->src_reg < 16 ? (e->src_kind == NVN_RB_UBOP ? &rp_S.ubo[st][e->src_reg] : &rp_S.ssbo[st][e->src_reg]) : NULL;
                if (sb && e->src_kind == NVN_RB_SBUFP && sb_unmapped(sb)) {   // 没有可绑真实内存的存储缓冲槽：绑 64 KiB 空缓冲、照画（见 sb_unmapped）
                    o->u.b.buf = rp_buf_for_null_storage();
                    if (!o->u.b.buf) return skip("storage_buffer_empty_failed", rec);
                    o->u.b.off = 0; o->u.b.len = 0x10000; break;
                }
                const int sbufp = e->src_kind == NVN_RB_SBUFP;
                if (!sb || !sb_len(sb, sbufp)) return skip("storage_buffer_unbound", rec);
                const uint64_t blen = sb_len(sb, sbufp);   // 「地址有效、长度 0」的槽是池剩余长度（见 sb_len）
                uint64_t wa, wl; const int clamped = sb_window(sb, sbufp, &wa, &wl);
                nvn_gpu_buf gb; uint64_t go;
                if (gfx && i < RP_PROG_ENT_MAX && g_sb_ok[st][i]) { gb = g_sb_buf[st][i]; go = g_sb_off[st][i]; }   // 开通道前已按同一窗口同步（见 rp_draw 开头）
                else if (!rp_buf_resolve(c, wa, wl, &gb, &go)) {
                    if (!sbufp) ubop_past_end_note(pg, pi, i, e, wa, wl);
                    return skip("storage_buffer_unresolved", rec);
                }
                // 镜像偏移必须对齐；UBOP 着色器按原基址取数，不能通过移动窗口补救。
                const uint32_t al = caps_cached()->min_ssbo_align;
                if (al > 1 && (go & (al - 1))) return skip("storage_buffer_offset_unaligned", rec);
                if (clamped & 1) nvn_unimpl("draw", "storage_buffer_window_clamped", rec);   // 超出 maxStorageBufferRange 的部分着色器访问不到：照画，具名记账
                if (clamped & 2) nvn_unimpl("draw", "storage_buffer_past_pool_end_clamped", rec);   // 伸出池尾的部分没有存储：照画，具名记账
                // 回写只登记游戏绑定的那一段（窗口前补的余数字节不是这个缓冲的，回写会盖掉相邻内容）
                if (e->access & NVN_GPU_ACC_W) { const uint64_t reach = wa + wl - sb->addr;   // 窗口里属于这个缓冲的长度（余数 < 对齐 ≤ 256，上限 ≥ 128 MiB，不会为负）
                    const uint64_t bytes = reach < blen ? reach : blen;
                    uint64_t copy_bytes = bytes;
                    if (st == 5 && sbufp && !g_disp_ind && g_disp_dim[0] &&
                        g_disp_dim[1] && g_disp_dim[2] && land_bound_on() && nvn_gpu_shader_write_end && rp_post_gpu_write_prefix) {
                        uint64_t end = nvn_gpu_shader_write_end(pg->sh[pi], i, e->set, e->binding, g_disp_dim[0]);
                        uint64_t padding = sb->addr - wa;
                        if (end > padding && end - padding < bytes) copy_bytes = end - padding;
                    }
                    const uint64_t padding = sb->addr - wa;
                    if (copy_bytes < bytes) { rp_perf_add(RP_PERF_LAND_PREFIX_N, 1); rp_perf_add(RP_PERF_LAND_PREFIX_SAVED, bytes - copy_bytes); }
                    if (st == NVN_GPU_SH_CS && copy_bytes <= UINT32_MAX && padding <= UINT32_MAX && rp_post_gpu_write_ssbo) {
                        if (rp_post_gpu_write_ssbo(sb->addr, bytes, copy_bytes, gb, go + padding)) {
                            o->u.b.land_skip = (uint32_t)padding;
                            o->u.b.land_bytes = (uint32_t)copy_bytes;
                        }
                    } else if (copy_bytes < bytes) rp_post_gpu_write_prefix(sb->addr, bytes, copy_bytes);
                    else if (rp_post_gpu_write_source)
                        rp_post_gpu_write_source(sb->addr, bytes, st == NVN_GPU_SH_CS ? NVN_GPU_LAND_CS_SSBO : NVN_GPU_LAND_OTHER);
                    else rp_post_gpu_write(sb->addr, bytes); }
                o->u.b.buf = gb; o->u.b.off = go; o->u.b.len = wl; break; }
            case NVN_RB_UBOA: case NVN_RB_SBUFQ: { cr_over = 1;   // 计算存储缓冲来自「用户 UBO 槽 r 内 src_off 处的 8 字节 guest 裸指针」（map 3，NVK_STORAGE_UBO_ADDRESS）；
                // SBUFQ 同形，指针与大小在 NVN2 推常量槽里（sbufq_snapshot）。图形阶段：开通道之前已解析（见 rp_draw 准备阶段），这里不解析、不再同步池页；计算派发走 uboa 快照。
                const int q = e->src_kind == NVN_RB_SBUFQ; uint64_t qa = 0, qn = 0;
                if (q) { const char *why = sbufq_snapshot(e, st, &qa, &qn); if (why) return skip(why, rec); }
                if (uboa) {
                    const uint64_t target = q ? qa : uboa[i];
                    nvn_gpu_buf gb; uint64_t go;
                    const uint8_t *pmem = NULL; uint64_t psz = 0;
                    if (!rp_pool_find(target, 1, &pmem, &psz)) return skip("storage_buffer_outside_pools", rec);
                    uint64_t extent = psz - (target - (uint64_t)(uintptr_t)pmem);
                    { nvn_gpu_caps cp; nvn_gpu_caps_get(&cp);   // 本函数作用域里没有外层 caps：这里自己取一次
                      if (cp.max_ssbo_range && extent > cp.max_ssbo_range) extent = cp.max_ssbo_range; }
                    if (qn && qn < extent) extent = qn;   // SBUFQ：描述符给了大小就只绑这一段
                    if (!extent) return skip("storage_buffer_indirect_empty", rec);
                    if (!rp_buf_resolve(c, target, extent, &gb, &go)) return skip("storage_buffer_unresolved", rec);
                    const uint32_t al = caps_cached()->min_ssbo_align;
                    if (al > 1 && (go & (al - 1))) return skip("storage_buffer_offset_unaligned", rec);
                    o->u.b.buf = gb; o->u.b.off = go; o->u.b.len = extent;
                } else {
                    if (st >= RP_PROG_STAGES || i >= RP_PROG_ENT_MAX || !g_uboa_ok[st][i])
                        return skip(g_uboa_why[st][i] ? g_uboa_why[st][i] : "storage_buffer_unresolved", rec);
                    o->u.b.buf = g_uboa_buf[st][i]; o->u.b.off = g_uboa_off[st][i]; o->u.b.len = g_uboa_len[st][i];
                }
                // SBUFQ 可写：登记 GPU 写回（游戏的这一段，同 SBUFP 的通用登记；UBOA 可写在快照里就具名拒了）
                if (q && (e->access & NVN_GPU_ACC_W)) {
                    if (rp_post_gpu_write_source) rp_post_gpu_write_source(qa, o->u.b.len, st == NVN_GPU_SH_CS ? NVN_GPU_LAND_CS_SSBO : NVN_GPU_LAND_OTHER);
                    else rp_post_gpu_write(qa, o->u.b.len);
                }
                break; }
            case NVN_RB_SUPPORT: {
                uint32_t flags = (rp_depth_zero() ? 0u : 1u) | 2u;   // 位 0：深度 −1..1；位 1：base vertex / instance 取内建（后端基线要求 shaderDrawParameters）
                // 内部分辨率（rp_rscale.h）：缩放的通道里 render_scale[0] / render_scale_y[0] = 通道比例，片元坐标除以它回到游戏坐标（编译端 Ryujinx
                //   InstEmitAttribute 对 FragCoord.xy 一律这样除）。取图倍率 render_scale[1..] 照旧 1：这边没有「哪个倍率槽对哪张贴图」的表，
                //   被取纹素 / 查尺寸的缩放图在开通道前就退回原尺寸了（rs_pre_draw）。计算阶段不在通道里，恒为 1
                const float rsc = st == 5 || !rp_rs_on() ? 1.0f : rp_pass_rscale();
                uint64_t tsm[2] = {0, 0}; float tsv = 1.0f;   // 取图倍率：倍率表精确的项按所绑贴图的存储比例写（rs_tex_scales）；关着时恒为空
                if (rp_rs_on()) (void)rs_tex_scales(pg, st, tsm, &tsv);
                // 这块内容只取决于长度、这两位与比例：同一次提交的同一段里填过一份就接着用（每笔每阶段新建一份 2.6 KB 是回放里的固定开销）
                static struct { nvn_gpu_cmd c; uint64_t sub; uint32_t bytes, flags; float rs, tsv; uint64_t tsm[2]; nvn_gpu_slice sl; } sup[4]; static int sup_next;
                { int hit = -1; uint64_t sub = rp_seg_serial();
                  for (int k = 0; k < 4; k++) if (sup[k].c == c && sup[k].sub == sub && sup[k].bytes == pg->support_bytes && sup[k].flags == flags && sup[k].rs == rsc && sup[k].tsv == tsv && sup[k].tsm[0] == tsm[0] && sup[k].tsm[1] == tsm[1]) hit = k;
                  if (hit >= 0) { o->u.b.buf = sup[hit].sl.buf; o->u.b.off = sup[hit].sl.off; o->u.b.len = pg->support_bytes; break; } }
                if (!alloc_copy(c, pg->support_bytes, NULL, &sl)) return skip("arena_alloc_failed", rec);
                if (SB_S2A_FLAGS + 4 <= pg->support_bytes) memcpy(sl.cpu + SB_S2A_FLAGS, &flags, 4);
                float one = 1.0f;
                if (SB_S2A_POINT + 4 <= pg->support_bytes) memcpy(sl.cpu + SB_S2A_POINT, &one, 4);
                for (uint32_t k = 0; k < SB_RENDER_SCALE_COUNT; k++) {
                    const float *v = !k ? &rsc : (tsm[k >> 6] >> (k & 63) & 1) ? &tsv : &one;   // 第 0 项是片元坐标倍率（通道比例），其余是取图倍率
                    if (SB_RENDER_SCALE + k * 16 + 4 <= pg->support_bytes) memcpy(sl.cpu + SB_RENDER_SCALE + k * 16, v, 4);
                    if (SB_RENDER_SCALE_Y + k * 16 + 4 <= pg->support_bytes) memcpy(sl.cpu + SB_RENDER_SCALE_Y + k * 16, v, 4);
                }
                sup[sup_next].c = c; sup[sup_next].sub = rp_seg_serial(); sup[sup_next].bytes = pg->support_bytes; sup[sup_next].flags = flags; sup[sup_next].rs = rsc; sup[sup_next].tsv = tsv; sup[sup_next].tsm[0] = tsm[0]; sup[sup_next].tsm[1] = tsm[1]; sup[sup_next].sl = sl; sup_next = (sup_next + 1) & 3;
                o->u.b.buf = sl.buf; o->u.b.off = sl.off; o->u.b.len = pg->support_bytes; break; }
            case NVN_RB_DRV0: {
                if (st == NVN_GPU_SH_FS && g_cold_drv.buf) {
                    o->u.b.buf = g_cold_drv.buf;
                    o->u.b.off = g_cold_drv.off;
                    o->u.b.len = DRV0_BYTES;
                    break;
                }
                if (gfx && g_ind_drv_ok[st]) {   // #941：间接绘制的 DRV0 由 GPU 写出，直接用那一片，不走内容缓存
                    o->u.b.buf = g_ind_drv[st].buf; o->u.b.off = g_ind_drv[st].off; o->u.b.len = DRV0_BYTES; break;
                }
                const uint64_t drv0_t0 = btm ? dt_now() : 0;
                drv0_key k; memset(&k, 0, sizeof k);
                k.c = c; k.seg = rp_seg_serial(); k.st = (uint32_t)st; k.base_instance = base_instance;
                for (int r = 0; r < 16; r++) { k.sb[r][0] = rp_S.ssbo[st][r].addr; k.sb[r][1] = rp_S.ssbo[st][r].size; }
                int cacheable = 1;
                if (st == 5) {   // 计算阶段的驱动段（nvn_mtl.m @9897）：0x200 派发组数，0x210 + 16r 常量缓冲表，0x310 + 16r 存储缓冲表（各项：地址 64 位、长度 32 位）
                    if (g_disp_ind) cacheable = 0;   // 间接派发：0x200 是从缓冲里拷过来的，不能复用旧内容
                    else { k.has_ub = 1;
                        for (int r = 0; r < 16; r++) { k.ub[r][0] = rp_S.ubo[5][r].addr; k.ub[r][1] = rp_S.ubo[5][r].size; }
                        memcpy(k.dim, g_disp_dim, sizeof k.dim); }
                }
                if (cacheable && flag_read("nvk_drv_memo") && drv0_lookup(&k, &sl)) {   // 同一段里内容相同：复用上次那片
                    rp_perf_add(RP_PERF_BIND_SLICE_HIT, 1);
                    o->u.b.buf = sl.buf; o->u.b.off = sl.off; o->u.b.len = DRV0_BYTES; break;
                }
                if (!alloc_copy(c, DRV0_BYTES, NULL, &sl)) return skip("arena_alloc_failed", rec);
                if (st == 5) {
                    memcpy(sl.cpu + 0x200, g_disp_dim, 12);
                    if (g_disp_ind) nvn_gpu_copy_buf(c, g_disp_ind, g_disp_ind_off, sl.buf, sl.off + 0x200, 12);
                    for (int r = 0; r < 16; r++) { uint64_t a = rp_S.ubo[5][r].addr; uint32_t sz = (uint32_t)rp_S.ubo[5][r].size; memcpy(sl.cpu + 0x210 + 16 * r, &a, 8); memcpy(sl.cpu + 0x210 + 16 * r + 8, &sz, 4); }
                    for (int r = 0; r < 16; r++) { uint64_t a = rp_S.ssbo[5][r].addr; uint32_t sz = (uint32_t)rp_S.ssbo[5][r].size; memcpy(sl.cpu + 0x310 + 16 * r, &a, 8); memcpy(sl.cpu + 0x310 + 16 * r + 8, &sz, 4); }
                } else {
                    for (int r = 0; r < 16; r++) { const p_bind_buf *sb = &rp_S.ssbo[st][r]; if (!sb->addr) continue;
                        uint64_t a = sb->addr; uint32_t sz = (uint32_t)sb->size; memcpy(sl.cpu + k_drv0_base[st] + 16 * r, &a, 8); memcpy(sl.cpu + k_drv0_base[st] + 16 * r + 8, &sz, 4); }
                    float max_point = 2047.0f; memcpy(sl.cpu + 0x610, &max_point, 4); memcpy(sl.cpu + 0x644, &base_instance, 4);
                }
                if (cacheable && flag_read("nvk_drv_memo")) drv0_store(&k, &sl);
                o->u.b.buf = sl.buf; o->u.b.off = sl.off; o->u.b.len = DRV0_BYTES; if (btm) g_bt[3] += dt_now() - drv0_t0; break; }
            case NVN_RB_DRV2: {   // 着色器把驱动句柄表 c2 当常量缓冲读：按完整驱动表填（同 iOS nvn_mtl.m DRV2，C2_TEX / C2_IMG / C2_SEPTEX / C2_SAMP）
                //   每项 8 字节、句柄在低 4 字节：组合槽 r 在 0x20 + 8r（r ≥ 32 与图像表同址，只在绑了该组合槽、且同址的图像槽没绑时写，同 iOS「Hades II」那条）；
                //   图像槽 r 在 0x120 + 8r；分离贴图槽 r 在 0x168 + 8r；分离采样器槽 r 在 0x568 + 8r（采样器号 << 20）。整段 0xA00，其余为 0
                enum { DRV2_BYTES = 0xA00, C2_TEX = 0x20, C2_IMG = 0x120, C2_SEPTEX = 0x168, C2_SAMP = 0x568 };
                drv2_key k; memset(&k, 0, sizeof k); k.c = c; k.seg = rp_seg_serial(); k.st = (uint32_t)st;
                for (int r = 0; r < 41; r++) k.h[r] = rp_S.tex[st][r];
                for (int r = 0; r < 8; r++) k.img[r] = rp_S.img[st][r];
                for (int r = 0; r < 128; r++) { k.sep[r] = rp_S.tex[st][128 + r]; k.samp[r] = rp_S.samp[st][r]; }
                if (flag_read("nvk_drv_memo") && drv2_lookup(&k, &sl)) {
                    rp_perf_add(RP_PERF_BIND_SLICE_HIT, 1);
                    o->u.b.buf = sl.buf; o->u.b.off = sl.off; o->u.b.len = DRV2_BYTES; break;
                }
                if (!alloc_copy(c, DRV2_BYTES, NULL, &sl)) return skip("arena_alloc_failed", rec);
                for (int r = 0; r < 8; r++) { uint32_t v = (uint32_t)k.img[r]; memcpy(sl.cpu + C2_IMG + 8 * r, &v, 4); }
                for (int r = 0; r < 41; r++) {
                    if (r >= 32 && (!k.h[r] || (r - 32 < 8 && k.img[r - 32]))) continue;
                    uint32_t v = (uint32_t)k.h[r]; memcpy(sl.cpu + C2_TEX + 8 * r, &v, 4);
                }
                for (int r = 0; r < 128; r++) { uint32_t v = (uint32_t)k.sep[r]; memcpy(sl.cpu + C2_SEPTEX + 8 * r, &v, 4); }
                for (int r = 0; r < 128; r++) { uint32_t v = (uint32_t)k.samp[r]; memcpy(sl.cpu + C2_SAMP + 8 * r, &v, 4); }
                if (flag_read("nvk_drv_memo")) drv2_store(&k, &sl);
                o->u.b.buf = sl.buf; o->u.b.off = sl.off; o->u.b.len = DRV2_BYTES; break; }
            case NVN_RB_C1: {
                if (!(pg->c1_ok >> pi & 1)) return skip("c1_segment_not_captured", rec);
                rp_perf_add(RP_PERF_UBO_C1_N, 1);
                // 程序自带常量段整段绑（内容恒定，段内一直有效）。只绑前 0x100 字节时，着色器读后段全得 0（八方旅人调色 LUT 读到第 2304 字节 → 场景整幅黑）。
                //   长度按 16 字节补齐（std140 vec4 数组）；补齐部分是暂存区里的 0，着色器读到的与「越界读 0」一致。
                const uint32_t c1n = (pg->c1_len[pi] + 15u) & ~15u;
                { const nvn_gpu_caps *cp = caps_cached(); if (cp->max_ubo_range && c1n > cp->max_ubo_range) return skip("c1_segment_over_ubo_range", rec); }
                if (!c1_slab_get(pg, pi, pg->c1[pi], pg->c1_len[pi], c1n, &sl)) { if (!slc_get_x(c, (uint64_t)(uintptr_t)pg ^ (uint64_t)(pi + 1) << 60, c1n, pg->c1[pi], &sl, 1)) return skip("arena_alloc_failed", rec); }
                o->u.b.buf = sl.buf; o->u.b.off = sl.off; o->u.b.len = c1n; break; }
            case NVN_RB_PUSH: {   // NVN2 推常量槽 src_reg（常量库 c[24 + k]）：本笔之前最后推进来的 256 字节（rp_state.c OP_PUSH_CONST / _PTR 拷进 rp_S.push）。
                //   同 iOS nvn_mtl.m push_gpu：从没推过的槽读 0；切片按推送序号 push_ver（全局递增，0 = 没推过）去重，同一段里没再推过的槽每笔绑同一片。
                //   内容在推送时已拷进回放状态、不随游戏内存变，按 stable 片处理（不看写代号）；键的最高字节 0x01 与常量缓冲的地址键分开
                const int pc = st == 5; const unsigned k = e->src_reg & (NVN2_PUSH_SLOTS - 1);
                if (!slc_get_x(c, 0x0100000000000000ull | (uint64_t)pc << 55 | rp_S.push_ver[pc][k], NVN2_PUSH_BYTES, rp_S.push[pc][k], &sl, 1))
                    return skip("arena_alloc_failed", rec);
                o->u.b.buf = sl.buf; o->u.b.off = sl.off; o->u.b.len = NVN2_PUSH_BYTES; break; }
            case NVN_RB_CBUF: {
                const uint64_t cbuf_t0 = btm ? dt_now() : 0;
                const p_bind_buf *ub = &rp_S.ubo[st][e->src_reg];
                if (gfx && i < RP_PROG_ENT_MAX) g_lb[pi].ub_staged[i] = 0;
                if (!ub->addr || !ub->size) return skip("uniform_buffer_unbound", rec);
                // 用户常量缓冲声明为 64 KiB（MAX_UNIFORM_BUFFER_SIZE、Ryujinx ConstantBufferSize）。
                const uint64_t len = cbuf_len(ub);   // 与准备阶段同一个有效长度
                const nvn_gpu_caps *cp = caps_cached();
                // 设备范围不能作为裁剪上限，否则着色器仍可能访问被截掉的字节。
                // 在交给后端前具名跳过此笔，避免后端的范围错误使整段作废。
                if (cp->max_ubo_range && len > cp->max_ubo_range) return skip("uniform_buffer_exceeds_device_range", rec);
                if (!rp_pool_find(ub->addr, len, NULL, NULL)) return skip("uniform_buffer_outside_pools", rec);
                rp_perf_add(RP_PERF_UBO_N, 1); rp_perf_add(RP_PERF_UBO_KB, len >> 10);
                const enum cbuf_source source = cbuf_mirror(c, st, i, ub, o);
                if (source == CBUF_MIRROR) {
                    cr_over = 1;
                    rp_perf_add(RP_PERF_UBO_MIRROR_N, 1);
                    if (btm) g_bt[4] += dt_now() - cbuf_t0;
                    break;
                }
                if (source == CBUF_UNPREPARED) nvn_unimpl("draw", "uniform_gpu_pending_unprepared", rec);
                if (source != CBUF_STAGED) nvn_unimpl("draw", "uniform_gpu_pending_unaligned", rec);
                CR_NOTE(ub->addr, len);
                // 暂存编码时看到的内容，按序的 OP_UPDATE_UB 之后会取新值。
                if (gfx && i < RP_PROG_ENT_MAX) { g_lb[pi].ub_a[i] = ub->addr; g_lb[pi].ub_s[i] = ub->size; g_lb[pi].ub_staged[i] = 1; }
                if (!slc_get(c, ub->addr, len, (const void *)(uintptr_t)ub->addr, &sl)) return skip("arena_alloc_failed", rec);
                o->u.b.buf = sl.buf; o->u.b.off = sl.off; o->u.b.len = len; if (btm) g_bt[4] += dt_now() - cbuf_t0; break; }
            case NVN_RB_VAC:   // 顶点存储拆分的保留位：vac_dispatch 按这一笔现填（0 vb_info / 1 vertex_output / 2 索引缓冲纹理）
                if (!g_bind_vac || e->src_reg >= 3 || g_vac_b[e->src_reg].cls != e->cls) return skip("vertex_compute_reserved_unprepared", rec);
                *o = g_vac_b[e->src_reg]; o->ent = (uint16_t)i; break;
            case NVN_RB_SPILL:   // 共享内存溢出缓冲：rp_dispatch 按这次的组数分好的那一片
                if (st != 5 || !g_spill_len) return skip("compute_spill_unallocated", rec);
                o->u.b.buf = g_spill.buf; o->u.b.off = g_spill.off; o->u.b.len = g_spill_len; break;
            case NVN_RB_IMG: {
                if ((e->cls != NVN_GPU_RES_IMAGE && e->cls != NVN_GPU_RES_IMAGE_TBUF) || e->count > 1) return skip(st == 5 ? "compute_image_shape" : "graphics_image_shape", rec);
                if (!tv[i]) return skip(st == 5 ? "compute_image_unresolved" : "graphics_image_unresolved", rec);
                if (e->cls == NVN_GPU_RES_IMAGE_TBUF) has_tbuf = 1;   // 本笔临时建的缓冲视图：这一组不留作下一笔沿用
                o->u.view = tv[i]; break; }
            case NVN_RB_FBC:   // 高级混合的目标快照：当前颜色附件 0 的视图（后端反馈快照在画前拷成「本笔之前」的内容）
                if (!tv[i] || !ts[i]) return skip("advanced_blend_target_unresolved", rec);
                o->u.ts.view = tv[i]; o->u.ts.samp = ts[i]; break;
            case NVN_RB_TBUF: {
                if (e->cls != NVN_GPU_RES_TBUF || !tv[i]) return skip("tbuf_view_unresolved", rec);
                has_tbuf = 1; o->u.view = tv[i]; break; }
            case NVN_RB_TEX: case NVN_RB_TEXU: {
                if (e->count > 1) {   // 贴图数组：逐项绑（视图与采样器已在开通道前取好，放在 g_av / g_as）
                    if (n + e->count > RP_PROG_ENT_MAX) return skip("too_many_bindings", rec);
                    for (uint32_t k = 0; k < e->count; k++) {
                        if (!g_av[pi][k]) return skip("texture_slot_unresolved", rec);
                        if (!g_as[pi][k]) return skip("sampler_slot_unresolved", rec);
                        nvn_gpu_binding *ok = &b[n + k]; memset(ok, 0, sizeof *ok); ok->ent = (uint16_t)i; ok->cls = e->cls; ok->elem = k;
                        ok->u.ts.view = g_av[pi][k]; ok->u.ts.samp = g_as[pi][k];
                    }
                    n += e->count - 1;   // 循环末尾再加 1
                    break;
                }
                if (!tv[i]) return skip("texture_slot_unresolved", rec);
                if (!ts[i]) return skip("sampler_slot_unresolved", rec);
                o->u.ts.view = tv[i]; o->u.ts.samp = ts[i]; break; }
            default: return skip("binding_source_unknown", rec);
        }
        if (part) __atomic_fetch_add(&g_bp[chk ? 2 : 1], 1, __ATOMIC_RELAXED);
        if (chk && memcmp(chk, o, sizeof *o)) {   // 片不同（暂存表的格被顶掉，另落了一份）不算不等，比内容；内容也不同才算
            int bad = chk->ent != o->ent || chk->cls != o->cls || chk->u.b.len != o->u.b.len || !chk_cpu || !sl.cpu;
            if (!bad) { if (e->src_kind == NVN_RB_CBUF && e->src_reg < 16) rp_ub_fill_fence(rp_S.ubo[st][e->src_reg].addr, chk->u.b.len); bad = memcmp(chk_cpu, sl.cpu, (size_t)chk->u.b.len) != 0; }
            if (bad) __atomic_fetch_add(&g_bp[3], 1, __ATOMIC_RELAXED);
        }
        if (gfx && i < RP_PROG_ENT_MAX) g_lb[pi].cpu[i] = sl.cpu;
        n++;
    }
    if (st == 5 && compute_access_on()) {
        for (uint32_t i = 0; i < n; i++) {
            if (!(rp_prog_ent(pg, pi)[b[i].ent].access & NVN_GPU_ACC_W)) continue;
            nvn_gpu_access_span span; int ok = 0;
            if (b[i].cls == NVN_GPU_RES_SSBO) ok = nvn_gpu_buf_access_span(b[i].u.b.buf, b[i].u.b.off, b[i].u.b.len, &span);
            else if (b[i].cls == NVN_GPU_RES_IMAGE || b[i].cls == NVN_GPU_RES_IMAGE_TBUF) ok = nvn_gpu_view_access_span(b[i].u.view, &span);
            if (!ok || g_ndispatch_access == RP_PROG_ENT_MAX) return skip("compute_write_span_unresolved", rec);
            g_dispatch_access[g_ndispatch_access++] = span;
        }
        // 编码派发前保证记账空间；分配失败必须拒绝，不能执行一笔此后无法追踪的写。
        if (!rp_access_reserve(&g_compute_access, g_ndispatch_access)) return skip("compute_write_tracking_alloc_failed", rec);
    }
    if (gfx) {
        // 和上一笔逐项相同、管线也没重设：后端手里的就是这一组，不用再发
        const int same = keep && !has_tbuf && !npool && g_lb[pi].n == n && !memcmp(g_lb[pi].b, b, (size_t)n * sizeof *b);
        g_lb[pi].c = c; g_lb[pi].seg = rp_seg_serial(); g_lb[pi].gen = rp_cpu_write_gen; g_lb[pi].reg_gen = rp_tex_reg_gen();
        g_lb[pi].wmark = cr_over ? 0 : rp_write_mark(); g_lb[pi].ncbuf_r = ncr; g_lb[pi].cbuf_r_over = cr_over; if (ncr) memcpy(g_lb[pi].cbuf_r, cr, (size_t)ncr * sizeof cr[0]);
        g_lb[pi].pg = pg; g_lb[pi].base_instance = base_instance; g_lb[pi].n = n; g_lb[pi].ok = !has_tbuf && !g_ind_drv_ok[st];   // #941：用 GPU 写出 DRV0 的这一组不留作下一笔沿用；纹素缓冲视图是本笔临时建的，也不留
        if (same) { rp_perf_add(RP_PERF_BIND_SKIP, 1); return 1; }
        memcpy(g_lb[pi].b, b, (size_t)n * sizeof *b);
    }
#undef CR_NOTE
    const nvn_gpu_stage gst = st == 5 || g_bind_vac ? NVN_GPU_SH_CS : (nvn_gpu_stage)st;   // 普通绑定与池表绑定同一阶段
    { const uint64_t bb = btm ? dt_now() : 0;
      nvn_gpu_bind(c, gst, b, n);
      if (btm) { const uint64_t be = dt_now(); g_bt[1] += be - bb; g_bt[2]++; g_bt[0] += be - btm0; } }
    if (npool) {   // 整池数组：后端按布局项把整张池表绑上（快照由后端引用到命令段完成）
        for (uint32_t i = 0; i < pg->nent[pi]; i++) {
            const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, pi)[i];
            if (e->src_kind != NVN_RB_TEXP && e->src_kind != NVN_RB_SAMPP) continue;
            nvn_gpu_err err = {0};
            if (!nvn_gpu_ok(nvn_gpu_pool_bind(c, gst, i, g_ptd[pool_row(st)][i], &err))) {
                if (nvn_unimpl("draw", "pool_bind_failed", rec) == 1 && err.why[0]) nvn_plat_log(NVN_PLAT_LOG_RED, "draw", err.why);
                return 0;
            }
        }
        if (gfx) g_lb[pi].ok = 0;   // 有池表的这组不留作下一笔整组沿用
    }
    return 1;
}

// 绘制时的动态状态（对照 nvn_mtl.m @12740–12776）。返回 0 = 裁剪矩形与目标没有交集：这笔什么都画不出，不发（iOS 同样跳过，不算未接）
static int fill_dyn(nvn_gpu_dyn *d, uint32_t tw, uint32_t th, const void *rec) {
    memset(d, 0, sizeof *d);
    d->nvp = 1;
    if (rp_S.has_vp) { memcpy(d->vp[0], rp_S.vp[0], 16); } else { d->vp[0][2] = (float)tw; d->vp[0][3] = (float)th; }
    d->vp[0][4] = rp_S.dr[0]; d->vp[0][5] = rp_S.dr[1];
    // 视口重排：只认「y 取反」（等于视口上下翻，正面判定在它之后做，绕序状态不用动）；其余重排照没重排画，记一笔
    { uint32_t sw; memcpy(&sw, rp_S.vp_sw[0], 4);
      if (sw == 0x100) { d->vp[0][1] += d->vp[0][3]; d->vp[0][3] = -d->vp[0][3]; }
      else if (sw) nvn_unimpl("gpu", "viewport_swizzle", rec); }
    // 裁剪矩形夹到目标范围内（原生接口不收负的起点；宽高是游戏给的任意数）
    if (rp_R.has_sc) {
        p_scissor sc;
        if (!rp_clip_scissor(&rp_R.sc, tw, th, &sc)) return 0;
        d->has_sc = 1; d->sc[0] = sc.x; d->sc[1] = sc.y; d->sc[2] = sc.w; d->sc[3] = sc.h;
    }
    { const float s = rp_rs_on() ? rp_pass_rscale() : 1.0f;   // 内部分辨率（rp_rscale.h）：游戏坐标 → 存储坐标。视口四项乘比例；裁剪起点向下、终点向上取整，再夹到存储尺寸
      if (s != 1.0f) {
          for (int k = 0; k < 4; k++) d->vp[0][k] *= s;
          if (d->has_sc) {
              int32_t x = d->sc[0], y = d->sc[1]; uint32_t w = (uint32_t)d->sc[2], h = (uint32_t)d->sc[3];
              const uint32_t sw = rp_rs_up(tw, s), sh = rp_rs_up(th, s);
              rp_rs_rect(s, &x, &y, &w, &h);
              if ((uint32_t)x >= sw || (uint32_t)y >= sh) return 0;
              if ((uint32_t)x + w > sw) w = sw - (uint32_t)x;
              if ((uint32_t)y + h > sh) h = sh - (uint32_t)y;
              if (!w || !h) return 0;
              d->sc[0] = x; d->sc[1] = y; d->sc[2] = (int32_t)w; d->sc[3] = (int32_t)h;
          }
      } }
    d->origin_ll = (uint8_t)rp_origin_lower_left(); d->depth_clamp = (uint8_t)(rp_S.depth_clamp != 0);
    d->po = rp_S.po;
    memcpy(d->st_vmask, rp_S.st_vmask, sizeof d->st_vmask); memcpy(d->st_wmask, rp_S.st_wmask, sizeof d->st_wmask); memcpy(d->st_ref, rp_S.st_ref, sizeof d->st_ref);
    memcpy(d->blend_color, rp_S.blend_color, sizeof d->blend_color);
    d->ds = rp_S.ds; d->poly = rp_S.poly; diag_eq2le(&d->ds);
    return 1;
}

// #658：小组由回放器以已解码记录单遍积累，禁止前瞻读取命令流。
static uint32_t g_decoded_count_n; static uint64_t g_decoded_count_stride;
void rp_draw_count_batch(nvn_gpu_cmd c, const p_draw *dr, const p_draw_idx *di,
                         const void *rec, uint32_t n, uint64_t stride) {
    g_decoded_count_n = n; g_decoded_count_stride = stride;
    rp_draw(c, dr, di, rec);
    g_decoded_count_n = 0; g_decoded_count_stride = 0;
}
// OP_MULTI_DRAW（超过 1,024 条的一次调用，前端整段录一条）：组大小与步长由记录直接给，不往后数
static uint32_t g_mdi_force_n; static uint64_t g_mdi_force_stride;
void rp_multi_draw(nvn_gpu_cmd c, const p_multi_draw *m, const void *rec) {
    if (!c || !m || m->max <= 0 || m->stride <= 0) { skip("multi_draw_invalid", rec); return; }
    g_mdi_force_n = (uint32_t)m->max; g_mdi_force_stride = (uint64_t)m->stride;
    if (m->itype >= 0) {
        p_draw_idx d; memset(&d, 0, sizeof d);
        d.prim = m->prim; d.itype = m->itype; d.instances = 1; d.ibuf = m->ibuf; d.ind = m->ind; d.mdi_cnt = m->cnt; d.mdi_i = 0;
        rp_draw(c, NULL, &d, rec);
    } else {
        p_draw d; memset(&d, 0, sizeof d);
        d.prim = m->prim; d.instances = 1; d.ind = m->ind; d.mdi_cnt = m->cnt; d.mdi_i = 0;
        rp_draw(c, &d, NULL, rec);
    }
    g_mdi_force_n = 0;
}
// OP_DRAW / OP_DRAW_IDX 共用。di 非空 = 带索引
// 分时：一笔绘制里各步各花多久（累计到 rp_perf，上屏那边每 5 秒报一次）
static uint64_t dt_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
// 分时抽样（#1103）：原先每笔取 10 次时钟 + 9 次原子加（世界稳态每帧约 1430 笔 → 1.4 万次取时钟），占回放线程约 3%，
// 而它只服务每 5 秒一行的「分时」读数。现在每 rp_tm_stride() 帧只完整计 1 帧：采样帧里逐步计时照旧，其余帧一次时钟都不取；
// 「分时」行里这些项按采样帧数求每帧值（rp_present.c）。抽样状态放在本文件：vk 隔离用例只链接 rp_draw.c / rp_state.c，不带 rp_exec.c。
int rp_tm_on;                  // 1 = 当前这一帧要逐步计时（上屏所在线程在帧边界翻，其它线程只读）
static unsigned g_tm_stride;   // 抽样间隔（帧）；0 = 还没读开关
static unsigned g_tm_n;        // 离上一个采样帧过了几帧（上屏所在线程独占）
// 按时间保底：离上一个采样帧开始过了 TM_FLOOR_NS 还没轮到，下一帧也计。只按帧数抽样时帧率越低越抽不到——
//   0.3 帧/秒的停帧一个 5 秒窗口一帧都计不到，最需要拆开的卡顿帧各步读数全是 0（起因：真机停帧局「本窗口计了 0 帧」）。
//   每次上屏多取一次时钟；常态 30–60 帧/秒时 32 帧本来就在 1 秒上下，保底几乎不触发，开销不变。
//   调试开关 nvk_tm_floor_ms（缺省 1000，0 = 不保底，夹到 0..60000）：抽样与全量逐字对比的单测关掉它，只比按帧数抽样。
static uint64_t g_tm_floor_ns; // 保底间隔（纳秒）；0 = 不保底
static uint64_t g_tm_t0;       // 上一个采样帧开始的时刻（上屏所在线程独占；会话重开时记成当下）
void rp_tm_reset(void) {       // 会话重开：重读开关。nvk_tm_full=1 压过 nvk_tm_stride
    const int full = nvn_plat_flag("nvk_tm_full", 0) != 0, v = nvn_plat_flag("nvk_tm_stride", 32);
    const unsigned s = full || v < 1 ? 1u : v > 1024 ? 1024u : (unsigned)v;
    const int fl = nvn_plat_flag("nvk_tm_floor_ms", 1000);
    g_tm_floor_ns = (uint64_t)(fl < 0 ? 0 : fl > 60000 ? 60000 : fl) * 1000000ull;
    g_tm_stride = s; g_tm_n = 0; g_tm_t0 = dt_now();
    __atomic_store_n(&rp_tm_on, s == 1, __ATOMIC_RELAXED);   // 每帧都计：从头就开着；否则第一个采样帧在第 s 帧
}
unsigned rp_tm_stride(void) { if (!g_tm_stride) rp_tm_reset(); return g_tm_stride; }
void rp_tm_frame_end(void) {   // 每次上屏调一次：刚结束的是采样帧就记一帧，再定下一帧要不要计时
    const int was = rp_tm();   // 先取：第一次调用时下面的 rp_tm_stride() 会读开关并改写它
    if (was) rp_perf_add(RP_PERF_TM_FRAMES, 1);
    const unsigned s = rp_tm_stride();
    const uint64_t now = dt_now();
    g_tm_n = g_tm_n + 1 >= s || (g_tm_floor_ns && now > g_tm_t0 && now - g_tm_t0 >= g_tm_floor_ns) ? 0 : g_tm_n + 1;
    if (g_tm_n == 0) g_tm_t0 = now;
    __atomic_store_n(&rp_tm_on, g_tm_n == 0, __ATOMIC_RELAXED);
}
// 余量归账（帧回放拆「rp_draw 整段 − 九步」用）：每个计时点记下「最后到达的是哪一步、在什么时刻」，外层在出口把余量记到那一步名下
static _Thread_local uint64_t t_dt_last; static _Thread_local int t_dt_step;
uint64_t rp_draw_resid_ns[11], rp_draw_resid_n[11];   // 下标：0 = 一个计时点都没到；1..9 = 九步（取程序 / 准备 / 取贴图 / 开通道 / 取管线 / 动态 / 绑定 / 交后端 / 收尾）；10 = 别的
static int dt_step_ix(int step) { switch (step) { case RP_PERF_D_PROG: return 1; case RP_PERF_D_PREP: return 2; case RP_PERF_D_TEX: return 3; case RP_PERF_D_PASS: return 4; case RP_PERF_D_PIPE: return 5;
    case RP_PERF_D_DYN: return 6; case RP_PERF_D_BIND: return 7; case RP_PERF_D_DRAW: return 8; case RP_PERF_D_TAIL: return 9; default: return 10; } }
#define DT(step) do { if (tm_ || ((step) == RP_PERF_D_PROG && dprog_)) { uint64_t n_ = dt_now(); rp_perf_add(step, n_ - dt_); if ((step) == RP_PERF_D_PROG) rp_perf_add(RP_PERF_D_PROG_N, 1); dt_ = n_; t_dt_last = n_; t_dt_step = dt_step_ix(step); } } while (0)
struct rp_vertex_decode {
    uint32_t mask;
    uint8_t stream[16];
    nvn_gpu_slice slice[16];
};

struct rp_vertex_range { uint64_t first, last; };

static int decode_read_source(uint64_t addr, uint64_t bytes, int index, const uint8_t **source,
                              const void *rec) {
    if (!rp_buf_cpu_read_source) return skip("vertex_cpu_decode_unavailable", rec);
    const int rc = rp_buf_cpu_read_source(addr, bytes, source);
    if (rc < 0) return skip(index ? "vertex_cpu_decode_index_range" : "vertex_cpu_decode_range", rec);
    if (rc > 0) return skip(index ? "vertex_cpu_decode_index_gpu_pending" : "vertex_cpu_decode_gpu_pending", rec);
    return 1;
}

// 保留原始索引与 baseVertex。范围检查和绘制必须用同一份 CPU 快照。
static int vertex_decode_indices(nvn_gpu_cmd c, const p_draw_idx *di, uint32_t count,
                                 int64_t restart_value, int expand, nvn_gpu_slice *indices,
                                 struct rp_vertex_range *range, const void *rec) {
    const uint32_t isz = 1u << di->itype;
    const uint64_t bytes = (uint64_t)count * isz;
    const uint8_t *source;
    if (!decode_read_source(di->ibuf, bytes, 1, &source, rec)) return 0;
    if (!alloc_copy(c, (uint64_t)count * 4, NULL, indices)) return skip("arena_alloc_failed", rec);
    if (!rp_cpu_peek(source, indices->cpu, (size_t)bytes)) return skip("vertex_cpu_decode_index_unreadable", rec);
    range->first = UINT64_MAX;
    range->last = 0;
    // Vulkan 1.1 核心支持 U32；倒序原位扩宽，U8 无需依赖扩展或后端再次读 CPU。
    uint32_t *dst = (void *)indices->cpu;
    for (uint32_t i = count; i-- > 0;) {
        const uint32_t raw = index_value(indices->cpu, isz, i);
        if ((int64_t)raw == restart_value) {
            if (!expand) dst[i] = UINT32_MAX;
            continue;
        }
        const int64_t vertex = (int64_t)raw + di->base_vertex;
        if (vertex < 0 || vertex > UINT32_MAX) return skip("vertex_cpu_decode_range", rec);
        if ((uint64_t)vertex < range->first) range->first = (uint64_t)vertex;
        if ((uint64_t)vertex > range->last) range->last = (uint64_t)vertex;
        if (!expand) {
            if (raw == UINT32_MAX && restart_value >= 0)
                return skip("vertex_cpu_decode_restart_collision", rec);
            dst[i] = raw;
        }
    }
    return 1;
}

// 合成绑定保留 Vulkan 的顶点/实例号。实例数据按 guest 除数展开为逐实例取数，
// 因而 divisor > 1 及非零 firstInstance 不依赖宿主的除数扩展。
static int vertex_decode(nvn_gpu_cmd c, struct rp_vertex_range vertices, uint32_t first_instance,
                         uint32_t instances, const va_st *attr, nvn_gpu_slice *out, const void *rec) {
    if (!nvn_vattr_cpu_decode) return skip("vertex_cpu_decode_unavailable", rec);
    const uint32_t stream = attr->stream;
    const uint64_t stride = rp_S.stream[stream].stride;
    const uint32_t divisor = rp_S.stream[stream].divisor;
    const struct rp_vertex_range fetch = !stride ? (struct rp_vertex_range){0, 0} :
        divisor ? (struct rp_vertex_range){first_instance, first_instance + (uint64_t)(instances - 1) / divisor} : vertices;
    const struct rp_vertex_range output = (stride && divisor) ?
        (struct rp_vertex_range){first_instance, first_instance + (uint64_t)instances - 1} : fetch;
    nvn_fmt_info info;
    const uint32_t format = nvn_vattr_fmt_canon(attr->fmt);
    if (!nvn_fmt_info_of(format, &info) || !info.bytes) return skip("vertex_cpu_decode_format", rec);

    const uint64_t bound = rp_S.vbuf[stream].size;
    const uint64_t base = nvn_ga2ca(rp_S.vbuf[stream].address);
    const uint64_t elem_end = (uint64_t)attr->offset + info.bytes;
    if (!base || elem_end > bound || (stride && fetch.last > (bound - elem_end) / stride))
        return skip("vertex_cpu_decode_range", rec);
    const uint64_t start = attr->offset + fetch.first * stride;
    const uint64_t bytes = (fetch.last - fetch.first) * stride + info.bytes;
    if (bytes > PTRDIFF_MAX || start > UINT64_MAX - base) return skip("vertex_cpu_decode_range", rec);
    const uint8_t *source;
    if (!decode_read_source(base + start, bytes, 0, &source, rec)) return 0;

    const uint64_t expanded = (output.last + 1) * 16;
    if (!alloc_copy(c, expanded, NULL, out)) return skip("arena_alloc_failed", rec);
    uint8_t *snapshot = malloc((size_t)bytes);
    if (!snapshot) return skip("vertex_cpu_decode_snapshot_alloc", rec);
    if (!rp_cpu_peek(source, snapshot, (size_t)bytes)) {
        free(snapshot);
        return skip("vertex_cpu_decode_source_unreadable", rec);
    }
    const uint64_t step = stride && divisor ? divisor : 1;
    float (*dst)[4] = (void *)out->cpu;
    for (uint64_t i = 0; i <= fetch.last - fetch.first; i++) {
        float value[4];
        if (nvn_vattr_cpu_decode(format, snapshot + i * stride, value) != info.bytes) {
            free(snapshot);
            return skip("vertex_cpu_decode_format", rec);
        }
        const uint64_t first = output.first + i * step;
        const uint64_t last = first + step - 1 < output.last ? first + step - 1 : output.last;
        for (uint64_t j = first; j <= last; j++) memcpy(dst[j], value, sizeof value);
    }
    free(snapshot);
    return 1;
}

// ---------- 内部分辨率的读法检查（rp_rscale.h；对照 Metal rs_bind_check / rs_pre_compute）----------
// 缩放的存储只在「片元阶段按归一化坐标采样」时读得对：纹素坐标、尺寸查询都按游戏尺寸算，Vulkan 这边又没有着色器的取图倍率表
//   （Metal 的 scale_exact / 尺寸 ABI；render_scale[1..] 恒为 1）。片元着色器的读法由着色器来源在装载时从 SPIR-V 证明
//   （rp_prog.rs_norm，见 spirv_sampler_use.h s2a_spirv_sample_only）；证明不了的、顶点 / 几何阶段读的、句柄数组读的都算不安全：
//   这里在取视图之前（通道可能还开着）收通道、换回原尺寸存储，这一笔就读到对的。整池数组在建表时排队（rp_rscale.inc rs_pool_note）。
//   片元着色器取纹素 / 查尺寸、而且整份程序的倍率表精确（rs_norm == 2）的不退回：支持缓冲按所绑贴图写取图倍率（rs_tex_scales）。
static const char *rs_read_why(const struct rp_prog *pg, int st, uint32_t i) {
    return st != 1 ? "被顶点 / 几何阶段读" : !pg->rs_norm[st][i] ? "片元着色器取纹素 / 查尺寸（或证明不了只按归一化坐标采样）" : NULL;
}
static void rs_note_exact(const struct rp_prog *pg) {   // 覆盖面读数：按倍率表读的缩放图（每份存储打一行）
    for (uint32_t i = 0; i < pg->nent[1]; i++) { int id = 0;
        if (pg->rs_norm[1][i] == 2 && rs_entry_id(pg, 1, i, &id) && rp_rs_state_id(id)) rp_rs_exact_note(id, pg->rs_si[1][i]); }
}
static void rs_pre_draw(nvn_gpu_cmd c, const struct rp_prog *pg) {
    enum { RSN = 64 };
    int ids[RSN]; const char *whys[RSN]; int n = 0;
    for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < pg->nent[st] && n < RSN; i++) {
        const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, st)[i];
        if (e->src_kind == NVN_RB_TEXU) {
            int tid = 0, sid = 0;
            if (e->count != 1 || e->src_reg2 >= pg->nusrc || usrc_ids(st, &pg->usrc[e->src_reg2], &tid, &sid)) continue;
            const char *why = rs_read_why(pg, st, i);
            if (why) { ids[n] = tid; whys[n++] = why; }
        } else if (e->src_kind == NVN_RB_TEX && e->count > 1) {
            for (uint32_t k = 0; k < e->count && n < RSN; k++) {
                int slot = (int)(e->src_reg + k) - RP_HANDLE_TABLE_FIRST_SLOT;
                uint64_t hk = slot >= 0 && slot < 32 ? rp_S.tex[st][slot] : 0;
                ids[n] = hk ? (int)(hk & 0xFFFFF) : rp_S.tex_base; whys[n++] = "被句柄数组读";
            }
        } else if (e->src_kind == NVN_RB_TEX && e->src_reg < RP_NTEX) {
            const char *why = rs_read_why(pg, st, i);
            if (!why) continue;
            uint64_t h = graphics_tex_handle(st, e->src_reg);
            ids[n] = h ? (int)(h & 0xFFFFF) : rp_S.tex_base; whys[n++] = why;
        }
    }
    rs_note_exact(pg);
    int need = 0;
    for (int k = 0; k < n && !need; k++) need = rp_rs_state_id(ids[k]) == 2;
    if (!need) { for (int k = 0; k < n; k++) if (rp_rs_state_id(ids[k]) == 1) rp_rs_native_id(c, ids[k], whys[k], 0); return; }   // 只报告：只记状态
    rp_pass_end(c);   // 换存储要在通道外（缩放拷贝）；随后开通道时按新存储重定这组目标的比例
    for (int k = 0; k < n; k++) rp_rs_native_id(c, ids[k], whys[k], 0);
}
// 计算派发前（同 Metal rs_pre_images / rs_pre_compute）：计算阶段读写的缩放图当场换回原尺寸；
//   绑在存储图像槽上、还没定比例的记成不缩（图像读写按游戏坐标的整数纹素，以后当渲染目标也不缩）
static void rs_pre_compute(nvn_gpu_cmd c, const struct rp_prog *pg) {
    enum { RSN = 64 };
    int ids[RSN], marks[RSN]; const char *whys[RSN]; int n = 0;
    for (uint32_t i = 0; i < pg->nent[0] && n < RSN; i++) {
        const nvn_gpu_layout_ent *e = &pg->ent[0][i];
        if (e->src_kind == NVN_RB_IMG && e->count <= 1 && e->src_reg < 32) {
            ids[n] = (int)(rp_S.img[5][e->src_reg] & 0xFFFFF); whys[n] = "绑在存储图像槽"; marks[n++] = 1;
        } else if (e->src_kind == NVN_RB_TEX && e->count <= 1 && e->src_reg < RP_NTEX) {
            uint64_t h = e->src_reg >= 32 && e->src_reg < 40 ? rp_S.img[5][e->src_reg - 32] : rp_S.tex[5][e->src_reg];
            ids[n] = h ? (int)(h & 0xFFFFF) : rp_S.tex_base; whys[n] = "被计算阶段读"; marks[n++] = 0;
        }
    }
    int need = rp_rs_on() == RP_RS_SCALE && rp_rs_queued();
    for (int k = 0; k < n && !need; k++) need = rp_rs_state_id(ids[k]) == 2;
    if (need) rp_pass_end(c);
    if (rp_rs_on() == RP_RS_SCALE) rp_rs_flush(c);
    for (int k = 0; k < n; k++) rp_rs_native_id(c, ids[k], whys[k], marks[k]);
}

// ---------- 真绘制与首遇推演（rp_peek.inc）共用的推导：同一份状态 / 程序得出同一个结果，配方才对得上 ----------
// 图元换算：没有原生对应的图元换成能画的图元号，要展开索引的记下展开方式（*quads）。四边形带不开重启时当三角带画（零头由调用方丢）
static uint32_t prim_shape(uint32_t prim, int gs, int ind, int restart, int *quads) {
    *quads = EXP_NONE;
    if (prim == 7) { *quads = EXP_QUADS; return 4; }
    if (prim == 2) { *quads = EXP_LOOP; return 1; }
    if (prim == 5 && gs && !ind) { *quads = EXP_GS_TSTRIP; return 4; }   // 带 GS 的三角带按 GL 序展开（带索引的读游戏索引）；间接的照原生画
    if ((prim == 6 || prim == 9) && gs && !ind) { *quads = EXP_GS_FAN; return 4; }   // 带 GS 的三角扇 / 多边形按扇展开（S2Arm）
    if (prim == 9) return 6;   // 多边形 = 三角扇（首点为扇心，绕序同扇）
    if (prim == 8) { if (gs || restart) { *quads = EXP_QSTRIP; return 4; } return 5; }   // 四边形带 = 三角带（带 GS 也展开，S2Arm）
    return prim;
}
// #977：着色器读了但游戏没设格式的属性（属性表外 / 格式 0）不取它的流；由核心补一条 RGBA32F、步长 0、内容全 0 的属性
// （编译端把这种输入按 Float 声明；同 iOS ZERO_ATTR、Ryujinx IsZero → 零缓冲），绑到一条没被有格式属性占用的流上。
// *streams 并上着色器读的有格式属性用到的流，*zattr = 要补零的属性。返回补零属性绑的流；-1 = 不用补；-2 = 没有空流
static int zero_attr_stream(const struct rp_state *S, const struct rp_prog *pg, uint32_t *streams, uint32_t *zattr) {
    uint32_t zused = 0; int zstream = -1;
    for (int i = 0; i < 16; i++) {
        const int has = i < S->nattr && S->attr[i].fmt;
        if (has) zused |= 1u << S->attr[i].stream;   // 有格式的属性都会在后端占一条绑定（不论着色器读不读）
        if (pg->attr_mask >> i & 1) { if (has) *streams |= 1u << S->attr[i].stream; else *zattr |= 1u << i; }
    }
    if (!*zattr) return -1;
    for (int s = 0; s < 16 && zstream < 0; s++) if (!(zused >> s & 1)) zstream = s;
    return zstream < 0 ? -2 : zstream;
}
// CPU 解码属性的合成流分配（S2Arm 的设备不支持格式 → CPU 换成 RGBA32F）：真绘制与首遇推演共用，管线键才逐字节相同。
//   占用 = 有格式属性的流 ∪ 补零流（同 zero_attr_stream 的口径）；要解码的属性按序号依次取第一条空流。返回解码属性位；UINT32_MAX = 没有空流
static uint32_t cpu_decode_streams(const struct rp_state *S, const struct rp_prog *pg, int zstream, struct rp_vertex_decode *d) {
    d->mask = 0;
    if (!nvn_vattr_must_cpu_decode) return 0;
    uint32_t used = zstream >= 0 ? 1u << zstream : 0;
    for (int i = 0; i < 16 && i < S->nattr; i++) if (S->attr[i].fmt && S->attr[i].stream < 16) used |= 1u << S->attr[i].stream;
    for (int i = 0; i < 16 && i < S->nattr; i++) {
        if (!(pg->attr_mask >> i & 1) || !S->attr[i].fmt || !nvn_vattr_must_cpu_decode(S->attr[i].fmt)) continue;
        int st = 0; while (st < 16 && (used >> st & 1)) st++;
        if (st == 16) return UINT32_MAX;
        d->stream[i] = (uint8_t)st; d->mask |= 1u << i; used |= 1u << st;
    }
    return d->mask;
}
// 这一笔的有效颜色写掩码：状态写掩码与程序输出掩码相与（既有诊断 nvk_fullmask：全写；管线与附件选择必须用同一掩码）
static uint32_t draw_color_mask(const struct rp_state *S, const struct rp_prog *pg) {
    static int fm = -1; if (fm < 0) fm = nvn_plat_flag("nvk_fullmask", 0);
    return fm ? 0xffffffffu : S->chmask.mask & pg->color_out_mask;
}
// nvk_ds_none：这笔碰不碰深度模板。深度测试关着时深度写不生效（Vulkan / NVN 同 GL），测试开着但比较恒真又不写也不碰；模板开着算碰。
static int draw_uses_ds(const struct rp_state *S) { return (S->ds.dt && (S->ds.dw || S->ds.df != NVN_DEPTH_FUNC_ALWAYS)) || S->ds.st; }
// 通道挂着（planned = 0）/ 规划要挂（planned = 1，冷片元预备）的颜色槽
static uint8_t pass_slot_mask(int planned) {
    uint8_t m = 0;
    for (int i = 0; i < 8; i++) if (planned ? rp_pass_slot_planned(i) : rp_pass_slot_attached(i)) m |= (uint8_t)(1u << i);
    return m;
}

// 管线配方：真绘制、冷片元预备（挂法按规划）与首遇推演（rp_peek.inc，状态与挂法都是推演出来的）共用这一个函数，三边的键才逐字节相同。
//   S / pg：状态与程序；colors：通道挂了哪些颜色槽（位 i）；ds_att：挂没挂深度模板；layer：选层折叠的当前层；quiet：不记未接（预备 / 推演不是真绘制）
static nvn_gpu_pipe_desc replay_pipe_desc(const struct rp_state *S, const struct rp_prog *pg, const p_set_rt *rt, uint32_t prim, int quads, int zattr,
                                          int zstream, const struct rp_vertex_decode *decoded, int clip_neg1, uint32_t color_write_mask,
                                          uint8_t colors, int ds_att, uint32_t layer, int quiet, const void *rec) {
    nvn_gpu_pipe_desc pd; memset(&pd, 0, sizeof pd);
    for (int st = 0; st < RP_PROG_STAGES; st++) pd.st[st].sh = pg->sh[st];
    if (pg->layer_sel) {   // 选层折叠：片元的「当前层」特化常量 1026 = 这一遍的层号（进管线键：每层一条管线）
        pd.st[NVN_GPU_SH_FS].nspec = 1;
        pd.st[NVN_GPU_SH_FS].spec[0] = (nvn_gpu_spec){.id = 1026, .type = NVN_GPU_SPEC_UINT, .bits = layer};
    }
    for (int i = 0; i < rt->n && i < 8; i++) { pd.cfmt[i] = rt->color[i] && (colors >> i & 1) ? (uint32_t)(rt->has_cview[i] && rt->cview[i].set_format ? rt->cview[i].format : rt->color[i]->d.format) : 0; pd.lmap[i] = (uint8_t)i; }
    if (rt->depth && ds_att) {   // nvk_ds_none：通道没挂深度模板时管线也不带
        nvn_fmt_info fi; uint32_t f = (uint32_t)rt->depth->d.format; int ok = nvn_fmt_info_of(f, &fi); if (!ok || fi.depth) pd.dfmt = f; if (ok && fi.stencil) pd.sfmt = f; }
    const tex_t *c0 = NULL; for (int i = 0; i < rt->n && i < 8 && !c0; i++) c0 = rt->color[i];   // 第一个有图的颜色槽
    pd.samples = c0 ? (uint32_t)c0->d.samples : rt->depth ? (uint32_t)rt->depth->d.samples : 0;
    pd.prim = prim; pd.patch_size = (uint32_t)S->patch_size; pd.prim_restart = (uint8_t)(S->restart.on != 0 && !quads);   // 要展开的图元，重启在展开时已经处理掉
    memcpy(pd.blend, S->blend, sizeof pd.blend); pd.color = S->color; pd.chmask = S->chmask; pd.ms = S->ms;
    // 归一化（对照 nvn_mtl.m pso_key_norm / pso_desc，docs/对照_iOS回放层语义.md 第 1 段）：
    //   · 片元着色器没写的输出分量不落帧缓冲：写掩码与着色器的输出映射相与（硬件只写着色器输出表里的；宿主上没写的输出是未定义值）；
    //   · 一个分量都不写的目标、没有图的槽：不混合；高级混合位只为查询保真，不进管线。
    pd.chmask.mask = color_write_mask;
    for (int i = 0; i < 8; i++) {
        if (!pd.cfmt[i] || !(pd.chmask.mask >> (4 * i) & 0xf)) continue;   // 不写 / 没挂：循环后 rp_pipe_desc_key_norm 清写掩码、混合位与参数
        const unsigned adv = pd.blend[i].adv_mode;
        pd.blend[i].adv_mode = 0; pd.blend[i].adv_overlap = 0; pd.blend[i].adv_premul = 0; pd.blend[i].adv_normdst = 0;
        // NVN 高级混合（只在颜色目标 0）：程序带目标快照（adv_blend）时片元已按公式算出预乘结果，管线直接写、不再混合；
        //   没有这个变体（模式不在片元能算的范围、库件、旧程序）照旧按普通混合函数画，具名记账
        if (adv && i == 0 && (pd.color.blend_en & 1u)) {
            if (pg->adv_blend) pd.color.blend_en &= (uint8_t)~1u;
            else if (!quiet) { char nm[48]; snprintf(nm, sizeof nm, "advanced_blend_not_emulated_0x%x", adv); nvn_unimpl("draw", nm, rec); }
        }
        // #1072：目标格式不能混合（G710 的 R32F / RGBA32F / RGBA4 / RGB5A1 等）：开着混合建管线是未定义行为。关混合、按格式具名记账。
        // 整数格式与开了逻辑运算时后端本来就不混合，不管。
        if ((pd.color.blend_en >> i & 1) && pd.color.logic_op == NVN_LOGIC_OP_COPY) {
            nvn_fmt_info cfi; int is_int = nvn_fmt_info_of(pd.cfmt[i], &cfi) && (cfi.kind == NVN_FMT_UINT || cfi.kind == NVN_FMT_SINT);
            if (!is_int && !(rp_fmt_caps(pd.cfmt[i]) & NVN_GPU_FMT_BLEND)) {
                if (!quiet) {
                    char nm[40]; snprintf(nm, sizeof nm, "blend_unsupported_fmt_0x%x", (unsigned)pd.cfmt[i]); nvn_unimpl("draw", nm, rec);
                }
                pd.color.blend_en &= (uint8_t)~(1u << i); memset(&pd.blend[i], 0, sizeof pd.blend[i]);
            }
        }
    }
    // 后端不读的参数清零（rp_pipe_desc_key_norm：没挂 / 不写的槽、混合关着时的 blend 参数、多重采样除 a2c 外九项；
    //   12-02 离线算 0100F2C0115B6000：种子 5866 条里 1213 条只因 blend、再 133 条只因 ms 成为不同的键）。
    //   预热派生「不挂」变体也走这一个函数（nvn_vk_pipe_warm.c），两边的键才逐字节相同。#1015 的诊断读游戏原值 S->ms.enable
    rp_pipe_desc_key_norm(&pd);
    // 只放着色器真读的属性（attr_mask）和它们用到的流（同旧首遇路径 nvn_vk_first_draw.c 按 attr_mask 取 location）。
    // 游戏设了格式、着色器不读的属性原先也烘进管线：同一程序因这些属性的格式 / 偏移 / 流步长不同就多出管线变体（换管线、首遇编译都跟着涨；
    // 参考 BOTWRecompAndroid #483「管线键不再烘入全部顶点属性」，在用管线降 35%），不读的属性格式在本设备没映射时还会让整条管线建失败。
    uint32_t pstreams = 0;
    // CPU 解码的属性（decoded，S2Arm：设备不支持的顶点格式在 CPU 上换成 RGBA32F 合成流）：管线里按合成流的 RGBA32F 声明；decoded 为空 = 没有
    for (int i = 0; i < S->nattr && i < 16; i++) if (pg->attr_mask >> i & 1) {
        const va_st *attr = &S->attr[i];
        if (decoded && (decoded->mask >> i & 1)) {
            const uint32_t stream = decoded->stream[i];
            pd.attr[i] = (va_st){.fmt = NVN_FORMAT_RGBA32F, .stream = stream};
            pd.stream[stream].stride = S->stream[attr->stream].stride ? 16 : 0;
            pd.stream[stream].divisor = S->stream[attr->stream].divisor != 0;
        } else {
            pd.attr[i] = *attr;
            if (attr->fmt && attr->stream < 16) pstreams |= 1u << attr->stream;
        }
    }
    for (int i = 0; i < S->nstream && i < 16; i++) if (pstreams >> i & 1) pd.stream[i] = S->stream[i];
    if (zattr) {
        for (int i = 0; i < 16; i++) if (zattr >> i & 1) { pd.attr[i].fmt = NVN_FORMAT_RGBA32F; pd.attr[i].offset = 0; pd.attr[i].stream = (uint32_t)zstream; }
        pd.stream[zstream].stride = 0; pd.stream[zstream].divisor = 0;
    }
    pd.ds = S->ds; pd.poly = S->poly; diag_eq2le(&pd.ds); pd.rast_discard = (uint8_t)(S->rast_discard != 0);
    // Ryujinx StateUpdater.UpdateFrontFace 与 EnumConversion 合成后，Vulkan 帧缓冲绕序 = API 值 XOR 队列 flip。
    // nvn_mtl 的同一表达式也是帧缓冲绕序，不能直接当本接口的 NDC 绕序。
    // 后端 C80 会按当前窗口原点转换 NDC → 帧缓冲；这里先消去这次转换，保留建队列时固定的 flip。
    pd.origin_ll = (uint8_t)(rp_origin_lower_left() != 0);
    pd.poly.front = (((S->poly.front == NVN_FRONT_FACE_CCW) != (s2a_nvn_rast_flip != 0)) != (pd.origin_ll != 0)) ? NVN_FRONT_FACE_CCW : NVN_FRONT_FACE_CW;
    pd.depth_clamp = (uint8_t)(S->depth_clamp != 0);
    pd.clip_neg1 = (uint8_t)(pg->z_raw && clip_neg1);   // 程序没做 near = -w 的深度改写：交给管线（只在 CAP_DEPTH_CLIP_CTL 时会出这种程序）
    return pd;
}

static int cold_prepare(nvn_gpu_cmd c, const nvn_gpu_pipe_desc *recipe, const nvn_gpu_draw_args *a) {
    struct rp_rec *const R = rp_rec_cur;
    nvn_gpu_cmd pre = NULL;
    if (!rp_cold_submit_scope(c, &pre)) return 0;
    const struct rp_cold_proof *proof = g_prog->cold;
    const uint32_t fs = NVN_GPU_SH_FS, ent = proof->fragment_ent;
    if (ent >= g_prog->nent[fs] || ent >= RP_PROG_ENT_MAX || !g_sb_ok[fs][ent]) return 0;
    const nvn_gpu_layout_ent *slot = &g_prog->ent[fs][ent];
    if (slot->src_kind != NVN_RB_SBUFP || slot->src_reg >= 16 || slot->count != 1 ||
        slot->cls != NVN_GPU_RES_SSBO || slot->access != NVN_GPU_ACC_R) return 0;

    nvn_gpu_pipe original = NULL, variant = NULL;
    if (!nvn_gpu_pipe_lookup(recipe, &original)) return 0;
    nvn_gpu_pipe_desc changed = *recipe;
    changed.st[fs].sh = proof->fragment;
    if (nvn_vk_pipe_demand_cold_kick(&changed, g_prog->identity, proof->variant_sha, &variant) != RP_FU_DEMAND_READY) return 0;

    const p_bind_buf *sb = &rp_S.ssbo[fs][slot->src_reg];
    uint64_t wa, wl;
    sb_window(sb, 1, &wa, &wl);
    struct nvn_gpu_cold_domain scan = {
        .buf = g_sb_buf[fs][ent], .fragment_ent = ent, .first_word = proof->first_word,
        .stride_words = proof->stride_words, .count = proof->count,
    };
    if (!nvn_gpu_buf_access_span(scan.buf, g_sb_off[fs][ent], wl, &scan.binding)) return 0;
    nvn_gpu_slice driver = {0};
    if (proof->prefix_mask) {
        // The same slice is consumed by the ordinary FS binding path below.
        if (!alloc_copy(c, DRV0_BYTES, NULL, &driver)) return 0;
        fill_graphics_drv(&driver, fs, 0);
        scan.prefix = (struct nvn_gpu_cold_prefix){
            .buf = driver.buf, .fragment_ent = proof->prefix_ent, .byte = proof->prefix_byte,
            .mask = proof->prefix_mask,
        };
        if (!nvn_gpu_buf_access_span(driver.buf, driver.off, DRV0_BYTES, &scan.prefix.binding)) return 0;
    }
    if (!nvn_vk_cold_guard_auto(c, pre, original, variant, a, &scan)) return 0;
    g_cold_drv = driver;
    return 1;
}

#ifdef S2A_RP_STATE_TEST
uint64_t rp_state_probe_tex;   // 跨线程延续守卫（t_rp_state）读的观察点：解析前读槽字，解析会轮转它
#endif
static int cap_nofs_hit(void);
static void rp_draw_body(nvn_gpu_cmd c, const p_draw *dr, const p_draw_idx *di, const void *rec);
// 外层：采样帧记 rp_draw 进门到出门的整段墙钟（RP_PERF_D_TOTAL）——和九步之和比，差额 = 中途提前返回 / 收尾之后没归到步里的部分
void rp_draw(nvn_gpu_cmd c, const p_draw *dr, const p_draw_idx *di, const void *rec) {
    if (!rp_tm()) { rp_draw_body(c, dr, di, rec); return; }
    const uint64_t t0 = dt_now(); t_dt_last = t0; t_dt_step = 0;
    rp_draw_body(c, dr, di, rec);
    const uint64_t t1 = dt_now(); rp_perf_add(RP_PERF_D_TOTAL, t1 - t0);
    if (t_dt_last >= t0 && t_dt_last <= t1) { __atomic_fetch_add(&rp_draw_resid_ns[t_dt_step], t1 - t_dt_last, __ATOMIC_RELAXED); __atomic_fetch_add(&rp_draw_resid_n[t_dt_step], 1, __ATOMIC_RELAXED); }
}
static void rp_draw_body(nvn_gpu_cmd c, const p_draw *dr, const p_draw_idx *di, const void *rec) {
    struct rp_rec *const R = rp_rec_cur;
#ifdef S2A_RP_STATE_TEST
    rp_state_probe_tex = rp_S.tex[1][5];
#endif
    if (!c) return;
    if (__atomic_load_n(&g_cap_on, __ATOMIC_ACQUIRE) && cap_nofs_hit()) return;   // 诊断：抓帧窗口里按片元程序键整笔不画（触发文件 nofs=，见 cap_cfg）
    g_cold_drv.buf = NULL;
    memset(g_ind_drv_ok, 0, sizeof g_ind_drv_ok);
    const int tm_ = rp_tm();   // 采样帧才逐步计时：非采样帧不取时钟、不做原子加
    const int dprog_ = tm_ || rp_fr_perf_on();   // nvk_hitch_log：取程序步每帧都计（长帧需要逐帧归因）
    uint64_t dt_ = dprog_ ? dt_now() : 0;
    uint32_t prim = (uint32_t)(di ? di->prim : dr->prim);
    const uint64_t ind = di ? di->ind : dr->ind;
    const uint64_t mcnt = di ? di->mdi_cnt : dr->mdi_cnt;
    uint32_t mdi_n = 0; uint64_t mdi_stride = 0;
    if (mcnt) {
        const int32_t mi = di ? di->mdi_i : dr->mdi_i;
        if (mi != 0) { skip("indirect_count_group_broken", rec); return; }
        if (g_mdi_force_n) { mdi_n = g_mdi_force_n; mdi_stride = g_mdi_force_stride; }
        else if (g_decoded_count_n) { mdi_n = g_decoded_count_n; mdi_stride = g_decoded_count_stride; }
        else { skip("indirect_count_group_unavailable", rec); return; }
        if (mdi_n == 1) mdi_stride = di ? 20 : 16;
        if (!ind || mdi_stride < (uint64_t)(di ? 20 : 16) || (mdi_stride & 3) || mdi_stride > 0xFFFFFFFFu) { skip("indirect_count_group_unavailable", rec); return; }
        nvn_gpu_caps caps; nvn_gpu_caps_get(&caps);   // 设备没开 drawIndirectCount 就不交（交了后端整段判失败），照旧报名跳过
        if (!(caps.caps & NVN_GPU_CAP_INDIRECT_COUNT)) { skip(g_decoded_count_n ? "indirect_count_unsupported" : "indirect_count_no_device_support", rec); return; }
    }
    if (ind && (prim == 2 || prim == 7 || prim == 8 || prim == 9 ||
                (di && di->itype == 0 && !(caps_cached()->caps & NVN_GPU_CAP_INDEX_UINT8)))) {
        skip("indirect_topology_or_index_conversion", rec); return;
    }
    same_mode_tick(); same_report();
    // DrawTransformFeedback：顶点数是 GPU 上的捕获计数（xfb_prepare 那套暂停时写进控制缓冲）÷ 顶点流 0 的步长（硬件 DrawAuto 的步长，同 iOS tfd_args）
    uint64_t tfc_addr = 0;
    if (dr && dr->tfc) {
        if (!nvn_gpu_xfb_set || !(caps_cached()->caps & NVN_GPU_CAP_XFB_DRAW)) { skip("transform_feedback_count", rec); return; }
        if (rp_S.tf_on) { skip("transform_feedback_count_while_capturing", rec); return; }
        tfc_addr = dr->tfc == 1 ? rp_S.tf_ctl : dr->tfc;   // 录制端没给地址记 1：最近一次 Begin 的控制缓冲、槽 0
        if (!tfc_addr) { skip("transform_feedback_count_no_counter", rec); return; }
        if (!rp_S.stream[0].stride) { skip("transform_feedback_count_no_stride", rec); return; }
    }
    if (rp_S.tf_on && (!nvn_gpu_xfb_set || !(caps_cached()->caps & NVN_GPU_CAP_XFB))) { skip("transform_feedback_active", rec); return; }   // 设备没开变换反馈（见 xfb_prepare）
    // 0..9 是普通图元，10..13 是四种邻接图元（直接映射 Vulkan 的 *_WITH_ADJACENCY，不展开）；14 是曲面细分补丁（PATCHES）
    if (!(prim <= 14)) { char nm[24]; snprintf(nm, sizeof nm, "prim_%u", prim); skip(nm, rec); return; }
    const uint32_t gstages = rp_shader_graphics_stages();
    const uint32_t tess_mask = (1u << NVN_GPU_SH_TCS) | (1u << NVN_GPU_SH_TES);
    const uint32_t tess_bound = gstages & tess_mask;
    if (prim == NVN_DRAW_PRIMITIVE_PATCHES) {
        nvn_gpu_caps caps; nvn_gpu_caps_get(&caps);
        if (!(caps.caps & NVN_GPU_CAP_TESSELLATION)) { skip("patches_without_tessellation_feature", rec); return; }
        if (tess_bound != tess_mask) { skip("incomplete_tessellation_stages", rec); return; }
        if (rp_S.patch_size <= 0 || (caps.max_patch_size && (uint32_t)rp_S.patch_size > caps.max_patch_size)) {
            skip("patch_size_exceeds_device_limit", rec); return;
        }
    } else {
        if (tess_bound) { skip("tessellation_without_patches_topology", rec); return; }
        if (prim >= 10) {   // Vulkan：设备没开 geometryShader 特性时不许用邻接拓扑（VUID-VkPipelineInputAssemblyStateCreateInfo-topology-00429）
            nvn_gpu_caps caps; nvn_gpu_caps_get(&caps);
            if (!(caps.caps & NVN_GPU_CAP_GEOMETRY)) { skip("adjacency_without_geometry_feature", rec); return; }
        }
    }
    // 三角带与扇的 guest GS 输入有固定顺序。直接绘制规范化为列表。
    // 间接参数由 GPU 决定，沿用 #696 的 Vulkan 原生三角带 / 扇。
    const int gs = (gstages & 4u) != 0;
    if (tfc_addr && (prim == 2 || prim == 7 || prim == 8 || (gs && (prim == 5 || prim == 6 || prim == 9)))) {
        skip("transform_feedback_count_topology", rec); return;   // 要按顶点数展开 / 改写的图元：顶点数在 GPU 上，CPU 展不了
    }
    uint32_t count = (uint32_t)(di ? di->count : dr->count);
    if (!count && !ind) return;
    if (ind) count = 0;   // GPU parameters, not stale direct fields, own the draw count.
    // 没有原生对应的图元：换成能画的图元号，要展开索引的记下展开方式（quads），索引在取资源那一步展开
    int restart = di && rp_S.restart.on;
    int quads = EXP_NONE;
    if (prim == 8 && !gs && !restart) { count &= ~1u; if (count < 4) return; }   // 四边形带当三角带画：零头 1 个点在三角带里会多画一个三角形，丢掉
    prim = prim_shape(prim, gs, ind != 0, restart, &quads);
    const p_set_rt *rt = rp_pass_target();
    if (!rt) { skip("draw_without_target", rec); return; }
    // 程序：管线状态或任一阶段的绑定变过才重新取（贴图槽里换了不同类型的贴图会换变体）
    // #977：带索引的条带（线带 / 三角带 / 扇，含多边形）开着重启、重启值按索引宽度截断后不是全 1：直接绘制改写索引，间接绘制具名不画。
    uint32_t rst_rv = 0; int rst_rewrite = 0;
    if (restart && !quads && (prim == 3 || prim == 5 || prim == 6) && di->itype >= 0 && di->itype <= 2) {
        const uint32_t ones = di->itype == 0 ? 0xFFu : di->itype == 1 ? 0xFFFFu : 0xFFFFFFFFu;
        rst_rv = (uint32_t)rp_S.restart.index & ones;
        rst_rewrite = rst_rv != ones;
    }
    if (rst_rewrite && ind) { skip("indirect_restart_index_not_all_ones", rec); return; }
    if (prim != g_prim || quads != g_quads) { g_prim = prim; g_quads = quads; rp_pso_dirty = 1; }
    // 窗口原点、光栅翻转和近裁模式都在状态块之外。近裁模式还会改变着色器变体，须在程序复用前检查。
    const int clip_neg1 = !rp_depth_zero();
    const int raster = (rp_origin_lower_left() != 0) | ((s2a_nvn_rast_flip != 0) << 1) | (clip_neg1 << 2);
    if (raster != g_raster) { g_raster = raster; rp_pso_dirty = 1; }
    int args_dirty = rp_args_dirty[0] || rp_args_dirty[1] || rp_args_dirty[2] || rp_args_dirty[3] || rp_args_dirty[4];
    int lib_retry = 0;   // 出库版绑定核对失败只回退现编一次：现编版再失败照旧具名跳过
    const int split_ubo = rp_ubo_dirty_split_on();
    if (split_ubo && !args_dirty)
        for (unsigned st = 0; st < RP_PROG_STAGES; ++st) args_dirty |= rp_args_ubo[st];
    int vac_done = 0;    // 顶点存储拆分的计算版已派发（出库回退换程序重来时不派发第二次：同一份客体代码，写的是同样的值）
    if (!g_prog || rp_pso_dirty || args_dirty) {
        struct rp_shader_req q; memset(&q, 0, sizeof q); q.prim = prim; q.rt_count = rt->n;
        for (int i = 0; i < rt->n && i < 8; i++) if (rt->color[i]) q.rt_format[i] = (uint32_t)(rt->has_cview[i] && rt->cview[i].set_format ? rt->cview[i].format : rt->color[i]->d.format);
        q.compile_defer_frame = rp_live_compile_defer_frame;
        const struct rp_prog *np = NULL;
        int sr = rp_shader_resolve(&q, &np);
        if (sr) { skip("program_unresolved", rec); g_prog = NULL; return; }
        if (np != g_prog) { g_prog = np; rp_pso_dirty = 1; }
    }
    // 选层折叠（设备没有几何着色器，翻译器折掉了「只选层」的几何阶段）：按目标层数逐层把这一笔整笔再画一遍——第 L 层只挂目标第 L 层，
    //   片元特化 1026 = L，层号不是 L 的片元丢弃。合起来等于几何阶段按层号把图元送到各层（UE4 三维调色查找表 32 层 × 1 笔）
    if (g_prog->layer_sel && !g_layer_iter) {
        uint32_t nl = rp_pass_layer_count();
        if (!nl) nl = 1;
        g_layer_iter = 1;
        for (uint32_t L = 0; L < nl; L++) { g_layer_cur = L; rp_pso_dirty = 1; rp_draw(c, dr, di, rec); }
        g_layer_iter = 0; g_layer_cur = 0; rp_pso_dirty = 1;
        rp_pass_want_slice(c, -1);
        return;
    }
draw_rebind:   // 出库回退落地：g_prog 已换现编版（pso_dirty 已置，下面按新程序重取资源与管线）
    // 完整立脏优先，程序变化或未证明布局的阶段按原路重绑。
    if (split_ubo) for (unsigned st = 0; st < RP_PROG_STAGES; ++st)
        if (rp_args_ubo[st] && (rp_pso_dirty || !ubo_patchable(g_prog, st))) rp_args_dirty[st] = 1;
    // 仅拒绝绑定 DRV0 且未证明不读 base instance 的已解码 count 组；单条间接/#941 和 OP_MULTI_DRAW 保持原路径。
    // 组大小 1（max_draws = 1）只有一条命令，没有「别的命令的 firstInstance 被第一条顶替」的问题，语义与单条间接绘制相同：
    //   不跳，走下面单条间接的那次 4 字节拷贝（firstInstance 取这一条记录的）。组大小 ≥ 2 照旧具名跳（#1787 第二处）。
    if (g_decoded_count_n > 1) {
        for (int st = 0; st < RP_PROG_STAGES; st++)
            for (uint32_t i = 0; i < g_prog->nent[st]; i++)
                if (rp_prog_ent(g_prog, st)[i].src_kind == NVN_RB_DRV0 && !(g_prog->binst_unread >> st & 1)) {
                    skip("indirect_count_driver_base_instance", rec); return;
                }
    }
    DT(RP_PERF_D_PROG);
    // 顶点存储拆分（程序带 vertexCompute 计算版）：去写版顶点画之前先派发计算版，写存储的那部分在那里做（见 vac_dispatch）；派发不成这笔不画
    if (g_prog->vac && !vac_done) { if (!vac_dispatch(c, g_prog, dr, di, rec)) return; vac_done = 1; }
    // 先把这笔要用的资源都取好：池镜像同步、贴图上传是传输，不能出现在通道里，必须在开通道之前做完
    nvn_gpu_buf vb_buf[16]; uint64_t vb_off[16]; uint32_t streams = 0;
    struct rp_vertex_decode decoded;
    decoded.mask = 0;
    nvn_gpu_slice index_snapshot = {0};
    for (int i = 0; i < 16 && i < rp_S.nattr; i++)
        if ((g_prog->attr_mask >> i & 1) && rp_S.attr[i].fmt && rp_S.attr[i].stream >= 16) { skip("vertex_stream_invalid", rec); return; }
    uint32_t zattr = 0; const int zstream = zero_attr_stream(&rp_S, g_prog, &streams, &zattr);
    if (zstream == -2) { skip("zero_attr_no_free_stream", rec); return; }
    // CPU 解码（S2Arm：设备不支持的顶点格式）：合成流按 cpu_decode_streams 分配（与首遇推演 rp_peek.inc 共用，管线键逐字节相同），数据在这里解码
    const uint32_t cpu_attrs = cpu_decode_streams(&rp_S, g_prog, zstream, &decoded);
    if (cpu_attrs == UINT32_MAX) { skip("vertex_cpu_decode_no_free_stream", rec); return; }
    if (cpu_attrs) {
        streams = 0;   // 原始流只取不走 CPU 解码的属性用到的
        for (int i = 0; i < 16 && i < rp_S.nattr; i++)
            if ((g_prog->attr_mask >> i & 1) && rp_S.attr[i].fmt && !(cpu_attrs >> i & 1)) streams |= 1u << rp_S.attr[i].stream;
        if (ind || mcnt) { skip("vertex_cpu_decode_indirect", rec); return; }
        const int32_t instances = di ? di->instances : dr->instances;
        const int32_t first_instance = di ? di->base_instance : dr->base_instance;
        if ((int32_t)count < 0 || instances < 0 || first_instance < 0 || (!di && dr->first < 0)) {
            skip("vertex_cpu_decode_range", rec);
            return;
        }
        struct rp_vertex_range vertices = {0};
        if (di) {
            if (di->itype < 0 || di->itype > 2) { skip("index_type_invalid", rec); return; }
            const uint32_t mask = UINT32_MAX >> (32 - (8u << di->itype));
            const int64_t restart_value = restart && (quads || prim == 3 || prim == 5 || prim == 6 || prim == 11 || prim == 13)
                ? (int64_t)(rp_S.restart.index & mask) : -1;
            if (!vertex_decode_indices(c, di, count, restart_value, quads, &index_snapshot, &vertices, rec)) return;
            if (vertices.first == UINT64_MAX) return;   // 全是重启标记，没有顶点输入
        } else {
            vertices = (struct rp_vertex_range){(uint32_t)dr->first, (uint64_t)(uint32_t)dr->first + count - 1};
        }
        for (int i = 0; i < 16; i++) if (cpu_attrs >> i & 1)
            if (!vertex_decode(c, vertices, (uint32_t)first_instance, instances ? (uint32_t)instances : 1,
                               &rp_S.attr[i], &decoded.slice[i], rec)) return;
    }
    const int misc_fast = draw_misc_fast();
    const int ib_reg = misc_fast && di && !ind && !quads && !rst_rewrite && di->itype >= 0 && di->itype <= 2;
    const uint64_t ib_bytes = ib_reg ? (uint64_t)count * (di->itype == 0 ? 1u : di->itype == 1 ? 2u : 4u) : 0;
    nvn_gpu_buf ib_pre_buf = NULL; uint64_t ib_pre_off = 0; int ib_pre_ok = 0;
    if (ib_reg && ib_bytes && ib_reuse_hit(c, di->ibuf, ib_bytes, &ib_pre_buf, &ib_pre_off)) ib_pre_ok = 1;
    {   // 一次抢锁解析全部顶点流（逐段各抢一次时这把锁和完成线程互抢，重叠档能吃到 13.7–16.6 毫秒/帧）
        uint64_t vaddr[16], vlen[16], voff[16]; unsigned char vok[16]; int nv = 0;
        for (int i = 0; i < 16; i++) if (streams >> i & 1) {
            uint64_t va = nvn_ga2ca(rp_S.vbuf[i].address), vn = rp_S.vbuf[i].size;   // 记录里的顶点缓冲地址是 GPU 地址
            if (!va || !vn) { skip("vertex_stream_unbound", rec); return; }
            vaddr[nv] = va; vlen[nv] = vn; nv++;
        }
        const int sv = same_list(SM_VB, c, streams, nv, vaddr, vlen, g_prog);
        if (nv && sm_take(SM_VB, sv)) {
            for (int i = 0; i < 16; i++) if (streams >> i & 1) { vb_buf[i] = g_sm.vb[i]; vb_off[i] = g_sm.vo[i]; }
        } else if (nv) {
            nvn_gpu_buf vbuf[16];
            const int batch_ib = ib_reg && ib_bytes && !ib_pre_ok && nv < 16;
            struct sm_env ib_open = {0};
            if (batch_ib) { vaddr[nv] = di->ibuf; vlen[nv] = ib_bytes; ib_open = sm_env_now(c); }
            same_open(SM_VB);
            rp_buf_resolve_multi(nv + batch_ib, vaddr, vlen, vbuf, voff, vok);
            int k = 0;
            for (int i = 0; i < 16; i++) if (streams >> i & 1) {
                if (!vok[k]) { skip("vertex_buffer_unresolved", rec); return; }
                vb_buf[i] = vbuf[k]; vb_off[i] = voff[k]; k++;
            }
            if (batch_ib && vok[nv]) {
                ib_pre_buf = vbuf[nv]; ib_pre_off = voff[nv]; ib_pre_ok = 1;
                ib_reuse_store(di->ibuf, ib_bytes, ib_pre_buf, ib_pre_off, &ib_open);
            }
            if (sv == 1) same_synced(SM_VB);
            if (sv == 1 && g_sm_mode == 2) for (int i = 0; i < 16; i++) if ((streams >> i & 1) && (vb_buf[i] != g_sm.vb[i] || vb_off[i] != g_sm.vo[i])) {
                char why[160]; snprintf(why, sizeof why, "流 %d 地址 %#llx：上一笔 %p+%#llx，这一笔 %p+%#llx", i, (unsigned long long)rp_S.vbuf[i].address, (void *)g_sm.vb[i], (unsigned long long)g_sm.vo[i], (void *)vb_buf[i], (unsigned long long)vb_off[i]);
                same_red(SM_VB, why); break; }
            for (int i = 0; i < 16; i++) if (streams >> i & 1) { g_sm.vb[i] = vb_buf[i]; g_sm.vo[i] = vb_off[i]; }
            same_close(SM_VB);
            if (__atomic_load_n(&g_cap_on, __ATOMIC_ACQUIRE) && !di && dr && !dr->ind) rec_vcmp(vb_buf, vb_off, streams, dr->first, (uint32_t)dr->count);
        }
    }
    // 存储缓冲同样要在开通道之前同步：同一次提交里第二次同步这块池页时要录成传输、结束通道（rp_xfer_cmd），
    // 放到发绑定时才做，通道会在设了管线之后被结束，这一笔的绑定与绘制落在通道外，后端置粘滞、整段作废
    // （#697 Mali 真机：「bind 在通道外（非计算管线）」）。这里先同步一遍，发绑定时同一段已同步过，走快路径、不再结束通道。
    // 解析失败不在这里报：发绑定时同样的解析会按原来的名字记未接。
    // 结果留给发绑定直接用（g_sb_pre），发绑定时不再解析：即使这块页在开通道之后又被别的游戏线程写脏，也不会在通道里再同步一次。
    {   // 一次抢锁把这一笔的存储缓冲全解析掉（同顶点流：逐段各抢一次锁会和完成线程互抢）
        enum { SB_BATCH = 64 };
        uint64_t ba[SB_BATCH], bl[SB_BATCH], bo[SB_BATCH]; nvn_gpu_buf bb[SB_BATCH]; unsigned char bok[SB_BATCH];
        int bs[SB_BATCH], bi[SB_BATCH], nb = 0, over = 0, nov = 0, ov_s[2] = {0, 0}; (void)ov_s;
        for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st] && i < RP_PROG_ENT_MAX; i++) {
            const nvn_gpu_layout_ent *e = &rp_prog_ent(g_prog, st)[i];
            if (e->src_kind != NVN_RB_SBUFP && e->src_kind != NVN_RB_UBOP) continue;
            const p_bind_buf *sb = e->src_reg < 16 ? (e->src_kind == NVN_RB_UBOP ? &rp_S.ubo[st][e->src_reg] : &rp_S.ssbo[st][e->src_reg]) : NULL;
            if (!sb || !sb_len(sb, e->src_kind == NVN_RB_SBUFP)) continue;
            uint64_t wa, wl; (void)sb_window(sb, e->src_kind == NVN_RB_SBUFP, &wa, &wl);   // 与发绑定时同一个窗口（被夹短的记账在发绑定那边）
            if (nb < SB_BATCH) { bs[nb] = st; bi[nb] = (int)i; ba[nb] = wa; bl[nb] = wl; nb++; }
            else { over = 1; ov_s[nov & 1] = st; nov++; }
        }
        const int ss = over ? 0 : same_list(SM_SB, c, (uint32_t)nb, nb, ba, bl, g_prog);
        if (sm_take(SM_SB, ss)) { }   // 上一笔的 g_sb_* 还是这一笔要的（同一程序、同一串窗口、代号没变）
        else {
        for (int st = 0; st < RP_PROG_STAGES; st++) memset(g_sb_ok[st], 0, ent_n(g_prog, st));   // 只清本程序用得到的项：之后的读都按 nent 夹住，换程序回到 draw_rebind 会再清
        same_open(SM_SB);
        if (over) { for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st] && i < RP_PROG_ENT_MAX; i++) {   // 超出一批的照旧逐段解析（一批里的下面再解析一次，同一提交里第二次就是快路）
            const nvn_gpu_layout_ent *e = &rp_prog_ent(g_prog, st)[i];
            if (e->src_kind != NVN_RB_SBUFP && e->src_kind != NVN_RB_UBOP) continue;
            const p_bind_buf *sb = e->src_reg < 16 ? (e->src_kind == NVN_RB_UBOP ? &rp_S.ubo[st][e->src_reg] : &rp_S.ssbo[st][e->src_reg]) : NULL;
            if (!sb || !sb_len(sb, e->src_kind == NVN_RB_SBUFP)) continue;
            uint64_t wa, wl; (void)sb_window(sb, e->src_kind == NVN_RB_SBUFP, &wa, &wl);
            if (rp_buf_resolve(c, wa, wl, &g_sb_buf[st][i], &g_sb_off[st][i])) g_sb_ok[st][i] = 1;
        } } else if (nb) {
            rp_buf_resolve_multi(nb, ba, bl, bb, bo, bok);
            for (int k = 0; k < nb; k++) if (bok[k]) { g_sb_buf[bs[k]][bi[k]] = bb[k]; g_sb_off[bs[k]][bi[k]] = bo[k]; g_sb_ok[bs[k]][bi[k]] = 1; }
            if (ss == 1) same_synced(SM_SB);
            if (ss == 1 && g_sm_mode == 2) for (int k = 0; k < nb; k++) if (g_sm.sbuf[k] != (bok[k] ? bb[k] : NULL) || (bok[k] && g_sm.soff[k] != bo[k])) {
                char why[200]; snprintf(why, sizeof why, "第 %d 项（阶段 %d 项 %d）窗口 %#llx+%llu：上一笔 %p+%#llx，这一笔 %s %p+%#llx", k, bs[k], bi[k], (unsigned long long)ba[k], (unsigned long long)bl[k], (void *)g_sm.sbuf[k], (unsigned long long)g_sm.soff[k], bok[k] ? "解析到" : "解析失败", (void *)bb[k], (unsigned long long)bo[k]);
                same_red(SM_SB, why); break; }
            for (int k = 0; k < nb && k < SM_NB; k++) { g_sm.sbuf[k] = bok[k] ? bb[k] : NULL; g_sm.soff[k] = bo[k]; }
        }
        if (!over) same_close(SM_SB);
        }
    }
    // 常量缓冲（NVN_RB_CBUF）的 GPU 待写回镜像同理，而且这条比存储缓冲更要命：
    // 在发绑定阶段才发现「有 GPU 待写回」再解析，会同步池页；同一次提交里第二次同步要录成传输（rp_xfer_cmd），
    // 那个函数会结束当前通道——通道一结束，这一笔后面的绑定与绘制就落在通道外，后端置首错
    // 「bind 在通道外（非计算管线）」→ 整段提交失败 → 时间线失败终态（真机表现：起局整屏黑，每帧 2 笔重复帧）。
    // 这里的解析发生在开通道之前，绑定阶段只消费结果（不解析、不传输、不切通道）。
    uint64_t ua[SM_NB], ul[SM_NB]; int nu = 0, uover = 0;
    for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st] && i < RP_PROG_ENT_MAX; i++) {
        const nvn_gpu_layout_ent *e = &rp_prog_ent(g_prog, st)[i];
        if (e->src_kind != NVN_RB_CBUF || e->src_reg >= 16) continue;
        if (nu == SM_NB) { uover = 1; break; }
        ua[nu] = rp_S.ubo[st][e->src_reg].addr; ul[nu] = rp_S.ubo[st][e->src_reg].size; nu++;
    }
    const int su = uover ? 0 : same_list(SM_UB, c, (uint32_t)nu, nu, ua, ul, g_prog);
    uint8_t pq_was[RP_PROG_STAGES][RP_PROG_ENT_MAX], ok_was[RP_PROG_STAGES][RP_PROG_ENT_MAX]; if (su == 1 && g_sm_mode == 2) { memcpy(pq_was, g_ub_pq, sizeof pq_was); memcpy(ok_was, g_ub_ok, sizeof ok_was); }
    if (!sm_take(SM_UB, su)) {
    for (int st = 0; st < RP_PROG_STAGES; st++) { const size_t n = ent_n(g_prog, st); memset(g_ub_ok[st], 0, n); memset(g_ub_pq[st], 0, n); }
    same_open(SM_UB);
    for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st] && i < RP_PROG_ENT_MAX; i++) {
        const nvn_gpu_layout_ent *e = &rp_prog_ent(g_prog, st)[i];
        if (e->src_kind != NVN_RB_CBUF || e->src_reg >= 16) continue;
        const p_bind_buf *ub = &rp_S.ubo[st][e->src_reg];
        if (!ub->addr || !ub->size) continue;
        const uint64_t len = cbuf_len(ub);   // 与发绑定同一口径（#2125：声明 64 KiB，超出按它截短）
        const nvn_gpu_caps *cp = caps_cached();
        if (cp->max_ubo_range && len > cp->max_ubo_range) continue;   // 这一笔在 bind_stage_at 开头会被具名跳过，不用预解析
        const int pend = rp_buf_gpu_pending(ub->addr, len);
        if (i < RP_PROG_ENT_MAX) g_ub_pq[st][i] = pend ? 2 : 1;
        if (!pend) continue;   // 没有 GPU 待写回：照旧暂存，不需要镜像
        nvn_gpu_buf mb; uint64_t mo;
        if (rp_buf_resolve(c, ub->addr, len, &mb, &mo)) { g_ub_buf[st][i] = mb; g_ub_off[st][i] = mo; g_ub_ok[st][i] = 1; }
    }
    if (su == 1) same_synced(SM_UB);
    if (su == 1 && g_sm_mode == 2) for (int st = 0; st < RP_PROG_STAGES; st++) { const size_t n = ent_n(g_prog, st); if (memcmp(pq_was[st], g_ub_pq[st], n) || memcmp(ok_was[st], g_ub_ok[st], n)) { char why[60]; snprintf(why, sizeof why, "阶段 %d 待写回 / 解析结果不同", st); same_red(SM_UB, why); break; } }
    if (!uover) same_close(SM_UB);
    }
    // UBOA 存储缓冲（storage_kind 2：UBO 槽内 8 字节裸指针）同理：发绑定时才解析，同一次提交里第二次同步池页会录成传输
    // （rp_xfer_cmd 结束通道）→ 这一笔后面的绑定与绘制落在通道外，后端置首错「bind 在通道外（非计算管线）」→
    // 整段提交失败、时间线进失败终态（真机 2026-12-05 TotK：arena_alloc_failed rc=-1006 → present_failed → 画面冻结）。
    // 这里在开通道之前解析好，发绑定只消费结果。
    memset(g_uboa_ok, 0, sizeof g_uboa_ok);
    for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st] && i < RP_PROG_ENT_MAX; i++) {
        const nvn_gpu_layout_ent *e = &rp_prog_ent(g_prog, st)[i];
        if (e->src_kind != NVN_RB_UBOA && e->src_kind != NVN_RB_SBUFQ) continue;
        uint64_t target, qn = 0;
        const char *why = e->src_kind == NVN_RB_SBUFQ ? sbufq_snapshot(e, st, &target, &qn) : uboa_snapshot(e, st, &target);
        if (why) { g_uboa_why[st][i] = why; continue; }
        const uint8_t *pmem = NULL; uint64_t psz = 0;
        if (!rp_pool_find(target, 1, &pmem, &psz)) { g_uboa_why[st][i] = "storage_buffer_outside_pools"; continue; }
        uint64_t extent = psz - (target - (uint64_t)(uintptr_t)pmem);
        const nvn_gpu_caps *cp = caps_cached();
        if (cp->max_ssbo_range && extent > cp->max_ssbo_range) extent = cp->max_ssbo_range;
        if (qn && qn < extent) extent = qn;   // SBUFQ：描述符给了大小就只绑这一段
        if (!extent) { g_uboa_why[st][i] = "storage_buffer_indirect_empty"; continue; }
        nvn_gpu_buf gb; uint64_t go;
        if (!rp_buf_resolve(c, target, extent, &gb, &go)) { g_uboa_why[st][i] = "storage_buffer_unresolved"; continue; }
        const uint32_t al = cp->min_ssbo_align;
        if (al > 1 && (go & (al - 1))) { g_uboa_why[st][i] = "storage_buffer_offset_unaligned"; continue; }
        g_uboa_buf[st][i] = gb; g_uboa_off[st][i] = go; g_uboa_len[st][i] = extent; g_uboa_ok[st][i] = 1;
    }
    nvn_gpu_draw_args a; memset(&a, 0, sizeof a);
    uint64_t indirect_bytes = 0, index_bytes = 0;
    if (di && (di->itype < 0 || di->itype > 2)) { skip("index_type_invalid", rec); return; }
    if (ind) {
        const uint64_t isize = di ? 20 : 16, ispan = mdi_n ? (uint64_t)(mdi_n - 1) * mdi_stride + isize : isize;
        if (!rp_buf_resolve(c, ind, ispan, &a.ind, &a.ind_off) || (a.ind_off & 3)) {
            skip("indirect_buffer_unresolved", rec); return;
        }
        indirect_bytes = ispan;
        a.max_draws = 1; a.stride = (uint32_t)isize;
        if (mdi_n) {   // 整组：GPU 读计数，画 min(计数, mdi_n) 条
            if (!rp_buf_resolve(c, mcnt, 4, &a.cnt, &a.cnt_off) || (a.cnt_off & 3)) { skip("indirect_count_unresolved", rec); return; }
            a.max_draws = mdi_n; a.stride = (uint32_t)mdi_stride;
        }
        if (di) {
            const uint8_t *mem = NULL; uint64_t bytes = 0;
            const uint64_t isz = 1u << di->itype;
            // The GPU owns firstIndex/indexCount. Resolve the registered binding tail,
            // not a CPU-derived count, without reading index or argument bytes.
            if (!rp_pool_find(di->ibuf, isz, &mem, &bytes)) { skip("index_buffer_unresolved", rec); return; }
            uint64_t off = di->ibuf - (uint64_t)(uintptr_t)mem;
            if (off > bytes || !rp_buf_resolve(c, di->ibuf, bytes - off, &a.ibuf, &a.ioff) || (a.ioff & (isz - 1))) {
                skip("index_buffer_unresolved", rec); return;
            }
            a.itype = (uint32_t)di->itype; index_bytes = bytes - off;
        }
    } else if (quads) {
        uint32_t isz = di ? (di->itype == 0 ? 1 : di->itype == 1 ? 2 : 4) : 0;
        if (quads == EXP_QUADS && count / 4 == 0) return;   // 不足一个四边形：什么都不画
        if ((quads == EXP_GS_TSTRIP || quads == EXP_GS_FAN) && count < 3) return;
        if (quads == EXP_QSTRIP && count < 4) return;
        const uint64_t source_bytes = (uint64_t)count * isz;
        if (di && !index_snapshot.cpu && !rp_pool_find(di->ibuf, source_bytes, NULL, NULL)) { skip("index_buffer_unresolved", rec); return; }
        if (di && !index_snapshot.cpu && gs && rp_buf_gpu_pending(di->ibuf, source_bytes)) { skip("geometry_index_gpu_pending", rec); return; }
        const uint64_t cap = quads == EXP_QUADS ? (uint64_t)(count / 4) * 6 : quads == EXP_LOOP ? (uint64_t)count * 2 :
                             quads == EXP_QSTRIP ? (uint64_t)((count - 2) / 2) * 6 : (uint64_t)(count - 2) * 3;
        if (cap > UINT32_MAX) { skip("expanded_index_count_too_large", rec); return; }
        nvn_gpu_slice sl; nvn_gpu_err err = {0};
        nvn_gpu_rc rc = nvn_gpu_arena_alloc(c, cap * 4, 4, &sl, &err);
        if (!nvn_gpu_ok(rc) || !sl.cpu) { arena_fail_detail(rc, &err, cap * 4); skip("arena_alloc_failed", rec); return; }
        const uint8_t *src = index_snapshot.cpu ? index_snapshot.cpu : di ? (const uint8_t *)(uintptr_t)di->ibuf : NULL;
        const uint32_t mask = isz == 1 ? UINT8_MAX : isz == 2 ? UINT16_MAX : UINT32_MAX;
        const int64_t rv = restart ? (int64_t)(rp_S.restart.index & mask) : -1;
        uint32_t *dst = (uint32_t *)(void *)sl.cpu;
        uint32_t n;
        switch (quads) {
            case EXP_QUADS: n = quad_expand(src, isz, count, rv, dst); break;
            case EXP_LOOP: n = loop_expand(src, isz, count, rv, dst); break;
            case EXP_QSTRIP: n = qstrip_expand(src, isz, count, rv, gs, dst); break;
            case EXP_GS_FAN: n = gs_fan_expand(src, isz, count, rv, dst); break;
            default: n = src ? gs_tstrip_expand_ix(src, isz, count, rv, dst) : gs_tstrip_expand(count, dst); break;
        }
        if (!n) return;
        a.ibuf = sl.buf; a.ioff = sl.off; a.itype = 2; a.base_vertex = di ? di->base_vertex : dr->first; count = n;
    } else if (index_snapshot.cpu) {
        a.ibuf = index_snapshot.buf;
        a.ioff = index_snapshot.off;
        a.itype = 2;
        a.base_vertex = di->base_vertex;
    } else if (rst_rewrite) {
        uint32_t isz = di->itype == 0 ? 1 : di->itype == 1 ? 2 : 4;
        if (!rp_pool_find(di->ibuf, (uint64_t)count * isz, NULL, NULL)) { skip("index_buffer_unresolved", rec); return; }
        nvn_gpu_slice sl; nvn_gpu_err err = {0};
        nvn_gpu_rc rc = nvn_gpu_arena_alloc(c, (uint64_t)count * 4, 4, &sl, &err);
        if (!nvn_gpu_ok(rc) || !sl.cpu) { arena_fail_detail(rc, &err, (uint64_t)count * 4); skip("arena_alloc_failed", rec); return; }
        count = restart_rewrite((const uint8_t *)(uintptr_t)di->ibuf, isz, count, rst_rv, (uint32_t *)(void *)sl.cpu);
        a.ibuf = sl.buf; a.ioff = sl.off; a.itype = 2; a.base_vertex = di->base_vertex;
    } else if (di) {
        uint32_t isz = di->itype == 0 ? 1 : di->itype == 1 ? 2 : 4;
        const uint64_t ib_n = (uint64_t)count * isz;
        if (ib_pre_ok) { a.ibuf = ib_pre_buf; a.ioff = ib_pre_off; }
        else {
            const struct sm_env ib_open = ib_reg ? sm_env_now(c) : (struct sm_env){0};
            if (!rp_buf_resolve(c, di->ibuf, ib_n, &a.ibuf, &a.ioff)) { skip("index_buffer_unresolved", rec); return; }
            if (ib_reg && ib_n) ib_reuse_store(di->ibuf, ib_n, a.ibuf, a.ioff, &ib_open);
        }
        a.itype = (uint32_t)di->itype; a.base_vertex = di->base_vertex; index_bytes = ib_n;
    } else a.first = (uint32_t)dr->first;
    if (ind || g_hz_mask) {
        // 要拷的阶段：用驱动段、编译器没证明不读 c0 + 0x644
        uint8_t need = 0;
        if (ind) for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st]; i++)
            if (rp_prog_ent(g_prog, st)[i].src_kind == NVN_RB_DRV0 && !(g_prog->binst_unread >> st & 1)) need |= (uint8_t)(1u << st);
        const int hz = hz_on() && rec && rec == rp_draw_stream && !mdi_n;
        if (hz) {
            g_hz_mask |= need;
            // 通道还没开（这一笔会开它）：开之前前瞻一遍，本通道里后面的间接绘制一起拷
            int built = 0;
            if (rp_pass_is_open && !rp_pass_is_open() && g_hz_mask) { hz_build(c, rec, g_hz_mask); built = 1; }
            if (need) {
                struct hz_ent *e = hz_take(c, rec, ind, di != NULL, a.ind, a.ind_off, need);
                if (!e && !built) {   // 表里没有（前瞻停在前面 / 作废了 / 阶段不够）：收通道，从这一笔重新前瞻；刚建过还没有就走下面的逐笔拷
                    if (!rp_pass_is_open || rp_pass_is_open()) rp_perf_add(RP_PERF_BINST_CUT, 1);
                    rp_pass_flush(c); hz_build(c, rec, g_hz_mask);
                    e = hz_take(c, rec, ind, di != NULL, a.ind, a.ind_off, need);
                    if (e) rp_perf_add(RP_PERF_BINST_ONE, 1);
                } else if (e) rp_perf_add(RP_PERF_BINST_HZ, 1);
                if (e) for (int st = 0; st < RP_PROG_STAGES; st++) if (need >> st & 1) {
                    g_ind_drv[st] = e->sl[st]; fill_graphics_drv(&g_ind_drv[st], st, 0);
                    g_ind_drv_ok[st] = 1; g_lb[st].ok = 0;
                }
            }
        }
    }
    if (ind) {
        int copied = 0;
        for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st]; i++) {
            if (rp_prog_ent(g_prog, st)[i].src_kind != NVN_RB_DRV0 || g_ind_drv_ok[st]) continue;
            // 编译器证明这一阶段不读 c0 + 0x644（cbdp 真时顶点阶段对它的读已换成内建 BaseInstance，间接绘制的 firstInstance 直接生效）：
            //   不拷、不为拷贝收通道，驱动段走普通内容缓存（base_instance 那个字没人读）。未知 / 读的照旧拷。
            if (g_prog->binst_unread >> st & 1) continue;
            if (!alloc_copy(c, DRV0_BYTES, NULL, &g_ind_drv[st])) { skip("arena_alloc_failed", rec); return; }
            fill_graphics_drv(&g_ind_drv[st], st, 0);
            // Stay in the main command stream after any GPU producer; a pre-submit
            // transfer command would move this read before that producer.
            if (!copied) { rp_perf_add(RP_PERF_BINST_ONE, 1); if (!rp_pass_is_open || rp_pass_is_open()) rp_perf_add(RP_PERF_BINST_CUT, 1); rp_pass_flush(c); }
            nvn_gpu_copy_buf(c, a.ind, a.ind_off + (di ? 16 : 12),
                             g_ind_drv[st].buf, g_ind_drv[st].off + 0x644, 4);
            g_ind_drv_ok[st] = 1; g_lb[st].ok = 0; copied = 1;
        }
        if (copied) nvn_gpu_barrier(c, NVN_BARRIER_ORDER_INDIRECT_DATA_BIT | NVN_BARRIER_INVALIDATE_SHADER_BIT);   // transfer writes visible to driver uniform reads
    }
    static nvn_gpu_view tv[RP_PROG_STAGES][RP_PROG_ENT_MAX]; static nvn_gpu_samp ts[RP_PROG_STAGES][RP_PROG_ENT_MAX];
afbc_draw_rebind:;
    const uint64_t afbc_before = afbc_generation();
    char tl[520]; size_t tn = 0; tl[0] = 0;   // 逐笔日志用：这笔采样的贴图
    int narr[RP_PROG_STAGES] = {0};
    DT(RP_PERF_D_PREP);
    if (rp_rs_on() && rp_rs_live()) rs_pre_draw(c, g_prog);   // 内部分辨率：取视图之前把这笔不安全地读的缩放图换回原尺寸（关着时一句返回）
    const int prebind = split_ubo && !g_log_left && rp_sample_pin_begin && rp_sample_pin_end;
    struct rp_sample_stamp prebind_stamp;
    static struct rp_sample_slot *pending[RP_PROG_STAGES * RP_PROG_ENT_MAX];
    const uint64_t prebind_cpu_write = rp_cpu_write_gen;
    size_t npending = 0;
    int reuse = 0, prebind_complete = 0;
    if (prebind) {
        rp_sample_pin_begin(&prebind_stamp);
        reuse = g_prebind.cmd == c && g_prebind.prog == g_prog && !prebind_stamp.blocked &&
            g_prebind.cpu_write == prebind_cpu_write && g_prebind.tex_base == rp_S.tex_base &&
            g_prebind.samp_base == rp_S.samp_base && g_prebind.tex_n == rp_S.tex_pool_n &&
            g_prebind.samp_n == rp_S.samp_pool_n && !memcmp(&g_prebind.stamp, &prebind_stamp, sizeof prebind_stamp);
    } else rp_view_pin_begin();
    // 中断、切换现编程序或关闭诊断开关的这一笔不会发布取了一半的槽。
    g_prebind.cmd = NULL;
    const int stx = same_tex(g_prog, g_log_left != 0, lib_retry);
    static nvn_gpu_view tv_was[RP_PROG_STAGES][RP_PROG_ENT_MAX]; static nvn_gpu_samp ts_was[RP_PROG_STAGES][RP_PROG_ENT_MAX];
    if (stx == 1 && g_sm_mode == 2) { memcpy(tv_was, tv, sizeof tv_was); memcpy(ts_was, ts, sizeof ts_was); }
    if (!sm_take(SM_TEX, stx)) {
    for (int st = 0; st < RP_PROG_STAGES; st++) { const size_t n = ent_n(g_prog, st); memset(tv[st], 0, n * sizeof tv[st][0]); memset(ts[st], 0, n * sizeof ts[st][0]); memset(g_gimg[st], 0, n * sizeof g_gimg[st][0]); }
    g_sm.tex_ok = 0; const uint64_t up0 = g_sm_mode == 2 ? rp_res_thread_uploads() : 0; rp_view_track_begin(); int tex_simple = 1;
    for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st]; i++) {
        const nvn_gpu_layout_ent *e = &rp_prog_ent(g_prog, st)[i];
        if (same_tex_kind(e)) tex_simple = 0;   // 缓冲贴图 / 目标快照 / 用户常量里的句柄 / 池数组 / 存储图像 / 贴图数组：每笔都有别的输入
        if (e->src_kind == NVN_RB_TBUF) {
            if (!tbuf_prepare(c, e, st, rp_prog_dtt(g_prog, st)[i], rp_prog_dcls(g_prog, st)[i], &tv[st][i], rec)) goto draw_done;
            continue;
        }
        if (e->src_kind == NVN_RB_FBC) {   // 高级混合的目标快照：颜色目标 0 当前的视图（同挂附件的视图描述），采样器任意（片元只取纹素）
            if (!rt->n || !rt->color[0]) { skip("advanced_blend_target_unresolved", rec); goto draw_done; }
            tv[st][i] = rp_view_for(rt->color[0], rt->has_cview[0] ? &rt->cview[0] : NULL, c);
            ts[st][i] = rp_sampler_for_query();
            continue;
        }
        if (e->src_kind == NVN_RB_FBC) {   // 高级混合的目标快照：颜色目标 0 当前的视图（同挂附件的视图描述），采样器任意（片元只取纹素）
            if (!rt->n || !rt->color[0]) { skip("advanced_blend_target_unresolved", rec); goto draw_done; }
            tv[st][i] = rp_view_for(rt->color[0], rt->has_cview[0] ? &rt->cview[0] : NULL, c);
            ts[st][i] = rp_sampler_for_query();
            continue;
        }
        if (e->src_kind == NVN_RB_TEXU) {   // 句柄在用户常量缓冲里：读句柄，取视图 / 采样器走与 NVN_RB_TEX 同一组函数
            if (e->count != 1 || e->src_reg2 >= g_prog->nusrc) { skip("uniform_handle_shape", rec); goto draw_done; }
            int tid = 0, sid = 0; const char *bad = usrc_ids(st, &g_prog->usrc[e->src_reg2], &tid, &sid);
            if (bad) { skip(bad, rec); goto draw_done; }
            int unb = 0;
            tv[st][i] = sampled_view(g_prog, lib_retry, &unb, 1, tid, rp_prog_dtt(g_prog, st)[i], rp_prog_dcls(g_prog, st)[i], 0, c, NULL);
            if (unb) {
                const struct rp_prog *np = lib_fallback_graphics(g_prog, &lib_retry, prim, rt, prebind);
                if (np) { g_prog = np; rp_pso_dirty = 1; goto draw_rebind; }
                if (unb == RP_DECL_NUMERIC_MISMATCH) { skip("sampled_numeric_fallback_failed", rec); goto draw_done; }
                tv[st][i] = rp_view_by_ubo_handle_decl(tid, rp_prog_dtt(g_prog, st)[i], rp_prog_dcls(g_prog, st)[i], c, NULL);
            }   // 没登记的号绑零贴图（Ryujinx null 贴图），不跳整笔
            // 立即数采样器池下标（#1594 片 3）：号没登记 = Ryujinx 的空采样器，绑默认采样器、整笔照画（片 6，不拿别的已登记采样器顶替）；
            //   登记了但后端建不出的仍具名跳过。samp_pool = 0（离线库登记号）口径不变
            const int const_samp = g_prog->usrc[e->src_reg2].samp_pool;
            ts[st][i] = const_samp ? rp_samp_for_const_handle(sid, tid, rp_S.samp_base, rp_S.samp_pool_n) : rp_samp_or_default(sid, tid);
            if (!ts[st][i] && const_samp) { skip("const_sampler_unresolved", rec); goto draw_done; }
            if (g_log_left && tn < sizeof tl - 40) tn += (size_t)snprintf(tl + tn, sizeof tl - tn, " u%d.%u+%#x=#%d/s%d", st, (unsigned)e->src_reg, (unsigned)e->src_off, tid, sid);
            continue;
        }
        if (e->src_kind == NVN_RB_TEXP || e->src_kind == NVN_RB_SAMPP) {   // 整池数组：池快照（取法见 pool_table_resolve，计算派发共用）
            const char *why = pool_table_resolve(c, g_prog, st, i, pool_row(st));
            if (why) { skip(why, rec); goto draw_done; }
            continue;
        }
        if (e->src_kind == NVN_RB_IMG && e->cls == NVN_GPU_RES_IMAGE_TBUF) {   // 图形阶段 imageBuffer：缓冲视图（见 image_tbuf_resolve）
            const char *why = image_tbuf_resolve(c, g_prog, st, i, st, &tv[st][i]);
            if (why) { skip(why, rec); goto draw_done; }
            continue;
        }
        if (e->src_kind == NVN_RB_IMG) {   // 图形阶段存储图像：与计算派发同一解析（image_resolve），句柄取这一阶段 BindImage 的槽
            const char *why = image_resolve(c, g_prog, st, i, st, &tv[st][i], &g_gimg_snap[st][i]);
            if (why) {
                const struct rp_prog *np = lib_fallback_graphics(g_prog, &lib_retry, prim, rt, prebind);   // 出库版声明与实绑不符：身份标坏换现编版，同一笔重绑
                if (np) { g_prog = np; rp_pso_dirty = 1; goto draw_rebind; }
                skip(why, rec); goto draw_done;
            }
            g_gimg[st][i] = &g_gimg_snap[st][i];
            continue;
        }
        if (e->src_kind != NVN_RB_TEX) continue;
        if (e->src_reg >= RP_NTEX || (e->src_reg2 != UINT16_MAX && e->count != 1) || !samp2_shape_ok(e->src_reg2)) {
            skip("separate_texture_shape", rec); goto draw_done;
        }
        if (e->count > 1) {
            if (e->count > RP_TEXARR_MAX || narr[st]++) { skip("texture_array_unsupported_shape", rec); goto draw_done; }
            for (uint32_t k = 0; k < e->count; k++) {
                int slot = (int)(e->src_reg + k) - RP_HANDLE_TABLE_FIRST_SLOT;
                uint64_t hk = slot >= 0 && slot < 32 ? rp_S.tex[st][slot] : 0;
                int unb = 0;
                g_av[st][k] = sampled_view(g_prog, lib_retry, &unb, 0, hk ? (int)(hk & 0xFFFFF) : rp_S.tex_base, rp_prog_dtt(g_prog, st)[i], rp_prog_dcls(g_prog, st)[i], 1, c, NULL);
                if (unb) {
                    const struct rp_prog *np = lib_fallback_graphics(g_prog, &lib_retry, prim, rt, prebind);
                    if (np) { g_prog = np; rp_pso_dirty = 1; goto draw_rebind; }
                    g_av[st][k] = rp_view_by_id_decl(hk ? (int)(hk & 0xFFFFF) : rp_S.tex_base, rp_prog_dtt(g_prog, st)[i], rp_prog_dcls(g_prog, st)[i], 1, c, NULL);
                }
                g_as[st][k] = rp_samp_or_default(hk ? (int)(hk >> 20) : rp_S.samp_base, hk ? (int)(hk & 0xFFFFF) : rp_S.tex_base);
                if (hk && !g_as[st][k]) { skip("sampler_slot_unresolved", rec); goto draw_done; }
            }
            // 已知声明的空元素直接取同类型零贴图；未知声明沿用首个有效视图。采样器仍共用首个有效项。
            { nvn_gpu_view fv = NULL; nvn_gpu_samp fs = NULL;
              for (uint32_t k = 0; k < e->count && !(fv && fs); k++) { if (!fv) fv = g_av[st][k]; if (!fs) fs = g_as[st][k]; }
              for (uint32_t k = 0; k < e->count; k++) { if (!g_av[st][k] && !rp_prog_dtt(g_prog, st)[i]) g_av[st][k] = fv; if (!g_as[st][k]) g_as[st][k] = fs; } }
            continue;
        }
        struct rp_sample_slot *slot = prebind && e->count == 1 && e->cls == NVN_GPU_RES_TEX_SAMP && e->src_reg2 == UINT16_MAX
            ? &g_prebind.slots[st][i] : NULL;
        if (slot && reuse && !rp_args_dirty[st] && rp_args_ubo[st] && slot->serial) {
            tv[st][i] = slot->view;
            ts[st][i] = slot->sampler;
            rp_view_track_note(slot->cpu);   // 不经取视图：照备忘命中报给沿用跟踪（nvk_draw_same），否则下一笔的贴图类判定漏掉这张的依赖
            continue;
        }
        if (slot) slot->serial = 0;
        uint64_t h = graphics_tex_handle(st, e->src_reg);
        tex_t tsnap, *tt = g_log_left ? &tsnap : NULL;   // 登记快照只给逐笔日志用：日志关时不拷
        if (rp_decl_where) rp_decl_where(st, e->src_reg, rp_S.skey[st]);   // 诊断：「贴图类型不符」行带上阶段 / 槽 / 着色器键
        { int unb = 0;
          tv[st][i] = sampled_view(g_prog, lib_retry, &unb, 0, h ? (int)(h & 0xFFFFF) : rp_S.tex_base, rp_prog_dtt(g_prog, st)[i], rp_prog_dcls(g_prog, st)[i], 0, c, tt);
          if (unb) {
              const struct rp_prog *np = lib_fallback_graphics(g_prog, &lib_retry, prim, rt, prebind);
              if (np) { g_prog = np; rp_pso_dirty = 1; goto draw_rebind; }
              if (unb == RP_DECL_NUMERIC_MISMATCH) { skip("sampled_numeric_fallback_failed", rec); goto draw_done; }
              tv[st][i] = rp_view_by_id_decl(h ? (int)(h & 0xFFFFF) : rp_S.tex_base, rp_prog_dtt(g_prog, st)[i], rp_prog_dcls(g_prog, st)[i], 0, c, tt);
          } }
        if (rp_decl_where) rp_decl_where(-1, -1, NULL);
        if (tt && tn < sizeof tl - 56) {
            int id = h ? (int)(h & 0xFFFFF) : rp_S.tex_base;
            if (tt->serial) {
                uint32_t pk[2] = {0, 0}; char pks[24];
                if (!tt->mem || tt->L.size < 8 || rp_cpu_peek(tt->mem, pk, sizeof pk)) snprintf(pks, sizeof pks, "%08x%08x", (unsigned)pk[0], (unsigned)pk[1]);
                else snprintf(pks, sizeof pks, "读不到");   // 无读权限单独标出，别当成全 0
                tn += (size_t)snprintf(tl + tn, sizeof tl - tn, " t%d.%u=#%llu(%#x %dx%d 态%x 存%s 标%#x 池%#x 包%d)", st, (unsigned)e->src_reg, (unsigned long long)tt->serial, (unsigned)tt->d.format, tt->d.width, tt->d.height, (unsigned)rp_tex_debug_state(tt->serial),
                                       pks, (unsigned)tt->d.flags, tt->pool ? (unsigned)tt->pool->flags : 0xffffu, (int)tt->has_layout);
            } else tn += (size_t)snprintf(tl + tn, sizeof tl - tn, " t%d.%u=#%d(无)", st, (unsigned)e->src_reg, id);
            if (tt->serial && tn < sizeof tl - 72) {   // 逐笔日志补：贴图目标 / 层数 / 级数、着色器声明的目标、登记视图的目标与层范围（查数组贴图层寻址用）
                tex_t t2; view_t v2; int hv2 = 0;
                if (rp_tex_snap_by_id(id, &t2, &v2, &hv2))
                    tn += (size_t)snprintf(tl + tn, sizeof tl - tn, "[目标%d 深%d 级%d 声明%d 视%d:目标%d/%d 层%u+%u/%d]", (int)tt->d.target, (int)tt->d.depth, (int)tt->d.levels, (int)rp_prog_dtt(g_prog, st)[i] - 1,
                                           hv2, hv2 ? (int)v2.target : -1, hv2 ? (int)v2.set_target : 0, hv2 ? (unsigned)v2.min_layer : 0u, hv2 ? (unsigned)v2.nlayers : 0u, hv2 ? (int)v2.set_layers : 0);
            }
        }
        if (e->src_reg2 != UINT16_MAX && (e->src_reg2 & NVN_GPU_SAMP2_CONST)) {
            // 类型 3 句柄（#1594）：采样器号 = 贴图字高 12 位 | 着色器里的立即数池下标（const_samp_id，同 Ryujinx ReadPackedId），
            //   硬件按当前绑定的采样器池取——登记号 = 采样器号 + 池起点（号 0 取池第 0 项）。不经 NVN 采样器槽。
            //   号没登记 = Ryujinx 的空采样器：绑默认采样器、整笔照画（片 6），不拿别的已登记采样器顶替；登记了但后端建不出的仍具名跳过。
            ts[st][i] = rp_samp_for_const_handle(const_samp_id((uint32_t)h, e->src_reg2 & NVN_GPU_SAMP2_ID_MASK) + rp_S.samp_base, h ? (int)(h & 0xFFFFF) : rp_S.tex_base,
                                                 rp_S.samp_base, rp_S.samp_pool_n);
            if (!ts[st][i]) { skip("const_sampler_unresolved", rec); goto draw_done; }
        } else if (e->src_reg2 != UINT16_MAX) {
            if (!rp_S.samp_bound[st][e->src_reg2]) { skip("separate_sampler_unbound", rec); goto draw_done; }
            uint64_t sh = rp_S.samp[st][e->src_reg2];
            ts[st][i] = rp_samp_or_default((int)(sh >> 20), h ? (int)(h & 0xFFFFF) : rp_S.tex_base);
            if (!ts[st][i]) { skip("separate_sampler_unresolved", rec); goto draw_done; }
        } else ts[st][i] = rp_samp_or_default(h ? (int)(h >> 20) : rp_S.samp_base, h ? (int)(h & 0xFFFFF) : rp_S.tex_base);
        if (slot && !prebind_stamp.blocked && h && tv[st][i] && ts[st][i]) {
            *slot = (struct rp_sample_slot){.view = tv[st][i], .sampler = ts[st][i],
                .tex_id = (int)(h & 0xFFFFF), .samp_id = (int)(h >> 20)};
            pending[npending++] = slot;
        }
    }
    { struct rp_view_track t; const int tr = rp_view_track_end(&t);
      if (stx == 1 && g_sm_mode == 2 && rp_res_thread_uploads() != up0) { uint64_t rp_res_thread_upload_last(int *how); int how = 0; const uint64_t ser = rp_res_thread_upload_last(&how);
          int st = 1; const uint64_t ls = nvn_dirty_log_serial ? nvn_dirty_log_serial(&st) : 0;
          uint64_t rp_res_thread_upload_prevser(void);
          char why[400]; snprintf(why, sizeof why, "完整路径上传了 %llu 次贴图，最近一张序号 %llu、方式 %d（1 整张 / 2 脏行，+4 走日志，+8 加保护没落地）；记下时日志序号 %llu（CPU 内容 %d）/ 现在 %llu（写完 %d）；这张贴图上一次读日志时序号 %llu",
                   (unsigned long long)(rp_res_thread_uploads() - up0), (unsigned long long)ser, how, (unsigned long long)g_sm.track.lser, g_sm.track.cpu, (unsigned long long)ls, st, (unsigned long long)rp_res_thread_upload_prevser()); same_red(SM_TEX, why); }
      if (stx == 1 && g_sm_mode == 2) for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st] && i < RP_PROG_ENT_MAX; i++)
          if (tv_was[st][i] != tv[st][i] || ts_was[st][i] != ts[st][i]) {
              char why[200]; snprintf(why, sizeof why, "阶段 %d 项 %u（来源 %d 寄存器 %d）：视图 %p→%p 采样器 %p→%p", st, i, rp_prog_ent(g_prog, st)[i].src_kind, rp_prog_ent(g_prog, st)[i].src_reg, (void *)tv_was[st][i], (void *)tv[st][i], (void *)ts_was[st][i], (void *)ts[st][i]);
              same_red(SM_TEX, why); st = RP_PROG_STAGES; break; }
      same_tex_store(g_prog, tr && tex_simple && !lib_retry, &t); }
    }
    if (afbc_before != afbc_generation()) goto afbc_draw_retry;
    DT(RP_PERF_D_TEX);
    // 按这一笔真正取到的视图和池快照落清除，避免再按槽号推断采样来源。挂起表为空时不收集。
    if (rp_pass_parked()) {
        // 每阶段至多有一组定长数组，每个其余布局项至多一个视图或池快照。
        static rp_pass_read rd[RP_PROG_STAGES * (RP_PROG_ENT_MAX + RP_TEXARR_MAX)];
        int nr = 0;
        for (int st = 0; st < RP_PROG_STAGES; st++)
            for (uint32_t i = 0; i < g_prog->nent[st]; i++) {
                const nvn_gpu_layout_ent *e = &rp_prog_ent(g_prog, st)[i];
                if (e->src_kind == NVN_RB_TEXP) {
                    rd[nr++] = (rp_pass_read){.pool = g_ptd[st][i]};
                    continue;
                }
                if (e->src_kind == NVN_RB_TEX && e->count > 1) {
                    for (uint32_t k = 0; k < e->count; k++) {
                        nvn_gpu_tex tex = nvn_gpu_view_texture(g_av[st][k]);
                        if (tex) rd[nr++] = (rp_pass_read){.tex = tex, .view = g_av[st][k]};
                    }
                } else if (tv[st][i]) {
                    nvn_gpu_tex tex = nvn_gpu_view_texture(tv[st][i]);
                    if (tex) rd[nr++] = (rp_pass_read){.tex = tex, .view = tv[st][i]};
                }
            }
        rp_pass_land_reads(c, rd, nr);
    }
    if (g_compute_access.n) {
        int need = 0;
        // 只碰本笔真正读取的绑定：不按派发次数、通道次数或某个着色器键加屏障。
#define ACCESS_READ(value) do { int ar_ = (value); if (ar_ < 0) { skip("graphics_read_span_unresolved", rec); goto draw_done; } need |= ar_; } while (0)
        ACCESS_READ(compute_read_buf(a.ind, a.ind_off, indirect_bytes));
        ACCESS_READ(compute_read_buf(a.cnt, a.cnt_off, a.cnt ? 4 : 0));
        ACCESS_READ(compute_read_buf(a.ibuf, a.ioff, index_bytes));
        for (int i = 0; i < 16 && !need; i++) if (streams >> i & 1) ACCESS_READ(compute_read_buf(vb_buf[i], vb_off[i], rp_S.vbuf[i].size));
        for (int st = 0; st < RP_PROG_STAGES && !need; st++) for (uint32_t i = 0; i < g_prog->nent[st] && !need; i++) {
            const nvn_gpu_layout_ent *e = &rp_prog_ent(g_prog, st)[i];
            if (e->src_kind == NVN_RB_CBUF) {
                nvn_gpu_binding mirror;
                if (cbuf_mirror(c, st, i, &rp_S.ubo[st][e->src_reg], &mirror) == CBUF_MIRROR)
                    ACCESS_READ(compute_read_buf(mirror.u.b.buf, mirror.u.b.off, mirror.u.b.len));
                continue;
            }
            if (!(e->access & NVN_GPU_ACC_R)) continue;
            if (e->src_kind == NVN_RB_SBUFP || e->src_kind == NVN_RB_UBOP) {
                const p_bind_buf *sb = e->src_reg < 16 ? (e->src_kind == NVN_RB_UBOP ? &rp_S.ubo[st][e->src_reg] : &rp_S.ssbo[st][e->src_reg]) : NULL;
                if (g_sb_ok[st][i] && sb) { uint64_t wa, wl; (void)sb_window(sb, e->src_kind == NVN_RB_SBUFP, &wa, &wl); ACCESS_READ(compute_read_buf(g_sb_buf[st][i], g_sb_off[st][i], wl)); }
                else if (sb && sb_unmapped(sb) && e->src_kind == NVN_RB_SBUFP) ACCESS_READ(compute_read_buf(rp_buf_for_null_storage(), 0, 0x10000));
            } else if (e->src_kind == NVN_RB_SBUFQ) {   // 推常量槽里的存储缓冲：准备阶段解析好的那一段（g_uboa_*）
                if (g_uboa_ok[st][i]) ACCESS_READ(compute_read_buf(g_uboa_buf[st][i], g_uboa_off[st][i], g_uboa_len[st][i]));
            } else if (e->src_kind == NVN_RB_TEXP) {
                ACCESS_READ(compute_read_pool(g_ptd[st][i]));
            } else if (e->src_kind == NVN_RB_IMG) {
                ACCESS_READ(compute_read_view(tv[st][i]));
            } else if (e->src_kind == NVN_RB_TEX || e->src_kind == NVN_RB_TEXU || texel_tmp(e)) {
                if (e->count > 1) { for (uint32_t k = 0; k < e->count && !need; k++) ACCESS_READ(compute_read_view(g_av[st][k])); }
                else ACCESS_READ(compute_read_view(tv[st][i]));
            }
        }
#undef ACCESS_READ
        if (need) {
            rp_pass_flush(c);
            uint32_t game_barrier = rp_pass_take_barrier();
            // 游戏屏障可能只挡片元（后端按 NVN 位收窄）：要顺带发布计算写给顶点阶段，带上着色器失效位让后端照旧全屏障
            if (game_barrier) nvn_gpu_barrier(c, game_barrier | NVN_BARRIER_INVALIDATE_SHADER_BIT);
            else nvn_gpu_compute_to_graphics(c);
            g_compute_access.n = 0;   // 同一发布覆盖此前全部计算写；重复读不会再加屏障
        }
    }
    if (!xfb_prepare(c, rec)) goto draw_done;
    nvn_gpu_buf tfc_buf = NULL; uint64_t tfc_off = 0;
    if (tfc_addr) {
        rp_pass_flush(c);   // 计数可能就是本通道里刚暂停写进的：结束通道让后端补「捕获写 → 之后读」的屏障
        if (!rp_buf_resolve(c, tfc_addr, 4, &tfc_buf, &tfc_off)) { skip("transform_feedback_count_unresolved", rec); goto draw_done; }
    }
    uint32_t color_write_mask = draw_color_mask(&rp_S, g_prog);   // 既有诊断 nvk_fullmask 在里面：管线与附件选择必须用同一掩码
    // 超集通道（见 rp_pass.c）：这一笔要是不读「超集里多挂、它自己不写」的那些槽的图，就允许挂全部槽、不收通道。
    // 读到了（自采样）就照旧按写掩码开通道。判不准一律当读到：存储图像、句柄解析不出、表满。
    { uint8_t ex = rp_pass_superset_extra(color_write_mask, rec);
      int ok = 0;
      if (ex) {
          ok = 1;
          uint64_t es[8]; nvn_gpu_tex eb[8]; int ne = 0;
          for (int i = 0; i < 8; i++) if (ex >> i & 1) { const tex_t *t = rp_pass_slot_tex(i); if (!t || !t->serial) { ok = 0; break; } es[ne++] = t->serial; }
          const uint64_t gen = rp_tex_reg_gen();
          const uint64_t sgen = misc_fast ? rp_tex_ser_gen() : 0;
          int sup_hit = 0;
          if (misc_fast && ok && g_sup_c.ok && g_sup_c.pg == g_prog && g_sup_c.ex == ex && g_sup_c.ne == ne &&
              g_sup_c.treg_gen == gen && g_sup_c.ser_gen == sgen && g_sup_c.tex_all == rp_V.all &&
              g_sup_c.tex_base == rp_S.tex_base && !memcmp(g_sup_c.es, es, (size_t)ne * sizeof es[0]) &&
              !memcmp(g_sup_c.tex_v, rp_V.tex, sizeof g_sup_c.tex_v) &&
              !memcmp(g_sup_c.img_v, rp_V.img, sizeof g_sup_c.img_v)) {
              ok = g_sup_c.res; sup_hit = 1;
#ifdef S2A_TEST_SEL_MEMO
              g_sup_c_hits++;
#endif
          }
          if (!sup_hit && ok) {
              for (int j = 0; j < ne; j++) eb[j] = rp_tex_backend_by_serial(es[j]);
              int cacheable = misc_fast;
              static tex_t sn;
              for (int st = 0; st < RP_PROG_STAGES && ok; st++)
                  for (uint32_t i = 0; i < g_prog->nent[st] && ok; i++) {
                      const nvn_gpu_layout_ent *e = &rp_prog_ent(g_prog, st)[i];   // S2Arm：曲面细分阶段的条目不在 ent[] 里
                      if (e->src_kind == NVN_RB_IMG) { cacheable = 0; ok = 0; break; }
                      int ids[2 * RP_TEXARR_MAX]; int nid = 0;
                      if (e->src_kind == NVN_RB_TEXU) {
                          cacheable = 0;
                          int tid = 0, sid = 0;
                          if (e->src_reg2 >= g_prog->nusrc || usrc_ids(st, &g_prog->usrc[e->src_reg2], &tid, &sid)) { ok = 0; break; }
                          ids[nid++] = tid;
                      } else if (e->src_kind == NVN_RB_TEX) {
                          uint32_t cnt = e->count > 1 ? e->count : 1;
                          if (cnt > sizeof ids / sizeof ids[0]) { ok = 0; break; }
                          for (uint32_t k = 0; k < cnt; k++) {
                              int slot = (int)e->src_reg + (e->count > 1 ? (int)k - RP_HANDLE_TABLE_FIRST_SLOT : 0);
                              if (slot < 0 || slot >= (e->count > 1 ? 32 : 40)) continue;
                              uint64_t h = graphics_tex_handle(st, (unsigned)slot);
                              ids[nid++] = h ? (int)(h & 0xFFFFF) : rp_S.tex_base;
                          }
                      } else continue;
                      for (int k = 0; k < nid && ok; k++) {
                          // 句柄 → (序号, 后端图) 按登记表代号缓存：同一代里句柄对应的登记不变，不必每笔都在锁里拷整份快照
                          enum { SUPC = 4096 };
                          static struct { uint64_t gen, serial; nvn_gpu_tex be; int id; uint8_t has; } cache[SUPC];
                          unsigned ci = (unsigned)ids[k] & (SUPC - 1);
                          if (cache[ci].gen != gen + 1 || cache[ci].id != ids[k]) {
                              cache[ci].gen = gen + 1; cache[ci].id = ids[k];
                              cache[ci].has = (uint8_t)rp_tex_snap_by_id(ids[k], &sn, NULL, NULL);
                              cache[ci].serial = cache[ci].has ? sn.serial : 0;
                              cache[ci].be = cache[ci].has ? rp_tex_backend_by_serial(sn.serial) : NULL;
                          }
                          if (!cache[ci].has) continue;   // 没登记的句柄：采不到渲染目标
                          for (int j = 0; j < ne; j++) if (cache[ci].serial == es[j] || (cache[ci].be && cache[ci].be == eb[j])) { ok = 0; break; }
                      }
                  }
              if (cacheable) {
                  g_sup_c.ok = 1; g_sup_c.res = ok; g_sup_c.ne = ne; g_sup_c.ex = ex; g_sup_c.pg = g_prog;
                  g_sup_c.tex_base = rp_S.tex_base; g_sup_c.tex_all = rp_V.all; g_sup_c.treg_gen = gen; g_sup_c.ser_gen = sgen;
                  memcpy(g_sup_c.es, es, (size_t)ne * sizeof es[0]);
                  memcpy(g_sup_c.tex_v, rp_V.tex, sizeof g_sup_c.tex_v);
                  memcpy(g_sup_c.img_v, rp_V.img, sizeof g_sup_c.img_v);
              } else if (misc_fast) g_sup_c.ok = 0;
          }
      }
      rp_pass_superset_allow(ok); }
    rp_pass_want_layered(c, g_prog->layer_out);   // 写层号的程序按分层通道画（八方旅人 32x32x32 调色 LUT：每个实例写一层）
    if (g_prog->adv_blend) rp_pass_force_feedback();   // 高级混合：片元读本笔之前的颜色附件，快照每笔重拍（不等游戏屏障）
    rp_pass_want_slice(c, g_prog->layer_sel ? (int)g_layer_cur : -1);   // 选层折叠：这一遍只挂目标第 g_layer_cur 层
    pass_store_order(c, streams);   // 前光栅阶段写与本通道已有访问同址：先结束通道（rp_pass.c rp_pass_sb_hit）
    rp_pass_prepare_draw(c, color_write_mask);   // 有效写掩码与像素区域共同决定这一笔的通道
    int depth_access = 0;
    if (rp_S.ds.dt) {
        if (rp_S.ds.dw) depth_access = RP_NOTE_DEPTH_WRITE;
        else if (rp_S.ds.df != NVN_DEPTH_FUNC_ALWAYS) depth_access = RP_NOTE_DEPTH_RO;
    }
    rp_pass_ds_next(c, (draw_uses_ds(&rp_S) ? RP_NOTE_DS : 0) | depth_access);
    rp_pass_fs_next(!di && !ind && !mcnt && dr->count >= 3 && dr->count <= 4 && !rp_S.color.blend_en, color_write_mask);   // 诊断 nvk_diag_fs_dontcare
    int cold_active = 0;
    if (g_prog->cold && dr && !di && !ind && !tfc_addr && !quads && !a.ibuf && count &&
        !dr->base_instance && (dr->instances == 0 || dr->instances == 1) &&
        nvn_gpu_pipe_lookup && nvn_vk_pipe_demand_cold_kick && nvn_vk_cold_guard_auto &&
        nvn_vk_cold_guard_draw && rp_cold_submit_scope && rp_pass_slot_planned &&
        rp_pass_is_open && !rp_pass_is_open()) {
        nvn_gpu_draw_args direct = a;
        direct.prim = prim; direct.count = count; direct.instances = 1;
        const nvn_gpu_pipe_desc recipe = replay_pipe_desc(&rp_S, g_prog, rt, prim, quads, zattr, zstream, &decoded, clip_neg1,
                                                          color_write_mask, pass_slot_mask(1), 1, g_layer_cur, 1, rec);
        cold_active = cold_prepare(c, &recipe, &direct);
    }
    if (!rp_pass_begin(c)) { skip("pass_begin_failed", rec); goto draw_done; }
    pass_store_note();
    if (afbc_before != afbc_generation()) goto afbc_draw_retry;
    DT(RP_PERF_D_PASS);   // 开通道单独记；打印时与取管线合成原来那一项，另出一行细分
    for (int st = 0; st < RP_PROG_STAGES; st++) { g_bind_keep[st] = !rp_args_dirty[st] && !rp_bind_dirty[st]; g_bind_part_dirty[st] = !rp_args_dirty[st] && rp_bind_dirty[st]; }
    g_pipe_set = 0;   // 换管线会把两个阶段都立脏，绑定状态变没变要在那之前取
    // 深度模板状态（测试 / 写 / 比较 / 模板函数与操作）进管线描述：通道没重开时也要在这里重取，否则沿用上一笔的深度设置
    if (rp_dss_dirty) rp_pso_dirty = 1;
    // 命令对象的地址可被新段复用，新段必须重新绑定管线。
    const uint64_t seg_serial = rp_seg_serial();
    if (rp_pso_dirty || !g_pipe || g_pipe_cmd != c || g_pipe_seg != seg_serial) {
        // 配方有没有可能变：只有状态真的变了（或本 cmd 还没取过管线）才值得记预热清单。换 cmd 时
        // g_pipe 会重取一次，但配方与上一笔相同——每次都记的话真机每帧 130 次配方序列化 + 散列，
        // 「开通道与取管线」会多 1 毫秒左右（旧包基线 4.35、预热包 5.3–6.05 就是这笔）。
        const int recipe_new = rp_pso_dirty || !g_pipe;
        nvn_gpu_pipe_desc pd = replay_pipe_desc(&rp_S, g_prog, rt, prim, quads, zattr, zstream, &decoded, clip_neg1,
                                                color_write_mask, pass_slot_mask(0), rp_pass_ds_attached(), g_layer_cur, 0, rec);
#if defined(__OHOS__)
        if (nvk_prog_pairs_rt_note && nvk_prog_pairs_drawn && recipe_new) {   // 状态变了才来：同一配方的后续绘制不进这里
            nvk_prog_pairs_rt_note(pd.cfmt, g_prog->color_out_mask, rp_frame());
            for (int st = 0; st < 5; st++) if (rp_S.bser[st] && (!st || rp_S.bser[st] != rp_S.bser[st - 1])) nvk_prog_pairs_drawn(rp_S.bser[st]);
        }
#endif
        g_ms_off = pd.samples > 1 && !rp_S.ms.enable;   // 描述里 ms 只剩 a2c（replay_pipe_desc），游戏开没开多重采样读原状态
        nvn_gpu_pipe np = NULL; nvn_gpu_err err = {0};
        const uint64_t pg0_ = tm_ ? dt_now() : 0;
        // 失败表（见 rp_pfail_kind）：表空时不算摘要；在表里 / 还在退避期的不交后端，跳过这笔
        const int vids = (caps_cached()->caps & NVN_GPU_CAP_VERTEX_INPUT_DYNAMIC) != 0;
        if (vids && nvn_gpu_set_vertex_input) {
            if (!nvn_gpu_ok(nvn_gpu_set_vertex_input(c, pd.attr, pd.stream, &err))) {
                if (nvn_unimpl("gpu", "vertex_input_dynamic", rec) == 1)
                    nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err.why);
                g_skips++; g_pipe = NULL; goto draw_done;
            }
        }
        const int pf_have = g_pipe_bad.n || g_pipe_retry.n;
        rp_pfail_k pfk = {0, 0}; if (pf_have) pfk = rp_pfail_key(&pd, vids);
        if (pf_have && rp_pfail_hit(&pfk)) { nvn_unimpl("gpu", "pipe_get_cached_fail", rec); g_skips++; g_pipe = NULL; goto draw_done; }
        const poly_st pf_poly0 = pd.poly;   // 点 / 线退回填充重试会改描述；失败表的键按本笔原样算
        int fu_skip = 0;
        nvn_gpu_rc r = rp_fu_enabled() ? rp_draw_pipe_async(&pd, rt, &np, &err, &fu_skip)
                                       : rp_pipe_get_sync(&pd, &np, &err);
        if (!fu_skip && r.code == NVN_GPU_E_UNSUPPORTED && rp_S.poly.mode != NVN_POLYGON_MODE_FILL) {   // 设备没有点 / 线填充模式：记一笔，照旧按填充画（不让这笔绘制消失）
            nvn_unimpl("gpu", "polygon_mode_not_fill", rec);
            pd.poly.mode = NVN_POLYGON_MODE_FILL; memset(&err, 0, sizeof err);
            r = rp_pipe_get_sync(&pd, &np, &err);
        }
        if (fu_skip) {   // 首次缺管线、本笔可安全丢：跳过（后台建，下几笔/下帧再画）
            rp_fu_skip_note(fu_skip); g_skips++; g_pipe = NULL; goto draw_done;
        }
        if (!nvn_gpu_ok(r)) {
            char logic_name[32];
            const char *name = "pipe_get";
            if (r.code == NVN_GPU_E_UNSUPPORTED && rp_S.color.logic_op != NVN_LOGIC_OP_COPY) {
                snprintf(logic_name, sizeof logic_name, "logic_op_%u", (unsigned)rp_S.color.logic_op);
                name = logic_name;
            }
            if (r.code == NVN_GPU_E_UNSUPPORTED && name != logic_name) {   // #977：实例除数大于 1，设备没有除数扩展 / 超上限
                for (int i = 0; i < 16; i++)
                    if (pd.attr[i].fmt && pd.attr[i].stream < 16 && pd.stream[pd.attr[i].stream].divisor > 1) { name = "vertex_divisor_gt1"; break; }
            }
            const uint64_t un = nvn_unimpl("gpu", name, rec);
            if (rp_pfail_kind(r.code) != RP_PFAIL_NONE) {   // 记表 + 每类第一次打红行（带原因、签名、程序键）
                if (!pf_have) { const poly_st cur = pd.poly; pd.poly = pf_poly0; pfk = rp_pfail_key(&pd, vids); pd.poly = cur; }
                rp_pfail_note(pfk, &pd, r.code, err.why);
            }
            else if (un == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err.why);   // 不记表的（会话关闭 / 设备丢失）照旧只报首行
            g_skips++; g_pipe = NULL; goto draw_done;
        }
        if (pf_have) rp_pfail_ok(&pfk);
        g_pipe = np; g_pipe_cmd = c; g_pipe_seg = seg_serial;
        if (recipe_new && nvk_pipe_warm_note_prog) nvk_pipe_warm_note_prog(&pd, g_prog, np);   // 下一局按这份配方提前建（验收看后端 warm 命中）；np 带清单标签，已记过的管线只加计数
        nvn_gpu_set_pipe(c, g_pipe); g_pipe_set = 1;
        if (tm_) rp_perf_add(RP_PERF_D_PGET, dt_now() - pg0_);   // 后端取管线 + 设管线（含在取管线那一项里）
        // 换管线：只有绑定布局（set / binding / 类别 / 数量）变了的阶段才立脏重发；布局没变时后端按管线布局自己判描述符组归属。
        for (int st = 0; st < RP_PROG_STAGES; st++) if (!prog_layout_same(g_lb[st].ok ? g_lb[st].pg : NULL, g_prog, st)) rp_args_dirty[st] = 1;
    }
    // #1015：多重采样目标上游戏关了多重采样。Vulkan 没有「目标多重采样、光栅按单样本」的开关（iOS 写满 sample_mask 的做法在 Vulkan 里
    // 等于没写：片元输出的样本掩码与光栅覆盖按位与）；照多重采样画，但具名记账，不静默。
    if (g_ms_off) nvn_unimpl("draw", "multisample_off_on_ms_target", rec);
    uint32_t tw = 1, th = 1;
    { int fi = -1; for (int i = 0; i < rt->n && i < 8 && fi < 0; i++) if (rt->color[i]) fi = i;   // 缺省视口的尺寸：第一个有图的颜色槽，没有就取深度目标
      if (fi >= 0) rp_pass_slot_size(fi, &tw, &th);   // 块压缩基底配一块当一个像素的视图时是块数（#709）
      else if (rt->depth) { uint32_t l = rt->has_dview && rt->dview.set_levels ? rt->dview.base_level : 0; tw = rt->depth->d.width >> l; th = rt->depth->d.height >> l; }
      rp_pass_noatt_size(&tw, &th);   // 无附件通道（颜色槽全空 / 全丢）：帧缓冲按开通道时取的视口尺寸，缺省视口与裁剪夹取都照它
      if (!tw) tw = 1;
      if (!th) th = 1; }
    DT(RP_PERF_D_PIPE);
    nvn_gpu_dyn dyn_now; const nvn_gpu_dyn *dynp = &g_sm.dyn;
    const int sd = same_dyn(c, tw, th);
    if (!sm_take(SM_DYN, sd)) {
        if (!fill_dyn(&dyn_now, tw, th, rec)) { g_sm.dyn_ok = 0; goto draw_done; }
        if (sd == 1 && g_sm_mode == 2 && memcmp(&dyn_now, &g_sm.dyn, sizeof dyn_now)) same_red(SM_DYN, "动态状态字节不同");
        g_sm.dyn = dyn_now; same_dyn_store(c, tw, th);
        nvn_gpu_set_dyn(c, &dyn_now);
    }
#define dyn (*dynp)
    if (g_sm.sent_c != c || g_sm.sent_all != rp_V.all) { g_sm.sent_c = c; g_sm.sent_all = rp_V.all; g_sm.sent = 0; }   // 新命令段 / 后端状态要全部重发：已发给后端的顶点流不算
    for (int i = 0; i < 16; i++) if (streams >> i & 1) {
        if (sm_short(SM_VB) && (g_sm.sent >> i & 1) && g_sm.sent_vb[i] == vb_buf[i] && g_sm.sent_vo[i] == vb_off[i]) continue;   // 后端里这条流就是它（每段开头已登记引用）
        g_sm.sent |= 1u << i; g_sm.sent_vb[i] = vb_buf[i]; g_sm.sent_vo[i] = vb_off[i];
        nvn_gpu_set_vbuf(c, (uint32_t)i, vb_buf[i], vb_off[i]);
    }
    for (int i = 0; i < 16 && decoded.mask; i++) if (decoded.mask >> i & 1) {
        g_sm.sent &= ~(1u << decoded.stream[i]);   // CPU 解码的合成流：不进「已发」登记（同零属性流）
        nvn_gpu_set_vbuf(c, decoded.stream[i], decoded.slice[i].buf, decoded.slice[i].off);
    }
    if (zattr) {   // 零属性的流：每笔从暂存区取 16 字节全 0
        nvn_gpu_slice zs;
        if (!alloc_copy(c, 16, NULL, &zs)) { skip("arena_alloc_failed", rec); goto draw_done; }
        g_sm.sent &= ~(1u << zstream); nvn_gpu_set_vbuf(c, (uint32_t)zstream, zs.buf, zs.off);
    }
    uint32_t base_instance = ind ? 0 : (uint32_t)(di ? di->base_instance : dr->base_instance);
    DT(RP_PERF_D_DYN);
    // 每个阶段都要发，程序里没有的阶段发零条：后端按阶段留着上一笔的绑定，不清掉的话「上一笔有片元、这一笔只有顶点」
    // 会带着旧的片元绑定去配没有片元布局的管线，后端报布局错、整段作废
    for (int st = 0; st < RP_PROG_STAGES; st++)
        if (!bind_stage_at(R, c, g_prog, st, st, base_instance, tv[st], ts[st], NULL, rec)) goto draw_done;
    DT(RP_PERF_D_BIND);   // 首版每笔都整组重发（support / c0 每笔在暂存区里新建）；按脏位省重发是后面的事
    a.prim = prim; a.count = count; a.instances = (uint32_t)(di ? di->instances : dr->instances); if (!a.instances) a.instances = 1; a.base_instance = base_instance;
    if (tfc_addr) { a.xfb_cnt = tfc_buf; a.xfb_cnt_off = tfc_off; a.xfb_stride = rp_S.stream[0].stride; }
    rp_occl_draw(c);
    if (!cold_active || !nvn_vk_cold_guard_draw(c, &a)) nvn_gpu_draw(c, &a);
    if (g_xfb_on) rp_S.tf_reset = 0;   // 从绑定起点写的槽已由这一笔开始写了（后端在第一笔绘制前开始捕获）
    for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st]; i++)   // 图形阶段写了的存储图像：内容归 GPU（CPU 读前要回读）
        if (g_gimg[st][i] && (rp_prog_ent(g_prog, st)[i].access & NVN_GPU_ACC_W)) rp_tex_mark_gpu_written(g_gimg[st][i]);
    // 首用跳过判据的 seen 标记：本笔真画成了，每个颜色/深度目标记「近两帧画过」（跳过的笔不走到这里，故不记）。
    if (rp_fu_enabled()) {
        uint64_t ff = rp_frame();
        for (int i = 0; i < rt->n && i < 8; i++) { const tex_t *t = rt->color[i]; if (!t) continue;
            s2a_fu_rt_mark_seen(t->serial, t->mem ? (uint64_t)(uintptr_t)t->mem : 0, (uint64_t)t->d.format, ff); }
        if (rt->depth) { const tex_t *t = rt->depth;
            s2a_fu_rt_mark_seen(t->serial, t->mem ? (uint64_t)(uintptr_t)t->mem : 0, (uint64_t)t->d.format, ff); }
    }
    rp_pass_note_draw(depth_access | (rp_S.ds.dt || rp_S.ds.dw || rp_S.ds.st ? RP_NOTE_DS : 0) | (prog_shader_writes(g_prog) ? RP_NOTE_SHADER_WRITE : 0));
    DT(RP_PERF_D_DRAW);
    if (g_log_left) {
        g_log_left--;
        char b[1100]; const blend_st *bl = &rp_S.blend[0];
        snprintf(b, sizeof b, "第 %llu 笔：图元 %u 数 %u 实例 %u%s 目标 #%llu %ux%u 格式 %#x 视图格式 %#x 颜色槽 %d 程序 %02x%02x/%02x%02x 混合 开%#x 源%u 目%u 掩码 %#x 视口 %.0f,%.0f %.0fx%.0f 裁剪 %d(%d,%d %dx%d) 深度测 %d 写 %d 函数 %d 模板 %d 剔除 %u 正面 %u%s",
                 (unsigned long long)g_draws, prim, count, a.instances, di ? " 带索引" : "", (unsigned long long)(rt->n && rt->color[0] ? rt->color[0]->serial : rt->depth ? rt->depth->serial : 0), tw, th, (unsigned)(rt->n && rt->color[0] ? rt->color[0]->d.format : 0), (unsigned)(rt->n && rt->color[0] && rt->has_cview[0] && rt->cview[0].set_format ? rt->cview[0].format : 0), rt->n,
                 rp_S.skey[0][0], rp_S.skey[0][1], rp_S.skey[1][0], rp_S.skey[1][1], (unsigned)rp_S.color.blend_en, (unsigned)bl->src_rgb, (unsigned)bl->dst_rgb, (unsigned)rp_S.chmask.mask,
                 dyn.vp[0][0], dyn.vp[0][1], dyn.vp[0][2], dyn.vp[0][3], dyn.has_sc, dyn.sc[0], dyn.sc[1], dyn.sc[2], dyn.sc[3], (int)rp_S.ds.dt, (int)rp_S.ds.dw, (int)rp_S.ds.df, (int)rp_S.ds.st, (unsigned)rp_S.poly.cull, (unsigned)rp_S.poly.front, tl);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b);
        if (rt->n > 1) { int o = snprintf(b, sizeof b, "  其余颜色目标："); for (int k = 1; k < rt->n; k++) o += snprintf(b + o, sizeof b - (size_t)o, " [%d]=#%llu(%#x)", k, (unsigned long long)(rt->color[k] ? rt->color[k]->serial : 0), (unsigned)(rt->color[k] ? rt->color[k]->d.format : 0)); nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b); }
        // 片元阶段第 0 个常量缓冲的前 20 个四元组与着色器自带常量段的前 2 个（调试取证：对照着色器里读的位置看内容对不对）
        { const p_bind_buf *ub = &rp_S.ubo[1][0];
          float uf[80];
          if (ub->addr && ub->size >= 320 && rp_pool_find(ub->addr, ub->size, NULL, NULL)) {
            if (!rp_cpu_peek((const void *)(uintptr_t)ub->addr, uf, sizeof uf)) { snprintf(b, sizeof b, "  片元常量 0（长 %llu）：读不到", (unsigned long long)ub->size); nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b); }
            else for (int q = 0; q < 20; q += 5) { int o = snprintf(b, sizeof b, "  片元常量 0（长 %llu）第 %d 项起：", (unsigned long long)ub->size, q);
                for (int k = q; k < q + 5; k++) o += snprintf(b + o, sizeof b - (size_t)o, "[%.3g %.3g %.3g %.3g]", (double)uf[k * 4], (double)uf[k * 4 + 1], (double)uf[k * 4 + 2], (double)uf[k * 4 + 3]);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b); } }
          if (g_prog->c1_ok >> 1 & 1) { float f[8]; memcpy(f, g_prog->c1[1], sizeof f);   // c1 至少 0x100 字节（c1_ok 的判据）
            snprintf(b, sizeof b, "  片元自带常量：[%.3g %.3g %.3g %.3g][%.3g %.3g %.3g %.3g]", (double)f[0], (double)f[1], (double)f[2], (double)f[3], (double)f[4], (double)f[5], (double)f[6], (double)f[7]);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b); } }
    }
    { const int cap_on = __atomic_load_n(&g_cap_on, __ATOMIC_ACQUIRE);
      const int hist_on = __atomic_load_n(&g_hist_on, __ATOMIC_ACQUIRE);
      if (cap_on || hist_on) { uint64_t ts4[HIST_TEX]; int nt = 0;
      for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st] && nt < HIST_TEX; i++) { const nvn_gpu_layout_ent *e = &rp_prog_ent(g_prog, st)[i];
          if (e->src_kind != NVN_RB_TEX || e->count > 1) continue;
          if (reuse && e->count == 1 && e->cls == NVN_GPU_RES_TEX_SAMP && e->src_reg2 == UINT16_MAX &&
              g_prebind.slots[st][i].serial) {
              ts4[nt++] = g_prebind.slots[st][i].serial;
              continue;
          }
          uint64_t h = graphics_tex_handle(st, e->src_reg); tex_t snap; view_t sv; int hv;
          if (rp_tex_snap_by_id(h ? (int)(h & 0xFFFFF) : rp_S.tex_base, &snap, &sv, &hv)) ts4[nt++] = snap.serial; }
      if (hist_on) {
          int noted = 0;
          for (int k = 0; k < rt->n; k++) if (rt->color[k]) { hist_note(rt->color[k]->serial, ts4, nt); noted = 1; }   // 每个颜色目标各记一条：多目标的绘制，第二个以后的目标也要能往上追
          if (!noted) hist_note(rt->depth ? rt->depth->serial : 0, ts4, nt);
      }
      if (cap_on) {
          char geo[200]; snprintf(geo, sizeof geo, "%u\t%u\t%u\t%d\t%u\t%.0f,%.0f,%.0fx%.0f\t%d:%d,%d,%dx%d\t%d%d%d%d\t%u", prim, count, a.instances, di ? di->base_vertex : (int)a.first, a.base_instance,
                   dyn.vp[0][0], dyn.vp[0][1], dyn.vp[0][2], dyn.vp[0][3], dyn.has_sc, dyn.sc[0], dyn.sc[1], dyn.sc[2], dyn.sc[3], (int)rp_S.ds.dt, (int)rp_S.ds.dw, (int)rp_S.ds.df, (int)rp_S.ds.st, (unsigned)rp_S.poly.cull);
          if (rp_rec_trace()) { char tb[160]; snprintf(tb, sizeof tb, "DRAW\t%02x%02x/%02x%02x\t#%llu\t混%#x 深测%d写%d", rp_S.skey[0][0], rp_S.skey[0][1], rp_S.skey[1][0], rp_S.skey[1][1], (unsigned long long)(rt->n && rt->color[0] ? rt->color[0]->serial : 0), (unsigned)rp_S.color.blend_en, (int)rp_S.ds.dt, (int)rp_S.ds.dw); rp_rec_note(tb); }
          rec_draw(rt, ts4, nt, geo, di ? di->base_vertex : (int64_t)a.first, count, di != NULL); cap_draw(c, rt, ts4, nt); } } }
    rp_pso_dirty = rp_dss_dirty = 0; memset(rp_args_dirty, 0, sizeof rp_args_dirty); memset(rp_bind_dirty, 0, sizeof rp_bind_dirty);
    if (split_ubo) memset(rp_args_ubo, 0, sizeof rp_args_ubo);
    g_draws++;
    prebind_complete = 1;
    DT(RP_PERF_D_TAIL);
#undef dyn
draw_done:
    g_cold_drv.buf = NULL;
    for (int st = 0; st < RP_PROG_STAGES; st++) for (uint32_t i = 0; i < g_prog->nent[st]; i++)
        if (texel_tmp(&rp_prog_ent(g_prog, st)[i]) && tv[st][i]) nvn_gpu_view_release(tv[st][i]);
    if (prebind && prebind_complete) {
        const int valid = npending ? rp_sample_pin_end(&prebind_stamp, pending, npending) : reuse;
        if (!npending) rp_view_pin_end();
        if (valid) {
            g_prebind.cmd = c; g_prebind.prog = g_prog; g_prebind.stamp = prebind_stamp;
            g_prebind.cpu_write = prebind_cpu_write; g_prebind.tex_base = rp_S.tex_base; g_prebind.samp_base = rp_S.samp_base;
            g_prebind.tex_n = rp_S.tex_pool_n; g_prebind.samp_n = rp_S.samp_pool_n;
        }
    } else rp_view_pin_end();
    return;

afbc_draw_retry:
    // 先取的采样视图可能还在旧图上。再次解析前交回借用和临时缓冲视图。
    for (int st = 0; st < RP_PROG_STAGES; st++)
        for (uint32_t i = 0; i < g_prog->nent[st]; i++)
            if (texel_tmp(&rp_prog_ent(g_prog, st)[i]) && tv[st][i]) nvn_gpu_view_release(tv[st][i]);
    rp_view_pin_end();
    g_ntwb = 0;
    goto afbc_draw_rebind;
}

// ---------- 调试：把「上屏那张图」和它上游几层的贴图读回落盘（开关 nvk_dump；rp_present 每 600 帧调一次） ----------
// 每笔绘制记下目标序号和它采样的头几张贴图序号；从上屏的那张图往回走：画到它的那些笔采样了谁，再往上，至多 3 层、12 张。
// 每张读第 0 级第 0 层的原始字节，写到缓存目录（没有就写诊断目录）的 nvkdump_<帧>_<层>_<序号>_<宽>x<高>_<格式>.raw。
struct dump_job { nvn_gpu_buf buf; uint64_t bytes; char path[300]; };
static void dump_done(void *user, const nvn_gpu_done *d) {
    struct dump_job *j = user;
    if (d->status != NVN_GPU_DONE_FAILED) { FILE *f = fopen(j->path, "wb"); if (f) { fwrite(nvn_gpu_buf_cpu(j->buf), 1, (size_t)j->bytes, f); fclose(f); nvn_plat_log(NVN_PLAT_LOG_INFO, "dump", j->path); } }
    nvn_gpu_buf_release(j->buf, NULL, NULL); free(j);
}
// 上屏线程只登记「要读回」；真正的读回在提交线程上、一次提交收尾时做（时间线的值只有提交线程能发）
static uint64_t g_dump_serial, g_dump_frame;
void rp_debug_dump_request(uint64_t present_serial, uint64_t frame) { __atomic_store_n(&g_hist_on, 1, __ATOMIC_RELEASE); __atomic_store_n(&g_dump_frame, frame, __ATOMIC_RELEASE); __atomic_store_n(&g_dump_serial, present_serial, __ATOMIC_RELEASE); }
static void dump_chain(uint64_t present_serial, uint64_t frame, uint64_t *fence);
void rp_debug_dump_poll(uint64_t *fence) {
    uint64_t s = __atomic_exchange_n(&g_dump_serial, 0, __ATOMIC_ACQ_REL);
    if (s) dump_chain(s, __atomic_load_n(&g_dump_frame, __ATOMIC_ACQUIRE), fence);
    cap_flush(fence);   // 逐笔抓帧：有待落盘的才做事
}
static void dump_chain(uint64_t present_serial, uint64_t frame, uint64_t *fence) {
    // 先用缓存目录：安卓上它在应用私有区，调试包可以用 run-as 取出来；诊断目录在外部存储的应用目录里，新系统上 adb 读不到
    const char *dir = nvn_plat_dir(NVN_PLAT_DIR_CACHE); if (!dir) dir = nvn_plat_dir(NVN_PLAT_DIR_DIAG);
    if (!dir) { nvn_plat_log(NVN_PLAT_LOG_WARN, "dump", "没有可写目录，不落盘"); return; }
    uint64_t list[DUMP_MAX]; int depth[DUMP_MAX], n = 0; list[n] = present_serial; depth[n++] = 0;
    // 点名要读的贴图序号（调试开关 nvk_dump_s0 … s5）：不靠往上追，直接读；层号记 9
    for (int k = 0; k < 6; k++) { char nm[24]; snprintf(nm, sizeof nm, "nvk_dump_s%d", k); int sv = nvn_plat_flag(nm, 0); if (sv > 0) { list[n] = (uint64_t)sv; depth[n++] = 9; } }
    uint32_t have = g_hist_n < HIST_N ? g_hist_n : HIST_N;
    for (int i = 0; i < n && n < DUMP_MAX; i++) {
        if (depth[i] >= 6) continue;
        for (uint32_t h = 0; h < have && n < DUMP_MAX; h++) { if (g_hist[h].target != list[i]) continue;
            for (int k = 0; k < HIST_TEX && n < DUMP_MAX; k++) { uint64_t s = g_hist[h].tex[k]; if (!s) continue;
                int seen = 0; for (int q = 0; q < n; q++) if (list[q] == s) seen = 1;
                if (!seen) { list[n] = s; depth[n++] = depth[i] + 1; } } }
    }
    for (int i = 0; i < n; i++) {
        nvn_gpu_tex g = rp_tex_backend_by_serial(list[i]); if (!g) continue;
        nvn_gpu_tex_info ti; nvn_gpu_tex_info_get(g, &ti);
        int bw = 1, bh = 1, bpb = nvn_fmt_bpb((int)ti.nvn_format, &bw, &bh);
        if (!bpb || bw != 1 || bh != 1 || !ti.w || !ti.h || ti.samples > 1 || ti.depth > 1) continue;   // 只读回不压缩的二维贴图：读回失败的段会让时间线进失败终态
        uint64_t row = (uint64_t)((ti.w + (uint32_t)bw - 1) / (uint32_t)bw) * (uint64_t)bpb, bytes = row * ((ti.h + (uint32_t)bh - 1) / (uint32_t)bh);
        struct dump_job *j = calloc(1, sizeof *j); nvn_gpu_err err = {0}; nvn_gpu_cmd c = NULL; nvn_gpu_cmd_desc cd = {0, "nvk dump"};
        if (!j || !nvn_gpu_ok(nvn_gpu_buf_create(bytes, NVN_GPU_MEM_SHARED, NULL, &j->buf, &err)) || !nvn_gpu_ok(nvn_gpu_cmd_begin(&cd, &c, &err))) { if (j && j->buf) nvn_gpu_buf_release(j->buf, NULL, NULL); free(j); continue; }
        j->bytes = bytes; snprintf(j->path, sizeof j->path, "%s/nvkdump_%llu_%d_%llu_%ux%u_%#x.raw", dir, (unsigned long long)frame, depth[i], (unsigned long long)list[i], ti.w, ti.h, ti.nvn_format);
        nvn_gpu_copy_tex_buf(c, g, 0, 0, NULL, j->buf, 0, row, bytes);
        *fence += 1;
        nvn_gpu_rc cr = nvn_gpu_cmd_commit(c, *fence, dump_done, j, &err);
        if (!nvn_gpu_ok(cr)) { char m[260]; snprintf(m, sizeof m, "读回 #%llu（%ux%u 格式 %#x）提交失败 %d：%s", (unsigned long long)list[i], ti.w, ti.h, ti.nvn_format, cr.code, err.why); nvn_plat_log(NVN_PLAT_LOG_RED, "dump", m); }
    }
}

// ---------- 调试：逐笔抓帧（开关 nvk_capture_frame=N，缺省关） ----------
// 用途：画面错误定位到具体哪一笔。第 N 帧上屏之后、第 N+1 帧上屏之前，每笔画到「颜色 0 格式 = nvk_capture_fmt」的绘制（缺省 0 = 不筛格式），
// 画完就在同一条命令流里收通道、把颜色 0 第 0 级第 0 层读回到共享缓冲；下一笔按 LOAD 续开通道，画面结果不变。
//   nvk_capture_skip=K 跳过前 K 笔符合条件的（分页往后抓），nvk_capture_max=M 至多抓 M 笔（缺省 96）。
//   nvk_capture_fs=<十进制>：只抓片元程序键（日志「程序 xxxx/yyyy」的 yyyy）等于它的笔，同一帧里前面的笔数每局会变，按程序定位才稳。
//   nvk_capture_inputs=1：同时读回这一笔采样的贴图（画之后读，绘制不写它们，内容同画之前），文件名里程序后面是 in<k>_<序号>；
//   深度面也读（D24S8 拷出深度面）；压缩、多重采样的读不回，清单里记「不可读回」。片元阶段的常量缓冲（c3 起）和着色器自带常量段同时写 .bin。配合 skip / max 只抓要看的那一笔。
// 通道切不开（有挂起的清除、多重采样、影子附件）的那一笔不抓，清单里记「切不开」。读回在本次提交之后另交一个空段，
// 它的完成回调统一落盘（同一队列上信号操作的第一同步域含此前提交的全部命令）：缓存目录 cap_<帧>_<序>_<笔>_<程序>_<序号>_<宽>x<高>_<格式>.raw，
// 清单 cap_<帧>.tsv 每行：序、笔号、程序、目标序号、宽、高、格式、深度测、深度写、深度函数、混合开、状态。
//   连抓：nvk_capture_count=K（缺省 1）从起始帧起连抓 K 帧，每帧各自计 skip / max、各写一份清单。
//   手动触发：nvk_capture_trigger=1 时上屏线程每 30 帧看一次缓存目录有没有 cap-trigger 文件，有就删掉它、从下一帧起连抓 K 帧
//   （偶发的画面错误按帧号抓不到时用：人停在出错的页面，从外面建这个文件）。文件内容可带本次的抓法，空格 / 换行分隔的
//   fmt= skip= max= inputs= fs= count= stride= x= y= w= h=（十进制，没写的沿用开关值）：换抓法不用重启游戏。
//   stride=S：每 S 帧抓一帧（共 count 帧，覆盖 count×S 帧）；w、h 非零：只读回 (x, y) 起 w×h 的矩形（落在这张贴图里才裁，否则整张），
//   文件名里的宽高写裁后的，另记 @x,y——偶发、成段出现的错误要拉长时间窗时，数据量按面积缩。
//   nofs=K（可写多个，至多 8 个）：窗口里片元程序键为 K 的绘制整笔不画（配 max=0 只跳不抓，不改 GPU 时序）——
//   时序相关的画面错误抓图会拖慢 GPU、错误随之消失时，按程序逐组去掉，看哪一组让结果固定下来。
//   passend=1：不逐笔切通道，只在渲染通道自然结束时读回它的颜色目标（fmt / skip / max 按通道计）——逐笔切通道本身改了 GPU 时序、
//   让时序相关的错误消失时用（11-29 选岛页左岛冷暖闪：每笔切开就不再出现）。
//   log=N：窗口里每帧头 N 笔出逐笔日志（同 nvk_drawlog），帧头记帧号——比对两类帧画了哪些笔、什么状态。
//   rec=<贴图序号>：不往帧里插任何拷贝 / 屏障 / 切通道（passend 在通道末尾读回会带进屏障，11-28 选岛页因此全暖），
//   每次提交交出之后在另交的空段里读这张图 (x, y) 起 w×h 的一块（R11G11B10 / RGBA8 等可读回格式），完成回调里只算均值，
//   写 rec_<起始帧>.tsv 一行（帧、提交末笔号、R G B 均值）。配 max=0 不抓逐笔。
//   vs=<顶点程序键>：窗口里顶点程序键等于它的每一笔，记一行输入指纹（帧、笔号、程序、数量、视口裁剪、深度、各阶段常量缓冲地址与内容散列、采样贴图序号）
//   到同一份 rec 清单，跟读回的冷暖逐帧对齐。fs=<片元程序键> 同时给出时，命中的笔另附各常量缓冲（至多 4 KiB）与本笔顶点（至多 4 KiB）的十六进制。
//   同一窗口里还记：T2B（贴图拷进缓冲：源图、区域、目的；换帧时附目的内存当时的字节）、GW（每次登记 GPU 写：地址、长度、当时的程序）、
//   VCMP（vs 命中的笔：镜像里本笔要读的顶点与游戏内存逐字节比）、POST（提交做完后再比一次，写在 rec_out）、PAGE（池镜像逐页判定：新的免传 / 直写 / 录拷贝前置段或主段）。
//   trace=1：窗口里每次开收通道（附件、载入保存方式、区域）、后端反馈重开、每一笔（程序、目标、混合、深度）各记一行——比对两类帧的通道结构。
//   用法：触发文件写 rec / vs / trace / fs 与 x y w h count；rec_in_<帧>.tsv / rec_out_<帧>.tsv 在缓存目录。
enum { CAP_MAX = 256 };
struct rec_post;
struct cap_job { nvn_gpu_buf buf; uint64_t bytes; char path[300], line[200]; int mean, fmt; uint32_t w, h; struct rec_post *post; int npost; };
static struct cap_job *g_cap_pend[CAP_MAX]; static int g_cap_npend, g_cap_seen, g_cap_taken;
struct cap_cfg { int fmt, skip, max, inputs, fs, count, stride, x, y, w, h, nofs[8], nnofs, passend, log, rec, vs, trace; };
static struct cap_cfg g_cap_cfg;            // 上屏线程写（只在没在抓时改）；提交线程在换帧时按发布序取一份
static struct cap_cfg g_cap_cur;            // 提交线程：本帧用的抓法
static uint64_t g_cap_frame;                // 提交线程：当前在抓的帧号（换帧时清 seen / taken / 清单名）
static uint64_t g_cap_frame_pub;            // 上屏线程发布（__atomic 读写）：要抓的帧号，0 = 不抓
static char g_cap_tsv[300];
void rp_capture_on_present(uint64_t shown) {   // 上屏线程：第 shown 帧刚交给呈现
    static int want = -1, trig; static uint64_t start;
    if (want < 0) { want = nvn_plat_flag("nvk_capture_frame", 0); trig = nvn_plat_flag("nvk_capture_trigger", 0);
        g_cap_cfg = (struct cap_cfg){.fmt = nvn_plat_flag("nvk_capture_fmt", 0), .skip = nvn_plat_flag("nvk_capture_skip", 0), .max = nvn_plat_flag("nvk_capture_max", 96),
                                     .inputs = nvn_plat_flag("nvk_capture_inputs", 0), .fs = nvn_plat_flag("nvk_capture_fs", 0), .count = nvn_plat_flag("nvk_capture_count", 1), .stride = 1};   // 其余（矩形、触发文件项）为 0
        if (want > 0) start = (uint64_t)want + 1; }
    if (want <= 0 && !trig) return;
    if (trig && !start && shown % 30 == 0) {
        const char *dir = nvn_plat_dir(NVN_PLAT_DIR_CACHE); char p[320];
        if (dir) { snprintf(p, sizeof p, "%s/cap-trigger", dir);
            FILE *f = fopen(p, "r");
            if (f) { char k[16]; int v;   // 本次抓法（见上方说明）
                g_cap_cfg.nnofs = 0;   // 不画名单每次触发重给，不沿用上一次
                while (fscanf(f, " %15[a-z]=%d", k, &v) == 2) {
                    if (!strcmp(k, "fmt")) g_cap_cfg.fmt = v; else if (!strcmp(k, "skip")) g_cap_cfg.skip = v; else if (!strcmp(k, "max")) g_cap_cfg.max = v;
                    else if (!strcmp(k, "inputs")) g_cap_cfg.inputs = v; else if (!strcmp(k, "fs")) g_cap_cfg.fs = v; else if (!strcmp(k, "count")) g_cap_cfg.count = v;
                    else if (!strcmp(k, "stride")) g_cap_cfg.stride = v; else if (!strcmp(k, "x")) g_cap_cfg.x = v; else if (!strcmp(k, "y")) g_cap_cfg.y = v;
                    else if (!strcmp(k, "w")) g_cap_cfg.w = v; else if (!strcmp(k, "h")) g_cap_cfg.h = v;
                    else if (!strcmp(k, "nofs") && g_cap_cfg.nnofs < 8) g_cap_cfg.nofs[g_cap_cfg.nnofs++] = v;
                    else if (!strcmp(k, "passend")) g_cap_cfg.passend = v;
                    else if (!strcmp(k, "log")) g_cap_cfg.log = v;
                    else if (!strcmp(k, "rec")) g_cap_cfg.rec = v; else if (!strcmp(k, "vs")) g_cap_cfg.vs = v; else if (!strcmp(k, "trace")) g_cap_cfg.trace = v; }
                fclose(f); unlink(p); start = shown + 1;
                if (g_cap_cfg.nnofs) { char m[160]; int o = snprintf(m, sizeof m, "抓帧窗口里不画的片元程序："); for (int i = 0; i < g_cap_cfg.nnofs; i++) o += snprintf(m + o, sizeof m - (size_t)o, " %04x", (unsigned)g_cap_cfg.nofs[i]); nvn_plat_log(NVN_PLAT_LOG_INFO, "capture", m); }
                char m[200]; snprintf(m, sizeof m, "抓帧触发：fmt=%d skip=%d max=%d inputs=%d fs=%d count=%d stride=%d 区域 %d,%d %dx%d", g_cap_cfg.fmt, g_cap_cfg.skip, g_cap_cfg.max, g_cap_cfg.inputs, g_cap_cfg.fs, g_cap_cfg.count, g_cap_cfg.stride, g_cap_cfg.x, g_cap_cfg.y, g_cap_cfg.w, g_cap_cfg.h);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "capture", m); } }
    }
    int count = g_cap_cfg.count < 1 ? 1 : g_cap_cfg.count, stride = g_cap_cfg.stride < 1 ? 1 : g_cap_cfg.stride;
    uint64_t next = shown + 1, pub = start && next >= start && next < start + (uint64_t)count * (uint64_t)stride && (next - start) % (uint64_t)stride == 0 ? next : 0;
    if (start && next >= start + (uint64_t)count * (uint64_t)stride) { nvn_plat_log(NVN_PLAT_LOG_INFO, "capture", "逐笔抓帧结束"); start = 0; }
    uint64_t was = __atomic_exchange_n(&g_cap_frame_pub, pub, __ATOMIC_ACQ_REL);
    if (pub && pub == start) { char m[160]; snprintf(m, sizeof m, "开始逐笔抓帧：第 %llu 帧起 %d 帧（每 %d 帧一帧）", (unsigned long long)pub, count, stride); nvn_plat_log(NVN_PLAT_LOG_INFO, "capture", m); }
    (void)was;
    __atomic_store_n(&g_cap_on, pub != 0, __ATOMIC_RELEASE);
}
static int cap_nofs_hit(void) {   // 提交线程：窗口期内上屏线程不改 g_cap_cfg（只在没在抓时改）
    const int fs = rp_S.skey[1][0] << 8 | rp_S.skey[1][1];
    for (int i = 0; i < g_cap_cfg.nnofs; i++) if (g_cap_cfg.nofs[i] == fs) return 1;
    return 0;
}
static void cap_line(const char *line) { FILE *f = fopen(g_cap_tsv, "a"); if (f) { fputs(line, f); fputc('\n', f); fclose(f); } }
// 读回一张贴图第 0 级第 0 层到待落盘列表；line 是清单这一行的前半，tag 拼进文件名。返回 0 = 读不回（已记清单）
static int cap_tex(nvn_gpu_cmd c, uint64_t serial, const char *dir, const char *line, const char *tag) {
    nvn_gpu_tex g = rp_tex_backend_by_serial(serial); nvn_gpu_tex_info ti = {0}; if (g) nvn_gpu_tex_info_get(g, &ti);
    char l[240]; int o = snprintf(l, sizeof l, "%s\t%s\t%llu\t%u\t%u\t%#x", line, tag, (unsigned long long)serial, ti.w, ti.h, ti.nvn_format);
    int bw = 1, bh = 1, bpb = g ? nvn_fmt_bpb((int)ti.nvn_format, &bw, &bh) : 0;
    nvn_fmt_info cfi; int cdepth = nvn_fmt_info_of(ti.nvn_format, &cfi) && cfi.depth;   // 深度面：后端拷出深度面（nvkdump 读过 D24S8），不要求 READBACK 能力位
    if (!bpb || bw != 1 || bh != 1 || !ti.w || !ti.h || ti.samples > 1 || ti.depth > 1 || (!cdepth && !(nvn_gpu_format_caps(ti.nvn_format) & NVN_GPU_FMT_READBACK))) {
        snprintf(l + o, sizeof l - (size_t)o, "\t不可读回"); cap_line(l); return 0; }
    const struct cap_cfg *q = &g_cap_cur;
    int crop = q->w > 0 && q->h > 0 && q->x >= 0 && q->y >= 0 && (uint32_t)(q->x + q->w) <= ti.w && (uint32_t)(q->y + q->h) <= ti.h;
    NVNcopyRegion rg = {crop ? q->x : 0, crop ? q->y : 0, 0, crop ? q->w : (int)ti.w, crop ? q->h : (int)ti.h, 1};
    uint64_t row = (uint64_t)rg.width * (uint64_t)bpb, bytes = row * (uint64_t)rg.height;
    struct cap_job *j = calloc(1, sizeof *j); nvn_gpu_err err = {0};
    if (!j || !nvn_gpu_ok(nvn_gpu_buf_create(bytes, NVN_GPU_MEM_SHARED, NULL, &j->buf, &err))) { free(j); snprintf(l + o, sizeof l - (size_t)o, "\t缓冲建不出"); cap_line(l); return 0; }
    snprintf(l + o, sizeof l - (size_t)o, "\t已抓"); { size_t ln = strlen(l); if (ln >= sizeof j->line) ln = sizeof j->line - 1; memcpy(j->line, l, ln); j->line[ln] = 0; }   // 超长照旧截断（原 snprintf 同义）
    j->bytes = bytes;   // 12-01 #220 清告警时这句被挤进了上一行的行尾注释，此后抓帧读回全写 0 字节
    if (crop) snprintf(j->path, sizeof j->path, "%s/cap_%llu_%s_%llu@%d,%d_%dx%d_%#x.raw", dir, (unsigned long long)g_cap_frame, tag, (unsigned long long)serial, rg.xoffset, rg.yoffset, rg.width, rg.height, ti.nvn_format);
    else snprintf(j->path, sizeof j->path, "%s/cap_%llu_%s_%llu_%ux%u_%#x.raw", dir, (unsigned long long)g_cap_frame, tag, (unsigned long long)serial, ti.w, ti.h, ti.nvn_format);
    nvn_gpu_copy_tex_buf(c, g, 0, 0, crop ? &rg : NULL, j->buf, 0, row, bytes);
    g_cap_pend[g_cap_npend++] = j;
    return 1;
}
// 逐帧记录（rec= / vs=）：提交线程。g_rec_touch = 本次提交画过 rec 那张图；输入指纹攒在 g_rec_in，cap_flush 落盘
static int g_rec_touch; static char g_rec_in[1 << 21]; static size_t g_rec_in_n; static char g_rec_out_path[300], g_rec_in_path[300];
// 逐帧记录：本帧贴图拷进缓冲（GPU 结果给 CPU 读）的目的地；换帧时把那块内存当时的内容（至多 256 字节）记进 rec_in，
// 看游戏下一帧读到的值与冷暖是否对应。
static uint64_t g_rec_t2b_dst[8], g_rec_t2b_len[8]; static int g_rec_t2b_n;
static void rec_in_put(const char *line) { size_t n = strlen(line); if (g_rec_in_n + n + 1 >= sizeof g_rec_in) return; memcpy(g_rec_in + g_rec_in_n, line, n); g_rec_in_n += n; g_rec_in[g_rec_in_n++] = '\n'; }
static void rec_t2b_dump(void) {
    for (int i = 0; i < g_rec_t2b_n; i++) {
        uint8_t m[256]; size_t n = g_rec_t2b_len[i] < sizeof m ? (size_t)g_rec_t2b_len[i] : sizeof m;
        char b[700]; int o = snprintf(b, sizeof b, "%llu\tMEM\t%llx+%llu\t", (unsigned long long)g_cap_frame, (unsigned long long)g_rec_t2b_dst[i], (unsigned long long)g_rec_t2b_len[i]);
        if (rp_cpu_peek((const void *)(uintptr_t)g_rec_t2b_dst[i], m, n)) for (size_t k = 0; k < n; k++) o += snprintf(b + o, sizeof b - (size_t)o, "%02x", m[k]);
        else o += snprintf(b + o, sizeof b - (size_t)o, "读不到");
        rec_in_put(b);
    }
    g_rec_t2b_n = 0;
}
void rp_rec_gw(uint64_t addr, uint64_t bytes, uint64_t row, uint32_t rows, uint32_t images) {   // 窗口内每次登记 GPU 写：地址、长度、当时绑的程序
    if (!__atomic_load_n(&g_cap_on, __ATOMIC_ACQUIRE) || !g_cap_frame || (!g_cap_cur.rec && !g_cap_cur.vs)) return;
    char b[240]; snprintf(b, sizeof b, "%llu\tGW\t%llx+%llu\t行 %llu×%u 层 %u\t程序 %02x%02x/%02x%02x 计算 %02x%02x\t笔号 %llu", (unsigned long long)g_cap_frame, (unsigned long long)addr, (unsigned long long)bytes,
                          (unsigned long long)row, rows, images, rp_S.skey[0][0], rp_S.skey[0][1], rp_S.skey[1][0], rp_S.skey[1][1], rp_S.skey[5][0], rp_S.skey[5][1], (unsigned long long)g_draws);
    rec_in_put(b);
}
static int cap_frame_sync(void);
// 提交做完之后再比一次（rec_post_check，cap_done 里）：GPU 读的那份镜像此刻的字节 与 画那一刻游戏内存的字节
struct rec_post { nvn_gpu_buf buf; uint64_t off, n, draw, frame, lo; uint8_t game[4096]; };
static struct rec_post g_rec_post[16]; static int g_rec_post_n;
// 顶点流在本笔解析之后：镜像（后端缓冲的 CPU 视图）里本笔要读的 [first, first + cnt) × 步长 与游戏内存逐字节比。
// 直写镜像的同步此刻已落进镜像；录成 GPU 拷贝的那几页此刻镜像里还是旧的，所以另记本页是不是本次提交刚同步过（只作对照）。
static void rec_vcmp(const nvn_gpu_buf *vb, const uint64_t *off, uint32_t streams, int32_t first, uint32_t cnt) {
    if (!cap_frame_sync() || !g_cap_cur.vs || (rp_S.skey[0][0] << 8 | rp_S.skey[0][1]) != g_cap_cur.vs || first < 0) return;
    for (int k = 0; k < 16; k++) if (streams >> k & 1) {
        const uint32_t sd = rp_S.stream[k].stride; const uint64_t ga = nvn_ga2ca(rp_S.vbuf[k].address), lo = ga + (uint64_t)first * sd, n = (uint64_t)cnt * sd;
        const uint8_t *mc = vb[k] ? nvn_gpu_buf_cpu(vb[k]) : NULL; if (!mc || !n || n > 4096) continue;
        static uint8_t gm[4096]; if (!rp_cpu_peek((const void *)(uintptr_t)lo, gm, (size_t)n)) continue;
        const uint8_t *mm = mc + off[k] + (uint64_t)first * sd;
        uint64_t bad = 0, f0 = UINT64_MAX, f1 = 0;
        for (uint64_t q = 0; q < n; q++) if (mm[q] != gm[q]) { bad++; if (f0 == UINT64_MAX) f0 = q; f1 = q; }
        if (g_rec_post_n < 16) { struct rec_post *rp = &g_rec_post[g_rec_post_n++]; rp->buf = vb[k]; rp->off = off[k] + (uint64_t)first * sd; rp->n = n; memcpy(rp->game, gm, (size_t)n); rp->draw = g_draws; rp->frame = g_cap_frame; rp->lo = lo; }
        char b[240]; snprintf(b, sizeof b, "%llu\tVCMP\t流 %d\t%llx+%llu\t不一致 %llu 字节\t首 %lld 末 %lld\t页 %llx..%llx\t笔号 %llu", (unsigned long long)g_cap_frame, k, (unsigned long long)lo, (unsigned long long)n,
                              (unsigned long long)bad, bad ? (long long)f0 : -1, bad ? (long long)f1 : -1, (unsigned long long)(lo >> 12), (unsigned long long)((lo + n - 1) >> 12), (unsigned long long)g_draws);
        rec_in_put(b);
    }
}
int rp_rec_trace(void) { return __atomic_load_n(&g_cap_on, __ATOMIC_ACQUIRE) && g_cap_frame && g_cap_cur.trace; }
int rp_rec_want(void) { return __atomic_load_n(&g_cap_on, __ATOMIC_ACQUIRE) && g_cap_frame && g_cap_cur.vs && (rp_S.skey[0][0] << 8 | rp_S.skey[0][1]) == g_cap_cur.vs; }
void rp_rec_note(const char *line) { char b[260]; snprintf(b, sizeof b, "%llu\t%s\t笔号 %llu", (unsigned long long)g_cap_frame, line, (unsigned long long)g_draws); rec_in_put(b); }
void rp_rec_t2b(const tex_t *t, uint32_t lv, const NVNcopyRegion *r, uint64_t dst, uint64_t bytes) {
    if (!__atomic_load_n(&g_cap_on, __ATOMIC_ACQUIRE) || !g_cap_frame || (!g_cap_cur.rec && !g_cap_cur.vs)) return;
    char b[300]; snprintf(b, sizeof b, "%llu\tT2B\t#%llu\t格式 %#x %ux%u 级 %u\t区域 %d,%d %dx%d\t-> %llx+%llu\t笔号 %llu", (unsigned long long)g_cap_frame, (unsigned long long)t->serial,
                          (unsigned)t->d.format, t->d.width, t->d.height, lv, r->xoffset, r->yoffset, r->width, r->height, (unsigned long long)dst, (unsigned long long)bytes, (unsigned long long)g_draws);
    rec_in_put(b);
    if (g_rec_t2b_n < 8) { g_rec_t2b_dst[g_rec_t2b_n] = dst; g_rec_t2b_len[g_rec_t2b_n++] = bytes; }
}
// 提交线程：换帧时清计数、取本帧抓法；0 = 不在抓
static int cap_frame_sync(void) {
    uint64_t fr = __atomic_load_n(&g_cap_frame_pub, __ATOMIC_ACQUIRE); if (!fr) return 0;
    if (fr != g_cap_frame) { rec_t2b_dump(); g_cap_frame = fr; g_cap_seen = g_cap_taken = 0; g_cap_tsv[0] = 0; g_cap_cur = g_cap_cfg;   // 连抓：每帧各自计数、各写清单；抓法按发布序（g_cap_frame_pub 的 acquire）取
        if (g_cap_cur.log > 0) {   // log=N：窗口里每帧头 N 笔逐笔出绘制日志（同 nvk_drawlog 的格式），前面标帧号，便于和读回的冷暖逐帧对齐
            char m[128]; snprintf(m, sizeof m, "抓帧第 %llu 帧逐笔日志开始（笔号 %llu 起）", (unsigned long long)fr, (unsigned long long)g_draws); nvn_plat_log(NVN_PLAT_LOG_INFO, "capture", m);
            g_log_left = g_cap_cur.log; } }
    return 1;
}
void rp_cap_pass_end(nvn_gpu_cmd c, const p_set_rt *rt) {
    if (!__atomic_load_n(&g_cap_on, __ATOMIC_ACQUIRE) || !cap_frame_sync() || !g_cap_cur.passend) return;
    const tex_t *t = rt->n && rt->color[0] ? rt->color[0] : rt->depth; if (!t) return;   // 只写深度的通道（阴影图）读深度
    if (g_cap_cur.fmt && (int)t->d.format != g_cap_cur.fmt) return;
    const int max_n = g_cap_cur.max > CAP_MAX ? CAP_MAX : g_cap_cur.max;
    if (g_cap_seen++ < g_cap_cur.skip || g_cap_taken >= max_n || g_cap_npend + rt->n > CAP_MAX) return;
    const char *dir = nvn_plat_dir(NVN_PLAT_DIR_CACHE); if (!dir) dir = nvn_plat_dir(NVN_PLAT_DIR_DIAG); if (!dir) return;
    if (!g_cap_tsv[0]) snprintf(g_cap_tsv, sizeof g_cap_tsv, "%s/cap_%llu.tsv", dir, (unsigned long long)g_cap_frame);
    char line[120], tag[48]; int seq = g_cap_taken++;
    snprintf(line, sizeof line, "%d\t%llu\tpassend", seq, (unsigned long long)g_draws);
    snprintf(tag, sizeof tag, "%03d_%llu_pe", seq, (unsigned long long)g_draws);
    if (t == rt->depth) { cap_tex(c, t->serial, dir, line, tag); return; }
    for (int k = 0; k < rt->n && k < 8; k++) if (rt->color[k]) { char tk[64]; if (k) snprintf(tk, sizeof tk, "%s_rt%d", tag, k); else snprintf(tk, sizeof tk, "%s", tag); cap_tex(c, rt->color[k]->serial, dir, line, tk); }
    if (rt->depth) { char tk[64]; snprintf(tk, sizeof tk, "%s_ds", tag); cap_tex(c, rt->depth->serial, dir, line, tk); }   // 挂着的深度模板一并读（量通道续开时深度载没载对）
}
// 逐帧记录（rec= / vs=）：提交线程。g_rec_touch = 本次提交画过 rec 那张图；输入指纹攒在 g_rec_in，cap_flush 落盘
static uint64_t rec_hash(uint64_t addr, uint64_t size) {   // FNV-1a，至多前 64 KiB；读不到记 0
    static uint8_t m[1 << 16]; size_t n = size > sizeof m ? sizeof m : (size_t)size;
    if (!addr || !n || !rp_cpu_peek((const void *)(uintptr_t)addr, m, n)) return 0;
    uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) { h ^= m[i]; h *= 1099511628211ull; } return h;
}
static void rec_draw(const p_set_rt *rt, const uint64_t *ts, int nt, const char *geo, int64_t first, uint32_t cnt, int indexed) {
    if (!cap_frame_sync() || (!g_cap_cur.rec && !g_cap_cur.vs)) return;
    for (int k = 0; k < rt->n && k < 8; k++) if (rt->color[k] && (int)rt->color[k]->serial == g_cap_cur.rec) g_rec_touch = 1;
    if (!g_cap_cur.vs || (rp_S.skey[0][0] << 8 | rp_S.skey[0][1]) != g_cap_cur.vs) return;
    if (g_rec_in_n + 65536 > sizeof g_rec_in) return;
    char *b = g_rec_in + g_rec_in_n; size_t cap = sizeof g_rec_in - g_rec_in_n; int o;
    o = snprintf(b, cap, "%llu\t%llu\t%02x%02x/%02x%02x\t#%llu\t%s\t", (unsigned long long)g_cap_frame, (unsigned long long)g_draws,
                 rp_S.skey[0][0], rp_S.skey[0][1], rp_S.skey[1][0], rp_S.skey[1][1], (unsigned long long)(rt->n && rt->color[0] ? rt->color[0]->serial : 0), geo);
    for (int st = 0; st < 2; st++) for (int k = 0; k < 16; k++) { const p_bind_buf *ub = &rp_S.ubo[st][k]; if (!ub->addr || !ub->size) continue;
        o += snprintf(b + o, cap - (size_t)o, " u%d.%d:%llx+%llu=%016llx", st, k, (unsigned long long)ub->addr, (unsigned long long)ub->size, (unsigned long long)rec_hash(ub->addr, ub->size)); }
    // 顶点流：不带索引的笔按本笔实际用到的顶点 [first, first + cnt) × 步长取游戏内存算散列（fs 命中的笔另附十六进制，至多 4 KiB）
    for (int k = 0; k < 16 && !indexed; k++) { const NVNbufferRange *vb = &rp_S.vbuf[k]; const uint32_t sd = rp_S.stream[k].stride; if (!vb->address || !sd || first < 0) continue;
        const uint64_t lo = vb->address + (uint64_t)first * sd, n = (uint64_t)cnt * sd; if (!n || n > (1u << 16)) continue;
        o += snprintf(b + o, cap - (size_t)o, " v%d:%llx/%u=%016llx", k, (unsigned long long)lo, sd, (unsigned long long)rec_hash(lo, n));
        static uint8_t vm[4096]; const size_t vn = n < sizeof vm ? (size_t)n : sizeof vm;
        if (g_cap_cur.fs && (rp_S.skey[1][0] << 8 | rp_S.skey[1][1]) == g_cap_cur.fs && g_rec_in_n + (size_t)o + 2 * vn + 64 < sizeof g_rec_in && rp_cpu_peek((const void *)(uintptr_t)lo, vm, vn)) {
            o += snprintf(b + o, cap - (size_t)o, " V%d=", k); for (size_t q = 0; q < vn; q++) o += snprintf(b + o, cap - (size_t)o, "%02x", vm[q]); } }
    if (g_cap_cur.fs && (rp_S.skey[1][0] << 8 | rp_S.skey[1][1]) == g_cap_cur.fs)
        for (int st = 0; st < 2; st++) for (int k = 0; k < 16; k++) { const p_bind_buf *ub = &rp_S.ubo[st][k]; static uint8_t m[4096]; size_t n = ub->size < sizeof m ? (size_t)ub->size : sizeof m;
            if (!ub->addr || !n || g_rec_in_n + (size_t)o + 2 * n + 64 > sizeof g_rec_in || !rp_cpu_peek((const void *)(uintptr_t)ub->addr, m, n)) continue;
            o += snprintf(b + o, cap - (size_t)o, " U%d.%d=", st, k); for (size_t q = 0; q < n; q++) o += snprintf(b + o, cap - (size_t)o, "%02x", m[q]); }
    o += snprintf(b + o, cap - (size_t)o, "\t");
    for (int k = 0; k < nt; k++) o += snprintf(b + o, cap - (size_t)o, " %llu", (unsigned long long)ts[k]);
    o += snprintf(b + o, cap - (size_t)o, "\n");
    g_rec_in_n += (size_t)o;
}
static float rec_f11(uint32_t m, uint32_t e, int mb) { return e == 0 ? (float)m / (float)(1 << mb) * 6.1035156e-05f : e == 31 ? 0.f : (1.f + (float)m / (float)(1 << mb)) * ldexpf(1.f, (int)e - 15); }
static void rec_mean(const struct cap_job *j) {   // 完成线程：均值写 rec_out 一行
    const uint8_t *u8 = nvn_gpu_buf_cpu(j->buf); const uint32_t *u = (const uint32_t *)(const void *)u8; double r = 0, g = 0, b = 0; uint64_t n = (uint64_t)j->w * j->h;
    if (j->fmt == 0x1) { for (uint64_t i = 0; i < n; i++) r += u8[i] / 255.0; g = b = r; n = n ? n : 1; }
    else for (uint64_t i = 0; i < n; i++) { uint32_t x = u[i];
        if (j->fmt == 0x3f) { r += rec_f11(x & 0x3f, (x >> 6) & 0x1f, 6); g += rec_f11((x >> 11) & 0x3f, (x >> 17) & 0x1f, 6); b += rec_f11((x >> 22) & 0x1f, (x >> 27) & 0x1f, 5); }
        else if (j->fmt == 0xa) { float fv; memcpy(&fv, &x, 4); r += fv; g += fv; b += fv; }
        else { r += (x & 255) / 255.0; g += (x >> 8 & 255) / 255.0; b += (x >> 16 & 255) / 255.0; } }
    FILE *f = fopen(g_rec_out_path, "a"); if (f) { fprintf(f, "%s\t%.5f\t%.5f\t%.5f\n", j->line, r / (double)n, g / (double)n, b / (double)n); fclose(f); }
}
static void cap_draw(nvn_gpu_cmd c, const p_set_rt *rt, const uint64_t *in, int nin) {
    struct rp_rec *const R = rp_rec_cur;
    const tex_t *t = rt->n ? rt->color[0] : NULL; if (!t || !c) return;
    if (!cap_frame_sync() || g_cap_cur.passend) return;
    const int fmt = g_cap_cur.fmt, fs = g_cap_cur.fs, skip_n = g_cap_cur.skip, inputs = g_cap_cur.inputs, max_n = g_cap_cur.max > CAP_MAX ? CAP_MAX : g_cap_cur.max;
    if (fmt && (int)t->d.format != fmt) return;
    if (fs && (rp_S.skey[1][0] << 8 | rp_S.skey[1][1]) != fs) return;
    if (g_cap_seen++ < skip_n || g_cap_taken >= max_n || g_cap_npend + 1 + (inputs ? nin : 0) > CAP_MAX) return;
    const char *dir = nvn_plat_dir(NVN_PLAT_DIR_CACHE); if (!dir) dir = nvn_plat_dir(NVN_PLAT_DIR_DIAG); if (!dir) return;
    if (!g_cap_tsv[0]) snprintf(g_cap_tsv, sizeof g_cap_tsv, "%s/cap_%llu.tsv", dir, (unsigned long long)g_cap_frame);
    // 清单一行：序、笔号、程序、深度测 / 写 / 函数、混合开；后接 cap_tex 写的 标记、序号、宽、高、格式、状态
    char line[120], tag[48]; int seq = g_cap_taken++;
    snprintf(line, sizeof line, "%d\t%llu\t%02x%02x/%02x%02x\t%d\t%d\t%d\t%#x", seq, (unsigned long long)g_draws,
             rp_S.skey[0][0], rp_S.skey[0][1], rp_S.skey[1][0], rp_S.skey[1][1], (int)rp_S.ds.dt, (int)rp_S.ds.dw, (int)rp_S.ds.df, (unsigned)rp_S.color.blend_en);
    if (!rp_pass_split_ok()) { char l[160]; snprintf(l, sizeof l, "%s\tout\t%llu\t0\t0\t0\t切不开", line, (unsigned long long)t->serial); cap_line(l); return; }
    rp_pass_end(c);   // 下一笔 rp_pass_prepare_draw 按 LOAD 续开
    snprintf(tag, sizeof tag, "%03d_%llu_%02x%02x-%02x%02x", seq, (unsigned long long)g_draws, rp_S.skey[0][0], rp_S.skey[0][1], rp_S.skey[1][0], rp_S.skey[1][1]);
    cap_tex(c, t->serial, dir, line, tag);
    for (int k = 1; k < rt->n && k < 8; k++) if (rt->color[k]) { char tk[64]; snprintf(tk, sizeof tk, "%s_rt%d", tag, k); cap_tex(c, rt->color[k]->serial, dir, line, tk); }   // 其余颜色目标（探针常写到这里）
    if (inputs) {   // 片元阶段常量：用户常量缓冲 c3+k（rp_S.ubo[1][k]，游戏内存）与着色器自带常量段 c1，原样写 cap_<帧>_<tag>_ub<槽>.bin / _c1.bin
        for (int k = 0; k < 16; k++) { const p_bind_buf *ub = &rp_S.ubo[1][k]; if (!ub->addr || !ub->size || ub->size > (1u << 20)) continue;
            void *m = malloc((size_t)ub->size); if (!m) continue;
            if (rp_cpu_peek((const void *)(uintptr_t)ub->addr, m, (size_t)ub->size)) { char pth[300]; snprintf(pth, sizeof pth, "%s/cap_%llu_%s_ub%d.bin", dir, (unsigned long long)g_cap_frame, tag, k + 3);
                FILE *f = fopen(pth, "wb"); if (f) { fwrite(m, 1, (size_t)ub->size, f); fclose(f); } }
            free(m); }
        if (g_prog->c1_ok >> 1 & 1) { char pth[300]; snprintf(pth, sizeof pth, "%s/cap_%llu_%s_c1.bin", dir, (unsigned long long)g_cap_frame, tag);
            FILE *f = fopen(pth, "wb"); if (f) { fwrite(g_prog->c1[1], 1, g_prog->c1_len[1], f); fclose(f); } }
    }
    if (inputs) for (int k = 0; k < nin; k++) { if (in[k] == t->serial) continue; char tk[64]; snprintf(tk, sizeof tk, "%s_in%d", tag, k); cap_tex(c, in[k], dir, line, tk); }
}
struct cap_batch { int n; struct cap_job *j[CAP_MAX]; };
static void cap_done(void *user, const nvn_gpu_done *d) {
    struct cap_batch *b = user;
    for (int i = 0; i < b->n; i++) { struct cap_job *j = b->j[i];
        if (j->mean == 2) { for (int q = 0; q < j->npost; q++) { const struct rec_post *rp = &j->post[q]; const uint8_t *mc = nvn_gpu_buf_cpu(rp->buf); uint64_t bad = 0, f0 = UINT64_MAX;
                if (mc) for (uint64_t x = 0; x < rp->n; x++) if (mc[rp->off + x] != rp->game[x]) { bad++; if (f0 == UINT64_MAX) f0 = x; }
                FILE *f = fopen(g_rec_out_path, "a"); if (f) { fprintf(f, "%llu\tPOST\t%llx+%llu\t完成后镜像与画时游戏内存不一致 %llu 字节 首 %lld\t笔号 %llu\n", (unsigned long long)rp->frame, (unsigned long long)rp->lo, (unsigned long long)rp->n, (unsigned long long)bad, bad ? (long long)f0 : -1, (unsigned long long)rp->draw); fclose(f); } }
            free(j->post); free(j); continue; }
        if (d->status != NVN_GPU_DONE_FAILED && j->mean) rec_mean(j);
        else if (d->status != NVN_GPU_DONE_FAILED) { FILE *f = fopen(j->path, "wb"); if (f) { fwrite(nvn_gpu_buf_cpu(j->buf), 1, (size_t)j->bytes, f); fclose(f); } cap_line(j->line); }
        nvn_gpu_buf_release(j->buf, NULL, NULL); free(j); }
    free(b);
}
static void cap_flush(uint64_t *fence) {   // 提交线程，本次提交交出之后
    const char *rdir = (g_rec_in_n || g_rec_touch) ? nvn_plat_dir(NVN_PLAT_DIR_CACHE) : NULL;
    if (rdir && !g_rec_out_path[0]) { snprintf(g_rec_out_path, sizeof g_rec_out_path, "%s/rec_out_%llu.tsv", rdir, (unsigned long long)g_cap_frame);
        snprintf(g_rec_in_path, sizeof g_rec_in_path, "%s/rec_in_%llu.tsv", rdir, (unsigned long long)g_cap_frame); }
    if (g_rec_in_n) { FILE *f = rdir ? fopen(g_rec_in_path, "a") : NULL; if (f) { fwrite(g_rec_in, 1, g_rec_in_n, f); fclose(f); } g_rec_in_n = 0; }
    struct cap_job *rj = NULL; nvn_gpu_tex rg_tex = NULL; NVNcopyRegion rrg = {0};
    if (g_rec_touch && rdir && g_cap_npend < CAP_MAX) {   // 读 rec 那张图的一块：只进下面另交的空段，帧内不插任何东西
        g_rec_touch = 0;
        nvn_gpu_tex_info ti = {0}; rg_tex = rp_tex_backend_by_serial((uint64_t)g_cap_cur.rec); if (rg_tex) nvn_gpu_tex_info_get(rg_tex, &ti);
        const struct cap_cfg *q = &g_cap_cur;
        const int rbpp = ti.nvn_format == 0x1 ? 1 : 4;   // R8 一字节；R11G11B10 / RGBA8 / R32F 四字节
        if (rg_tex && (ti.nvn_format == 0x3f || ti.nvn_format == 0x25 || ti.nvn_format == 0x1 || ti.nvn_format == 0xa) && q->w > 0 && q->h > 0 && q->x >= 0 && q->y >= 0 && (uint32_t)(q->x + q->w) <= ti.w && (uint32_t)(q->y + q->h) <= ti.h) {
            rrg = (NVNcopyRegion){q->x, q->y, 0, q->w, q->h, 1};
            rj = calloc(1, sizeof *rj); nvn_gpu_err e2 = {0};
            if (rj && nvn_gpu_ok(nvn_gpu_buf_create((uint64_t)q->w * q->h * rbpp, NVN_GPU_MEM_SHARED, NULL, &rj->buf, &e2))) {
                rj->mean = 1; rj->fmt = (int)ti.nvn_format; rj->w = (uint32_t)q->w; rj->h = (uint32_t)q->h; rj->bytes = (uint64_t)q->w * q->h * rbpp;
                snprintf(rj->line, sizeof rj->line, "%llu\t%llu", (unsigned long long)g_cap_frame, (unsigned long long)g_draws);
            } else { free(rj); rj = NULL; }
        }
    }
    struct rec_post *rpp = NULL; int rpn = 0;
    if (g_rec_post_n) { rpp = malloc(sizeof(struct rec_post) * (size_t)g_rec_post_n); if (rpp) { memcpy(rpp, g_rec_post, sizeof(struct rec_post) * (size_t)g_rec_post_n); rpn = g_rec_post_n; } g_rec_post_n = 0; }
    if (rpn && g_cap_npend < CAP_MAX) { struct cap_job *pj = calloc(1, sizeof *pj); if (pj) { pj->mean = 2; pj->post = rpp; pj->npost = rpn; rpp = NULL; g_cap_pend[g_cap_npend++] = pj; } }
    free(rpp);
    if (!g_cap_npend && !rj) return;
    struct cap_batch *b = calloc(1, sizeof *b); nvn_gpu_err err = {0}; nvn_gpu_cmd c = NULL; nvn_gpu_cmd_desc cd = {0, "nvk capture"};
    if (rj && b && nvn_gpu_ok(nvn_gpu_cmd_begin(&cd, &c, &err))) { nvn_gpu_copy_tex_buf(c, rg_tex, 0, 0, &rrg, rj->buf, 0, rj->bytes / (uint64_t)rrg.height, rj->bytes); g_cap_pend[g_cap_npend++] = rj; rj = NULL; }
    else if (rj) { nvn_gpu_buf_release(rj->buf, NULL, NULL); free(rj); rj = NULL; }
    if (!b || (!c && !nvn_gpu_ok(nvn_gpu_cmd_begin(&cd, &c, &err)))) { free(b); nvn_plat_log(NVN_PLAT_LOG_RED, "capture", "开不出落盘用的空段，本批丢弃"); for (int i = 0; i < g_cap_npend; i++) { nvn_gpu_buf_release(g_cap_pend[i]->buf, NULL, NULL); free(g_cap_pend[i]); } g_cap_npend = 0; return; }
    b->n = g_cap_npend; memcpy(b->j, g_cap_pend, sizeof(b->j[0]) * (size_t)g_cap_npend); g_cap_npend = 0;
    *fence += 1;
    if (!nvn_gpu_ok(nvn_gpu_cmd_commit(c, *fence, cap_done, b, &err))) { char m[260]; snprintf(m, sizeof m, "落盘空段提交失败：%s", err.why); nvn_plat_log(NVN_PLAT_LOG_RED, "capture", m); }
}

// ---------- 计算派发（nvn_mtl.m dispatch @13556） ----------
// 取计算程序 → 落地待折清除并结束通道（派发在通道外，且可能读写那些目标）→ 绑定 NVN 阶段 5 的资源 → 派发。
// 范围：直接与池镜像参数的原生间接派发；常量缓冲、驱动段、按槽绑定的存储缓冲、单张组合贴图与图像。贴图数组：记账跳过。
static nvn_hmap g_cpipes = {.klen = 8};   // 计算程序 → 计算管线
static nvn_hmap g_cpipe_bad = {.klen = 16};   // 建管线失败过的（计算程序, 着色器）：失败是确定的，不再每次派发同步重建（读档后每帧 26 次 × ~27 毫秒）
// 计算程序（布局只有 ent[0]）逐项取贴图视图 / 采样器 / 图像（rp_dispatch 与顶点存储拆分的计算版 vac_dispatch 共用一份）。
//   st：回放状态的阶段——派发 5（计算阶段的槽），顶点转计算 0（顶点阶段的槽）。返回 NULL = 取齐；k_cs_skipped = 已具名跳过；
//   k_cs_rebind = 出库版声明与实绑不符，*pgp 已换成现编版（调用方从头重绑）；其余 = 跳过原因（调用方 skip）
static const char k_cs_skipped[] = "", k_cs_rebind[] = "";
static const char *compute_views(nvn_gpu_cmd c, const struct rp_prog **pgp, int st, int *lib_retry, nvn_gpu_view *tv, nvn_gpu_samp *ts,
                                 tex_t *img_snap, const tex_t **images, const void *rec) {
    const struct rp_prog *pg = *pgp;
    for (uint32_t i = 0; i < pg->nent[0]; i++) { const nvn_gpu_layout_ent *e = &pg->ent[0][i];
        if (e->src_kind == NVN_RB_TBUF) {
            rp_pass_flush(c);
            if (!tbuf_prepare(c, e, st, pg->dtt[0][i], pg->dcls[0][i], &tv[i], rec)) return k_cs_skipped;
            continue;
        }
        if (e->src_kind == NVN_RB_IMG && e->cls == NVN_GPU_RES_IMAGE_TBUF) {   // 计算 imageBuffer：缓冲视图（见 image_tbuf_resolve）；写过的对齐副本派发后拷回
            const char *why = image_tbuf_resolve(c, pg, 0, i, st, &tv[i]);
            if (why) return why;
            continue;
        }
        if (e->src_kind == NVN_RB_IMG) {
            const char *why = image_resolve(c, pg, 0, i, st, &tv[i], &img_snap[i]);
            if (why) {
                const struct rp_prog *np = lib_fallback_compute(pg, lib_retry);   // 出库版声明与实绑不符：身份标坏换现编版，同一笔重绑
                if (np) { *pgp = np; return k_cs_rebind; }
                return why;
            }
            images[i] = &img_snap[i];
            continue;
        }
        if (e->src_kind == NVN_RB_TEXP || e->src_kind == NVN_RB_SAMPP) {   // 整池数组（#1594 片 8）：与绘制同一个取池快照函数，表挂在 g_ptd 的计算阶段那一行
            const char *why = pool_table_resolve(c, pg, 0, i, pool_row(st));
            if (why) return why;
            continue;
        }
        if (e->src_kind == NVN_RB_TEXU) {   // 贴图字在游戏用户常量缓冲里的类型 3 句柄（#1594 片 10）：读法、采样器号、没登记 / 建不出的处理与图形阶段同一份
            if (e->count != 1 || e->src_reg2 >= pg->nusrc) return "uniform_handle_shape";
            int tid = 0, sid = 0; const char *bad = usrc_ids(st, &pg->usrc[e->src_reg2], &tid, &sid);   // 常量缓冲取这一阶段（派发 5 / 顶点转计算 0）绑的那一份
            if (bad) return bad;
            tv[i] = rp_view_by_ubo_handle_decl(tid, pg->dtt[0][i], pg->dcls[0][i], c, NULL);   // 没登记的号绑零贴图（Ryujinx null 贴图），不跳整次派发
            const int const_samp = pg->usrc[e->src_reg2].samp_pool;
            ts[i] = const_samp ? rp_samp_for_const_handle(sid, tid, rp_S.samp_base, rp_S.samp_pool_n) : rp_samp_or_default(sid, tid);
            if (!ts[i] && const_samp) return "const_sampler_unresolved";   // 号没登记 = 默认采样器（片 6）；登记了但后端建不出才具名跳过
            continue;
        }
        if (e->src_kind != NVN_RB_TEX) continue;
        // 类型 3 句柄（#1594 片 7）：布局项 src_reg2 带常量采样器标记 + 池下标，形状校验与图形阶段同一份（samp2_shape_ok）；数组 / 认不出的形状仍具名跳过
        if (e->count > 1 || e->src_reg >= RP_NTEX || (e->src_reg2 != UINT16_MAX && (e->count != 1 || !samp2_shape_ok(e->src_reg2)))) return "compute_texture_array";
        const int cs_const = e->src_reg2 != UINT16_MAX && (e->src_reg2 & NVN_GPU_SAMP2_CONST);
        // 贴图槽 32..39 = c2 图像句柄表第 0..7 项被当贴图采样：取图像槽绑着的句柄（同 iOS nvn_mtl.m tex_slot_h）；没绑同组合槽，读作池第 0 项
        uint64_t h = e->src_reg >= 32 && e->src_reg < 40 ? rp_S.img[st][e->src_reg - 32] : rp_S.tex[st][e->src_reg];
        if (rp_decl_where) rp_decl_where(st, e->src_reg, rp_S.skey[st]);   // 诊断：「贴图类型不符」行带上阶段 / 槽 / 着色器键（同图形阶段）
        { int unb = 0;
          tv[i] = sampled_view(pg, *lib_retry, &unb, 0, h ? (int)(h & 0xFFFFF) : rp_S.tex_base, pg->dtt[0][i], pg->dcls[0][i], 0, c, NULL);
          if (unb) {
              const struct rp_prog *np = lib_fallback_compute(pg, lib_retry);
              if (np) { *pgp = np; return k_cs_rebind; }
              if (unb == RP_DECL_NUMERIC_MISMATCH) return "sampled_numeric_fallback_failed";
              tv[i] = rp_view_by_id_decl(h ? (int)(h & 0xFFFFF) : rp_S.tex_base, pg->dtt[0][i], pg->dcls[0][i], 0, c, NULL);
          } }
        if (rp_decl_where) rp_decl_where(-1, -1, NULL);
        if (cs_const) {
            // 采样器号 = 贴图字高 12 位 | 着色器里的立即数池下标（const_samp_id，同 Ryujinx ReadPackedId），登记号 = 采样器号 + 池起点；
            //   号没登记 = 空采样器：绑默认采样器照派发（同图形阶段片 6）；登记了但后端建不出的具名跳过。不经 NVN 采样器槽。
            ts[i] = rp_samp_for_const_handle(const_samp_id((uint32_t)h, e->src_reg2 & NVN_GPU_SAMP2_ID_MASK) + rp_S.samp_base, h ? (int)(h & 0xFFFFF) : rp_S.tex_base,
                                             rp_S.samp_base, rp_S.samp_pool_n);
            if (!ts[i]) return "const_sampler_unresolved";
        } else if (e->src_reg2 != UINT16_MAX) {
            if (!rp_S.samp_bound[st][e->src_reg2]) return "separate_sampler_unbound";
            ts[i] = rp_samp_or_default((int)(rp_S.samp[st][e->src_reg2] >> 20), h ? (int)(h & 0xFFFFF) : rp_S.tex_base);
            if (!ts[i]) return "separate_sampler_unresolved";
        } else {
            ts[i] = rp_samp_or_default(h ? (int)(h >> 20) : rp_S.samp_base, h ? (int)(h & 0xFFFFF) : rp_S.tex_base);
            if (tv[i] && !ts[i] && pg->sampler_unused[0][i]) ts[i] = rp_sampler_for_query();
        }
    }
    return NULL;
}

// ---------- 顶点存储拆分（编译结果 vertexCompute）：这笔绘制之前派发计算版 ----------
// 宿主没有 vertexPipelineStoresAndAtomics 时，直连编译器把写存储缓冲的顶点着色器拆成两份：去写版顶点（程序的 sh[0]，照常画）与 Ryujinx 顶点转计算版
//   （pg->vac，存储写保留）。这里照 Ryujinx VtgAsComputeState.RunVertex 跑计算版：结束通道 → 计算管线 → 绑 vb_info / vertex_output / 索引缓冲纹理
//   与客体资源（顶点阶段的槽、绑到计算管线；取法与 rp_dispatch 同一份 compute_views / bind_stage_at）→ 派发 → 屏障（计算写对之后所有读可见）。
//   返回 1 = 派发了；0 = 这笔不画（已具名记账）。等价性没有把握的形态一律具名跳过，不画错：
//     间接 / 多绘（顶点数在 GPU 上，CPU 分不了输出、算不了组数）；带索引且开着图元重启（Ryujinx 计算版把重启索引也当顶点跑，按它的号写存储）；
//     带索引且计算版里有原子（同一顶点号被多个索引引用时图形管线可能只跑一次，计算版跑多次，计数不同）；
//     首顶点 ≠ 0（Ryujinx 计算版的 VertexIndex = vertex_counts.z + (vertex_counts.z + 索引)，首顶点加了两次，与图形管线的 gl_VertexIndex 不同）；
//     内部分辨率开着（计算版的贴图读没有倍率证明）；整池数组（池快照表按图形阶段行存，计算版没有自己的行）
// g_bind_vac：bind_stage_at 这一组是顶点转计算版（状态取 st = 0 的槽、绑到计算阶段、不碰图形阶段的沿用 / 预解析缓存）；
// g_vac_b：本笔现填的保留位绑定（NVN_RB_VAC 的 src_reg 0 vb_info / 1 vertex_output / 2 索引缓冲纹理）
static int vac_dispatch(nvn_gpu_cmd c, const struct rp_prog *gp, const p_draw *dr, const p_draw_idx *di, const void *rec) {
    struct rp_rec *const R = rp_rec_cur;
    const struct rp_vac *va = gp->vac; const struct rp_prog *pg = &va->prog;
    if ((di ? di->ind : dr->ind) || (di ? di->mdi_cnt : dr->mdi_cnt)) return skip("vertex_compute_indirect", rec);
    if (di && va->atomic) return skip("vertex_compute_atomic_indexed", rec);   // 带索引时图形管线按顶点号去重、计算版每个索引都跑：计数会多
    if (di && rp_S.restart.on) return skip("vertex_compute_primitive_restart", rec);
    const int32_t first = di ? di->base_vertex : dr->first;
    if (first) return skip("vertex_compute_first_vertex_nonzero", rec);
    if (rp_rs_on()) return skip("vertex_compute_render_scale", rec);
    for (uint32_t i = 0; i < pg->nent[0]; i++)
        if (pg->ent[0][i].src_kind == NVN_RB_TEXP || pg->ent[0][i].src_kind == NVN_RB_SAMPP) return skip("vertex_compute_pool_array", rec);
    const uint32_t count = (uint32_t)(di ? di->count : dr->count);
    uint32_t instances = (uint32_t)(di ? di->instances : dr->instances); if (!instances) instances = 1;
    const uint32_t base_instance = (uint32_t)(di ? di->base_instance : dr->base_instance);
    uint32_t groups[3];
    if (rp_vac_groups(count, instances, va->local, groups)) return skip("vertex_compute_too_many_groups", rec);
    const nvn_gpu_caps *cap = caps_cached();
    const uint64_t out_bytes = (uint64_t)count * instances * va->out_bytes;
    if (cap->max_ssbo_range && out_bytes > cap->max_ssbo_range) return skip("vertex_compute_output_too_large", rec);
    static nvn_gpu_view tv[RP_PROG_ENT_MAX]; static nvn_gpu_samp ts[RP_PROG_ENT_MAX]; static tex_t img_snap[RP_PROG_ENT_MAX];
    const tex_t *images[RP_PROG_ENT_MAX];
    memset(tv, 0, sizeof tv); memset(ts, 0, sizeof ts); memset(images, 0, sizeof images); memset(g_vac_b, 0, sizeof g_vac_b);
    nvn_gpu_view ibv = NULL; int ok = 0;
    g_ntwb = 0;
    rp_view_pin_begin();
    { int no_retry = 1;   // 计算版不是出库件：没有现编版可退
      const char *why = compute_views(c, &pg, 0, &no_retry, tv, ts, img_snap, images, rec);
      if (why) { if (why != k_cs_skipped) skip(why == k_cs_rebind ? "vertex_compute_rebind" : why, rec); goto done; } }
    rp_pass_flush(c);   // 派发在通道外
    {   // 索引缓冲纹理（着色器按 u32 读 ib_data[geometry_counts.w + 线程号 x]）：带索引的绑游戏索引（镜像偏移按纹素对齐往前取整，余数进 geometry_counts.w，
        //   同 Ryujinx SetIndexBufferTexture 的 misalignedOffset）；不带索引的放 0..count-1（SetSequentialIndexBufferTexture）
        const uint64_t al = cap->min_texel_align > 1 ? cap->min_texel_align : 1;
        uint32_t ib_off = 0; nvn_gpu_err err = {0}; nvn_gpu_rc rc;
        if (di) {
            if (di->itype < 0 || di->itype > 2) { skip("index_type_invalid", rec); goto done; }
            const uint32_t isz = di->itype == 0 ? 1u : di->itype == 1 ? 2u : 4u, fmt = di->itype == 0 ? NVN_FORMAT_R8UI : di->itype == 1 ? NVN_FORMAT_R16UI : NVN_FORMAT_R32UI;
            nvn_gpu_buf ib = NULL; uint64_t io = 0;
            if (!rp_buf_resolve(c, di->ibuf, (uint64_t)count * isz, &ib, &io)) { skip("vertex_compute_index_buffer_unresolved", rec); goto done; }
            const uint64_t mis = io % al;
            if (mis % isz) { skip("vertex_compute_index_buffer_unaligned", rec); goto done; }
            ib_off = (uint32_t)(mis / isz);
            const uint64_t bytes = (uint64_t)count * isz + mis;
            if (cap->max_texel_elems && bytes / isz > cap->max_texel_elems) { skip("vertex_compute_index_buffer_too_many_elements", rec); goto done; }
            rc = nvn_gpu_view_create_buf(ib, io - mis, bytes, fmt, &ibv, &err);
        } else {
            if (cap->max_texel_elems && count > cap->max_texel_elems) { skip("vertex_compute_index_buffer_too_many_elements", rec); goto done; }
            nvn_gpu_slice sl;
            rc = nvn_gpu_arena_alloc(c, (uint64_t)count * 4, (uint32_t)(al > 4 ? al : 4), &sl, &err);
            if (!nvn_gpu_ok(rc) || !sl.cpu) { arena_fail_detail(rc, &err, (uint64_t)count * 4); skip("arena_alloc_failed", rec); goto done; }
            rp_vac_seq_fill((uint32_t *)(void *)sl.cpu, count);
            rc = nvn_gpu_view_create_buf(sl.buf, sl.off, (uint64_t)count * 4, NVN_FORMAT_R32UI, &ibv, &err);
        }
        if (!nvn_gpu_ok(rc) || !ibv) {
            ibv = NULL;
            if (nvn_unimpl("draw", "vertex_compute_index_view_failed", rec) == 1 && err.why[0]) nvn_plat_log(NVN_PLAT_LOG_RED, "draw", err.why);
            g_skips++; goto done;
        }
        g_vac_b[2].cls = NVN_GPU_RES_TBUF; g_vac_b[2].u.view = ibv;
        nvn_gpu_slice info;
        if (!alloc_copy(c, RP_VAC_INFO_BYTES, NULL, &info)) { skip("arena_alloc_failed", rec); goto done; }
        rp_vac_info_fill(info.cpu, count, instances, first, base_instance, rp_vac_primitives((uint32_t)(di ? di->prim : dr->prim), count), ib_off);
        g_vac_b[0].cls = NVN_GPU_RES_UBO; g_vac_b[0].u.b.buf = info.buf; g_vac_b[0].u.b.off = info.off; g_vac_b[0].u.b.len = RP_VAC_INFO_BYTES;
        nvn_gpu_slice outs;   // 顶点输出（位置、属性）没人读：图形那笔用去写版顶点自己算；只是计算版要写的地方
        rc = nvn_gpu_arena_alloc(c, out_bytes, cap->min_ssbo_align ? cap->min_ssbo_align : 256, &outs, &err);
        if (!nvn_gpu_ok(rc)) { arena_fail_detail(rc, &err, out_bytes); skip("arena_alloc_failed", rec); goto done; }
        g_vac_b[1].cls = NVN_GPU_RES_SSBO; g_vac_b[1].u.b.buf = outs.buf; g_vac_b[1].u.b.off = outs.off; g_vac_b[1].u.b.len = out_bytes;
    }
    uint64_t key = (uint64_t)(uintptr_t)pg; nvn_gpu_pipe cp = nvn_hm_get(&g_cpipes, &key);
    if (!cp) {   // 同 rp_dispatch：按程序缓存计算管线，确定失败的记下不再重建
        uint64_t bkey[2] = {(uint64_t)(uintptr_t)pg, (uint64_t)(uintptr_t)pg->sh[0]};
        if (nvn_hm_get(&g_cpipe_bad, bkey)) { nvn_unimpl("gpu", "vertex_compute_pipeline", rec); g_skips++; goto done; }
        nvn_gpu_stage_desc cs; memset(&cs, 0, sizeof cs); cs.sh = pg->sh[0]; nvn_gpu_err err = {0};
        rp_host_block_begin();   // 回放缓存没命中：交后端现建计算管线（宿主阻塞段）
        nvn_gpu_rc cr = nvn_gpu_cpipe_get(&cs, NVN_GPU_PIPE_SYNC, &cp, &err);
        rp_host_block_end();
        if (!nvn_gpu_ok(cr) || !cp) {
            if (nvn_unimpl("gpu", "vertex_compute_pipeline", rec) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err.why);
            if (cr.code != NVN_GPU_E_STOPPED) nvn_hm_put(&g_cpipe_bad, bkey, (void *)(uintptr_t)1);
            g_skips++; goto done;
        }
        nvn_hm_put(&g_cpipes, &key, cp);
    }
    nvn_gpu_set_pipe(c, cp);
    g_pipe = NULL; g_pipe_cmd = NULL; rp_dirty_all();   // 后端的当前管线换成了计算管线：这笔绘制的管线与绑定全部重发
    g_bind_vac = 1;
    { const int bound = bind_stage_at(R, c, pg, 0, 0, base_instance, tv, ts, NULL, rec);
      g_bind_vac = 0;
      if (!bound) goto done; }
    for (uint32_t i = 0; i < pg->nent[0]; i++) if (images[i] && (pg->ent[0][i].access & NVN_GPU_ACC_W)) rp_tex_mark_gpu_written(images[i]);
    // 之前的写对计算版可见：游戏待发的屏障（同 rp_dispatch）与还没发布的计算写（g_compute_access）合成一道
    { const uint32_t bar = rp_pass_take_barrier();
      if (bar || g_compute_access.n) { nvn_gpu_barrier(c, g_compute_access.n ? bar | NVN_BARRIER_INVALIDATE_SHADER_BIT : bar); g_compute_access.n = 0; } }   // 有没发布的计算写：带着色器失效位（后端全屏障，同改前）
    nvn_gpu_dispatch(c, cp, groups[0], groups[1], groups[2], NULL, 0);
    texel_wb_flush(c);
    nvn_gpu_barrier(c, NVN_BARRIER_INVALIDATE_SHADER_BIT);   // 计算写（客体存储缓冲）→ 这笔绘制与之后的一切读（后端按全屏障发）
    g_compute_access.n = 0;
    ok = 1;
done:
    g_ntwb = 0;
    for (uint32_t i = 0; i < pg->nent[0]; i++) if (texel_tmp(&pg->ent[0][i]) && tv[i]) nvn_gpu_view_release(tv[i]);
    if (ibv) nvn_gpu_view_release(ibv);
    memset(g_vac_b, 0, sizeof g_vac_b);
    rp_view_pin_end();
    return ok;
}
// 计算存储图像的视图格式：按着色器的声明取，不按贴图自己的格式（对齐 Ryujinx TextureBindingsManager 按绑定的格式取贴图 / 视图，iOS nvn_mtl.m img_fit）。
//   声明 Unknown：数值类（dcls：0 浮点，1 uint，2 sint）和贴图相同就用贴图的格式；不同就取同字节数、目标数值类的格式
//     （RG32F 被按位读成 uint → RG32UI，原始位不变）。Vulkan 要求视图数值类与 Sampled Type 一致（VUID-07753）。
//   声明具体格式（宿主不支持无格式读时 SULD.B 声明 R32ui 一类）：和贴图格式相同照用；字节数相同取声明的格式；
//     字节数不同 Vulkan 建不出与声明一致的视图，报名跳过，不按贴图格式硬绑（那是未定义行为）。
//   声明没解析出来（dtt = 0）：照旧用贴图格式。
static const uint8_t k_spv_img_nvn[40] = {   // SPIR-V Image Format 枚举 → NVN 格式
    [1] = 0x2E, [2] = 0x29, [3] = 0x0A, [4] = 0x25, [5] = 0x26, [6] = 0x16, [7] = 0x11, [8] = 0x3F, [9] = 0x05, [10] = 0x2A,
    [11] = 0x3D, [12] = 0x12, [13] = 0x0D, [14] = 0x06, [15] = 0x01, [16] = 0x2B, [17] = 0x13, [18] = 0x0E, [19] = 0x07, [20] = 0x02,
    [21] = 0x30, [22] = 0x2D, [23] = 0x28, [24] = 0x0C, [25] = 0x18, [26] = 0x15, [27] = 0x10, [28] = 0x09, [29] = 0x04, [30] = 0x2F,
    [31] = 0x2C, [32] = 0x27, [33] = 0x0B, [34] = 0x3E, [35] = 0x17, [36] = 0x14, [37] = 0x0F, [38] = 0x08, [39] = 0x03 };
static const char *image_view_format(uint32_t have, uint8_t dtt, uint8_t dcls, uint8_t difmt, uint32_t *want) {
    *want = have;
    if (!dtt) return NULL;
    nvn_fmt_info fi;
    if (!nvn_fmt_info_of(have, &fi) || fi.bw != 1 || fi.bh != 1 || fi.depth || fi.stencil) return NULL;   // 压缩 / 深度模板：存储能力检查照旧拦
    if (difmt) {
        uint32_t f = difmt < sizeof k_spv_img_nvn ? k_spv_img_nvn[difmt] : 0; nvn_fmt_info di;
        if (!f || !nvn_fmt_info_of(f, &di)) return "compute_image_decl_format_unmapped";
        if (f == have) return NULL;
        if (di.bytes != fi.bytes) return "compute_image_decl_format_size_mismatch";
        *want = f; return NULL;
    }
    int cls = fi.kind == NVN_FMT_UINT ? 1 : fi.kind == NVN_FMT_SINT ? 2 : 0;
    if (dcls > 2 || dcls == cls) return NULL;
    static const uint8_t ui[17] = {[1] = 0x03, [2] = 0x08, [4] = 0x0B, [8] = 0x17, [16] = 0x2F}, si[17] = {[1] = 0x04, [2] = 0x09, [4] = 0x0C, [8] = 0x18, [16] = 0x30},
                         fl[17] = {[2] = 0x05, [4] = 0x0A, [8] = 0x16, [16] = 0x2E};
    uint32_t f = fi.bytes <= 16 ? (dcls == 1 ? ui : dcls == 2 ? si : fl)[fi.bytes] : 0;
    if (!f) return "compute_image_class_no_view";
    *want = f; return NULL;
}
// 存储图像（NVN_RB_IMG）解析：计算派发与图形绘制同一口径（声明选视图格式、可存储、只取起始级且不重排、声明目标）。
//   stage = NVN 阶段号（取 rp_S.img[stage] 的句柄），pi / i = 程序里的阶段下标与项。成功返回 NULL，*out 为视图、*snapout 为登记快照；
//   失败返回具名原因：计算 / 图形各一组名字，计数分得开。
static const char *const g_imgw[2][6] = {
    {"compute_image_shape", "compute_image_unresolved", "compute_image_storage_unsupported", "compute_image_view_unsupported", "compute_image_decl_type_mismatch", "compute_image_decl_view_failed"},
    {"graphics_image_shape", "graphics_image_unresolved", "graphics_image_storage_unsupported", "graphics_image_view_unsupported", "graphics_image_decl_type_mismatch", "graphics_image_decl_view_failed"}};
static const char *image_why_graphics(const char *why) {   // image_view_format 的原因名换成图形阶段那组
    static const char *const m[][2] = {{"compute_image_decl_format_unmapped", "graphics_image_decl_format_unmapped"},
        {"compute_image_decl_format_size_mismatch", "graphics_image_decl_format_size_mismatch"}, {"compute_image_class_no_view", "graphics_image_class_no_view"}};
    for (unsigned k = 0; k < sizeof m / sizeof m[0]; k++) if (!strcmp(why, m[k][0])) return m[k][1];
    return why;
}
static const char *image_resolve(nvn_gpu_cmd c, const struct rp_prog *pg, int pi, uint32_t i, int stage, nvn_gpu_view *out, tex_t *snapout) {
    const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, pi)[i]; const int gfx = stage != 5;
#define IMGW(k) g_imgw[gfx][k]
    *out = NULL;
    if (e->cls != NVN_GPU_RES_IMAGE || e->count > 1 || e->src_reg >= 32) return IMGW(0);
    uint64_t h = rp_S.img[stage][e->src_reg];
    tex_t snap; view_t view; int has_view;
    if (!rp_tex_snap_by_id((int)(h & 0xFFFFF), &snap, &view, &has_view)) return IMGW(1);
    uint32_t format = has_view && view.set_format ? (uint32_t)view.format : (uint32_t)snap.d.format, vfmt;
    { const char *why = image_view_format(format, rp_prog_dtt(pg, pi)[i], rp_prog_dcls(pg, pi)[i], rp_prog_difmt(pg, pi)[i], &vfmt); if (why) return gfx ? image_why_graphics(why) : why; }
    { uint32_t a = rp_storage_srgb_alias(vfmt); if (a) vfmt = a; }   // sRGB 贴图按同位宽 UNORM 视图写（后端能力位见 rp_storage_srgb_alias）
    // 贴图没带图像标志不在这里拒：Switch 硬件写图像不看这个标志，存储用途由 rp_tex_ensure_storage 在下面换底补上（补不了按 *_storage_upgrade 具名跳过）
    if (!(nvn_gpu_format_caps(vfmt) & NVN_GPU_FMT_STORAGE)) {
        // 前 4 次把格式与两个条件打出来（后端这个格式不能当存储图像；图像标志一并打，供对照）。
        //   可存储按实际要建的视图格式（按着色器声明选的 vfmt）判，所以贴图格式与视图格式都打
        static int said;
        if (said < 4) { said++; char b[240]; snprintf(b, sizeof b, "%s图像不可写：贴图 %d 格式 %#x（视图改过格式 %d）、按声明的视图格式 %#x、带图像标志 %d、后端可存储 %d",
            gfx ? "图形阶段" : "计算", (int)(h & 0xFFFFF), format, has_view && view.set_format, vfmt, !!(snap.d.flags & NVN_TEXTURE_FLAGS_IMAGE), !!(nvn_gpu_format_caps(vfmt) & NVN_GPU_FMT_STORAGE));
            nvn_plat_log(NVN_PLAT_LOG_RED, "draw", b); }
        return IMGW(2);
    }
    uint32_t levels = has_view && view.set_levels ? (view.nlevels ? view.nlevels : 1) : (snap.d.levels ? snap.d.levels : 1);
    int swizzled = 0;
    for (int ch = 0; ch < 4; ch++) {
        uint32_t sw = has_view && view.set_swizzle ? view.swz[ch] : snap.set_swz ? (snap.swz >> (3 * ch) & 7) : (uint32_t)(2 + ch);
        if (sw <= 5 && sw != (uint32_t)(2 + ch)) swizzled = 1;
    }
    view_t fv; if (has_view) fv = view; else memset(&fv, 0, sizeof fv);
    // 图像访问只碰视图的起始级、不经重排：存储图像的视图按 Vulkan 只能一级，重排按上游参考实现取恒等（compat/tree TextureView.GetIdentityImageView）。
    //   贴图带多级 mip 或带重排时，按起始级建单级、恒等重排的存储视图，不整笔拒绝（原先整个派发跳过，写的贴图留着旧内容）
    int one_level = levels != 1 || swizzled;
    if (one_level) {
        uint8_t base = has_view && view.set_levels ? view.base_level : 0;
        static int said;
        if (said < 4) { said++; char b[240]; snprintf(b, sizeof b, "%s图像按单级恒等视图写：贴图 %d %ux%ux%u 目标 %d 格式 %#x、%u 级（起始级 %u）、重排 %d",
            gfx ? "图形阶段" : "计算", (int)(h & 0xFFFFF), snap.d.width, snap.d.height, snap.d.depth, snap.d.target, format, levels, base, swizzled);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "draw", b); }
        fv.set_levels = 1; fv.base_level = base; fv.nlevels = 1;
        fv.set_swizzle = 1; fv.swz[0] = 2; fv.swz[1] = 3; fv.swz[2] = 4; fv.swz[3] = 5;
    }
    int target_change = rp_decl_view_target(&snap, &fv, has_view || one_level, rp_prog_dtt(pg, pi)[i]);   // 单级恒等时 fv 已是记录：别让它整份清零
    if (target_change < 0) return IMGW(4);
    if (rp_tex_ensure_storage && !rp_tex_ensure_storage(&snap, c))
        return gfx ? "graphics_image_storage_upgrade" : "compute_image_storage_upgrade";
    *out = rp_view_by_id((int)(h & 0xFFFFF), c, snapout);
    if (!*out || !snapout->serial) return IMGW(1);
    if (target_change || vfmt != format || one_level) {   // 目标、格式、单级恒等在同一份存储视图上组合。
        if (vfmt != format) { fv.set_format = 1; fv.format = (uint16_t)vfmt; }
        *out = rp_view_for(snapout, &fv, c);
        if (!*out) return IMGW(5);
    }
    return NULL;
#undef IMGW
}
// 图像槽里的缓冲贴图（imageBuffer，布局类别 IMAGE_TBUF）：按槽句柄取登记的 BUFFER 贴图，按声明选视图格式（同 image_resolve 的 image_view_format：
//   声明了格式就用声明的，Eden / Ryujinx 同样取着色器的显式格式），在池镜像上建存储纹素缓冲视图（texel_bind，不对齐时走对齐副本）。
//   着色器会写的这一段登记 GPU 写（段完成后回写游戏内存，同可写存储缓冲）。成功返回 NULL，*out 为本笔临时视图（调用方释放）
static const char *image_tbuf_resolve(nvn_gpu_cmd c, const struct rp_prog *pg, int pi, uint32_t i, int stage, nvn_gpu_view *out) {
    static const char *const nm[2][6] = {
        {"compute_image_tbuf_shape", "compute_image_tbuf_unresolved", "compute_image_tbuf_texture_shape", "compute_image_tbuf_format_unsupported", "compute_image_tbuf_buffer_unresolved", "compute_image_tbuf_decl_type_mismatch"},
        {"graphics_image_tbuf_shape", "graphics_image_tbuf_unresolved", "graphics_image_tbuf_texture_shape", "graphics_image_tbuf_format_unsupported", "graphics_image_tbuf_buffer_unresolved", "graphics_image_tbuf_decl_type_mismatch"}};
    const nvn_gpu_layout_ent *e = &rp_prog_ent(pg, pi)[i]; const int gfx = stage != 5;
    *out = NULL;
    if (e->cls != NVN_GPU_RES_IMAGE_TBUF || e->count != 1 || e->src_reg >= 8) return nm[gfx][0];
    if (rp_prog_dtt(pg, pi)[i] != NVN_TEXTURE_TARGET_BUFFER + 1) return nm[gfx][5];
    const uint64_t h = rp_S.img[stage][e->src_reg];
    tex_t t; view_t v; int hv = 0;
    if (!rp_tex_snap_by_id((int)(h & 0xFFFFF), &t, &v, &hv)) return nm[gfx][1];
    // 槽里不是缓冲贴图：Ryujinx 只绑同维度的（Texture.GetTargetTexture），iOS 给声明类型的空图像；这里具名跳过，不拿别的类型硬绑
    if (t.d.target != NVN_TEXTURE_TARGET_BUFFER || (hv && v.set_target && v.target != NVN_TEXTURE_TARGET_BUFFER) ||
        !t.mem || !t.pool || !t.d.width || t.d.levels > 1 || t.d.samples > 1) return nm[gfx][2];
    const uint32_t format = hv && v.set_format ? (uint32_t)v.format : (uint32_t)t.d.format;
    uint32_t vfmt;
    { const char *why = image_view_format(format, rp_prog_dtt(pg, pi)[i], rp_prog_dcls(pg, pi)[i], rp_prog_difmt(pg, pi)[i], &vfmt); if (why) return gfx ? image_why_graphics(why) : why; }
    nvn_fmt_info base, view;
    if (!nvn_fmt_info_of((uint32_t)t.d.format, &base) || !nvn_fmt_info_of(vfmt, &view) || !base.bytes || base.bw != 1 || base.bh != 1 || base.depth || base.stencil ||
        view.bytes != base.bytes || view.bw != 1 || view.bh != 1 || view.depth || view.stencil) return nm[gfx][3];
    const uint64_t bytes = (uint64_t)base.bytes * t.d.width;   // 与 tbuf_prepare 那行写法不同：run.sh --tbuf-neg-elements 按那一行做负控，锚点要唯一
    nvn_gpu_buf buf = NULL; uint64_t off = 0;
    if (!rp_buf_resolve(c, (uint64_t)(uintptr_t)t.mem, bytes, &buf, &off)) return nm[gfx][4];
    const int write = (e->access & NVN_GPU_ACC_W) != 0;
    const char *why = texel_bind(c, buf, off, bytes, base.bytes, vfmt, gfx ? 2 : 1, write, out);
    if (why) return why;
    if (write) {
        const uint64_t addr = (uint64_t)(uintptr_t)t.mem;
        if (rp_post_gpu_write_source) rp_post_gpu_write_source(addr, bytes, NVN_GPU_LAND_IMAGE);
        else rp_post_gpu_write(addr, bytes);
    }
    return NULL;
}
void rp_dispatch(nvn_gpu_cmd c, const p_dispatch *dp, const void *rec) {
    struct rp_rec *const R = rp_rec_cur;
    if (!c) return;
    const int tm = rp_tm();   // 逐步计时只在采样帧里做：关着时这一支一次时钟都不取（#1103）
    rp_perf_add(RP_PERF_DISP_N, 1);   // 派发次数（其余命令里最贵的一项，看它到底多少次）
    const uint64_t t_disp0 = tm ? dt_now() : 0;
    if (!dp->ind && (dp->x <= 0 || dp->y <= 0 || dp->z <= 0)) return;   // 0 组：空操作
    const struct rp_prog *pg = NULL;
    { const uint64_t sh0 = tm ? dt_now() : 0;
      int srx = rp_shader_resolve_compute(&pg);
      if (tm) rp_perf_add(RP_PERF_DISP_SHADER_NS, dt_now() - sh0);
      if (srx) { skip("compute_program_unresolved", rec); return; } }
    static nvn_gpu_view tv[RP_PROG_ENT_MAX]; static nvn_gpu_samp ts[RP_PROG_ENT_MAX];
    static tex_t img_snap[RP_PROG_ENT_MAX];   // 存储图像的登记快照（调用方持有；登记表会扩容换地址）
    const tex_t *images[RP_PROG_ENT_MAX];
    uint64_t uboa[RP_PROG_ENT_MAX];
    int lib_retry = 0;   // 出库版绑定核对失败只回退现编一次：现编版再失败照旧具名跳过
cs_rebind:
    g_ntwb = 0;
    const uint64_t afbc_before = afbc_generation();
    memset(tv, 0, sizeof tv); memset(ts, 0, sizeof ts); memset(images, 0, sizeof images);
    const uint64_t r0 = tm ? dt_now() : 0;
    rp_perf_add(RP_PERF_DISP_ENTS, pg->nent[0]);
    if (rp_rs_on()) rs_pre_compute(c, pg);   // 内部分辨率：取视图之前（关着时一句返回）
    rp_view_pin_begin();
    // SSBO / imageBuffer 会为本笔尚未执行的 GPU 写预先登记。立即消费的 UBO 指针先取快照，
    // 即使它所在的 UBO 同时是本笔的可写绑定，也只会因更早的 GPU 写而拒绝。
    for (uint32_t i = 0; i < pg->nent[0]; i++) {
        const nvn_gpu_layout_ent *e = &pg->ent[0][i];
        if (e->src_kind != NVN_RB_UBOA && e->src_kind != NVN_RB_SBUFQ) continue;
        uint64_t qn;
        const char *why = e->src_kind == NVN_RB_SBUFQ ? sbufq_snapshot(e, NVN_GPU_SH_CS, &uboa[i], &qn) : uboa_snapshot(e, NVN_GPU_SH_CS, &uboa[i]);
        if (why) { skip(why, rec); goto done; }
    }
    { const char *why = compute_views(c, &pg, 5, &lib_retry, tv, ts, img_snap, images, rec);
      if (why == k_cs_rebind) goto cs_rebind;
      if (why) { if (why != k_cs_skipped) skip(why, rec); goto done; } }
    if (afbc_before != afbc_generation()) {
        for (uint32_t i = 0; i < pg->nent[0]; i++)
            if (texel_tmp(&pg->ent[0][i]) && tv[i]) nvn_gpu_view_release(tv[i]);
        rp_view_pin_end();
        goto cs_rebind;
    }
    if (tm) rp_perf_add(RP_PERF_DISP_RESOLVE_NS, dt_now() - r0);
    { const uint64_t f0 = tm ? dt_now() : 0;
      rp_pass_flush(c);
      if (tm) rp_perf_add(RP_PERF_DISP_FLUSH_NS, dt_now() - f0); }
    g_disp_ind = NULL; g_disp_ind_off = 0;
    { const uint64_t in0 = tm ? dt_now() : 0;
      int bad = dp->ind && ((dp->ind & 3) || !rp_buf_resolve(c, dp->ind, 12, &g_disp_ind, &g_disp_ind_off));
      if (tm) rp_perf_add(RP_PERF_DISP_IND_NS, dt_now() - in0);
      if (bad) { skip("dispatch_indirect_unresolved", rec); goto done; } }
    // 共享内存溢出缓冲（同 iOS nvn_mtl.m dispatch 的 cs->spill）：每个线程组一片，按这次真正派发的组数分，派发后不留。
    //   间接派发的组数在记录里：只在这几个字没有待落地的 GPU 写时按游戏内存里的实值分；GPU 写出的读不到，报名跳过，不猜上限。
    g_spill_len = 0;
    if (pg->spill_bytes) {
        if (g_spill_on < 0) g_spill_on = nvn_plat_flag("nvk_spill", 1) != 0;
        if (!g_spill_on) { skip("compute_spill_disabled", rec); goto done; }
        uint32_t dims[3];
        if (dp->ind) {
            if (rp_buf_gpu_write_pending(dp->ind, 12) != 0) { skip("compute_spill_indirect_gpu_written", rec); goto done; }
            memcpy(dims, (const void *)(uintptr_t)dp->ind, sizeof dims);
            // 同一份快照既决定分配大小，也交给 GPU 派发。原镜像可能有尚未执行的
            // 同步拷贝，不能从它的映射地址推断 GPU 最终读到的值。
            nvn_gpu_slice args;
            if (!alloc_copy(c, sizeof dims, dims, &args)) { skip("compute_spill_indirect_snapshot_failed", rec); goto done; }
            g_disp_ind = args.buf; g_disp_ind_off = args.off;
        } else { dims[0] = (uint32_t)dp->x; dims[1] = (uint32_t)dp->y; dims[2] = (uint32_t)dp->z; }
        uint64_t groups = 1;
        for (int i = 0; i < 3; i++) {
            if (!dims[i]) { groups = 0; break; }
            if (groups > UINT64_MAX / dims[i]) { skip("compute_spill_size_overflow", rec); goto done; }
            groups *= dims[i];
        }
        if (!groups) groups = 1;   // 0 组的间接派发什么都不跑，绑定仍要合法
        if (groups > UINT64_MAX / pg->spill_bytes) { skip("compute_spill_size_overflow", rec); goto done; }
        const uint64_t bytes = groups * pg->spill_bytes;
        const nvn_gpu_caps *cap = caps_cached();
        if (!cap->max_ssbo_range) { skip("compute_spill_range_unknown", rec); goto done; }
        if (bytes > (512ull << 20) || bytes > cap->max_ssbo_range) { skip("compute_spill_too_large", rec); goto done; }
        nvn_gpu_err err = {0};
        nvn_gpu_rc arc = nvn_gpu_arena_alloc(c, bytes, cap->min_ssbo_align ? cap->min_ssbo_align : 256, &g_spill, &err);
        if (!nvn_gpu_ok(arc)) { arena_fail_detail(arc, &err, bytes); skip("compute_spill_alloc_failed", rec); goto done; }
        g_spill_len = bytes;
        if (g_spill_said < 64) {
            g_spill_said++; char m[280]; uint64_t key = 0; for (int b = 0; b < 8; b++) key = key << 8 | rp_S.skey[5][b];
            const char *why = nvk_shader_cs_lib_note ? nvk_shader_cs_lib_note(rp_S.skey[5]) : NULL;
            snprintf(m, sizeof m, "spill 派发 #%d：程序键 %016llx，%s %llu 组 × %u 字节 = %llu 字节；%s", g_spill_said, (unsigned long long)key,
                     dp->ind ? "间接" : "直接", (unsigned long long)groups, pg->spill_bytes, (unsigned long long)bytes,
                     pg->lib_sourced ? "出库版" : why ? why : "没有出库记录");
            nvn_plat_log(NVN_PLAT_LOG_INFO, "replay", m);
        }
    }
    uint64_t key = (uint64_t)(uintptr_t)pg; nvn_gpu_pipe cp = nvn_hm_get(&g_cpipes, &key);
    if (!cp) {
        uint64_t bkey[2] = {(uint64_t)(uintptr_t)pg, (uint64_t)(uintptr_t)pg->sh[0]};
        if (nvn_hm_get(&g_cpipe_bad, bkey)) { nvn_unimpl("gpu", "compute_pipeline", rec); g_skips++; goto done; }
        nvn_gpu_stage_desc cs; memset(&cs, 0, sizeof cs); cs.sh = pg->sh[0]; nvn_gpu_err err = {0};
        rp_host_block_begin();   // 回放缓存没命中：交后端现建计算管线（宿主阻塞段）
        nvn_gpu_rc cr = nvn_gpu_cpipe_get(&cs, NVN_GPU_PIPE_SYNC, &cp, &err);
        rp_host_block_end();
        if (!nvn_gpu_ok(cr) || !cp) {
            if (nvn_unimpl("gpu", "compute_pipeline", rec) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err.why);
            if (cr.code != NVN_GPU_E_STOPPED) {   // 会话关闭中不算确定失败
                nvn_hm_put(&g_cpipe_bad, bkey, (void *)(uintptr_t)1);
                static unsigned said; if (said < 16) { said++; char b[320]; snprintf(b, sizeof b, "计算管线建失败，记下不再重建：程序 %p 着色器 %p 码 %d：%s（第 %u 个失败的程序）", (void *)pg, (void *)pg->sh[0], cr.code, err.why, said); nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", b); }
            }
            g_skips++; goto done;
        }
        nvn_hm_put(&g_cpipes, &key, cp);
    }
    const uint64_t b0 = tm ? dt_now() : 0;
    nvn_gpu_set_pipe(c, cp);
    g_pipe = NULL; g_pipe_cmd = NULL; g_pipe_seg = 0; rp_dirty_all();   // 后端的当前管线换成了计算管线：下一笔绘制全部重发
    g_disp_dim[0] = dp->ind ? 0 : (uint32_t)dp->x; g_disp_dim[1] = dp->ind ? 0 : (uint32_t)dp->y; g_disp_dim[2] = dp->ind ? 0 : (uint32_t)dp->z;
    g_ndispatch_access = 0;
    if (!bind_stage_at(R, c, pg, 0, 5, 0, tv, ts, uboa, rec)) goto done;
    for (uint32_t i = 0; i < pg->nent[0]; i++) if (images[i] && (pg->ent[0][i].access & NVN_GPU_ACC_W)) rp_tex_mark_gpu_written(images[i]);
    // 游戏屏障（#978）：派发在通道外，等不到下一个通道开头，这里取走待发位交给后端；间接参数的那道合在同一次里
    uint32_t bar = rp_pass_take_barrier() | (g_disp_ind ? NVN_BARRIER_ORDER_INDIRECT_DATA_BIT | NVN_BARRIER_INVALIDATE_SHADER_BIT : 0);
    if (bar) { nvn_gpu_barrier(c, g_compute_access.n ? bar | NVN_BARRIER_INVALIDATE_SHADER_BIT : bar); g_compute_access.n = 0; }   // 同上：清掉计算写记账前要真发布给所有阶段
#if defined(__OHOS__)
    if (nvk_prog_pairs_drawn) nvk_prog_pairs_drawn(rp_S.cser);
#endif
    nvn_gpu_dispatch(c, cp, g_disp_dim[0], g_disp_dim[1], g_disp_dim[2], g_disp_ind, g_disp_ind_off);
    texel_wb_flush(c);   // imageBuffer 的对齐副本：派发写完拷回池镜像
    for (size_t i = 0; i < g_ndispatch_access; i++) rp_access_write(&g_compute_access, &g_dispatch_access[i]);
    if (nvk_pipe_warm_note_prog && nvn_plat_flag("nvk_compute_warm", 1)) {
        static const nvn_gpu_pipe_desc compute_recipe = {0};
        nvk_pipe_warm_note_prog(&compute_recipe, pg, cp);
    }
    if (tm) rp_perf_add(RP_PERF_DISP_BIND_NS, dt_now() - b0);
    g_dispatches++;
done:
    g_ntwb = 0;   // 没派发成（跳过）：副本没被写过，不拷回
    for (uint32_t i = 0; i < pg->nent[0]; i++)
        if (texel_tmp(&pg->ent[0][i]) && tv[i]) nvn_gpu_view_release(tv[i]);
    rp_view_pin_end();
    if (tm) rp_perf_add(RP_PERF_DISP_TOT_NS, dt_now() - t_disp0);
}

void rp_draw_stats(uint64_t *draws, uint64_t *skips) { if (draws) *draws = g_draws; if (skips) *skips = g_skips; }
void rp_draw_reset(void) { struct rp_rec *const R = rp_rec_cur; c1_slab_reset(); g_prebind.cmd = NULL; g_land_bound = -1; rp_access_reset(&g_compute_access); g_compute_access_on = -1; g_ndispatch_access = 0; g_caps_ok = 0; g_ubf_w = 0; g_ubf_done = 0; g_ubf_top_t = 0; memset(g_ubf, 0, sizeof g_ubf); memset(g_ubf_hot, 0, sizeof g_ubf_hot); g_ubf_steal = -1; g_arena_reason_n = 0; g_arena_reason_full = 0; rp_peek_reset(); g_misc_fast = -1; g_ib_c.ok = 0; g_sup_c.ok = 0;   // 会话重开：能力表重新取
    g_hist_on = nvn_plat_flag("nvk_dump", 0) != 0; g_hist_n = 0;   // 调试历史：会话开始按 nvk_dump 定；旧的绘制历史不跨会话

    g_spill_on = -1; g_spill_said = 0;
    rp_tm_reset();   // 分时抽样的开关也重新读（#1103）
    memset(g_ind_drv_ok, 0, sizeof g_ind_drv_ok); memset(g_ind_drv, 0, sizeof g_ind_drv); memset(g_lb, 0, sizeof g_lb);   // #941
    memset(g_hzt, 0, sizeof g_hzt); g_hzi = 0; g_hz_mask = 0; g_hz_on = hz_mode(nvn_plat_flag("nvk_binst_hoist", 2));   // 批量拷开关会话打开时读定
    free(g_cpipes.slots); nvn_hm_init(&g_cpipes, 8); free(g_cpipe_bad.slots); nvn_hm_init(&g_cpipe_bad, 16); rp_pfail_reset(); g_prog = NULL; g_pipe = NULL; g_pipe_cmd = NULL; g_pipe_seg = 0; g_draws = g_skips = 0; g_prim = ~0u; g_quads = -1; g_raster = -1; g_ms_off = 0; };
#include "rp_peek.inc"   // 首遇推演：用上面的配方推导（prim_shape / replay_pipe_desc …），所以收在末尾
