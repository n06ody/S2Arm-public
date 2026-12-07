// 渲染目标与通道（对齐 nvn_mtl.m：OP_SET_RT @14565、OP_CLEAR_COLOR @14578、OP_CLEAR_DS @14599、rp_begin_ex @5100 一带、rp_flush @5232）。
//   · OP_SET_RT 只换目标，不开通道；通道在下一笔绘制时才开。
//   · 整屏、全通道的清除不编码任何东西：记成「待折清除」，开通道时落成该附件的 load = CLEAR。
//     一直没有绘制：换目标或提交时为它开一个只做清除的通道。
//   · 目标绑定跨命令缓冲、跨提交保留（记录内的贴图快照拷一份自己留着）；打开的通道与待折清除不跨提交。
//   · 带裁剪或带写掩码的清除（裁剪矩形盖不满目标 / 只写部分颜色通道 / 只写部分模板位）：像绘制一样开通道（待折清除先落），
//     在通道里按矩形清（后端 nvn_gpu_clear_rect，写掩码一并交给它）。清完后端的管线与动态状态不保证，下一笔绘制前全部重发。
// 还没接：通道合并（TBDR 上省带宽的手段，不影响画面）。
// 存储操作这里一律给 STORE；后端在每个物理通道收的时候按「这一段实际写过哪些附件」再定（backend_vulkan.c「推迟定存储」，nvk_defer_store）：
//   没写的有 STORE_OP_NONE 就存 NONE、没有就照旧 STORE；写过的一律 STORE。仍不做存储前瞻（下一次用之前会被整张清掉的附件存成 DONT_CARE）：
//   之后有没有人采样（经贴图池 / 着色器里的句柄）证不了，而通道被交段 / 屏障 / 第二次同步 / 反馈快照切开后还要按 LOAD 续开。
//   详见 docs/harmony/渲染优化结论.md。
#include <time.h>
#include "rp_exec.h"
#include "rp_access.h"
#include "rp_auto_window.h"
#include "rp_state.h"
#include "rp_res.h"
#include "rp_rscale.h"
#include "nvn_first_use.h"   // 首用跳过判据的 fresh 标记（iOS rt_fresh_now）
#include "nvn_unimpl.h"
#include "nvn_plat.h"
#include "nvn_fmt_info.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

// 弱链接登记（tools/weak_link_decl.py，场合 replay = 回放核心宿主单测）：后端 / 首用模块的可选件，缺实现时地址为空、走不到调用
// 弱链接[replay]：s2a_fu_rt_mark_fresh
// 弱链接[replay]：nvn_gpu_pass_area_saved
#pragma weak nvn_gpu_pass_area_saved

// 首用跳过开关（安卓 demand 层，弱引用）：iOS / 鸿蒙 / 宿主单测没有实现 → 不标记，行为同现状。
int nvn_vk_pipe_demand_on(void) __attribute__((weak));
#pragma weak s2a_fu_rt_mark_fresh   // 只编回放核的宿主门禁可能没链接 nvn_first_use.c；缺实现时 enabled 为假、不会调用
// 弱链接[replay]：nvk_fu_reflect_on
int nvk_fu_reflect_on(void) __attribute__((weak));
static int rp_pass_fu_enabled(void) { return nvn_vk_pipe_demand_on && nvn_vk_pipe_demand_on(); }
// 内部分辨率（rp_rscale.h）：这些入口在 rp_res.c / rp_pass.c 里；只编回放核一部分的宿主单测不链它们（地址为空），开关关着时也走不到调用
// 弱链接[replay]：rp_rs_pass_pre
// 弱链接[replay]：rp_rs_pass_post
#pragma weak rp_rs_pass_pre
#pragma weak rp_rs_pass_post

static struct {
    p_set_rt rt; tex_t kept[9]; int has_rt;
    int open;                 // 后端通道开着
    uint8_t colors, want_colors;   // 当前通道 / 下一笔绘制要挂的颜色槽；清除可独立恢复目标
    uint8_t layered, want_layered; // 当前通道 / 下一笔绘制是不是分层通道（程序的顶点 / 几何阶段写层号，见 rp_pass_want_layered）
    uint16_t slice1, want_slice1;  // 当前通道 / 下一笔绘制只挂目标的第 (slice1 − 1) 层（选层折叠逐层画，见 rp_pass_want_slice）；0 = 不切层
    uint8_t na_from_rt;            // 全零掩码：无附件，但光栅范围仍受逻辑目标尺寸限制
    uint32_t barrier_bits;    // 游戏发过的屏障位：下一个通道前交给后端
    int tex_bar_pend;         // 游戏发过让贴图写可见的屏障（纹理失效 / 片元顺序），还没告诉后端：下一笔绘制前告诉（nvn_gpu_note_texture_barrier）
    int sw_pend, sw_split;    // 当前通道里有绘制的着色器写了存储缓冲 / 存储图像；其后游戏发过带顺序位的屏障 = 下一笔绘制前要结束通道（见 rp_pass_barrier）
    struct { uint64_t lo, hi; } sb[32]; int nsb, sb_over;   // 当前通道里各笔访问过的存储缓冲 / 顶点流地址段（rp_pass_sb_*）；记满后 sb_over = 1，之后一律按相交算
    int has_ds, ds_used, ndraw;   // 当前通道：挂了深度模板附件、有绘制 / 清除用到它、绘制笔数（读数用）
    int ds_none, ds_next_use;     // nvk_ds_none：当前通道没挂逻辑目标里的深度模板；下一次开通道时那一笔用不用深度模板（缺省 1 = 用）
    int ds_draw_open;             // 正在由绘制开通道（rp_pass_begin）：ds_next_use 只对它算数，清除等别的路径开通道一律按「用」
    int fs_next; uint32_t fs_mask; // 诊断 nvk_diag_fs_dontcare：下一次开通道的那一笔像全屏一笔（≤4 顶点、不混合），及它的颜色写掩码
    uint32_t cur_kpix;            // 当前通道的千像素（读数用：0–1 笔通道各吃掉多少像素）
    // 渲染区域（开关 debug.s2a.nvk_pass_area，缺省 1）：附件只在区域内载入 / 保存。区域只按「裁剪矩形」收缩——后端把裁剪矩形原样交给
    // Vulkan，光栅出来的像素一定在它里面，所以收缩一定安全；视口带原点翻转，先不参与（要按窗口原点翻 y，等有真机验证再加）。
    struct rp_auto_window area_window;
    int area_sample, area_cut;
    // 同一通道里后来的绘制 / 矩形清除越出区域（或没有裁剪）时先收通道、整张 LOAD 重开（rp_pass_prepare_draw、pass_clear_rect；后端 pass_ensure_area 再兜一道）。
    int area_on; int32_t ax, ay; uint32_t aw, ah;   // 当前通道的区域（帧缓冲坐标）
    int area_want; int32_t wx, wy; uint32_t ww, wh; // 下一笔绘制要求的区域（rp_pass_prepare_draw 设，rp_pass_begin 用）
    // 上一个通道的管线形状（各颜色槽的附件格式、深度 / 模板格式、采样数）：Vulkan 的管线对象与渲染通道的格式绑在一起，
    // 形状变了必须重取管线（见 rp_pass_begin 末尾）；形状没变、目标只是换了张同格式的图，管线与绑定都不用重发
    uint32_t shape_c[8], shape_d, shape_s, shape_smp; int shape_ok;
    uint32_t na_w, na_h;          // 无附件通道（一个附件都没挂，只为片元副作用 / 遮挡计数）的帧缓冲尺寸；有附件的通道是 0
    float rs;                     // 内部分辨率：当前通道的比例（rp_rscale.h；1 = 原尺寸）。通道尺寸、视口 / 裁剪 / 清除矩形按它从游戏坐标换成存储坐标
    uint32_t pass_w, pass_h;    // 实际公共通道尺寸；不跨视图 pin 窗口保存可重录的后端句柄
} P = {.want_colors = 0xff, .rs = 1.0f, .ds_next_use = 1};

// 只编回放核一部分的宿主夹具 / 平台件可能不链 rp_store_plan.c：给弱定义，缺实现时一律 STORE。
// 全量回放（安卓 / 鸿蒙 / t_nvn_replay）链 rp_store_plan.c，强定义覆盖这些桩。
__attribute__((weak)) void rp_store_plan_build(const uint64_t *h, int n) { (void)h; (void)n; }
__attribute__((weak)) void rp_store_plan_invalidate(void) {}
__attribute__((weak)) int rp_store_plan_allow(const void *rec, uint64_t ser, uint32_t lv, uint32_t sl, int plane, int written, int *why) {
    (void)rec; (void)ser; (void)lv; (void)sl; (void)plane; (void)written;
    if (why) *why = RP_STORE_INDEX;
    return 0;
}
__attribute__((weak)) void rp_store_plan_hit(int faces, uint64_t bytes) { (void)faces; (void)bytes; }
__attribute__((weak)) void rp_store_plan_try(int faces) { (void)faces; }
__attribute__((weak)) void rp_store_plan_miss(int why) { (void)why; }
__attribute__((weak)) uint64_t rp_store_plan_take(uint64_t out[12]) { if (out) memset(out, 0, 12 * sizeof *out); return 0; }
__attribute__((weak)) void rp_store_plan_idx_take(uint64_t out[9]) { if (out) memset(out, 0, 9 * sizeof *out); }
__attribute__((weak)) void rp_store_plan_note_present(uint64_t ser) { (void)ser; }

// ---------- 提交内 DONT_CARE 前瞻的输入（rp_store_plan.c）----------
// 开遍那一笔在 rp_draw.c 里把「这一笔会写哪些颜色 / 深度 / 模板」交进来；只对预测会写的面做。
// rec 为空（draw_tex / 清除开遍 / 宿主直调）时不省。索引本身在 nvn_be_sub_index 建，见 rp_store_plan.c。
static const void *g_store_rec;
static uint8_t g_store_color_writes;
static int g_store_depth_write, g_store_stencil_write;
void rp_pass_store_plan_note(const void *rec, uint8_t color_writes, int depth_write, int stencil_write) {
    g_store_rec = rec; g_store_color_writes = color_writes;
    g_store_depth_write = depth_write; g_store_stencil_write = stencil_write;
}
void rp_pass_store_seed_rt(p_set_rt *out) {
    if (!out) return;
    if (!P.has_rt) { memset(out, 0, sizeof *out); return; }
    *out = P.rt;
}
static int store_alias_color(int i) {
    const tex_t *t = P.rt.color[i];
    for (int j = 0; j < P.rt.n && j < 8; j++)
        if (j != i && P.rt.color[j] && rp_tex_storage_aliases(t, P.rt.color[j])) return 1;
    return P.rt.depth && rp_tex_storage_aliases(t, P.rt.depth);
}
static int store_alias_depth(void) {
    for (int j = 0; j < P.rt.n && j < 8; j++)
        if (P.rt.color[j] && rp_tex_storage_aliases(P.rt.depth, P.rt.color[j])) return 1;
    return 0;
}
static uint64_t store_face_bytes(const tex_t *t, uint32_t w, uint32_t h, uint32_t layers) {
    if (!t || !w || !h) return 0;
    nvn_fmt_info fi;
    if (!nvn_fmt_info_of((uint32_t)t->d.format, &fi) || fi.bw > 1 || fi.bh > 1 || !fi.bytes) return 0;
    const uint32_t samples = t->d.samples > 1 ? (uint32_t)t->d.samples : 1;
    return (uint64_t)(w / fi.bw) * (h / fi.bh) * fi.bytes * samples * (layers ? layers : 1);
}


// 视图看到的尺寸（像素）。块压缩基底配非压缩视图（一块当一个像素，见 bc_view）时按块数算：通道、整屏清除判断、清除矩形都用它
static int bc_view(const tex_t *t, const view_t *v, int has_v, uint32_t *bw, uint32_t *bh);
static void level_size(const tex_t *t, const view_t *v, int has_v, uint32_t *w, uint32_t *h) {
    uint32_t l = has_v && v->set_levels ? v->base_level : 0;
    *w = t->d.width >> l; *h = rp_tex_height(t) >> l;
    if (!*w) *w = 1;
    if (!*h) *h = 1;
    uint32_t bw, bh; if (bc_view(t, v, has_v, &bw, &bh)) { *w = (*w + bw - 1) / bw; *h = (*h + bh - 1) / bh; }
}
static void extent_min(uint32_t *w, uint32_t *h, uint32_t aw, uint32_t ah) {
    if (!*w || aw < *w) *w = aw;
    if (!*h || ah < *h) *h = ah;
}
static int scissor_full(const tex_t *t, const view_t *v, int has_v) {
    if (!rp_R.has_sc) return 1;
    uint32_t w, h; level_size(t, v, has_v, &w, &h);
    return rp_R.sc.x <= 0 && rp_R.sc.y <= 0 && (int64_t)rp_R.sc.x + rp_R.sc.w >= (int64_t)w && (int64_t)rp_R.sc.y + rp_R.sc.h >= (int64_t)h;
}
// 裁剪矩形与目标（该级）求交。0 = 交集为空（这次清除什么都不动）
static int scissor_rect(const tex_t *t, const view_t *v, int has_v, nvn_gpu_clear *o) {
    uint32_t w, h; level_size(t, v, has_v, &w, &h);
    int64_t x0 = 0, y0 = 0, x1 = w, y1 = h;
    if (rp_R.has_sc) {
        if (rp_R.sc.x > x0) x0 = rp_R.sc.x;
        if (rp_R.sc.y > y0) y0 = rp_R.sc.y;
        if ((int64_t)rp_R.sc.x + rp_R.sc.w < x1) x1 = (int64_t)rp_R.sc.x + rp_R.sc.w;
        if ((int64_t)rp_R.sc.y + rp_R.sc.h < y1) y1 = (int64_t)rp_R.sc.y + rp_R.sc.h;
    }
    if (x1 <= x0 || y1 <= y0) return 0;
    o->x = (int32_t)x0; o->y = (int32_t)y0; o->w = (uint32_t)(x1 - x0); o->h = (uint32_t)(y1 - y0);
    return 1;
}
// 清除值按附件格式的数值类别换算（整数格式的转换同 iOS 的清除三角形，nvn_mtl.m:14426）。out 是 16 字节的 f / u / i 联合
static void color_value(int i, const float rgba[4], void *out) {
    const tex_t *t = P.rt.color[i];
    nvn_fmt_info fi; int kind = nvn_fmt_info_of((uint32_t)(P.rt.has_cview[i] && P.rt.cview[i].set_format ? P.rt.cview[i].format : t->d.format), &fi) ? fi.kind : NVN_FMT_UNORM;
    union { float f[4]; uint32_t u[4]; int32_t i[4]; } v;
    for (int k = 0; k < 4; k++) { float f = rgba[k];
        if (kind == NVN_FMT_UINT) v.u[k] = isnan(f) || f <= 0 ? 0u : f >= 4294967295.0f ? 0xffffffffu : (uint32_t)f;
        else if (kind == NVN_FMT_SINT) v.i[k] = isnan(f) ? 0 : f >= 2147483647.0f ? INT32_MAX : f <= -2147483648.0f ? INT32_MIN : (int32_t)f;
        else v.f[k] = f; }
    memcpy(out, &v, sizeof v);
}
static float depth_value(float d) { return isnan(d) ? 0 : d < 0 ? 0 : d > 1 ? 1 : d; }
// 颜色槽 i 挂的图（同一级、同一层）在更靠前的槽里已经挂过。记录里是贴图对象的快照，按序号比。rt：哪组目标（回放是 P.rt，首遇推演是推演到的那组）
static int dup_slot_rt(const p_set_rt *rt, int i, uint8_t colors) {
    const tex_t *t = rt->color[i]; if (!t) return 0;
    uint32_t lv = rt->has_cview[i] && rt->cview[i].set_levels ? rt->cview[i].base_level : 0, ly = rt->has_cview[i] && rt->cview[i].set_layers ? rt->cview[i].min_layer : 0;
    for (int j = 0; j < i; j++) { const tex_t *u = rt->color[j]; if (!(colors >> j & 1) || !u || u->serial != t->serial) continue;
        uint32_t lj = rt->has_cview[j] && rt->cview[j].set_levels ? rt->cview[j].base_level : 0, yj = rt->has_cview[j] && rt->cview[j].set_layers ? rt->cview[j].min_layer : 0;
        if (lj == lv && yj == ly) return 1; }
    return 0;
}
// 先按这一笔的有效写掩码筛掉，再去重；早先的零掩码别名不能吃掉后面的可写槽。
static uint8_t select_colors_rt(const p_set_rt *rt, uint8_t wanted) {
    uint8_t selected = 0;
    for (int i = 0; i < rt->n && i < 8; i++)
        if ((wanted >> i & 1) && rt->color[i] && !dup_slot_rt(rt, i, selected)) selected |= (uint8_t)(1u << i);
    return selected;
}
// 弱链接[replay]：rp_tex_ensure_view_format
#pragma weak rp_tex_ensure_view_format
static uint8_t select_colors_now(uint8_t wanted) { return select_colors_rt(&P.rt, wanted); }
// 上面这个结果只由（目标快照 P.rt，wanted）决定，而每笔绘制要算三四次（准备、超集挂法、开通道入口），换目标一帧才一百多次：
// 按 wanted 记住，P.rt 一改就全部作废（sel_drop：改 P.rt 的每一处都要调）。S2A_TEST_SEL_MEMO：用例里每次命中都重算一遍比对，并比对 P.rt 里用到的各项（漏了作废但结果碰巧相同也算错）。
static uint8_t g_sel_tab[256]; static uint64_t g_sel_ok[4];
static int g_sup_all = -1;   // sup_all 的结果（-1 = 没算过），同样只由 P.rt 决定
static void sel_drop(void) { memset(g_sel_ok, 0, sizeof g_sel_ok); g_sup_all = -1; }
#ifdef S2A_TEST_SEL_MEMO
static int g_sel_bad, g_sel_hit; static uint64_t g_sel_fp;
static uint64_t sel_fp(void) {   // 选择用到的各项：槽数、各槽的序号与格式、视图
    uint64_t h = 1469598103934665603ull ^ (uint64_t)P.rt.n;
    for (int i = 0; i < P.rt.n && i < 8; i++) {
        const tex_t *t = P.rt.color[i];
        uint64_t q[2] = {t ? t->serial : 0, t ? (uint64_t)t->d.format : 0};
        for (int k = 0; k < 2; k++) h = (h ^ q[k]) * 1099511628211ull;
        h = (h ^ (uint64_t)P.rt.has_cview[i]) * 1099511628211ull;
        if (P.rt.has_cview[i]) { const uint8_t *b = (const uint8_t *)&P.rt.cview[i]; for (size_t k = 0; k < sizeof P.rt.cview[i]; k++) h = (h ^ b[k]) * 1099511628211ull; }
    }
    return h;
}
static int sel_any(void) { return g_sel_ok[0] || g_sel_ok[1] || g_sel_ok[2] || g_sel_ok[3] || g_sup_all >= 0; }
static void sel_check(void) { if (!sel_any()) g_sel_fp = sel_fp(); else if (g_sel_fp != sel_fp()) g_sel_bad++; }
int rp_test_sel_bad(void) { return g_sel_bad; }
int rp_test_sel_hit(void) { return g_sel_hit; }
#endif
static uint8_t select_colors(uint8_t wanted) {
#ifdef S2A_TEST_SEL_MEMO
    sel_check();
#endif
    uint64_t *w = &g_sel_ok[wanted >> 6]; const uint64_t bit = 1ull << (wanted & 63);
    if (!(*w & bit)) { *w |= bit; g_sel_tab[wanted] = select_colors_now(wanted); }
#ifdef S2A_TEST_SEL_MEMO
    else { g_sel_hit++; if (g_sel_tab[wanted] != select_colors_now(wanted)) g_sel_bad++; }
#endif
    return g_sel_tab[wanted];
}
static int pass_begin_colors(nvn_gpu_cmd c, uint8_t colors, int layered, int clear_only);
static int slot_kind_rt(const p_set_rt *rt, int i, uint32_t *bytes, const char **why);
static int slot_kind(int i, uint32_t *bytes, const char **why) { return slot_kind_rt(&P.rt, i, bytes, why); }

// ---------- 超集通道（写掩码换槽不收通道；2026-11-29 起恒开，开关已删，见 docs/harmony/决策记录.md ADR-021）----------
static int g_sup_ok;          // rp_draw 判过：下一笔不读超集里多挂的那些槽（用一次就清）
static uint64_t g_sup_n;      // 读数：多少笔因此没有收通道（每 5 秒随帧率日志打一次）
// 目标里能直接挂的颜色槽（有图、不重复、不走影子拷贝）
static uint8_t sup_all_rt(const p_set_rt *rt, uint8_t s) {
    uint8_t r = 0;
    for (int i = 0; i < rt->n && i < 8; i++) if ((s >> i & 1) && slot_kind_rt(rt, i, NULL, NULL) == 0) r |= (uint8_t)(1u << i);
    return r;
}
static uint8_t sup_all_now(void) { return sup_all_rt(&P.rt, select_colors(0xff)); }
static uint8_t sup_all(void) {
#ifdef S2A_TEST_SEL_MEMO
    sel_check();
#endif
    if (g_sup_all < 0) g_sup_all = sup_all_now();
#ifdef S2A_TEST_SEL_MEMO
    else if (g_sup_all != sup_all_now()) g_sel_bad++;
#endif
    return (uint8_t)g_sup_all;
}
// nvk_pass_plan_full（缺省 0）：新通道的这一笔已写全部可挂颜色槽时，跳过命令前瞻。
// nvk_misc_fast（缺省 0，#324）：合并回放零碎开销根修（超集前瞻满槽早退、空挂起清除表 O(1)、开通道开关缓存与批量标 GPU 写）。
static int g_plan_full, g_fl_misc = -1;
static int g_fl_diag_load, g_fl_diag_store, g_fl_clear_only = 1, g_fl_diag_fs, g_fl_state_keep = 1, g_fl_rt_cont = 1;
static inline int misc_fast_on(void) { if (g_fl_misc < 0) rp_pass_flags_refresh(); return g_fl_misc; }
static uint8_t g_sup_set;      // 本笔判过的挂法：rp_pass_prepare_draw 在 g_sup_ok 时挂这一组（rp_pass_superset_extra 给出）
static uint8_t mask_slots(uint32_t color_write_mask) {
    uint8_t w = 0;
    for (int i = 0; i < 8; i++) if (color_write_mask >> (4 * i) & 0xf) w |= (uint8_t)(1u << i);
    return w;
}
// 通道规划（超集通道的挂法）：从本笔记录往后看到这个通道必然结束的地方，把途中每一笔按当时写掩码要写的槽并起来，开通道时只挂这些
//   （不再一律挂全部槽：多挂一槽就多一次整张载入 + 保存）。只看状态里的写掩码（OP_BIND_STATE 第 2 类），不看后面各笔程序的输出掩码——
//   宁多不少。规划只决定开通道时挂哪些；之后每一笔照旧自己判（要写没挂的槽 / 采样多挂的那张图 → 收通道重开），正确性不靠前瞻。
//   停在一定收通道的命令（换目标、清除、拷贝、派发、屏障、等同步、子列表、结束）或看满 PLAN_SCAN 条；跟 OP_JUMP。
enum { PLAN_SCAN = 4096 };
// 本笔（rec 那一条）按它确切的写掩码算（w0：状态写掩码与程序输出掩码相与之后的槽），从下一条起往后只看状态写掩码
#ifdef S2A_TEST_SEL_MEMO
static unsigned g_plan_calls, g_plan_steps;
unsigned rp_test_plan_calls(void) { return g_plan_calls; }
unsigned rp_test_plan_steps(void) { return g_plan_steps; }
#endif
static uint8_t plan_writes(const void *rec, uint32_t chmask, uint8_t w0, uint8_t all) {
#ifdef S2A_TEST_SEL_MEMO
    g_plan_calls++;
#endif
    uint8_t w = w0; const uint8_t *p = rec;
    const int fast = misc_fast_on();
    if (fast && (w & all) == all) return w;
    { op_hdr h0; memcpy(&h0, p, sizeof h0); if (h0.size < 8 || (h0.size & 7)) return w; p += h0.size; }
    for (int k = 0; k < PLAN_SCAN; k++) {
#ifdef S2A_TEST_SEL_MEMO
        g_plan_steps++;
#endif
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7)) break;
        switch (h.op) {
            case OP_JUMP: { const uint8_t *to; memcpy(&to, p + 8, 8); if (!to) return w; p = to; continue; }
            case OP_DRAW: case OP_DRAW_IDX: case OP_MULTI_DRAW: w |= mask_slots(chmask); if (fast && (w & all) == all) return w; break;
            case OP_BIND_STATE: { p_bind_state b; if (h.size - 8 >= sizeof b) { memcpy(&b, p + 8, sizeof b); if (b.kind == 2) { chmask_st cm; memcpy(&cm, b.bytes, sizeof cm); chmask = cm.mask; } } break; }
            case OP_SET_RT: case OP_CLEAR_COLOR: case OP_CLEAR_DS: case OP_CLEAR_TEX: case OP_COPY_T2B: case OP_COPY_B2T: case OP_COPY_T2T:
            case OP_DISPATCH: case OP_BARRIER: case OP_WAIT_SYNC: case OP_CALL: case OP_END: case OP_DRAW_TEX: return w;
            default: break;   // 其余（绑定、状态、计数器、常量更新等）不结束通道，越过
        }
        p += h.size;
    }
    return w;
}
// rec：本笔记录头；只有它就是命令循环当前这条（rp_draw_stream）时才往后看，否则退回挂全部能挂的槽
uint8_t rp_pass_superset_extra(uint32_t color_write_mask, const void *rec) {
    g_sup_set = 0;
    if (!P.has_rt) return 0;
    uint8_t wanted = select_colors(mask_slots(color_write_mask));
    uint8_t all = sup_all();
    if (!all || (wanted & ~all)) return 0;
    uint8_t set;
    if (P.open && (wanted & ~P.colors) == 0) set = (uint8_t)(P.colors & all);   // 开着、要写的都已挂：就用已挂的这组，不收通道
    // 要开新通道（或要写的槽没挂、这一笔会收通道重开）：从这一笔往后重新规划
    else if (g_plan_full && wanted == all) set = all;   // 下一步总要并入 wanted，前瞻结果又只能取 all 的子集
    else if (rec && rec == rp_draw_stream) set = (uint8_t)(select_colors(plan_writes(rec, rp_S.chmask.mask, wanted, all)) & all);
    else set = all;
    set |= wanted;
    if (set & ~all) return 0;
    g_sup_set = set;
    return (uint8_t)(set & ~wanted);
}
void rp_pass_superset_allow(int ok) { g_sup_ok = ok; }
const tex_t *rp_pass_slot_tex(int i) { return P.has_rt && i >= 0 && i < P.rt.n && i < 8 ? P.rt.color[i] : NULL; }
uint64_t rp_pass_superset_count(void) { return g_sup_n; }

// ---------- 深度 / 块压缩贴图经颜色视图当渲染目标：影子 ----------
// 对照 nvn_mtl.m shrt_block @4762 / bcrt_view @4778 / bcrt_attach @4801 / bcrt_flush @4792：深度格式的图不能当颜色附件，也建不了
// 颜色格式的视图。画进一张视图格式的影子：通道前把基底那一级那一层的内容逐字节拷进影子，通道后拷回。只有视图一个像素的字节
// 等于基底一个像素的字节、且基底的存储字节就是游戏的字节的才走（D16、D32F；D24S8 不算）。影子按槽常驻复用。
// 块压缩格式同一套影子（#709，iOS bcrt_attach）：视图一个像素的字节等于基底一块的字节（BC1 / BC4 8 字节，其余 16），一块当一个像素，
// 影子按块数建；基底那边拷贝区域按像素给（整级），缓冲里一行就是一行块。基底在本设备上不能直接采样（后端走计算解码，存储里已经不是
// 游戏的字节）的不走，照旧当空槽记账。
// 三维的块压缩基底（#773，iOS bcrt_attach 的 z = depthPlane；一款程序的 32x32x32 三维压缩贴图一个深度切片一个通道）同一套影子：视图的
// 层号在三维贴图上是深度切片，原样当基底拷贝的 layer——后端 nvn_gpu_copy_tex_buf / copy_buf_tex 在三维贴图上把它转成 zoffset、depth 1
// （越界回 E_ARG）；影子仍是二维的块宽 x 块高，不建三维视图（附件视图见下面的 att_view，不经这条路）。
typedef struct { nvn_gpu_tex g; nvn_gpu_view v; uint32_t fmt, w, h; } shadow_t;
static shadow_t g_sh[8];
static struct { nvn_gpu_tex base; uint32_t level, layer, w, h, bytes, bw, bh; } g_shu[8];   // 当前通道里各槽用着的影子（base 为空 = 没用）；w、h 是影子的尺寸，bw、bh 是基底那一级的像素尺寸

// 块压缩基底配「一块当一个像素」的非压缩视图：回 1 并给块的宽高。只看格式，不看能不能挂（slot_kind 判）
static int bc_view(const tex_t *t, const view_t *v, int has_v, uint32_t *bw, uint32_t *bh) {
    nvn_fmt_info b, f;
    if (!has_v || !v->set_format || !nvn_fmt_info_of((uint32_t)t->d.format, &b) || (b.bw <= 1 && b.bh <= 1)) return 0;
    if (!nvn_fmt_info_of(v->format, &f) || f.bw != 1 || f.bh != 1 || f.depth || f.stencil || f.expand || f.bytes != b.bytes) return 0;
    *bw = b.bw; *bh = b.bh;
    return 1;
}
// 颜色槽 i：0 = 照常挂；1 = 走影子（*bytes 一个像素的字节）；-1 = 挂不了（*why 记账名）
static int slot_kind_rt(const p_set_rt *rt, int i, uint32_t *bytes, const char **why) {
    const tex_t *t = rt->color[i]; nvn_fmt_info b, v;
    if (!nvn_fmt_info_of((uint32_t)t->d.format, &b)) return 0;
    if (b.bw > 1 || b.bh > 1) {
        if (why) *why = "color_target_compressed";
        uint32_t bw, bh;
        if (!bc_view(t, &rt->cview[i], rt->has_cview[i], &bw, &bh)) return -1;
        if (!(nvn_gpu_format_caps((uint32_t)t->d.format) & NVN_GPU_FMT_SAMPLE)) return -1;   // 设备不能直接采样（后端走计算解码）：存储里不是游戏的字节，不能逐字节拷
        if (!(nvn_gpu_format_caps(rt->cview[i].format) & NVN_GPU_FMT_RENDER)) return -1;
        if (bytes) *bytes = b.bytes;
        return 1;
    }
    if (!b.depth && !b.stencil) return 0;
    if (why) *why = "color_target_depth";
    if (b.stencil || (b.bytes != 2 && !(b.bytes == 4 && b.kind == NVN_FMT_FLOAT)) || !rt->has_cview[i] || !rt->cview[i].set_format) return -1;
    if (!nvn_fmt_info_of(rt->cview[i].format, &v) || v.bw != 1 || v.bh != 1 || v.depth || v.stencil || v.expand || v.bytes != b.bytes) return -1;
    if (!(nvn_gpu_format_caps(rt->cview[i].format) & NVN_GPU_FMT_RENDER)) return -1;
    if (bytes) *bytes = b.bytes;
    return 1;
}
// 返回值只反映可见的 staging 分配结果；void 拷贝编码器的 sticky 错误仍由提交报告。
static int shadow_copy(nvn_gpu_cmd c, int i, int back) {
    uint64_t row = (uint64_t)g_shu[i].w * g_shu[i].bytes, img = row * g_shu[i].h;   // 缓冲里一行 = 影子一行 = 基底一行块
    nvn_gpu_slice sl; nvn_gpu_err e = {0};
    if (!nvn_gpu_ok(nvn_gpu_arena_alloc(c, img, 16, &sl, &e))) { nvn_unimpl("pass", back ? "shadow_copyback_staging" : "shadow_load_staging", P.rt.color[i]); return 0; }
    NVNcopyRegion r = {0, 0, 0, (int)g_shu[i].w, (int)g_shu[i].h, 1};     // 影子那边（像素 = 块）
    NVNcopyRegion rb = {0, 0, 0, (int)g_shu[i].bw, (int)g_shu[i].bh, 1};  // 基底那边按像素：深度影子与 r 相同，块压缩是整级的像素尺寸
    if (!back) { nvn_gpu_copy_tex_buf(c, g_shu[i].base, g_shu[i].level, g_shu[i].layer, &rb, sl.buf, sl.off, row, img); nvn_gpu_copy_buf_tex(c, sl.buf, sl.off, row, img, g_sh[i].g, 0, 0, &r); }
    else { nvn_gpu_copy_tex_buf(c, g_sh[i].g, 0, 0, &r, sl.buf, sl.off, row, img); nvn_gpu_copy_buf_tex(c, sl.buf, sl.off, row, img, g_shu[i].base, g_shu[i].level, g_shu[i].layer, &rb); }
    return 1;
}
// 回影子的视图（当附件用）；开不了回 NULL（已记账）。cleared：这个槽开通道时整屏清除，不用先拷基底的内容
static nvn_gpu_view shadow_attach(nvn_gpu_cmd c, int i, const tex_t *t, uint32_t bytes, int cleared) {
    uint32_t w, h, fmt = P.rt.cview[i].format; level_size(t, &P.rt.cview[i], 1, &w, &h);
    shadow_t *s = &g_sh[i];
    if (!s->g || s->fmt != fmt || s->w != w || s->h != h) {
        rp_perf_add(RP_PERF_P_SHADOW_NEW, 1); if (s->g) rp_perf_add(RP_PERF_P_SHADOW_SWAP, 1);   // 常驻读数：同一槽交替格式 / 尺寸会在这里反复重建
        if (s->v) nvn_gpu_view_release(s->v);
        if (s->g) nvn_gpu_tex_release(s->g);
        memset(s, 0, sizeof *s);
        nvn_gpu_tex_desc d; memset(&d, 0, sizeof d);
        d.d.target = NVN_TEXTURE_TARGET_2D; d.d.format = (int)fmt; d.d.width = w; d.d.height = h; d.d.depth = 1; d.d.levels = 1; d.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_RENDER;
        nvn_gpu_err e = {0};
        if (!nvn_gpu_ok(nvn_gpu_tex_create(&d, &s->g, &e)) || !nvn_gpu_ok(nvn_gpu_view_create(s->g, NULL, &s->v, &e))) {
            if (s->g) nvn_gpu_tex_release(s->g);
            memset(s, 0, sizeof *s);
            if (nvn_unimpl("pass", "depth_target_shadow_create", t) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", e.why);
            return NULL;
        }
        s->fmt = fmt; s->w = w; s->h = h;
    } else rp_perf_add(RP_PERF_P_SHADOW_REUSE, 1);
    nvn_gpu_tex base = rp_tex_resolve(t, c);
    if (!base) return NULL;
    g_shu[i].base = base; g_shu[i].level = P.rt.cview[i].set_levels ? P.rt.cview[i].base_level : 0; g_shu[i].layer = P.rt.cview[i].set_layers ? P.rt.cview[i].min_layer : 0;
    g_shu[i].w = w; g_shu[i].h = h; g_shu[i].bytes = bytes;
    { uint32_t l = g_shu[i].level; g_shu[i].bw = t->d.width >> l; g_shu[i].bh = rp_tex_height(t) >> l;   // 基底那一级的像素尺寸（不按块取整：拷贝区域到级的边上）
      if (!g_shu[i].bw) g_shu[i].bw = 1;
      if (!g_shu[i].bh) g_shu[i].bh = 1; }
    if (!cleared && !shadow_copy(c, i, 0)) { memset(&g_shu[i], 0, sizeof g_shu[i]); return NULL; }
    return s->v;
}
// ---------- 3D 贴图的深度切片当附件 ----------
// NVN 视图的层号在 3D 贴图上是深度切片（nvn_mtl.m attach() 落到 depthPlane）。Vulkan 的 3D 视图起点只能是 0，深度子范围只能用 2D（阵列）视图
//（nvn_vk_texview.h 文件头与 plan_make 的错误信息都这么说），所以 3D 附件带层号时请求 2D 阵列目标，层号、级别等其余字段原样。
// 游戏自己把目标设成 3D 也一样：Vulkan 的 3D 视图本身就不能当附件（不管起点是不是 0），附件只认层号，视图上的 3D 目标对附件没有意义
//（真机实测有游戏对 3D 贴图的第 k 片显式设「3D 目标 + 层号 k」，原样递下去，后端就在通用视图那一步拒绝，#724）。
// 游戏设的是 2D / 2D 阵列等附件合法的目标、没带层号的（首片）、不是 3D 的贴图：视图记录原样。tmp 由调用方给，生命期同这次取视图。
static const view_t *att_view(const tex_t *t, int has_v, const view_t *v, view_t *tmp) {
    if (!has_v) return NULL;
    if (t->d.target != NVN_TEXTURE_TARGET_3D || !v->set_layers || (v->set_target && v->target != NVN_TEXTURE_TARGET_3D)) return v;
    *tmp = *v; tmp->set_target = 1; tmp->target = NVN_TEXTURE_TARGET_2D_ARRAY;
    return tmp;
}
// 分层通道（顶点 / 几何阶段写层号）里附件从挂接层起能给几层，同 iOS nvn_mtl.m 开分层通道时 renderTargetArrayLength 的取法：
//   3D = 该级的深度切片数 − 起始切片；阵列 = 层数 − 起始层；立方体 = 6 面 − 起始面；其余 1。
//   视图显式设了层数的不超过它（NVN 视图的层范围就是这张目标可写的层）。
// 选层折叠逐层画（rp_pass_want_slice）：附件只挂从挂接层起的第 slice 层（单层视图；三维贴图按二维阵列视图取一个深度切片，同 att_view）
static const view_t *att_view_slice(const tex_t *t, int has_v, const view_t *v, view_t *tmp, uint32_t slice) {
    if (has_v) *tmp = *v; else memset(tmp, 0, sizeof *tmp);
    const uint32_t lv = has_v && v->set_levels ? v->base_level : 0, from = has_v && v->set_layers ? v->min_layer : 0;
    tmp->set_levels = 1; tmp->base_level = (uint8_t)lv; tmp->nlevels = 1;
    tmp->set_layers = 1; tmp->min_layer = (uint16_t)(from + slice); tmp->nlayers = 1;
    tmp->set_target = 1; tmp->target = NVN_TEXTURE_TARGET_2D_ARRAY;
    (void)t;
    return tmp;
}
static uint32_t att_layers_avail(const tex_t *t, int has_v, const view_t *v) {
    const uint32_t lv = has_v && v->set_levels ? v->base_level : 0, from = has_v && v->set_layers ? v->min_layer : 0;
    uint32_t all;
    switch (t->d.target) {
    case NVN_TEXTURE_TARGET_3D: all = (uint32_t)t->d.depth >> lv; break;
    case NVN_TEXTURE_TARGET_1D_ARRAY: all = rp_tex_layer_count(t); break;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: all = (uint32_t)t->d.depth; break;
    case NVN_TEXTURE_TARGET_CUBEMAP: all = 6; break;
    default: return 1;
    }
    uint32_t n = all > from ? all - from : 1;
    if (has_v && v->set_layers && v->nlayers && v->nlayers < n) n = v->nlayers;
    return n;
}
// 分层通道的附件视图：起始层起 nl 层的二维阵列视图（3D 贴图的深度切片在 Vulkan 里只能经二维阵列视图当附件，见 att_view；
//   附件只取一级）。nl <= 1 照旧走 att_view。tmp 由调用方给，生命期同这次取视图。
static const view_t *att_view_n(const tex_t *t, int has_v, const view_t *v, view_t *tmp, uint32_t nl) {
    if (nl <= 1) return att_view(t, has_v, v, tmp);
    if (has_v) *tmp = *v; else memset(tmp, 0, sizeof *tmp);
    const uint32_t lv = has_v && v->set_levels ? v->base_level : 0, from = has_v && v->set_layers ? v->min_layer : 0;
    tmp->set_levels = 1; tmp->base_level = (uint8_t)lv; tmp->nlevels = 1;
    tmp->set_layers = 1; tmp->min_layer = (uint16_t)from; tmp->nlayers = (uint16_t)nl;
    tmp->set_target = 1; tmp->target = NVN_TEXTURE_TARGET_2D_ARRAY;
    return tmp;
}
void rp_pass_note_draw(int note) { P.ndraw++; if (note & RP_NOTE_DS) P.ds_used = 1; if (note & RP_NOTE_SHADER_WRITE) P.sw_pend = 1; }
// 深度模板按需（开关 nvk_ds_none，缺省 0）：开通道的那一笔不测深度、不写深度、不用模板时，这个通道不挂深度模板附件
// （塞尔达全屏后处理通道挂着 720p 深度却从不碰它，每帧白载入白保存；Pura X 的驱动没有 VK_EXT_load_store_op_none，只能不挂）。
// 管线形状跟着走（pipe_shape / rp_draw 取管线都看 rp_pass_ds_attached），不挂深度的通道用无深度格式的管线。
// 通道里后来有一笔要用、或要在通道里清深度，先收通道，下一次开通道照常挂上——没挂的那一段没碰过深度，存储里的内容还是对的。
// rp_draw 在 rp_pass_begin 之前调 rp_pass_ds_next。
static int ds_none_on(void) { static int v = -1; if (v < 0) v = nvn_plat_flag("nvk_ds_none", 0) != 0; return v; }
// 诊断开关 nvk_diag_fs_dontcare（缺省 0，只在测量构建里开，画面可能错）：开通道那一笔像全屏一笔（3–4 顶点、非索引、不混合）时，
// 它写满四个通道的颜色附件不载入（DONTCARE），量「颜色载入」里全屏后处理那一截值多少。还没证明这一笔盖满整张，所以只是上限。
void rp_pass_fs_next(int cand, uint32_t color_write_mask) { P.fs_next = cand; P.fs_mask = color_write_mask; }
void rp_pass_ds_next(nvn_gpu_cmd c, int uses_ds) {
    P.ds_next_use = uses_ds;
    if (uses_ds && P.open && P.ds_none) rp_pass_end(c);
    // 挂着深度模板、却由一笔不碰深度模板的绘制开头、此后还没有一笔用过的通道：遇到第一笔要用深度模板的绘制时续开（LOAD / STORE），
    // 让它成为新通道的第一笔。语义等价（多切一刀、按载入续开），只在「通道以不碰深度的绘制开头」时多一次开收。
    //   来历（11-29，Maleoon 916）：选岛页左岛光晕闪。回放在一串光晕中途续开通道（池镜像第二次同步），续开后第一笔恰是唯一关深度测试的那笔光晕，
    //   同一通道里后面开着深度测试的光晕没被岛挡住、加色叠到岛上（左岛忽冷）。逐帧记录：续开的帧 100% 出错；这里续开后 43/43 正确、
    //   关掉 35/35 出错；光晕每笔单独一个通道也正确。纯 Vulkan 最小复现（ohos/host/ds_first_probe.inc，13 组：清 / 画深度、拷快照、局部）
    //   在同一台设备上全部正确，触发条件尚未定位到驱动或本层的具体一处，所以对所有设备生效、不按设备事实分支。
    if (uses_ds && P.open && P.has_ds && P.ndraw && !P.ds_used) rp_pass_end(c);
}
void rp_pass_slot_size(int i, uint32_t *w, uint32_t *h) { level_size(P.rt.color[i], &P.rt.cview[i], P.rt.has_cview[i], w, h); }
void rp_pass_noatt_size(uint32_t *w, uint32_t *h) { if (P.na_w && P.na_h) { *w = P.na_w; *h = P.na_h; } }

// 无附件通道的帧缓冲尺寸。NVN 允许不挂任何渲染目标照样绘制（片元着色器只写存储缓冲 / 图像、或只为遮挡计数），
// 光栅范围由视口与裁剪矩形定：片元落不出视口，所以帧缓冲盖住视口 0 的右下角就够；没设视口时用裁剪矩形；两样都没有返回 0。
// 夹到设备的最大目标尺寸（Vulkan maxFramebufferWidth / Height 与 maxImageDimension2D 同级，caps.max_tex_dim）。
static int noatt_extent(uint32_t *w, uint32_t *h) {
    double x1 = 0, y1 = 0;
    if (rp_S.has_vp) {
        const float *v = rp_S.vp[0];
        x1 = v[2] >= 0 ? (double)v[0] + v[2] : v[0];
        y1 = v[3] >= 0 ? (double)v[1] + v[3] : v[1];   // 负高度（上下翻）的视口：右下角是起点本身
    } else if (rp_R.has_sc) {
        x1 = (double)rp_R.sc.x + rp_R.sc.w; y1 = (double)rp_R.sc.y + rp_R.sc.h;
    }
    if (!(x1 >= 1) || !(y1 >= 1)) return 0;
    nvn_gpu_caps cp; nvn_gpu_caps_get(&cp);
    double lim = cp.max_tex_dim ? (double)cp.max_tex_dim : 16384.0;
    *w = (uint32_t)ceil(x1 < lim ? x1 : lim); *h = (uint32_t)ceil(y1 < lim ? y1 : lim);
    return 1;
}
static int noatt_ok(void) { nvn_gpu_caps cp; nvn_gpu_caps_get(&cp); return (cp.caps & NVN_GPU_CAP_NO_ATTACH_PASS) != 0; }
// 内部分辨率：这组目标交给 rp_rs_pass_pre / post 的附件表（全部颜色图 + 深度图，不论这一笔挂不挂）。影子槽（深度 / 块压缩图当颜色目标，
//   内容按原尺寸逐字节拷进拷出）不可缩，原因由这里给。返回个数
static int rs_targets(const tex_t *ts[9], const char *why[9]) {
    int n = 0;
    for (int i = 0; i < P.rt.n && i < 8; i++) if (P.rt.color[i]) { ts[n] = P.rt.color[i]; why[n] = slot_kind(i, NULL, NULL) ? "颜色槽走影子附件（深度 / 块压缩图当颜色目标）" : NULL; n++; }
    if (P.rt.depth) { ts[n] = P.rt.depth; why[n] = NULL; n++; }
    return n;
}
float rp_pass_rscale(void) { return P.open ? P.rs : 1.0f; }
static float g_rs_bound = 1.0f;   // 上一个开成的通道的比例：变了就让图形阶段的绑定整组重建（支持缓冲 render_scale[0] 跟着换，不能被「整组沿用」带过去）
// 通道里的清除矩形（游戏坐标，已与目标那一级求交）→ 存储坐标，再夹到存储的那一级里。比例 1 不动
static void rs_clear_rect(nvn_gpu_clear *cl, const tex_t *t, const view_t *v, int has_v) {
    if (P.rs == 1.0f) return;
    uint32_t w, h; level_size(t, v, has_v, &w, &h); w = rp_rs_up(w, P.rs); h = rp_rs_up(h, P.rs);
    rp_rs_rect(P.rs, &cl->x, &cl->y, &cl->w, &cl->h);
    if ((uint32_t)cl->x >= w || (uint32_t)cl->y >= h) { cl->w = cl->h = 0; return; }
    if ((uint32_t)cl->x + cl->w > w) cl->w = w - (uint32_t)cl->x;
    if ((uint32_t)cl->y + cl->h > h) cl->h = h - (uint32_t)cl->y;
}
int rp_pass_ds_attached(void) { return P.has_rt && P.rt.depth && !P.ds_none; }
int rp_pass_slot_attached(int i) { return P.has_rt && i >= 0 && i < P.rt.n && i < 8 && (P.colors >> i & 1) && P.rt.color[i] && slot_kind(i, NULL, NULL) >= 0; }
int rp_pass_slot_planned(int i) {
    return P.has_rt && i >= 0 && i < P.rt.n && i < 8 && (P.want_colors >> i & 1) &&
           P.rt.color[i] && slot_kind(i, NULL, NULL) >= 0;
}

// 同一组目标（对齐 nvn_mtl.m rt_same @10955）：颜色 / 深度个数、每张图的序号、视图记录逐字节相同就算同一组。
// 不比对象指针：游戏会按值拷贴图对象，指针不可信（同一个序号才是同一张图）。
// 这一遍可证的像素区域：裁剪矩形（设了才有）按目标尺寸裁。只收裁剪、不看视口：后端把裁剪原样交给 Vulkan，
// 像素一定落在它里面；视口带窗口原点翻转，要按原点翻 y 才能用，等真机验证过再接。返回 0 = 不能收缩（整张）。
static int pass_area(p_scissor *sc) {
    uint32_t tw = 0, th = 0;
    for (int i = 0; i < P.rt.n && i < 8; i++) if (P.rt.color[i]) { level_size(P.rt.color[i], &P.rt.cview[i], P.rt.has_cview[i], &tw, &th); break; }
    if (!tw && P.rt.depth) level_size(P.rt.depth, &P.rt.dview, P.rt.has_dview, &tw, &th);
    return rp_R.has_sc && rp_clip_scissor(&rp_R.sc, tw, th, sc);
}
static int rt_same(const p_set_rt *a, const p_set_rt *b) {
    if (a->n != b->n || (!a->depth) != (!b->depth) || (a->depth && a->depth->serial != b->depth->serial) || a->has_dview != b->has_dview) return 0;
    if (a->has_dview && memcmp(&a->dview, &b->dview, sizeof a->dview)) return 0;
    for (int k = 0; k < a->n && k < 8; k++) {
        if ((!a->color[k]) != (!b->color[k]) || (a->color[k] && a->color[k]->serial != b->color[k]->serial) || a->has_cview[k] != b->has_cview[k]) return 0;
        if (a->has_cview[k] && memcmp(&a->cview[k], &b->cview[k], sizeof a->cview[k])) return 0;
    }
    return 1;
}
// 当前目标的管线形状：各颜色槽的附件格式、深度 / 模板格式、采样数。取法与 rp_draw.c 取管线描述时逐项一致
// （那边按 rp_pass_slot_attached 判槽、用同一组格式与采样数填 cfmt / dfmt / sfmt / samples）——形状一样，管线对象就可以照用。
// 目标 rt 上挂 att（颜色槽位）与深度（ds_att）的通道的管线形状。首遇推演（rp_pass_peek_draw）用同一个函数
static void pipe_shape_rt(const p_set_rt *rt, uint8_t att, int ds_att, uint32_t cf[8], uint32_t *dfmt, uint32_t *sfmt, uint32_t *samples) {
    memset(cf, 0, 8 * sizeof *cf); *dfmt = *sfmt = 0; *samples = 0;
    for (int i = 0; i < rt->n && i < 8; i++) {
        const tex_t *t = rt->color[i];
        if (!t || !(att >> i & 1)) continue;
        cf[i] = (uint32_t)(rt->has_cview[i] && rt->cview[i].set_format ? rt->cview[i].format : t->d.format);
    }
    if (rt->depth && ds_att) {
        nvn_fmt_info fi; uint32_t f = (uint32_t)rt->depth->d.format; int ok = nvn_fmt_info_of(f, &fi);
        if (!ok || fi.depth) *dfmt = f;
        if (ok && fi.stencil) *sfmt = f;
    }
    const tex_t *c0 = NULL; for (int i = 0; i < rt->n && i < 8 && !c0; i++) c0 = rt->color[i];   // 采样数取第一个有图的颜色槽，没有取深度目标（同 rp_draw.c）
    *samples = c0 ? (uint32_t)c0->d.samples : rt->depth ? (uint32_t)rt->depth->d.samples : 0;
}
static void pipe_shape(uint32_t cf[8], uint32_t *dfmt, uint32_t *sfmt, uint32_t *samples) {
    uint8_t att = 0; for (int i = 0; i < 8; i++) if (rp_pass_slot_attached(i)) att |= (uint8_t)(1u << i);
    pipe_shape_rt(&P.rt, att, !P.ds_none, cf, dfmt, sfmt, samples);
}

// ---------- 待折清除的挂起（开关 debug.s2a.nvk_clear_park，缺省 1；0 = 旧行为）----------
// 整屏清除不编码任何东西，只表示「这个附件下一次被当附件时载入成这个值」。旧做法是换目标 / 提交收尾时为它开一个只做清除的通道
//（真机每帧 159 个通道里 132.7 个是 0–1 笔，换目标结束 135.4 次）。现在把清除挂起，等下一个把它当附件的通道吃掉（load = CLEAR）：
// 一个通道可以同时吃掉好几个目标的清除，纯清除通道就没了。
// 身份 = 贴图序号 + 级 + 层 + 类别（颜色 / 深度模板）：同一张图挂不同视图还是同一份存储，级 / 层取自视图记录。
// 绘制前按宿主底图落地采样和图像依赖（rp_pass_land_reads）；通道外操作通过 rp_pass_flush 兑现剩余项。
enum { PK_COLOR = 0, PK_DEPTH = 1 };   // 类别：颜色槽 / 深度模板
enum { PK_ENT = 16, PK_GRP = 8 };      // 挂起项 / 目标组（一组 = 一次 SET_RT 的附件表；落地时一组开一个只做清除的通道）
static struct {                        // 挂起项
    uint8_t used, kind, slot, grp;     // kind 见 PK_*；slot 颜色槽号；grp 属于哪一组目标
    uint8_t has_view; view_t view;     // 挂起时的视图记录（级 / 层 / 格式原样用）
    uint8_t cd, cs; float dv; uint32_t sv;   // 深度 / 模板两面与各自的清除值
    float rgba[4];                     // 颜色清除值（原始值，消费时按附件格式换算，见 color_value）
} g_pk[PK_ENT];
static struct {                        // 目标组：附件表 + 快照（照 P.kept 自己留一份：记录所在的命令内存在这次提交之后可能被复用）
    uint8_t used; uint64_t seq; p_set_rt rt; tex_t kept[9];
} g_pkg[PK_GRP];
static uint64_t g_pk_seq;
static int g_pk_used, g_pkg_used;
static inline void pk_set_used(int e, uint8_t v) {
    if (g_pk[e].used == v) return;
    g_pk[e].used = v;
    g_pk_used += v ? 1 : -1;
}
static inline void pkg_set_used(int g, uint8_t v) {
    if (g_pkg[g].used == v) return;
    g_pkg[g].used = v;
    g_pkg_used += v ? 1 : -1;
}
// 每笔绘制都要看的开关：换目标与开提交时读一次（rp_pass_flags_refresh）。每笔现读的话，读时钟、散列名字、比串，
// 真机上一笔四个开关每帧一万六千多次，合 0.9 毫秒。
// 因此中途改开关要到下一次换目标 / 开提交才生效。查过：没有用例或诊断依赖同一提交内中途切换
//（鸿蒙的开关是起局时的环境变量；安卓 setprop 本来也隔 250 毫秒才重读）。
static int g_fl_park = -1, g_fl_area = -1;
void rp_pass_flags_refresh(void) {
    g_fl_park = nvn_plat_flag("nvk_clear_park", 1) != 0;
    g_fl_area = nvn_plat_flag("nvk_pass_area", 1) != 0;
    g_plan_full = nvn_plat_flag("nvk_pass_plan_full", 0) != 0;
    g_fl_misc = nvn_plat_flag("nvk_misc_fast", 0) != 0;
    if (g_fl_misc) {
        g_fl_diag_load = nvn_plat_flag("nvk_diag_load_dontcare", 0) != 0;
        g_fl_diag_store = nvn_plat_flag("nvk_diag_store_dontcare", 0) != 0;
        g_fl_clear_only = nvn_plat_flag("nvk_clear_only_attachments", 1) != 0;
        g_fl_diag_fs = nvn_plat_flag("nvk_diag_fs_dontcare", 0) != 0;
        g_fl_state_keep = nvn_plat_flag("nvk_state_keep", 1) != 0;
        g_fl_rt_cont = nvn_plat_flag("nvk_rt_cont", 1) != 0;
    }
}
static int park_on(void) { if (g_fl_park < 0) rp_pass_flags_refresh(); return g_fl_park; }
static int area_on(void) { if (g_fl_area < 0) rp_pass_flags_refresh(); return g_fl_area; }

// 槽的子资源身份：贴图序号 + 级 + 层
// 同段互不重叠的清除各自等到使用它的遍。表内按录制顺序保存，原视图由本段保活。
enum { TEX_CLEAR_SLOTS = 32 };
typedef struct {
    tex_t tex;
    nvn_gpu_view view;
    nvn_gpu_tex image;
    nvn_gpu_access_span span;
    nvn_gpu_clear value;
    uint32_t level, layer;
    int is_int;
    uint8_t delayed;
} parked_tex_clear;
static parked_tex_clear g_tex_clear[TEX_CLEAR_SLOTS];
static nvn_gpu_cmd g_tex_clear_cmd;
int rp_tex_clear_active;   // 表中项数，仅回放线程读写

// 前置段先于主段执行。已折叠或兑现的清除也要留到本段结束，避免后续传输越过它。
enum { TEX_CLEAR_HISTORY = 128 };
static struct tex_clear_write {
    nvn_gpu_tex image;
    uint64_t serial, addr, len;
} g_tex_clear_writes[TEX_CLEAR_HISTORY];
static unsigned g_tex_clear_write_count;
static uint64_t g_tex_clear_write_seg;

static struct rp_tex_fold_stats g_tex_fold_stats;
static int tex_clear_delay_on(void) { return nvn_plat_flag("nvk_clear_tex_delay", 1) != 0; }

void rp_tex_fold_stats_take(struct rp_tex_fold_stats *stats) {
    for (int i = 0; i < RP_TF_N; i++)
        stats->counts[i] = __atomic_exchange_n(&g_tex_fold_stats.counts[i], 0, __ATOMIC_RELAXED);
    stats->delayed = __atomic_exchange_n(&g_tex_fold_stats.delayed, 0, __ATOMIC_RELAXED);
    stats->delayed_hit = __atomic_exchange_n(&g_tex_fold_stats.delayed_hit, 0, __ATOMIC_RELAXED);
    stats->delayed_fallback = __atomic_exchange_n(&g_tex_fold_stats.delayed_fallback, 0, __ATOMIC_RELAXED);
    stats->crossed_passes = __atomic_exchange_n(&g_tex_fold_stats.crossed_passes, 0, __ATOMIC_RELAXED);
    stats->read_cuts = __atomic_exchange_n(&g_tex_fold_stats.read_cuts, 0, __ATOMIC_RELAXED);
    stats->other_cuts = __atomic_exchange_n(&g_tex_fold_stats.other_cuts, 0, __ATOMIC_RELAXED);
}

void rp_tex_fold_count(enum rp_tex_fold_result result) {
    __atomic_fetch_add(&g_tex_fold_stats.counts[result], 1, __ATOMIC_RELAXED);
}

// 弱链接[replay]：nvn_gpu_cmd_keep_clear_view
#pragma weak nvn_gpu_cmd_keep_clear_view
// 弱链接[replay]：nvn_gpu_clear_kept_view
#pragma weak nvn_gpu_clear_kept_view

// 弱链接[replay]：nvn_gpu_clear_kept_batch
#pragma weak nvn_gpu_clear_kept_batch

static void tex_clear_count(const parked_tex_clear *p, enum rp_tex_fold_result reason) {
    rp_tex_fold_count(reason);
    if (p->delayed) __atomic_fetch_add(&g_tex_fold_stats.delayed_fallback, 1, __ATOMIC_RELAXED);
}

static void tex_clear_emit(nvn_gpu_cmd c, const parked_tex_clear *p, enum rp_tex_fold_result reason) {
    const nvn_gpu_clear *cl = &p->value;
    nvn_gpu_clear_kept_view(c, p->view, cl->value.f, cl->value.u, p->is_int);
    tex_clear_count(p, reason);
}

static void tex_clear_land(nvn_gpu_cmd c, uint32_t mask, enum rp_tex_fold_result reason) {
    if (!mask || !rp_tex_clear_active || c != g_tex_clear_cmd) return;
    // 传输清除只许在通道外录制。保留防御性收遍，并按收遍事件计数。
    if (P.open) {
        uint64_t *cuts = reason == RP_TF_FALL_READ ? &g_tex_fold_stats.read_cuts : &g_tex_fold_stats.other_cuts;
        __atomic_fetch_add(cuts, 1, __ATOMIC_RELAXED);
        rp_pass_end(c);
    }
    nvn_gpu_kept_clear items[TEX_CLEAR_SLOTS];
    unsigned count = 0;
    for (int i = 0; i < rp_tex_clear_active; i++) {
        if (!(mask & (UINT32_C(1) << i))) continue;
        const parked_tex_clear *p = &g_tex_clear[i];
        items[count++] = (nvn_gpu_kept_clear){p->view, &p->value, p->is_int};
    }
    int submitted = count > 1 && nvn_gpu_clear_kept_batch;
    if (submitted) nvn_gpu_clear_kept_batch(c, items, count);
    int kept = 0;
    for (int i = 0; i < rp_tex_clear_active; i++) {
        if (mask & (UINT32_C(1) << i)) {
            if (submitted) tex_clear_count(&g_tex_clear[i], reason);
            else tex_clear_emit(c, &g_tex_clear[i], reason);
        } else {
            if (kept != i) g_tex_clear[kept] = g_tex_clear[i];
            kept++;
        }
    }
    rp_tex_clear_active = kept;
}

void rp_pass_land_tex_clear(nvn_gpu_cmd c, enum rp_tex_fold_result reason) { tex_clear_land(c, UINT32_MAX, reason); }

static int tex_clear_same_texture(const tex_t *t, const tex_t *s) {
    return t->serial == s->serial && t->mem == s->mem && t->pool == s->pool &&
           t->off == s->off && t->L.size == s->L.size && !memcmp(&t->d, &s->d, sizeof t->d);
}

// 同一底图只有在后端能确认有效 mip / 层 / 面范围时才可按子资源分开。
static int tex_clear_view_overlaps(const parked_tex_clear *p, nvn_gpu_view view) {
    nvn_gpu_access_span span;
    return !p->span.storage || !view || !nvn_gpu_view_access_span(view, &span) ||
           p->span.storage != span.storage || rp_access_intersects(&p->span, &span);
}

static int tex_clear_ranges_overlap(uint64_t a, uint64_t n, uint64_t b, uint64_t m) {
    return n && m && (a <= b ? b - a < n : a - b < m);
}

// 同一存储的部分重叠、两个池映到重叠地址和未证明的范围都走原传输。
static int tex_clear_overlap(const tex_t *t, const tex_t *s) {
    if (!t || !s) return 0;
    if (t->serial == s->serial || !t->mem || !t->L.size || !t->pool ||
        (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || (t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) ||
        !s->mem || !s->L.size || !s->pool ||
        (s->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || (s->d.flags & NVN_TEXTURE_FLAGS_SPARSE)) return 1;
    return tex_clear_ranges_overlap((uintptr_t)t->mem, t->L.size, (uintptr_t)s->mem, s->L.size);
}

static void tex_clear_remember(const tex_t *t, nvn_gpu_tex image) {
    const uint64_t segment = rp_seg_serial();
    if (segment != g_tex_clear_write_seg) {
        g_tex_clear_write_seg = segment;
        g_tex_clear_write_count = 0;
    }
    if (g_tex_clear_write_count > TEX_CLEAR_HISTORY) return;
    const struct tex_clear_write write = {image, t->serial, (uintptr_t)t->mem, t->L.size};
    for (unsigned i = 0; i < g_tex_clear_write_count; i++) {
        const struct tex_clear_write *old = &g_tex_clear_writes[i];
        if (old->image == write.image && old->serial == write.serial &&
            old->addr == write.addr && old->len == write.len) return;
    }
    if (g_tex_clear_write_count < TEX_CLEAR_HISTORY)
        g_tex_clear_writes[g_tex_clear_write_count++] = write;
    else g_tex_clear_write_count = TEX_CLEAR_HISTORY + 1;   // 未知历史只禁止前置
}

int rp_pass_tex_clear_xfer(nvn_gpu_cmd c, const struct rp_tex_clear_access *access) {
    if (!g_tex_clear_write_count || g_tex_clear_write_seg != rp_seg_serial()) return 0;
    const tex_t *t = access->tex;
    const int unknown_tex = t && (!t->mem || !t->pool || !t->L.size ||
        (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || (t->d.flags & NVN_TEXTURE_FLAGS_SPARSE));
    if (rp_tex_clear_active) {
        const int exact = access->has_level && access->image && t && tex_clear_delay_on();
        uint32_t conflicts = 0;
        for (int i = 0; i < rp_tex_clear_active; i++) {
            const parked_tex_clear *p = &g_tex_clear[i];
            const int separate_mip = exact && access->image == p->image && p->span.storage &&
                tex_clear_same_texture(t, &p->tex) && access->level != p->level;
            if ((!separate_mip && (access->image == p->image || tex_clear_overlap(t, &p->tex))) ||
                tex_clear_ranges_overlap(access->addr, access->len, (uintptr_t)p->tex.mem, p->tex.L.size))
                conflicts |= UINT32_C(1) << i;
        }
        if (conflicts) {
            tex_clear_land(c ? c : g_tex_clear_cmd, conflicts, RP_TF_FALL_TRANSFER);
            return 1;
        }
    }
    if (unknown_tex || g_tex_clear_write_count > TEX_CLEAR_HISTORY) return 1;
    for (unsigned i = 0; i < g_tex_clear_write_count; i++) {
        const struct tex_clear_write *p = &g_tex_clear_writes[i];
        if (access->image == p->image ||
            (t && (t->serial == p->serial ||
                   tex_clear_ranges_overlap((uintptr_t)t->mem, t->L.size, p->addr, p->len))) ||
            tex_clear_ranges_overlap(access->addr, access->len, p->addr, p->len)) return 1;
    }
    return 0;
}

static void park_land_for_tex_clear(nvn_gpu_cmd c, const tex_t *t);

void rp_pass_prepare_tex_clear(nvn_gpu_cmd c, const tex_t *t, int can_park) {
    if (P.open) rp_pass_end(c);
    if (t && rp_tex_clear_active) park_land_for_tex_clear(c, t);
    // 清除前的游戏屏障先在通道外交给后端。之后的屏障仍按各自消费点处理。
    if (can_park && P.barrier_bits) nvn_gpu_barrier(c, rp_pass_take_barrier());
    if (!rp_tex_clear_active || c != g_tex_clear_cmd) return;
    if (!can_park) { rp_pass_land_tex_clear(c, RP_TF_FALL_CLEAR); return; }
    uint32_t conflicts = 0;
    for (int i = 0; i < rp_tex_clear_active; i++)
        if (tex_clear_overlap(t, &g_tex_clear[i].tex)) conflicts |= UINT32_C(1) << i;
    if (conflicts) tex_clear_land(c, conflicts, RP_TF_FALL_ALIAS);
    else if (rp_tex_clear_active == TEX_CLEAR_SLOTS) tex_clear_land(c, 1u, RP_TF_FALL_FULL);   // 最早项先兑现
}

enum rp_tex_fold_result rp_pass_park_tex_clear(nvn_gpu_cmd c, const tex_t *t, const view_t *v, nvn_gpu_view gpu,
                                               const nvn_gpu_clear *value, int is_int) {
    if (P.open || rp_tex_clear_active >= TEX_CLEAR_SLOTS ||
        (rp_tex_clear_active && c != g_tex_clear_cmd)) return RP_TF_PARK_ORDER;
    if (!nvn_gpu_cmd_keep_clear_view || !nvn_gpu_clear_kept_view) return RP_TF_PARK_REF;
    nvn_gpu_tex image = nvn_gpu_view_texture(gpu);
    if (!image || !nvn_gpu_cmd_keep_clear_view(c, gpu)) return RP_TF_PARK_REF;
    uint32_t conflicts = 0;
    for (int i = 0; i < rp_tex_clear_active; i++)
        if (image == g_tex_clear[i].image) conflicts |= UINT32_C(1) << i;
    tex_clear_land(c, conflicts, RP_TF_FALL_ALIAS);
    nvn_gpu_access_span span = {0};
    if (tex_clear_delay_on() && (!nvn_gpu_view_access_span(gpu, &span) || span.aspects != 1 ||
        span.level != v->base_level || span.levels != 1 || span.layer != v->min_layer || span.layers != 1))
        memset(&span, 0, sizeof span);
    g_tex_clear_cmd = c;
    g_tex_clear[rp_tex_clear_active++] = (parked_tex_clear){
        .tex = *t, .view = gpu, .image = image, .span = span, .value = *value,
        .level = v->base_level, .layer = v->min_layer, .is_int = is_int,
    };
    tex_clear_remember(t, image);
    return RP_TF_N;   // 已入表，等终局再计数。
}

static void tex_clear_land_target(nvn_gpu_cmd c, const tex_t *t, enum rp_tex_fold_result reason) {
    uint32_t conflicts = 0;
    for (int i = 0; i < rp_tex_clear_active; i++)
        if (tex_clear_overlap(t, &g_tex_clear[i].tex)) conflicts |= UINT32_C(1) << i;
    tex_clear_land(c, conflicts, reason);
}

void rp_pass_tex_clear_before_tex(nvn_gpu_cmd c, const tex_t *t) {
    if (c != g_tex_clear_cmd) return;
    uint32_t conflicts = 0;
    for (int i = 0; i < rp_tex_clear_active; i++) {
        const tex_t *s = &g_tex_clear[i].tex;
        if (tex_clear_overlap(t, s) && !tex_clear_same_texture(t, s)) conflicts |= UINT32_C(1) << i;
    }
    tex_clear_land(c, conflicts, RP_TF_FALL_ALIAS);
}

void rp_pass_tex_clear_before_buf(nvn_gpu_cmd c, uint64_t addr, uint64_t len) {
    if (!len || (c && c != g_tex_clear_cmd)) return;
    uint32_t conflicts = 0;
    for (int i = 0; i < rp_tex_clear_active; i++) {
        const tex_t *s = &g_tex_clear[i].tex;
        if (tex_clear_ranges_overlap(addr, len, (uintptr_t)s->mem, s->L.size)) conflicts |= UINT32_C(1) << i;
    }
    tex_clear_land(g_tex_clear_cmd, conflicts, RP_TF_FALL_BUFFER);
}

// 槽的子资源身份：贴图序号 + 级 + 层
static void slot_id(const tex_t *t, int has_v, const view_t *v, uint64_t *ser, uint32_t *lv, uint32_t *ly) {
    *ser = t ? t->serial : 0;
    *lv = has_v && v->set_levels ? (uint32_t)v->base_level : 0;
    *ly = has_v && v->set_layers ? (uint32_t)v->min_layer : 0;
}
static void pk_id(int e, uint64_t *ser, uint32_t *lv, uint32_t *ly) {   // 挂起项 e 的子资源身份（从它那一组的附件表取）
    const p_set_rt *rt = &g_pkg[g_pk[e].grp].rt;
    if (g_pk[e].kind == PK_DEPTH) slot_id(rt->depth, rt->has_dview, &rt->dview, ser, lv, ly);
    else slot_id(rt->color[g_pk[e].slot], rt->has_cview[g_pk[e].slot], &rt->cview[g_pk[e].slot], ser, lv, ly);
}
static int park_find(uint64_t ser, uint32_t lv, uint32_t ly, int kind) {   // 同一子资源的挂起项；-1 = 没有
    if (misc_fast_on() && !g_pk_used) return -1;
    for (int e = 0; e < PK_ENT; e++) if (g_pk[e].used && g_pk[e].kind == kind) {
        uint64_t s2; uint32_t l2, y2; pk_id(e, &s2, &l2, &y2);
        if (s2 == ser && l2 == lv && y2 == ly) return e;
    }
    return -1;
}
static void park_land_group(nvn_gpu_cmd c, int g);
// 单独落地的原因（常开计数，「分时（薄通道，每帧）」行）：落地入口先设，park_land_group 按它记。缺省 = 通道外操作（拷贝 / 派发 / 报告 / 换目标且开关关着等走 rp_pass_flush 的）
static int g_land_why = RP_PERF_P_LAND_OUT;
static void park_land_oldest(nvn_gpu_cmd c) {   // 表满：先把挂得最早的一组落地（等于把旧行为的一次提前落地搬到这里）
    const int why0 = g_land_why; g_land_why = RP_PERF_P_LAND_FULL;
    int g = -1;
    for (int k = 0; k < PK_GRP; k++) if (g_pkg[k].used && (g < 0 || g_pkg[k].seq < g_pkg[g].seq)) g = k;
    if (g >= 0) park_land_group(c, g);
    g_land_why = why0;
}
static int park_group(nvn_gpu_cmd c) {   // 当前目标那一组：按附件表比（rt_same）；没有就新建（组也满了先落地最早的一组）
    for (int g = 0; g < PK_GRP; g++) if (g_pkg[g].used && rt_same(&g_pkg[g].rt, &P.rt)) return g;
    int g = -1;
    for (int k = 0; k < PK_GRP && g < 0; k++) if (!g_pkg[k].used) g = k;
    if (g < 0) { park_land_oldest(c); for (int k = 0; k < PK_GRP && g < 0; k++) if (!g_pkg[k].used) g = k; }
    if (g < 0) return -1;
    pkg_set_used(g, 1); g_pkg[g].seq = ++g_pk_seq; g_pkg[g].rt = P.rt;
    for (int i = 0; i < 8; i++) if (g_pkg[g].rt.color[i]) { g_pkg[g].kept[i] = *g_pkg[g].rt.color[i]; g_pkg[g].rt.color[i] = &g_pkg[g].kept[i]; }
    if (g_pkg[g].rt.depth) { g_pkg[g].kept[8] = *g_pkg[g].rt.depth; g_pkg[g].rt.depth = &g_pkg[g].kept[8]; }
    return g;
}
static int park_slot(nvn_gpu_cmd c, int kind, int slot) {   // 取（必要时新建）一条挂起项：同子资源已挂起就改挂到当前这组并覆盖值。-1 = 记不下
    int g = park_group(c);
    if (g < 0) return -1;
    const p_set_rt *rt = &g_pkg[g].rt;
    int has_v = kind == PK_DEPTH ? rt->has_dview : rt->has_cview[slot];
    const view_t *v = kind == PK_DEPTH ? &rt->dview : &rt->cview[slot];
    uint64_t ser; uint32_t lv, ly;
    slot_id(kind == PK_DEPTH ? rt->depth : rt->color[slot], has_v, v, &ser, &lv, &ly);
    int e = park_find(ser, lv, ly, kind);
    if (e >= 0) {   // 同一子资源已经挂着：改挂到当前这组，值由调用方覆盖（深度 / 模板两面在这里合起来，不能整项清掉）
        g_pk[e].grp = (uint8_t)g; g_pk[e].slot = (uint8_t)slot;
        g_pk[e].has_view = (uint8_t)has_v; if (has_v) g_pk[e].view = *v;
        return e;
    }
    for (e = 0; e < PK_ENT && g_pk[e].used; e++) {}
    if (e == PK_ENT) { park_land_oldest(c); for (e = 0; e < PK_ENT && g_pk[e].used; e++) {} }
    if (e == PK_ENT) return -1;
    memset(&g_pk[e], 0, sizeof g_pk[e]);
    pk_set_used(e, 1); g_pk[e].kind = (uint8_t)kind; g_pk[e].slot = (uint8_t)slot; g_pk[e].grp = (uint8_t)g;
    g_pk[e].has_view = (uint8_t)has_v; if (has_v) g_pk[e].view = *v;
    return e;
}
static void park_put_color(nvn_gpu_cmd c, int i, const float rgba[4]) {
    int e = park_slot(c, PK_COLOR, i);
    if (e < 0) return;
    memcpy(g_pk[e].rgba, rgba, sizeof g_pk[e].rgba);
    rp_perf_add(RP_PERF_P_PARK, 1);
}
// 深度 / 模板：同一张图的两面合成一项（游戏常常先清深度、再清模板两条命令）
static void park_put_depth(nvn_gpu_cmd c, int do_d, float dv, int do_s, uint32_t sv) {
    int e = park_slot(c, PK_DEPTH, 0);
    if (e < 0) return;
    if (do_d) { g_pk[e].cd = 1; g_pk[e].dv = dv; }
    if (do_s) { g_pk[e].cs = 1; g_pk[e].sv = sv & 0xff; }
    rp_perf_add(RP_PERF_P_PARK, 1);
}
static int park_color(int i) { uint64_t s; uint32_t lv, ly; slot_id(P.rt.color[i], P.rt.has_cview[i], &P.rt.cview[i], &s, &lv, &ly); return park_find(s, lv, ly, PK_COLOR); }
static int park_depth(void) { if (!P.rt.depth) return -1; uint64_t s; uint32_t lv, ly; slot_id(P.rt.depth, P.rt.has_dview, &P.rt.dview, &s, &lv, &ly); return park_find(s, lv, ly, PK_DEPTH); }
static int park_here(void) {   // 当前目标上还有挂起的清除（续接前必须判）
    for (int i = 0; i < P.rt.n && i < 8; i++) if (P.rt.color[i] && park_color(i) >= 0) return 1;
    return park_depth() >= 0;
}
static void park_gc(void) {   // 空了的组放掉（组位有限）
    if (misc_fast_on() && !g_pkg_used) return;
    for (int g = 0; g < PK_GRP; g++) if (g_pkg[g].used) {
        int any = 0; for (int e = 0; e < PK_ENT; e++) if (g_pk[e].used && g_pk[e].grp == g) any = 1;
        if (!any) pkg_set_used(g, 0); }
}
// 落地一组：用这一组自己的附件表开一个只做清除的通道（开通道时把这一组的挂起项吃掉），开完就结束。
// 落地要开通道，所以当前通道先收掉（调用方随后会重开它：rp_draw 的贴图解析循环在开通道之前调，见 rp_pass_land_reads）。
// 管线形状与脏位是给「有绘制的通道」记的：落地通道一笔都不画，前后原样还原，不打扰下一笔。
static void park_land_group(nvn_gpu_cmd c, int g) {
    if (!g_pkg[g].used) return;
    int any = 0; for (int e = 0; e < PK_ENT; e++) if (g_pk[e].used && g_pk[e].grp == g) any = 1;
    if (c && any) {
        rp_perf_add(g_land_why, 1);
        rp_pass_end(c);
        p_set_rt save_rt = P.rt; tex_t save_kept[9]; memcpy(save_kept, P.kept, sizeof save_kept);
        int save_has = P.has_rt;
        uint32_t sc[8], sd, ss, sm; memcpy(sc, P.shape_c, sizeof sc); sd = P.shape_d; ss = P.shape_s; sm = P.shape_smp;
        int sok = P.shape_ok; uint8_t pso = rp_pso_dirty, dss = rp_dss_dirty;
        P.rt = g_pkg[g].rt; P.has_rt = 1; sel_drop();
        if (pass_begin_colors(c, 0xff, 0, 1)) rp_pass_end(c);   // 显式清除不受绘制写掩码影响
        P.rt = save_rt; memcpy(P.kept, save_kept, sizeof save_kept); P.has_rt = save_has; sel_drop();
        memcpy(P.shape_c, sc, sizeof sc); P.shape_d = sd; P.shape_s = ss; P.shape_smp = sm; P.shape_ok = sok;
        rp_pso_dirty = pso; rp_dss_dirty = dss;
    }
    for (int e = 0; e < PK_ENT; e++) if (g_pk[e].used && g_pk[e].grp == g) pk_set_used(e, 0);
    pkg_set_used(g, 0);
}
static void park_land_selected(nvn_gpu_cmd c, unsigned groups) {
    for (;;) {
        int g = -1;
        for (int k = 0; k < PK_GRP; k++)
            if ((groups & (1u << k)) && g_pkg[k].used && (g < 0 || g_pkg[k].seq < g_pkg[g].seq)) g = k;
        if (g < 0) return;
        park_land_group(c, g);
    }
}
// 提交收尾 / 开关关着时换目标：所有还挂着的组按先后落地。
static void park_land_all(nvn_gpu_cmd c) { park_land_selected(c, (1u << PK_GRP) - 1); }
static void park_drop_all(void) { memset(g_pk, 0, sizeof g_pk); memset(g_pkg, 0, sizeof g_pkg); g_pk_seq = 0; g_pk_used = g_pkg_used = 0; }
static const tex_t *park_texture(int e) {
    const p_set_rt *rt = &g_pkg[g_pk[e].grp].rt;
    return g_pk[e].kind == PK_DEPTH ? rt->depth : rt->color[g_pk[e].slot];
}

static void park_land_for_tex_clear(nvn_gpu_cmd c, const tex_t *t) {
    unsigned groups = 0;
    for (int e = 0; e < PK_ENT; e++) {
        if (!g_pk[e].used) continue;
        if (tex_clear_overlap(park_texture(e), t)) groups |= 1u << g_pk[e].grp;
    }
    park_land_selected(c, groups);
}

static void park_land_alias_targets(nvn_gpu_cmd c, const p_set_rt *next) {
    if (!c || (misc_fast_on() && !g_pk_used)) return;
    unsigned groups = 0;
    for (int e = 0; e < PK_ENT; e++) {
        if (!g_pk[e].used) continue;
        const unsigned group = 1u << g_pk[e].grp;
        if (groups & group) continue;
        const tex_t *target = park_texture(e);
        for (int i = 0; i < next->n && i < 8; i++) {
            if (rp_tex_storage_aliases(target, next->color[i])) {
                groups |= group;
                break;
            }
        }
        if (!(groups & group) && rp_tex_storage_aliases(target, next->depth)) groups |= group;
    }
    if (groups) { const int why0 = g_land_why; g_land_why = RP_PERF_P_LAND_ALIAS; park_land_selected(c, groups); g_land_why = why0; }
}

void rp_pass_land_reads(nvn_gpu_cmd c, const rp_pass_read *reads, int n) {
    if (!c || n <= 0) return;
    if (rp_tex_clear_active) {
        uint32_t conflicts = 0;
        const int delayed = tex_clear_delay_on();
        for (int i = 0; i < n; i++) {
            // 整池快照可能含按不同描述建立的别名，后端贴图身份不足以排除。
            if (reads[i].pool) { conflicts = UINT32_MAX; break; }
            for (int j = 0; j < rp_tex_clear_active; j++) {
                const parked_tex_clear *p = &g_tex_clear[j];
                if (reads[i].tex == p->image &&
                    (!delayed || tex_clear_view_overlaps(p, reads[i].view)))
                    conflicts |= UINT32_C(1) << j;
            }
        }
        tex_clear_land(c, conflicts, RP_TF_FALL_READ);
    }
    unsigned groups = 0;
    for (int e = 0; e < PK_ENT; e++) {
        if (!g_pk[e].used) continue;
        const unsigned group = 1u << g_pk[e].grp;
        if (groups & group) continue;
        if (rp_tex_is_read(park_texture(e), reads, n)) groups |= group;
    }
    if (groups) { const int why0 = g_land_why; g_land_why = RP_PERF_P_LAND_READ; park_land_selected(c, groups); g_land_why = why0; }
}

// ---------- 诊断 nvk_diag_reload（缺省 0，只读读数）：同一目标本帧被载入第几次 ----------
// 每个开成的通道记一条：用哪组目标（按颜色 / 深度序号的指纹编字母）、载入了几个附件、画了几笔、因什么收的。
// 上屏时 rp_pass_reload_report 打出最近一帧：重复载入总数、载入最多的目标、整帧通道序列（看 G-buffer 是否被别的目标反复切开）。
#define RL_PASS 400
#define RL_TGT 52
#define RL_SUB 256
typedef struct { uint64_t sig; uint32_t w, h, fmt; uint8_t nc, ds; uint16_t opens, loads; } rl_tgt;
typedef struct { uint8_t t, loads, why; uint16_t nd; } rl_pass;
typedef struct { uint64_t frame; int np, nt, nsub, loads, reloads; rl_pass p[RL_PASS]; rl_tgt t[RL_TGT]; uint64_t sub[RL_SUB]; uint16_t subn[RL_SUB]; } rl_frame;
static rl_frame g_rl, g_rl_last; static char g_rl_why = '?';
static int rl_on(void) { static int on = -1; if (on < 0) on = nvn_plat_flag("nvk_diag_reload", 0) != 0; return on; }
static void rl_sub(uint64_t ser, uint32_t lv, uint32_t ly, int ds) {
    uint64_t k = ser * 1315423911ull ^ ((uint64_t)lv << 48) ^ ((uint64_t)ly << 32) ^ (uint64_t)ds << 63;
    for (int i = 0; i < g_rl.nsub; i++) if (g_rl.sub[i] == k) { g_rl.subn[i]++; g_rl.reloads++; return; }
    if (g_rl.nsub < RL_SUB) { g_rl.sub[g_rl.nsub] = k; g_rl.subn[g_rl.nsub++] = 1; }
}
static void rl_note(const nvn_gpu_pass_desc *d) {
    if (!rl_on()) return;
    uint64_t f = rp_frame();
    if (f != g_rl.frame) { if (g_rl.np) g_rl_last = g_rl; memset(&g_rl, 0, sizeof g_rl); g_rl.frame = f; }
    uint64_t sig = 1469598103934665603ull; int loads = 0; uint32_t fmt = 0; uint8_t nc = 0;
    for (int i = 0; i < P.rt.n && i < 8; i++) {
        if (!d->color[i].view || !P.rt.color[i]) continue;
        uint64_t ser; uint32_t lv, ly; slot_id(P.rt.color[i], P.rt.has_cview[i], &P.rt.cview[i], &ser, &lv, &ly);
        sig = (sig ^ (ser * 31 + lv * 7 + ly + (uint64_t)i * 1000003)) * 1099511628211ull;
        if (!nc) fmt = (uint32_t)P.rt.color[i]->d.format;
        nc++;
        if (d->color[i].load == NVN_GPU_LOAD_LOAD) { loads++; rl_sub(ser, lv, ly, 0); }
    }
    int ds = (d->depth.view || d->stencil.view) && P.rt.depth;
    if (ds) {
        uint64_t ser; uint32_t lv, ly; slot_id(P.rt.depth, P.rt.has_dview, &P.rt.dview, &ser, &lv, &ly);
        sig = (sig ^ (ser * 131 + lv * 7 + ly)) * 1099511628211ull;
        if (!nc) fmt = (uint32_t)P.rt.depth->d.format;
        if ((d->depth.view && d->depth.load == NVN_GPU_LOAD_LOAD) || (d->stencil.view && d->stencil.load == NVN_GPU_LOAD_LOAD)) { loads++; rl_sub(ser, lv, ly, 1); }
    }
    int t = 0; for (; t < g_rl.nt && g_rl.t[t].sig != sig; t++) {}
    if (t == g_rl.nt) { if (t >= RL_TGT) t = RL_TGT - 1; else { g_rl.nt++; memset(&g_rl.t[t], 0, sizeof g_rl.t[t]); g_rl.t[t].sig = sig; g_rl.t[t].w = d->w; g_rl.t[t].h = d->h; g_rl.t[t].fmt = fmt; g_rl.t[t].nc = nc; g_rl.t[t].ds = (uint8_t)ds; } }
    g_rl.t[t].opens++; g_rl.t[t].loads += (uint16_t)loads; g_rl.loads += loads;
    if (g_rl.np < RL_PASS) { rl_pass *r = &g_rl.p[g_rl.np++]; r->t = (uint8_t)t; r->loads = (uint8_t)loads; r->nd = 0; r->why = '?'; }
}
static void rl_end(void) {   // 收通道：补上这一条的笔数与收的原因（原因由调用方先放进 g_rl_why）
    if (rl_on() && g_rl.np && g_rl.np <= RL_PASS) { rl_pass *r = &g_rl.p[g_rl.np - 1]; if (r->why == '?') { r->nd = (uint16_t)(P.ndraw > 65535 ? 65535 : P.ndraw); r->why = (uint8_t)g_rl_why; } }
    g_rl_why = '?';
}
static char rl_letter(int t) { return (char)(t < 26 ? 'A' + t : 'a' + (t - 26)); }
void rp_pass_reload_report(void) {
    if (!rl_on() || !g_rl_last.np) return;
    const rl_frame *F = &g_rl_last; char b[1200]; int n;
    n = snprintf(b, sizeof b, "反复载入（nvk_diag_reload，第 %llu 帧）：通道 %d 个、附件载入 %d 次，其中同一子资源本帧第二次及以后 %d 次；目标组 %d 个。载入最多的组：",
                 (unsigned long long)F->frame, F->np, F->loads, F->reloads, F->nt);
    int used[RL_TGT] = {0};
    for (int k = 0; k < 10; k++) {
        int best = -1; for (int t = 0; t < F->nt; t++) if (!used[t] && (best < 0 || F->t[t].loads > F->t[best].loads)) best = t;
        if (best < 0 || !F->t[best].loads) break;
        used[best] = 1;
        n += snprintf(b + n, sizeof b - (size_t)n, " %c=%ux%u 格式0x%x 色%u%s 开%u 载%u；", rl_letter(best), F->t[best].w, F->t[best].h, F->t[best].fmt, F->t[best].nc, F->t[best].ds ? "+深" : "", F->t[best].opens, F->t[best].loads);
        if (n > (int)sizeof b - 120) break;
    }
    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
    // 序列：字母 = 目标组，数字 = 载入个数，/ 后 = 笔数，末字母 = 收的原因（T 换目标、M 写掩码变、C 清除、S 交段 / 同步、? 其它）
    for (int i = 0; i < F->np; ) {
        n = snprintf(b, sizeof b, "反复载入序列 %d–%d：", i, i + 39 < F->np ? i + 39 : F->np - 1);
        for (int k = 0; k < 40 && i < F->np; k++, i++) n += snprintf(b + n, sizeof b - (size_t)n, " %c%u/%u%c", rl_letter(F->p[i].t), F->p[i].loads, F->p[i].nd, F->p[i].why);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
    }
}
// 仅内部余区重开路径使用可见拷回失败；不把此结果当作后端执行成功。
void rp_cap_pass_end(nvn_gpu_cmd c, const p_set_rt *rt) __attribute__((weak));
int rp_rec_trace(void) __attribute__((weak)); void rp_rec_note(const char *line) __attribute__((weak));   // 逐帧记录（rp_draw.c）   // 诊断：逐笔抓帧的「通道自然结束时读回」模式（rp_draw.c，缺省不做事）
static int pass_end_checked(nvn_gpu_cmd c) {
    int copied = 1; const int was_open = P.open;
    if (P.open) rp_perf_add(RP_PERF_PASSEND_N, 1);
    if (P.open && c && P.area_sample) {
        unsigned extra = 0;
        uint64_t saved = nvn_gpu_pass_area_saved(c, &extra);
        unsigned cuts = extra + (unsigned)P.area_cut;
        // A split reopens with full LOAD/STORE. Give its local prefix no net credit.
        rp_auto_observe(&P.area_window, cuts ? 0 : saved, (uint64_t)P.pass_w * P.pass_h, cuts);
    }
    P.area_sample = P.area_cut = 0;
    if (P.open) rl_end();
    if (P.open && rp_rec_trace && rp_rec_trace()) rp_rec_note("PASS\t收");
    if (P.open && c) { nvn_gpu_pass_end(c); for (int i = 0; i < 8; i++) if (g_shu[i].base && !shadow_copy(c, i, 1)) copied = 0; }   // 画进影子的内容拷回各自的深度贴图
    if (P.open) { if (P.has_ds) { rp_perf_add(RP_PERF_P_DS, 1); if (!P.ds_used) rp_perf_add(RP_PERF_P_DS_IDLE, 1); } if (P.ndraw <= 1) rp_perf_add(RP_PERF_P_ONE, 1);
                  if (!P.ndraw) rp_perf_add(RP_PERF_P_CLEARONLY, 1);
                  if (P.ndraw <= 1) {   // 0–1 笔通道的构成：挂不挂深度模板、各吃掉多少像素（碎片化到底是阴影/深度遍还是轻量目标）
                      if (P.has_ds) rp_perf_add(RP_PERF_P_TINY_DS, 1); else rp_perf_add(RP_PERF_P_TINY_NODS, 1);
                      rp_perf_add(RP_PERF_P_TINY_KPIX, (uint64_t)P.cur_kpix);
                  } }   // 一笔绘制都没有的通道：只为落地待折清除（或一开就被别的操作截断）
    memset(g_shu, 0, sizeof g_shu);
    P.open = 0; P.area_on = 0; P.area_want = 0; rp_occl_pass_closed();
    if (was_open && c && P.has_rt && rp_cap_pass_end) rp_cap_pass_end(c, &P.rt);   // 通道已收：此处读回不额外切通道
    return copied;
}
void rp_pass_end(nvn_gpu_cmd c) { (void)pass_end_checked(c); }

// 开通道（已开着直接回 1）。0 = 开不了（已记账）：调用方跳过这笔绘制。
static uint64_t pb_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
#define PB(step) do { if (tm_) { uint64_t n_ = pb_now(); rp_perf_add(step, n_ - pb_); pb_ = n_; } } while (0)
static int pass_area_contains(int32_t x, int32_t y, uint32_t w, uint32_t h) {
    return x >= P.ax && y >= P.ay && (int64_t)x + w <= (int64_t)P.ax + P.aw &&
           (int64_t)y + h <= (int64_t)P.ay + P.ah;
}
// 局部遍只续接已知落在区域内的命令。扩大或失去范围证明时整面 LOAD 重开，
// 既保留已经画出的内容，也限制同一遍因连续扩大剪裁而反复重开。
// 弱链接[replay]：nvn_gpu_note_texture_barrier
void nvn_gpu_note_texture_barrier(nvn_gpu_cmd c) __attribute__((weak));
// 这一笔的片元要读「本笔之前」的颜色附件（高级混合的目标快照 NVN_RB_FBC）：每笔都要重拍，不等游戏屏障（同一通道里连着几笔高级混合，后一笔要看到前一笔的结果）
void rp_pass_force_feedback(void) { P.tex_bar_pend = 1; }
void rp_pass_prepare_draw(nvn_gpu_cmd c, uint32_t color_write_mask) {
    if (P.tex_bar_pend) { P.tex_bar_pend = 0; if (nvn_gpu_note_texture_barrier) nvn_gpu_note_texture_barrier(c); }   // 屏障在这一笔之前：先告诉后端，这一笔的反馈快照就得重拍
    if (P.open && P.sw_split) { rp_perf_add(RP_PERF_P_CUT_BAR, 1); rp_pass_end(c); }   // 通道里的着色器写之后游戏发过屏障：这一笔另开通道（见 rp_pass_barrier）
    uint8_t wanted = 0;
    for (int i = 0; i < 8; i++) if (color_write_mask >> (4 * i) & 0xf) wanted |= (uint8_t)(1u << i);
    wanted = select_colors(wanted);
    // 后端没声明无附件通道时，全零且无深度仍须保留原目标，不能把原本可执行的片元副作用 / 查询变成跳过。
    // 部分槽被筛掉、有深度、或后端明确支持无附件通道时，才真的移除全部零掩码颜色槽。
    if (!wanted && !P.rt.depth && !noatt_ok()) wanted = select_colors(0xff);
    // 超集通道：这一笔只写目标的一部分颜色槽、又不读其余槽的图（rp_draw 判过，见
    // rp_pass_superset_extra）时，把目标的全部普通颜色槽都挂上。管线按通道的附件给格式、按这笔的写掩码给 0 掩码，多挂的槽什么都不写；
    // 省掉的是「写掩码一变就收通道、整张载入保存再重开」（塞尔达 G-buffer 每帧在 4 / 5 个附件之间来回切十几次）。
    if (g_sup_ok && g_sup_set && (wanted & ~g_sup_set) == 0 && (wanted || P.rt.depth)) { if (wanted != g_sup_set) g_sup_n++; wanted = g_sup_set; }
    g_sup_ok = 0;
    if (P.open && P.colors != wanted) { g_rl_why = 'M'; rp_pass_end(c); }
    P.want_colors = wanted;
    P.area_want = 0;
    if (P.open && P.na_w && !P.na_from_rt) {   // 真无目标通道按视口定；零掩码留下的逻辑目标尺寸不能随视口扩大
        uint32_t w = 0, h = 0;
        if (noatt_extent(&w, &h) && (w > P.na_w || h > P.na_h)) rp_pass_end(c);
    }
    if (P.open && !P.area_on) return;
    p_scissor sc;
    const int mode = area_on() ? nvn_plat_flag("nvk_pass_area", 2) : 0;   // area_on()：按提交 / 换目标缓存的总开关（鸿蒙 #206）；开着时取安卓的档位（2 = 自动窗口，缺省）
    const int known = (mode == 1 || (mode == 2 && nvn_gpu_pass_area_saved)) && !rp_occl_want() && pass_area(&sc);
    if (P.open) {
        if (P.area_on && (!known || !pass_area_contains(sc.x, sc.y, (uint32_t)sc.w, (uint32_t)sc.h))) {
            P.area_cut = 1;
            rp_pass_end(c);
        }
        return;
    }
    if (known) { P.area_want = mode; P.wx = sc.x; P.wy = sc.y; P.ww = (uint32_t)sc.w; P.wh = (uint32_t)sc.h; }
}
// 大附件的整张清除不能折进较小公共区域：先用原视图单独清整张，再让公共通道 LOAD。
// 不经 pass_begin_colors 递归，不换逻辑目标；影子附件沿用本次视图，最终由 rp_pass_end 拷回。
static int fu_ds_clear(const nvn_gpu_pass_desc *d) {
    const int depth = d->depth.view && d->depth.load == NVN_GPU_LOAD_CLEAR;
    const int stencil = d->stencil.view && d->stencil.load == NVN_GPU_LOAD_CLEAR;
    if (!(depth || stencil)) return 0;
    if (!nvk_fu_reflect_on || !nvk_fu_reflect_on()) return 1;
    return (!d->depth.view || depth) && (!d->stencil.view || stencil);
}

static void pass_land_full(nvn_gpu_cmd c, nvn_gpu_pass_desc *d, int color,
                           uint32_t w, uint32_t h, const tex_t *t) {
    nvn_gpu_pass_desc one; memset(&one, 0, sizeof one);
    one.w = w; one.h = h; one.layers = d->layers;
    if (color >= 0) {
        one.ncolor = (uint32_t)color + 1; one.color[color] = d->color[color];
    } else {
        one.depth = d->depth; one.stencil = d->stencil;
        one.clear_depth = d->clear_depth; one.clear_stencil = d->clear_stencil;
    }
    nvn_gpu_pass_begin(c, &one);
    nvn_gpu_pass_end(c);
    rp_perf_add(RP_PERF_PASSES, 1);
    rp_tex_mark_gpu_written(t);
    if (rp_pass_fu_enabled() && (color >= 0 || !nvk_fu_reflect_on || !nvk_fu_reflect_on() || fu_ds_clear(&one)))
        s2a_fu_rt_mark_fresh(t->serial, rp_frame());
    if (color >= 0) d->color[color].load = NVN_GPU_LOAD_LOAD;
    else { d->depth.load = NVN_GPU_LOAD_LOAD; d->stencil.load = NVN_GPU_LOAD_LOAD; }
    rp_dirty_all();
}
// RM-24：开通道失败（rp_draw 报 pass_begin_failed）时是哪个附件的视图没取到。前 6 次各打一行红字，只在失败路径上走。
static void pass_fail_note(const char *what, int slot, int kind, const tex_t *t) {
    static int said; if (said >= 6) return; said++;
    char b[400]; snprintf(b, sizeof b, "开通道失败：%s 槽 %d%s 取不到附件视图——格式 0x%x %ux%u 深 %u 级 %u 目标 %u 贴图 %p 序号 %llu 登记 %d（0 没序号 / 1 不在表 / 2 在表）（本局第 %d 次）", what, slot, kind ? "（影子附件）" : "",
        t ? (unsigned)t->d.format : 0u, t ? (unsigned)t->d.width : 0u, t ? (unsigned)t->d.height : 0u, t ? (unsigned)t->d.depth : 0u, t ? (unsigned)t->d.levels : 0u, t ? (unsigned)t->d.target : 0u, (const void *)t, t ? (unsigned long long)t->serial : 0ull, rp_tex_state(t), said);
    nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", b);
}
// 截去纯清除遍里不写的附件。已解析的描述仍是原路径的尺寸、视图与零初始化，
// 先确认删掉附件不会改变覆盖范围或可观察的别名内容，再改挂载表。
static int trim_clear_attachment(const tex_t *t, const view_t *view, const tex_t *const *seen, int count,
                                 uint32_t caps) {
    if (!t->serial || !t->mem || !t->L.size || t->d.target != NVN_TEXTURE_TARGET_2D ||
        t->d.depth != 1 || t->d.samples > 1 || (t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) ||
        (t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) ||
        (view && view->set_format && view->format != (uint32_t)t->d.format) ||
        !(nvn_gpu_format_caps((uint32_t)t->d.format) & caps)) return 0;
    uintptr_t address = (uintptr_t)t->mem;
    for (int i = 0; i < count; i++) {
        const tex_t *p = seen[i];
        uintptr_t other = (uintptr_t)p->mem;
        if (t->serial == p->serial || (address <= other ? other - address < t->L.size : address - other < p->L.size))
            return 0;
    }
    return 1;
}

static int area_attachment_safe(const tex_t *t, const tex_t *const *others, int count) {
    if (!t->serial || !t->mem || !t->L.size || t->d.target != NVN_TEXTURE_TARGET_2D ||
        t->d.depth != 1 || t->d.samples > 1 || (t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) ||
        !t->pool || (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) return 0;
    const uintptr_t address = (uintptr_t)t->mem;
    for (int i = 0; i < count; i++) {
        const tex_t *p = others[i];
        const uintptr_t other = (uintptr_t)p->mem;
        if (p->serial == t->serial ||
            (address <= other ? other - address < t->L.size : address - other < p->L.size)) return 0;
    }
    return 1;
}

static int trim_park_clear(nvn_gpu_pass_desc *d, const uint32_t cw[8], const uint32_t ch[8], uint32_t dw, uint32_t dh) {
    if (d->layers != 1 || d->occlusion) return 0;
    const tex_t *seen[9];
    int count = 0;
    uint8_t clears = 0, attached = 0;
    for (uint32_t i = 0; i < d->ncolor; i++) {
        if (!d->color[i].view) continue;
        const tex_t *t = P.rt.color[i];
        if (g_shu[i].base || cw[i] != d->w || ch[i] != d->h ||
            !trim_clear_attachment(t, P.rt.has_cview[i] ? &P.rt.cview[i] : NULL, seen, count, NVN_GPU_FMT_RENDER))
            return 0;
        seen[count++] = t;
        attached |= (uint8_t)(1u << i);
        if (d->color[i].load == NVN_GPU_LOAD_CLEAR) clears |= (uint8_t)(1u << i);
    }
    const int has_ds = d->depth.view || d->stencil.view;
    const int clear_ds = (d->depth.view && d->depth.load == NVN_GPU_LOAD_CLEAR) ||
                         (d->stencil.view && d->stencil.load == NVN_GPU_LOAD_CLEAR);
    if (has_ds && (dw != d->w || dh != d->h ||
        !trim_clear_attachment(P.rt.depth, P.rt.has_dview ? &P.rt.dview : NULL, seen, count, NVN_GPU_FMT_DEPTH))) return 0;
    if ((!clears && !clear_ds) || (attached == clears && has_ds == clear_ds)) return 0;
    for (uint32_t i = 0; i < d->ncolor; i++)
        if (!(clears & (1u << i))) d->color[i].view = NULL;
    // 有一面待清即保留整个 DS；另一面按原来的 LOAD/STORE 保存。
    if (!clear_ds) d->depth.view = d->stencil.view = NULL;
    return 1;
}

static int pass_area_safe(const nvn_gpu_pass_desc *d, const uint32_t cw[8], const uint32_t ch[8],
                          uint32_t dw, uint32_t dh) {
    if (d->layers != 1 || d->occlusion) return 0;
    const tex_t *seen[8];
    int count = 0;
    for (uint32_t i = 0; i < d->ncolor; i++) {
        if (!d->color[i].view) continue;
        const int store_ok = d->color[i].store == NVN_GPU_STORE_STORE ||
            (d->color[i].store == NVN_GPU_STORE_DONTCARE && ((d->store_proven >> i) & 1));
        if (d->color[i].load != NVN_GPU_LOAD_LOAD || !store_ok ||
            g_shu[i].base || cw[i] != d->w || ch[i] != d->h ||
            !area_attachment_safe(P.rt.color[i], seen, count)) return 0;
        seen[count++] = P.rt.color[i];
    }
    if (d->depth.view || d->stencil.view) {
        const int ds_ok = (!d->depth.view || (d->depth.load == NVN_GPU_LOAD_LOAD &&
            (d->depth.store == NVN_GPU_STORE_STORE || (d->depth.store == NVN_GPU_STORE_DONTCARE && ((d->store_proven >> 8) & 1))))) &&
            (!d->stencil.view || (d->stencil.load == NVN_GPU_LOAD_LOAD &&
            (d->stencil.store == NVN_GPU_STORE_STORE || (d->stencil.store == NVN_GPU_STORE_DONTCARE && ((d->store_proven >> 9) & 1)))));
        return dw == d->w && dh == d->h && area_attachment_safe(P.rt.depth, seen, count) && ds_ok;
    }
    return count != 0;
}

static int tex_clear_view_matches(const parked_tex_clear *p, nvn_gpu_view v) {
    return v && nvn_gpu_view_texture(v) == p->image;
}

static int tex_clear_att_matches(const parked_tex_clear *p, const tex_t *t, const nvn_gpu_att *a,
                                 int exact) {
    if (tex_clear_view_matches(p, a->resolve)) return 1;
    if (!a->view) return 0;
    const int same_image = tex_clear_view_matches(p, a->view);
    if (exact && same_image && t && tex_clear_same_texture(t, &p->tex))
        return tex_clear_view_overlaps(p, a->view);
    return same_image || tex_clear_overlap(t, &p->tex);
}

static int tex_clear_pass_matches(const parked_tex_clear *p, const nvn_gpu_pass_desc *d, int exact) {
    if (tex_clear_att_matches(p, P.rt.depth, &d->depth, 0) || tex_clear_att_matches(p, P.rt.depth, &d->stencil, 0))
        return 1;
    for (uint32_t i = 0; i < d->ncolor; i++)
        if (tex_clear_att_matches(p, P.rt.color[i], &d->color[i], exact && !g_shu[i].base)) return 1;
    return 0;
}

static int tex_clear_attachment_identity(const tex_t *t, const view_t *v) {
    if (v && ((v->set_format && v->format != (uint32_t)t->d.format) ||
              (v->set_target && v->target != t->d.target))) return 0;
    // 视图的通道映射取代纹理自带的映射。只折叠明确保持 RGBA 顺序的附件。
    const uint8_t rgba[4] = {NVN_TEXTURE_SWIZZLE_R, NVN_TEXTURE_SWIZZLE_G,
                             NVN_TEXTURE_SWIZZLE_B, NVN_TEXTURE_SWIZZLE_A};
    if (v && v->set_swizzle) return !memcmp(v->swz, rgba, sizeof rgba);
    if (!t->set_swz) return 1;
    for (unsigned i = 0; i < 4; i++)
        if (((t->swz >> (3 * i)) & 7u) != rgba[i]) return 0;
    return 1;
}

static int tex_clear_slot(const parked_tex_clear *p, const nvn_gpu_pass_desc *d, int exact) {
    if (d->w != p->value.w || d->h != p->value.h ||
        tex_clear_att_matches(p, P.rt.depth, &d->depth, 0) ||
        tex_clear_att_matches(p, P.rt.depth, &d->stencil, 0)) return -1;
    int found = -1;
    for (uint32_t i = 0; i < d->ncolor; i++) {
        if (tex_clear_view_matches(p, d->color[i].resolve)) return -1;
        if (!d->color[i].view) continue;
        const tex_t *t = P.rt.color[i];
        const nvn_gpu_tex image = nvn_gpu_view_texture(d->color[i].view);
        if (!tex_clear_att_matches(p, t, &d->color[i], exact && !g_shu[i].base)) continue;
        const int hv = P.rt.has_cview[i];
        const view_t *v = &P.rt.cview[i];
        const uint32_t level = hv && v->set_levels ? v->base_level : 0;
        const uint32_t layer = hv && v->set_layers ? v->min_layer : 0;
        if (found >= 0 || !tex_clear_same_texture(t, &p->tex) || d->color[i].load != NVN_GPU_LOAD_LOAD ||
            g_shu[i].base || image != p->image ||
            level != p->level || layer != p->layer ||
            !tex_clear_attachment_identity(t, hv ? v : NULL)) return -1;
        found = (int)i;
    }
    return found;
}

// ---------- 薄通道 b：纯清除通道改通道外清（开关 nvk_thin_clear，缺省 1）----------
// 挂起的整屏清除没被下一个用这组目标的通道吃掉、要单独落地时（落地原因见 park_land_group 的计数），旧做法开一个只做清除的通道；
// 这组目标里另有按 LOAD 挂上、又裁不掉的附件（trim_park_clear 不成：尺寸不一、别名、影子、视图换格式……）时，那几个附件整片载入再原样存回，
// 是纯浪费。这时改为只把要清的附件在通道外清（后端 nvn_gpu_clear_att_image：同一级同一层、同一个值，同步同通道外传输），通道不开。
// 只在「要清的每个附件后端都接得住」时才改，任何一个接不住就照旧开通道（一个都不先清）；影子附件、分层、缩比例、诊断开关开着的不改。
// 弱链接[replay]：nvn_gpu_clear_att_image
// 弱链接[replay]：nvn_gpu_clear_att_image_ok
int nvn_gpu_clear_att_image(nvn_gpu_cmd c, nvn_gpu_view v, uint32_t aspects, const void *color16, float depth, uint32_t stencil) __attribute__((weak));
int nvn_gpu_clear_att_image_ok(nvn_gpu_view v, uint32_t aspects) __attribute__((weak));
enum { THIN_ASP_DEPTH = 2, THIN_ASP_STENCIL = 4 };   // = VK_IMAGE_ASPECT_DEPTH_BIT / STENCIL_BIT（回放核心不含 Vulkan 头）
static int thin_clear_on(void) { static int v = -1; if (v < 0) v = nvn_plat_flag("nvk_thin_clear", NVK_THIN_CLEAR_DEFAULT) != 0; return v; }
// d 里要清的附件全部改通道外清：回 1 = 都清了（调用方不开通道）；0 = 有一个接不住，什么都没录
static int thin_clear_outside(nvn_gpu_cmd c, const nvn_gpu_pass_desc *d) {
    if (!nvn_gpu_clear_att_image || !nvn_gpu_clear_att_image_ok || !thin_clear_on() || d->layers != 1 || d->occlusion || P.rs != 1.0f) return 0;
    int loads = 0, clears = 0;
    const uint32_t dasp = (d->depth.view && d->depth.load == NVN_GPU_LOAD_CLEAR ? THIN_ASP_DEPTH : 0) | (d->stencil.view && d->stencil.load == NVN_GPU_LOAD_CLEAR ? THIN_ASP_STENCIL : 0);
    const nvn_gpu_view dsv = d->depth.view ? d->depth.view : d->stencil.view;
    for (uint32_t i = 0; i < d->ncolor && i < 8; i++) {
        if (!d->color[i].view) continue;
        if (g_shu[i].base) return 0;
        if (d->color[i].load == NVN_GPU_LOAD_CLEAR) { clears++; if (!nvn_gpu_clear_att_image_ok(d->color[i].view, 0)) return 0; }
        else if (d->color[i].load == NVN_GPU_LOAD_LOAD) loads++;
        else return 0;
    }
    if (dsv) {
        if ((d->depth.view && d->depth.load == NVN_GPU_LOAD_DONTCARE) || (d->stencil.view && d->stencil.load == NVN_GPU_LOAD_DONTCARE)) return 0;
        if (dasp) { clears++; if (!nvn_gpu_clear_att_image_ok(dsv, dasp)) return 0; }
        if ((d->depth.view && d->depth.load == NVN_GPU_LOAD_LOAD) || (d->stencil.view && d->stencil.load == NVN_GPU_LOAD_LOAD)) loads++;
    }
    if (!clears || !loads) return 0;   // 没有白载入（全是要清的）：开通道清本来就不读，不改
    for (uint32_t i = 0; i < d->ncolor && i < 8; i++)
        if (d->color[i].view && d->color[i].load == NVN_GPU_LOAD_CLEAR) (void)nvn_gpu_clear_att_image(c, d->color[i].view, 0, &d->color[i].clear, 0, 0);
    if (dasp) (void)nvn_gpu_clear_att_image(c, dsv, dasp, NULL, d->clear_depth, d->clear_stencil);
    rp_perf_add(RP_PERF_P_THIN_CLR, 1); rp_perf_add(RP_PERF_P_THIN_CLR_LOADS, (uint64_t)loads);
    return 1;
}

static void store_plan_color(nvn_gpu_pass_desc *d, int i, const tex_t *t, int shadow, uint32_t w, uint32_t h, uint32_t layers) {
    if (!g_store_rec || !P.ds_draw_open || !(P.colors >> i & 1)) return;
    if (!(g_store_color_writes >> i & 1)) { rp_store_plan_miss(RP_STORE_UNWRITTEN); return; }
    rp_store_plan_try(1);
    if (shadow) { rp_store_plan_miss(RP_STORE_SHADOW); return; }
    if (store_alias_color(i)) { rp_store_plan_miss(RP_STORE_ALIAS); return; }
    uint64_t ser; uint32_t lv, sl;
    slot_id(t, P.rt.has_cview[i], &P.rt.cview[i], &ser, &lv, &sl);
    int why = RP_STORE_INDEX;
    if (!rp_store_plan_allow(g_store_rec, ser, lv, sl, 0, 1, &why)) { rp_store_plan_miss(why); return; }
    d->color[i].store = NVN_GPU_STORE_DONTCARE;
    d->store_proven |= (uint16_t)(1u << i);
    rp_store_plan_hit(1, store_face_bytes(t, w, h, layers));
}
static void store_plan_ds(nvn_gpu_pass_desc *d, int plane, int written, uint32_t w, uint32_t h, uint32_t layers) {
    if (!g_store_rec || !P.ds_draw_open || !P.rt.depth) return;
    if (!written) { rp_store_plan_miss(RP_STORE_UNWRITTEN); return; }
    rp_store_plan_try(1);
    if (store_alias_depth()) { rp_store_plan_miss(RP_STORE_ALIAS); return; }
    uint64_t ser; uint32_t lv, sl;
    slot_id(P.rt.depth, P.rt.has_dview, &P.rt.dview, &ser, &lv, &sl);
    int why = RP_STORE_INDEX;
    if (!rp_store_plan_allow(g_store_rec, ser, lv, sl, plane, 1, &why)) { rp_store_plan_miss(why); return; }
    if (plane == 1) { d->depth.store = NVN_GPU_STORE_DONTCARE; d->store_proven |= (uint16_t)(1u << 8); }
    else { d->stencil.store = NVN_GPU_STORE_DONTCARE; d->store_proven |= (uint16_t)(1u << 9); }
    rp_store_plan_hit(1, store_face_bytes(P.rt.depth, w, h, layers));
}

static int pass_begin_colors(nvn_gpu_cmd c, uint8_t colors, int layered, int clear_only) {
    const int area_want = P.area_want;
    P.area_want = 0;   // 只给下一次开遍，解析附件失败也不能遗留给独立清除。
    colors = select_colors(colors);
    layered = layered != 0;
    const uint16_t slice1 = P.want_slice1;
    if (slice1) layered = 0;   // 切层：每层单开一个普通通道
    if (P.open && P.colors == colors && P.layered == layered && P.slice1 == slice1) return 1;
    if (P.open) { g_rl_why = 'M'; rp_pass_end(c); }
    if (!c || !P.has_rt) { if (c) nvn_unimpl("pass", "draw_without_target", NULL); return 0; }
    P.colors = colors;
    // 内部分辨率：开通道之前给这组目标定比例（缩放模式下可能换存储、退回原尺寸，所以在取附件视图之前）。两个开关都关时 rp_rs_on() 为 0
    const tex_t *rs_ts[9]; const char *rs_why[9]; int rs_n = 0;
    P.rs = 1.0f;
    if (rp_rs_on()) { rs_n = rs_targets(rs_ts, rs_why); P.rs = rp_rs_pass_pre(c, rs_ts, rs_why, rs_n); }
    int any_color = 0; for (int i = 0; i < P.rt.n && i < 8; i++) if (P.rt.color[i]) any_color = 1;
    if (P.rt.n < 0 || P.rt.n > 8) { nvn_unimpl("pass", "no_attachment", NULL); return 0; }
    if (!any_color && !P.rt.depth && !noatt_ok()) { nvn_unimpl("pass", "no_attachment", NULL); return 0; }   // 后端开不了无附件通道（iOS 现在）：这笔跳过
    // 同一底图的不同层可同时挂接。先完成可能的换底，再借用任何附件视图。
    if (rp_tex_ensure_view_format) for (int i = 0; i < P.rt.n; i++) {
        const tex_t *t = P.rt.color[i];
        const view_t *v = &P.rt.cview[i];
        uint32_t shadow_bytes = 0;
        if (t && (colors >> i & 1) && P.rt.has_cview[i] && v->set_format &&
            !slot_kind(i, &shadow_bytes, NULL) && !rp_tex_ensure_view_format(t, v, c, 1)) return 0;
    }
    rp_view_pin_begin();   // 下面取到的视图在本函数结束前不能被轮转放掉
    const int tm_ = rp_tm();   // 分时抽样（#1103）：只在采样帧里计时
    uint64_t pb_ = tm_ ? pb_now() : 0;   // 四段计时：取附件视图 / 屏障 / 后端开通道 / 记 GPU 写过
    nvn_gpu_pass_desc d; memset(&d, 0, sizeof d);
    uint32_t cw[8] = {0}, ch[8] = {0}, dw = 0, dh = 0;
    int nattached = 0;
    int taken[9], ntake = 0;   // 这个通道吃掉的挂起项（开通道成功后才移出表：开不了要留着下次落地）
    // 分层通道的层数：各附件从挂接层起能给的层数取最小（iOS nvn_mtl.m 同取法）；影子附件（块压缩 / 深度当颜色）只有一层。
    //   只有一层可给时就是普通通道：写到更高层的图元按 Vulkan 规则丢弃，与 NVN 目标只有一层时一致。
    uint32_t lay_n = 1;
    if (layered) {
        uint32_t m = UINT32_MAX;
        for (int i = 0; i < P.rt.n && i < 8; i++) {
            const tex_t *t = P.rt.color[i];
            if (!t || !(colors >> i & 1)) continue;
            uint32_t sb = 0; const uint32_t a = slot_kind(i, &sb, NULL) ? 1 : att_layers_avail(t, P.rt.has_cview[i], &P.rt.cview[i]);
            if (a < m) m = a;
        }
        if (P.rt.depth) { const uint32_t a = att_layers_avail(P.rt.depth, P.rt.has_dview, &P.rt.dview); if (a < m) m = a; }
        if (m != UINT32_MAX && m > 1) lay_n = m;
    }
    for (int i = 0; i < P.rt.n; i++) {
        const tex_t *t = P.rt.color[i];
        if (!t) continue;   // 颜色槽里的空位：描述里留空（view = NULL），后端按「不用的槽」处理
        if (!(P.colors >> i & 1)) continue;   // 零写掩码 / 去重后的空槽，不能进入帧缓冲或被记成 GPU 写过
        uint32_t sbytes = 0; const char *why = NULL; int kind = slot_kind(i, &sbytes, &why);
        if (kind < 0) { nvn_unimpl("pass", why, t); continue; }   // 深度 / 块压缩格式的图挂在颜色槽、又走不了影子：当空槽（画到这个槽的内容丢掉）
        int pk = park_color(i);   // 这个槽挂着待折清除：载入时清成挂起值
        view_t av;
        uint64_t sh0_ = kind ? pb_now() : 0;
        nvn_gpu_view v = kind ? shadow_attach(c, i, t, sbytes, pk >= 0) :
            rp_view_for_attach(t, slice1 ? att_view_slice(t, P.rt.has_cview[i], &P.rt.cview[i], &av, slice1 - 1u) : att_view_n(t, P.rt.has_cview[i], &P.rt.cview[i], &av, lay_n), c);
        if (kind) { rp_perf_add(RP_PERF_PB_SHADOW, pb_now() - sh0_); rp_perf_add(RP_PERF_P_SHADOW, 1); }   // 影子附件（深度/块压缩图经颜色视图当目标）：拷贝通道是我们加的，单独计数
        if (!v) { pass_fail_note("颜色", i, kind, t); memset(g_shu, 0, sizeof g_shu); rp_view_pin_end(); return 0; }
        nattached++;
        d.color[i].view = v; d.color[i].store = NVN_GPU_STORE_STORE;
        d.color[i].load = pk >= 0 ? NVN_GPU_LOAD_CLEAR : NVN_GPU_LOAD_LOAD;
        if (pk >= 0) { color_value(i, g_pk[pk].rgba, &d.color[i].clear); taken[ntake++] = pk; }
        level_size(t, &P.rt.cview[i], P.rt.has_cview[i], &cw[i], &ch[i]);
        extent_min(&d.w, &d.h, cw[i], ch[i]);   // 只统计掩码 / 去重 / 视图解析后真正挂入的附件
        if (!clear_only) store_plan_color(&d, i, t, kind, cw[i], ch[i], lay_n);
    }
    d.ncolor = (uint32_t)P.rt.n; d.layers = lay_n;
    P.na_w = P.na_h = 0; P.na_from_rt = 0;
    if (!nattached && !P.rt.depth) {   // 一个附件都没挂（没设目标，或颜色槽全成了空槽）：后端能开无附件通道就按视口尺寸开，片元副作用 / 遮挡计数照常
        if (!noatt_ok()) { rp_view_pin_end(); nvn_unimpl("pass", "no_attachment", NULL); return 0; }   // 开不了（iOS 现在）：这个通道的绘制跳过
        if (any_color && !P.colors) {
            for (int i = 0; i < P.rt.n; i++) if (P.rt.color[i]) { level_size(P.rt.color[i], &P.rt.cview[i], P.rt.has_cview[i], &d.w, &d.h); break; }
            P.na_from_rt = 1;
        } else if (!noatt_extent(&d.w, &d.h)) { rp_view_pin_end(); nvn_unimpl("pass", "no_attachment_no_extent", NULL); return 0; }
        P.na_w = d.w; P.na_h = d.h;
    }
    int pdpk = park_depth();   // 深度模板挂着的待折清除（一项可以带两面）
    int pcd = pdpk >= 0 && g_pk[pdpk].cd, pcs = pdpk >= 0 && g_pk[pdpk].cs;
    // ds_next_use 只认绘制自己开的通道：rp_draw 设了「不用」却没走到 rp_pass_begin（冷启 / 跳过）、或 rp_pass_reset 清零后，
    //   这个值会被随后的局部深度模板清除开通道拿去，清除落进不挂深度模板的通道、后端只能空操作（#302 真机：开着 1 ds_none 1 已画 0 笔）。
    P.ds_none = P.rt.depth && nattached && P.ds_draw_open && !P.ds_next_use && !pcd && !pcs && ds_none_on();   // 至少挂了一个颜色附件才能把深度摘掉
    P.ds_next_use = 1;   // 只管紧接着的这一次开通道；清除等别的路径开通道一律按「用」
    if (P.rt.depth && !P.ds_none) {
        nvn_fmt_info fi = {0}; int ok = nvn_fmt_info_of((uint32_t)P.rt.depth->d.format, &fi);
        view_t av;
        nvn_gpu_view v = rp_view_for(P.rt.depth, slice1 ? att_view_slice(P.rt.depth, P.rt.has_dview, &P.rt.dview, &av, slice1 - 1u) : att_view_n(P.rt.depth, P.rt.has_dview, &P.rt.dview, &av, lay_n), c);
        if (!v) { pass_fail_note("深度模板", 8, 0, P.rt.depth); memset(g_shu, 0, sizeof g_shu); rp_view_pin_end(); return 0; }
        if (!ok || fi.depth) { d.depth.view = v; d.depth.store = NVN_GPU_STORE_STORE; d.depth.load = pcd ? NVN_GPU_LOAD_CLEAR : NVN_GPU_LOAD_LOAD; if (pcd) d.clear_depth = g_pk[pdpk].dv; }
        if (ok && fi.stencil) { d.stencil.view = v; d.stencil.store = NVN_GPU_STORE_STORE; d.stencil.load = pcs ? NVN_GPU_LOAD_CLEAR : NVN_GPU_LOAD_LOAD; if (pcs) d.clear_stencil = (uint32_t)g_pk[pdpk].sv & 0xff; }
        if (d.depth.view || d.stencil.view) {
            level_size(P.rt.depth, &P.rt.dview, P.rt.has_dview, &dw, &dh);
            extent_min(&d.w, &d.h, dw, dh);
            if (!clear_only && d.depth.view) store_plan_ds(&d, 1, g_store_depth_write, dw, dh, lay_n);
            if (!clear_only && d.stencil.view) store_plan_ds(&d, 2, g_store_stencil_write, dw, dh, lay_n);
        }
    }
    PB(RP_PERF_PB_VIEW);
    if (P.barrier_bits) { nvn_gpu_barrier(c, P.barrier_bits); P.barrier_bits = 0; }
    PB(RP_PERF_PB_BAR);
    d.occlusion = (uint8_t)rp_occl_want();
    rp_perf_add(RP_PERF_P_KPIX, (uint64_t)d.w * d.h / 1000);
    P.cur_kpix = (uint32_t)((uint64_t)d.w * d.h / 1000);
    uint32_t color_loads = 0;
    for (int i = 0; i < P.rt.n && i < 8; i++)
        color_loads += d.color[i].view && d.color[i].load == NVN_GPU_LOAD_LOAD;
    for (int i = 0; i < P.rt.n && i < 8; i++)   // 刚建、该是全零的目标：不在 CPU 上搬一整张零，这个通道载入时清成零（已有整屏清除的照它的值清）
        if (d.color[i].view && rp_tex_take_zero(P.rt.color[i]) && d.color[i].load != NVN_GPU_LOAD_CLEAR) { d.color[i].load = NVN_GPU_LOAD_CLEAR; memset(&d.color[i].clear, 0, sizeof d.color[i].clear); }
    const int mf = misc_fast_on();
    const int diag_load = mf ? g_fl_diag_load : nvn_plat_flag("nvk_diag_load_dontcare", 0);
    const int diag_store = mf ? g_fl_diag_store : nvn_plat_flag("nvk_diag_store_dontcare", 0);
    const int trimmed = clear_only && !diag_load && !diag_store &&
        (mf ? g_fl_clear_only : nvn_plat_flag("nvk_clear_only_attachments", 1)) && trim_park_clear(&d, cw, ch, dw, dh);
    const int use_area = !clear_only && area_want && !diag_load && !diag_store &&
        (area_want != 2 || rp_auto_probe(&P.area_window)) && pass_area_safe(&d, cw, ch, dw, dh);
    P.area_sample = use_area && area_want == 2;
    unsigned folded_tex = 0;
    if (rp_tex_clear_active) {
        // 仅跨过与待清子资源无交集的通道。相交但不能折入时，仍在开遍前按原视图兑现。
        // 缩过的区域保持原样，避免替一个颜色附件清除而扩大其他附件的载存。
        const int delay = tex_clear_delay_on();
        const int local = use_area && (P.wx || P.wy || P.ww < d.w || P.wh < d.h);
        const int compatible = !clear_only && !diag_load && !diag_store && !layered && d.layers == 1 && !d.occlusion;
        int kept = 0;
        for (int i = 0; i < rp_tex_clear_active; i++) {
            parked_tex_clear *p = &g_tex_clear[i];
            const int matches = tex_clear_pass_matches(p, &d, delay);
            if (delay && !matches) {
                if (!p->delayed) {
                    p->delayed = 1;
                    __atomic_fetch_add(&g_tex_fold_stats.delayed, 1, __ATOMIC_RELAXED);
                }
                if (kept != i) g_tex_clear[kept] = *p;
                kept++;
                continue;
            }
            enum rp_tex_fold_result reason = RP_TF_FALL_TARGET;
            int slot = -1;
            if (matches) {
                if (!compatible) reason = RP_TF_FALL_PASS;
                else if (local) reason = RP_TF_FALL_AREA;
                else slot = tex_clear_slot(p, &d, delay);
            }
            if (slot < 0) { tex_clear_emit(c, p, reason); continue; }
            rp_tex_fold_count(RP_TF_HIT);
            if (p->delayed) __atomic_fetch_add(&g_tex_fold_stats.delayed_hit, 1, __ATOMIC_RELAXED);
            d.color[slot].load = NVN_GPU_LOAD_CLEAR;
            memcpy(&d.color[slot].clear, &p->value.value, sizeof d.color[slot].clear);
            folded_tex |= 1u << slot;
            color_loads--;
        }
        if (kept) __atomic_fetch_add(&g_tex_fold_stats.crossed_passes, 1, __ATOMIC_RELAXED);
        rp_tex_clear_active = kept;
    }
    P.has_ds = d.depth.view || d.stencil.view; P.ds_used = pcd || pcs; P.ndraw = 0; P.sw_pend = P.sw_split = 0; P.nsb = P.sb_over = 0;
    if (trimmed) rp_perf_add(RP_PERF_P_TRIM, 1);
    if (clear_only && !trimmed && !diag_load && !diag_store && thin_clear_outside(c, &d)) {   // 薄通道 b：只清要清的附件，通道不开
        if (rp_pass_fu_enabled()) {
            const uint64_t ff = rp_frame();
            for (uint32_t i = 0; i < d.ncolor && i < 8; i++) if (d.color[i].view && d.color[i].load == NVN_GPU_LOAD_CLEAR && P.rt.color[i]) s2a_fu_rt_mark_fresh(P.rt.color[i]->serial, ff);
            if (((d.depth.view && d.depth.load == NVN_GPU_LOAD_CLEAR) || (d.stencil.view && d.stencil.load == NVN_GPU_LOAD_CLEAR)) && P.rt.depth) s2a_fu_rt_mark_fresh(P.rt.depth->serial, ff);
        }
        if (mf) {
            const tex_t *wl[9]; int nw = 0;
            for (uint32_t i = 0; i < d.ncolor && i < 8; i++) if (d.color[i].view && d.color[i].load == NVN_GPU_LOAD_CLEAR) wl[nw++] = P.rt.color[i];
            if (P.rt.depth && ((d.depth.view && d.depth.load == NVN_GPU_LOAD_CLEAR) || (d.stencil.view && d.stencil.load == NVN_GPU_LOAD_CLEAR))) wl[nw++] = P.rt.depth;
            rp_tex_mark_gpu_written_multi(wl, nw);
        } else {
            for (uint32_t i = 0; i < d.ncolor && i < 8; i++) if (d.color[i].view && d.color[i].load == NVN_GPU_LOAD_CLEAR) rp_tex_mark_gpu_written(P.rt.color[i]);
            if (P.rt.depth && ((d.depth.view && d.depth.load == NVN_GPU_LOAD_CLEAR) || (d.stencil.view && d.stencil.load == NVN_GPU_LOAD_CLEAR))) rp_tex_mark_gpu_written(P.rt.depth);
        }
        for (int k = 0; k < ntake; k++) pk_set_used(taken[k], 0);   // 同开通道成功：吃掉的挂起项移出表
        if (pdpk >= 0) pk_set_used(pdpk, 0);
        park_gc();
        rp_view_pin_end();
        rp_dirty_all();   // 同矩形清：通道外录过传输，后端状态不保证
        return 0;
    }
    if (!trimmed && color_loads) rp_perf_add(RP_PERF_P_LOADC, color_loads);
    for (int i = 0; i < P.rt.n && i < 8; i++)
        if (d.color[i].view && d.color[i].load == NVN_GPU_LOAD_CLEAR && (cw[i] > d.w || ch[i] > d.h))
            pass_land_full(c, &d, i, cw[i], ch[i], P.rt.color[i]);
    if (((d.depth.view && d.depth.load == NVN_GPU_LOAD_CLEAR) || (d.stencil.view && d.stencil.load == NVN_GPU_LOAD_CLEAR)) && (dw > d.w || dh > d.h))
        pass_land_full(c, &d, -1, dw, dh, P.rt.depth);
    // 诊断开关（只在测量构建里开，不用于出货）：把载入 / 保存全换成 DONTCARE，量「附件载入保存」在 GPU 上到底值多少毫秒。
    // 开了画面会错（前一遍的内容不再载入、这一遍的内容不再保存），只读读数用。
    if (P.fs_next && (mf ? g_fl_diag_fs : nvn_plat_flag("nvk_diag_fs_dontcare", 0)))
        for (uint32_t i = 0; i < d.ncolor && i < 8; i++)
            if (d.color[i].view && d.color[i].load == NVN_GPU_LOAD_LOAD && (P.fs_mask >> (4 * i) & 0xf) == 0xf) d.color[i].load = NVN_GPU_LOAD_DONTCARE;
    P.fs_next = 0;
    if (diag_load) {
        for (uint32_t i = 0; i < d.ncolor && i < 8; i++) if (d.color[i].view) d.color[i].load = NVN_GPU_LOAD_DONTCARE;
        if (d.depth.view) d.depth.load = NVN_GPU_LOAD_DONTCARE;
        if (d.stencil.view) d.stencil.load = NVN_GPU_LOAD_DONTCARE;
    }
    if (diag_store) {
        for (uint32_t i = 0; i < d.ncolor && i < 8; i++) if (d.color[i].view) d.color[i].store = NVN_GPU_STORE_DONTCARE;
        if (d.depth.view) d.depth.store = NVN_GPU_STORE_DONTCARE;
        if (d.stencil.view) d.stencil.store = NVN_GPU_STORE_DONTCARE;
    }
    // 渲染区域（开关 debug.s2a.nvk_pass_area）：本遍有清除负载（清除要覆盖整张附件）时不缩；否则用 rp_pass_prepare_draw 给的区域，
    // 没有就给整张。后端按它设 renderArea：附件只在区域内载入 / 保存，区域外保持原内容。
    P.area_on = 0;
    if (use_area && P.rs == 1.0f && (uint32_t)P.wx < d.w && (uint32_t)P.wy < d.h) {
        const uint32_t w = P.ww < d.w - (uint32_t)P.wx ? P.ww : d.w - (uint32_t)P.wx;
        const uint32_t h = P.wh < d.h - (uint32_t)P.wy ? P.wh : d.h - (uint32_t)P.wy;
        if (P.wx || P.wy || w != d.w || h != d.h) {
            d.area_x = P.ax = P.wx; d.area_y = P.ay = P.wy;
            d.area_w = P.aw = w; d.area_h = P.ah = h; P.area_on = 1;
            rp_perf_add(RP_PERF_P_AREA, 1);
            rp_perf_add(RP_PERF_P_AREA_KPIX, (uint64_t)w * h / 1000);
        }
    }
    if (P.rs != 1.0f) { d.w = rp_rs_up(d.w, P.rs); d.h = rp_rs_up(d.h, P.rs); }   // 内部分辨率：帧缓冲按存储尺寸（缩放开关缺省关）；缩放的通道不收缩区域
    P.pass_w = d.w; P.pass_h = d.h;
    if (rp_rec_trace && rp_rec_trace()) { char b[300]; int o = snprintf(b, sizeof b, "PASS\t开 %ux%u 色%u", d.w, d.h, d.ncolor);
        for (uint32_t i = 0; i < d.ncolor && i < 8; i++) if (d.color[i].view) o += snprintf(b + o, sizeof b - (size_t)o, " c%u#%llu载%d存%d", i, (unsigned long long)(P.rt.color[i] ? P.rt.color[i]->serial : 0), (int)d.color[i].load, (int)d.color[i].store);
        if (d.depth.view) o += snprintf(b + o, sizeof b - (size_t)o, " 深#%llu载%d存%d", (unsigned long long)(P.rt.depth ? P.rt.depth->serial : 0), (int)d.depth.load, (int)d.depth.store);
        if (d.stencil.view) o += snprintf(b + o, sizeof b - (size_t)o, " 模载%d存%d", (int)d.stencil.load, (int)d.stencil.store);
        snprintf(b + o, sizeof b - (size_t)o, " 区%d,%d %ux%u 遮%d", d.area_x, d.area_y, d.area_w, d.area_h, (int)d.occlusion); rp_rec_note(b); }
    nvn_gpu_pass_begin(c, &d);
    rl_note(&d);
    // 大附件已单独落地；剩下的 CLEAR 尺寸等于公共范围，开通道后才可标 fresh。
    if (rp_pass_fu_enabled()) {
        uint64_t ff = rp_frame();
        if (!P.area_on) {
            for (uint32_t i = 0; i < d.ncolor && i < 8; i++)
                if (!(folded_tex & (1u << i)) && d.color[i].view && d.color[i].load == NVN_GPU_LOAD_CLEAR && P.rt.color[i])
                    s2a_fu_rt_mark_fresh(P.rt.color[i]->serial, ff);
            if (fu_ds_clear(&d) && P.rt.depth) s2a_fu_rt_mark_fresh(P.rt.depth->serial, ff);
        }
    }
    PB(RP_PERF_PB_BE);
    if (rs_n) rp_rs_pass_post(rs_ts, rs_why, rs_n);   // 覆盖面报告（只报告模式）：附件存储此时都建好了
    rp_view_pin_end();
    rp_occl_pass_opened(d.occlusion);
    rp_perf_add(RP_PERF_PASSES, 1);
    if (P.ds_none) {   // 深度按需（nvk_ds_none）：这个通道没挂深度模板——省掉的是一整张深度的载入 + 保存
        uint32_t zw = 0, zh = 0; level_size(P.rt.depth, &P.rt.dview, P.rt.has_dview, &zw, &zh);
        nvn_fmt_info zf; const uint32_t zb = nvn_fmt_info_of((uint32_t)P.rt.depth->d.format, &zf) && zf.bytes ? zf.bytes : 4;
        rp_perf_add(RP_PERF_P_DSNONE, 1); rp_perf_add(RP_PERF_P_DSNONE_KB, ((uint64_t)zw * zh * zb * 2 + 1023) / 1024);
    }
    if (mf) {
        const tex_t *wl[9]; int nw = 0;
        for (int i = 0; i < P.rt.n; i++) if (d.color[i].view) wl[nw++] = P.rt.color[i];
        if (P.rt.depth && !P.ds_none && (!trimmed || P.has_ds)) wl[nw++] = P.rt.depth;
        rp_tex_mark_gpu_written_multi(wl, nw);
    } else {
        for (int i = 0; i < P.rt.n; i++) if (d.color[i].view) rp_tex_mark_gpu_written(P.rt.color[i]);
        if (P.rt.depth && !P.ds_none && (!trimmed || P.has_ds)) rp_tex_mark_gpu_written(P.rt.depth);
    }
    PB(RP_PERF_PB_MARK);
    for (int k = 0; k < ntake; k++) pk_set_used(taken[k], 0);   // 开通道成功了：吃掉的挂起项移出表
    if (pdpk >= 0) pk_set_used(pdpk, 0);
    park_gc();
    P.open = 1; P.layered = (uint8_t)layered; P.slice1 = slice1;
    if (P.rs != g_rs_bound) { memset(rp_args_dirty, 1, 5); g_rs_bound = P.rs; }   // 内部分辨率：比例 1 时恒不成立
    // 通道边界不等于状态边界（开关 debug.s2a.nvk_state_keep，缺省 1 = 新行为，0 = 旧行为全部重发）。
    // Vulkan 的管线、描述符集、动态状态在 vkCmdBeginRenderPass 前后都保持，不必因为换了通道就重发；
    // 真要让后端状态失效的路径各自已经 rp_dirty_all()，这里不动它们：矩形清（本文件两处）、计算派发（rp_draw.c）、
    // 清贴图（rp_clear_tex.c）、新段与中途交段（rp_exec.c）、会话复位（rp_state.c）。
    // 通道本身只剩两件会让后端手里的东西作废：
    //   · 管线对象绑着渲染通道的附件格式：形状（颜色 / 深度 / 模板格式、采样数）变了必须重取管线；
    //   · 深度模板状态进了管线描述：绘制取管线前也把 rp_dss_dirty 并进 rp_pso_dirty（通道内改状态，#368），这里管清除等别的路径开的通道。
    { uint32_t cf[8], df, sf, smp; pipe_shape(cf, &df, &sf, &smp);
      if (!P.shape_ok || P.shape_d != df || P.shape_s != sf || P.shape_smp != smp || memcmp(P.shape_c, cf, sizeof cf)) {
          memcpy(P.shape_c, cf, sizeof cf); P.shape_d = df; P.shape_s = sf; P.shape_smp = smp; P.shape_ok = 1; rp_pso_dirty = 1; } }
    if (rp_dss_dirty) rp_pso_dirty = 1;
    if (!(mf ? g_fl_state_keep : nvn_plat_flag("nvk_state_keep", 1))) rp_dirty_all();   // 旧行为：通道边界 = 状态边界，已发给后端的管线 / 动态状态 / 绑定全部重发
    return 1;
}
int rp_pass_begin(nvn_gpu_cmd c) { P.ds_draw_open = 1; const int r = pass_begin_colors(c, P.want_colors, P.want_layered, 0); P.ds_draw_open = 0; g_store_rec = NULL; return r; }
// 绘制前调（rp_pass_prepare_draw 之前）：这一笔的程序写不写层号。开着的通道分层与否和它不同就收掉重开
// （同 iOS nvn_mtl.m draw：g_pass.layered != g_rp_layered 时 rp_end）。不写层号的绘制不进分层通道：
// 分层通道里没写层号的图元一律落第 0 层，结果相同，但只为写层号的程序付多层帧缓冲的代价。
// 选层折叠（几何阶段被翻译器折掉、片元按层号丢弃）：下一笔只挂目标的第 slice 层（< 0 = 不切层）；与开着的通道不同就收掉重开
void rp_pass_want_slice(nvn_gpu_cmd c, int slice) {
    const uint16_t s1 = slice < 0 ? 0 : (uint16_t)(slice + 1);
    if (P.open && P.slice1 != s1) rp_pass_end(c);
    P.want_slice1 = s1;
}
// 当前目标能逐层画几层：颜色附件与深度从挂接层起可给层数的最小值（同分层通道的取法）；没有目标 0
uint32_t rp_pass_layer_count(void) {
    if (!P.has_rt) return 0;
    uint32_t m = UINT32_MAX;
    for (int i = 0; i < P.rt.n && i < 8; i++) if (P.rt.color[i]) { const uint32_t a = att_layers_avail(P.rt.color[i], P.rt.has_cview[i], &P.rt.cview[i]); if (a < m) m = a; }
    if (P.rt.depth) { const uint32_t a = att_layers_avail(P.rt.depth, P.rt.has_dview, &P.rt.dview); if (a < m) m = a; }
    return m == UINT32_MAX ? 0 : m;
}
void rp_pass_want_layered(nvn_gpu_cmd c, int layered) {
    layered = layered != 0;
    if (P.open && P.layered != layered) rp_pass_end(c);
    P.want_layered = (uint8_t)layered;
}

// 结束当前通道；还挂着的待折清除各自落地（一组目标开一个只做清除的通道）
static void pass_flush(nvn_gpu_cmd c, int land_tex) {
    rp_pass_end(c);              // 先收当前通道：落地要另开通道
    if (land_tex && rp_tex_clear_active) rp_pass_land_tex_clear(c, RP_TF_FALL_BOUNDARY);
    if (c) park_land_all(c);     // 挂起到这里还没被任何通道吃掉的：提交收尾落地（同旧行为的一次落地，只是可能多组一起）
    else park_drop_all();        // 没有段：清除无处落，丢弃（提交已按失败处理）
}
void rp_pass_flush_submit(nvn_gpu_cmd c) { g_land_why = RP_PERF_P_LAND_SUBMIT; rp_pass_flush(c); g_land_why = RP_PERF_P_LAND_OUT; }   // 提交收尾（同 rp_pass_flush，只是落地按「提交收尾」计）

void rp_pass_flush(nvn_gpu_cmd c) { pass_flush(c, 1); }
void rp_pass_flush_copy(nvn_gpu_cmd c) { pass_flush(c, 0); }

// 着色器变体请求使用目标槽数与每槽有效颜色格式（见 rp_draw）；在取程序之前判断，不能等开通道再置脏。
static int rt_shader_same(const p_set_rt *a, const p_set_rt *b) {
    if (a->n != b->n) return 0;
    for (int i = 0; i < a->n && i < 8; i++) {
        uint32_t af = a->color[i] ? (uint32_t)(a->has_cview[i] && a->cview[i].set_format ? a->cview[i].format : a->color[i]->d.format) : 0;
        uint32_t bf = b->color[i] ? (uint32_t)(b->has_cview[i] && b->cview[i].set_format ? b->cview[i].format : b->color[i]->d.format) : 0;
        if (af != bf) return 0;
    }
    return 1;
}
void rp_pass_set_rt(nvn_gpu_cmd c, const p_set_rt *r) {
    rp_pass_flags_refresh();
    if (!P.has_rt || !rt_shader_same(&P.rt, r)) rp_pso_dirty = 1;
    // 同目标续接（对齐 nvn_mtl.m:15060 的 g_enc && g_enc_mode != 1 && !pend && R.has_rt && rt_same → 只换逻辑目标）：
    // 通道开着、没有待折清除、这组目标与当前的一致 → 只更新目标快照，不结束 / 不重开通道。游戏常在一帧里反复重设同一组目标
    //（iOS 注释里那款每帧 180–285 次遮挡查询各重设一次），每次重开通道都要把整张附件重新载入一遍。
    // 开关 debug.s2a.nvk_rt_cont（缺省 1；0 = 旧行为：每次 SET_RT 都是通道边界）。
    // !park_here() 现在是恒成立的（整屏清除会先 rp_pass_end，见 rp_pass_clear_color / rp_pass_clear_ds），留着防以后改坏：
    // 一旦把带待折清除的通道接下去，那次清除就落不到附件上，或者落到下一个通道之后把刚画的内容盖掉。
    if (P.open && P.has_rt && !park_here() && (misc_fast_on() ? g_fl_rt_cont : nvn_plat_flag("nvk_rt_cont", 1)) && rt_same(&P.rt, r)) {
        P.rt = *r;   // 不 sel_drop：rt_same 比过颜色槽选择用到的每一项（槽数、各槽序号、视图），结果不会变
        // 快照照旧留在自己这份（记录所在的命令内存在这次提交之后可能被复用，见下面的说明）
        for (int i = 0; i < 8; i++) if (P.rt.color[i]) { P.kept[i] = *P.rt.color[i]; P.rt.color[i] = &P.kept[i]; }
        if (P.rt.depth) { P.kept[8] = *P.rt.depth; P.rt.depth = &P.kept[8]; }
        rp_perf_add(RP_PERF_P_CONT, 1);
        return;
    }
    if (P.open) rp_perf_add(RP_PERF_P_CUT_RT, 1);
    rp_perf_add(RP_PERF_SETRT_N, 1);
    { struct timespec ts0; clock_gettime(CLOCK_MONOTONIC, &ts0); uint64_t s0 = (uint64_t)ts0.tv_sec * 1000000000ull + (uint64_t)ts0.tv_nsec;
      // 开关开着（缺省）：只收当前通道，待折清除挂起（等下一个把它当附件的通道吃掉，见 park 段）；关着 = 旧行为：先落地再换目标
      g_rl_why = 'T';
      if (rp_tex_clear_active || park_on()) {
          rp_pass_end(c);
          // 换到共用底图的另一个序号：先用旧附件视图兑现清除。否则 A→B→A 的最后一次清色可能被 B 的旧组盖掉；
          // 直接把旧清色折进 B 的通道，也可能按 B 的其它视图格式换算。
          park_land_alias_targets(c, r);
      } else rp_pass_flush(c);
      struct timespec ts1; clock_gettime(CLOCK_MONOTONIC, &ts1); uint64_t s1 = (uint64_t)ts1.tv_sec * 1000000000ull + (uint64_t)ts1.tv_nsec;
      rp_perf_add(RP_PERF_SETRT_END_NS, s1 - s0); }
    P.rt = *r; P.has_rt = 1; sel_drop();
    // 记录里的贴图指针指向记录内的快照，记录所在的命令内存这次提交之后可能被复用：自己留一份（nvn_mtl.m rt_keep_state @4453）
    for (int i = 0; i < 8; i++) if (P.rt.color[i]) { P.kept[i] = *P.rt.color[i]; P.rt.color[i] = &P.kept[i]; }
    if (P.rt.depth) { P.kept[8] = *P.rt.depth; P.rt.depth = &P.kept[8]; }
}

static void clear_piece(nvn_gpu_clear *out, int *n, const nvn_gpu_clear *src,
                        int64_t x0, int64_t y0, int64_t x1, int64_t y1) {
    if (x1 <= x0 || y1 <= y0) return;
    out[*n] = *src;
    out[*n].x = (int32_t)x0; out[*n].y = (int32_t)y0;
    out[*n].w = (uint32_t)(x1 - x0); out[*n].h = (uint32_t)(y1 - y0);
    (*n)++;
}
// 显式清除不能因公共通道较小而丢掉请求余区。先清公共区域内交集，再以同一目标视图
// 单独 LOAD / STORE 清最多四块互不重叠的余区；颜色通道 / DS 面和模板掩码逐块原样保留。
static void clear_remainder_failed(const char *why, const nvn_gpu_clear *cl) {
    if (nvn_unimpl("pass", why, cl) == 1) {
        char msg[240];
        snprintf(msg, sizeof msg, "clear remainder: slot=%d rect=%d,%d %u,%u color_mask=%u depth=%d stencil=%d stencil_mask=%u",
                 cl->color, cl->x, cl->y, cl->w, cl->h, cl->color_mask, cl->depth, cl->stencil, cl->stencil_mask);
        nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", msg);
    }
}
static void pass_clear_rect(nvn_gpu_cmd c, const nvn_gpu_clear *cl) {
    if (P.area_on && !pass_area_contains(cl->x, cl->y, cl->w, cl->h)) {
        P.area_cut = 1;
        const uint8_t colors = P.colors;
        const int layered = P.layered;
        rp_pass_end(c);
        if (!pass_begin_colors(c, colors, layered, 0)) {
            clear_remainder_failed("clear_rect_reopen_failed", cl);
            return;
        }
    }
    int64_t x0 = cl->x, y0 = cl->y, x1 = x0 + cl->w, y1 = y0 + cl->h;
    int64_t ax = P.area_on ? P.ax : 0, ay = P.area_on ? P.ay : 0;
    int64_t ax1 = ax + (P.area_on ? P.aw : P.pass_w), ay1 = ay + (P.area_on ? P.ah : P.pass_h);
    int64_t ix0 = x0 > ax ? x0 : ax, iy0 = y0 > ay ? y0 : ay;
    int64_t ix1 = x1 < ax1 ? x1 : ax1, iy1 = y1 < ay1 ? y1 : ay1;
    nvn_gpu_clear inside[1], outside[4]; int ni = 0, no = 0;
    clear_piece(inside, &ni, cl, ix0, iy0, ix1, iy1);
    if (!ni) outside[no++] = *cl;
    else {
        clear_piece(outside, &no, cl, x0, y0, x1, iy0);
        clear_piece(outside, &no, cl, x0, iy1, x1, y1);
        clear_piece(outside, &no, cl, x0, iy0, ix0, iy1);
        clear_piece(outside, &no, cl, ix1, iy0, x1, iy1);
    }
    rp_occl_pause(c);
    if ((cl->depth || cl->stencil) && !P.has_ds) {   // 诊断（#302 / #358）：核心自己记的「这个通道挂没挂深度模板」与要清的面对不上，前 4 次打现场
        static int said;
        if (said < 4) {
            said++;
            char b[260];
            snprintf(b, sizeof b, "核心通道没挂深度模板却要在里面清深度模板（清 深度 %d 模板 %d；开着 %d ds_none %d 颜色槽 %#x 已画 %d 笔 通道 %ux%u 缩小区域 %d；深度目标 %s；第 %d 次）",
                     cl->depth, cl->stencil, P.open, P.ds_none, (unsigned)P.colors, P.ndraw, P.pass_w, P.pass_h, P.area_on, P.rt.depth ? "有" : "无", said);
            nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", b);
        }
    }
    if (ni) nvn_gpu_clear_rect(c, &inside[0]);
    if (no) {
        // 先收公共通道（影子内容也先拷回）。旧附件视图可能已从缓存 release，不能将
        // 保存的 desc.view 再录进辅助通道；重新走有界 pin / 视图解析，且此时允许传输。
        if (!pass_end_checked(c)) {
            clear_remainder_failed("clear_remainder_copyback_failed", cl);
            rp_dirty_all();
            return;   // 不从未更新的基底重载影子覆盖刚清过的公共区域
        }
        p_set_rt saved = P.rt;
        uint8_t colors = 0;
        if (cl->color >= 0) {
            int i = cl->color;
            for (int j = 0; j < 8; j++) if (j != i) P.rt.color[j] = NULL;
            P.rt.n = i + 1; P.rt.depth = NULL; P.rt.has_dview = 0;
            colors = (uint8_t)(1u << i);
        } else {
            P.rt.n = 0;
            memset(P.rt.color, 0, sizeof P.rt.color);
        }
        sel_drop();
        if (pass_begin_colors(c, colors, 0, 0)) {
            rp_occl_pause(c);
            for (int k = 0; k < no; k++) nvn_gpu_clear_rect(c, &outside[k]);
            // 影子再次拷回：这次包含余区，公共区域由辅助通道的 LOAD 保留
            if (!pass_end_checked(c)) clear_remainder_failed("clear_remainder_copyback_failed", cl);
        } else clear_remainder_failed("clear_remainder_pass_begin_failed", cl);
        P.rt = saved; sel_drop();
    }
    rp_dirty_all();
}

void rp_pass_clear_color(nvn_gpu_cmd c, const p_clear_color *cc, const void *rec) {
    if (!P.has_rt || cc->index < 0 || cc->index >= P.rt.n || cc->index >= 8 || !P.rt.color[cc->index]) { nvn_unimpl("pass", "clear_color_no_target", rec); return; }
    if (!(cc->mask & 0xf)) return;
    int i = cc->index;
    if (rp_tex_clear_active) tex_clear_land_target(c, P.rt.color[i], RP_TF_FALL_CLEAR);
    if ((cc->mask & 0xf) != 0xf || !scissor_full(P.rt.color[i], &P.rt.cview[i], P.rt.has_cview[i])) {
        nvn_gpu_clear cl; memset(&cl, 0, sizeof cl); cl.color = i; cl.color_mask = (uint8_t)(cc->mask & 0xf); cl.stencil_mask = 0xff;
        if (!scissor_rect(P.rt.color[i], &P.rt.cview[i], P.rt.has_cview[i], &cl)) return;
        // 与 iOS clear_color_tri 一样：目标没挂进当前通道时，为显式清除恢复附件；下一笔绘制再按自己的掩码筛。
        if (!c || (!(P.open && rp_pass_slot_attached(i)) && !pass_begin_colors(c, (uint8_t)(1u << i), 0, 0))) { if (c) nvn_unimpl("pass", "clear_rect_pass_begin_failed", rec); return; }
        color_value(i, cc->rgba, &cl.value);
        rs_clear_rect(&cl, P.rt.color[i], &P.rt.cview[i], P.rt.has_cview[i]);
        if (!cl.w || !cl.h) return;
        pass_clear_rect(c, &cl);
        return;
    }
    if (P.open) rp_perf_add(RP_PERF_P_CUT_CLEAR, 1);
    if (P.open) { g_rl_why = 'C'; rp_pass_end(c); }   // 通道中的整屏清除：结束这一通道，清除挂到下一个通道开头（其余附件照常 LOAD）
    park_put_color(c, i, cc->rgba);   // 挂起：下一个把这个槽当附件的通道载入时清成这个值
}

void rp_pass_clear_ds(nvn_gpu_cmd c, const p_clear_ds *cd, const void *rec) {
    if (!P.has_rt || !P.rt.depth) { nvn_unimpl("pass", "clear_ds_no_target", rec); return; }
    int sm = cd->stencil_mask & 0xff;
    if (!cd->depth_mask && !sm) return;
    // 目标实际有哪些面：没有的面这次清除对它无事可做（同 rp_pass_begin 的附件判定）
    nvn_fmt_info fi = {0}; int ok = nvn_fmt_info_of((uint32_t)P.rt.depth->d.format, &fi);
    int do_d = cd->depth_mask && (!ok || fi.depth), do_s = sm && ok && fi.stencil;
    if (!do_d && !do_s) return;
    if (rp_tex_clear_active) tex_clear_land_target(c, P.rt.depth, RP_TF_FALL_CLEAR);
    if (!scissor_full(P.rt.depth, &P.rt.dview, P.rt.has_dview) || (do_s && sm != 0xff)) {
        nvn_gpu_clear cl; memset(&cl, 0, sizeof cl); cl.color = -1; cl.color_mask = 0xf; cl.stencil_mask = (uint8_t)(do_s ? sm : 0xff);
        if (!scissor_rect(P.rt.depth, &P.rt.dview, P.rt.has_dview, &cl)) return;
        // 没挂深度模板的通道里清不了深度模板：收了重开（清除开通道不认绘制的「不用深度」意向，重开一定挂上）。
        //   不只认 nvk_ds_none（P.has_ds 是实际挂没挂，裁剪后也算）；非 ds_none 的情形前 4 次打核心现场。
        if (P.open && !P.has_ds) {
            static int said;
            if (!P.ds_none && said < 4) {
                said++;
                char b[300];
                snprintf(b, sizeof b, "局部深度模板清除时开着的通道没挂深度模板（不是 nvk_ds_none）：收了重开——颜色槽 %#x 分层 %u 切层 %u 已画 %d 笔 用过深度 %d 缩小区域 %d；深度目标 格式 %#x 序号 %llu 视图 %d；清 深度 %d 模板 %d 掩码 %#x（第 %d 次）",
                         (unsigned)P.colors, (unsigned)P.layered, (unsigned)P.slice1, P.ndraw, P.ds_used, P.area_on, (unsigned)P.rt.depth->d.format,
                         (unsigned long long)P.rt.depth->serial, P.rt.has_dview, do_d, do_s, (unsigned)sm, said);
                nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", b);
            }
            rp_pass_end(c);
        }
        if (!c || (!P.open && !pass_begin_colors(c, 0xff, 0, 0))) { if (c) nvn_unimpl("pass", "clear_rect_pass_begin_failed", rec); return; }
        cl.depth = (uint8_t)do_d; cl.stencil = (uint8_t)do_s; cl.depth_value = depth_value(cd->depth); cl.stencil_value = (uint32_t)cd->stencil & 0xff;
        rs_clear_rect(&cl, P.rt.depth, &P.rt.dview, P.rt.has_dview);
        if (!cl.w || !cl.h) return;
        pass_clear_rect(c, &cl);
        return;
    }
    if (P.open) { g_rl_why = 'C'; rp_pass_end(c); }
    park_put_depth(c, do_d, depth_value(cd->depth), do_s, cd->stencil);   // 挂起：深度 / 模板两面合成一项
}

// 游戏的屏障：记下位，下一个通道前交给后端（nvn_mtl.m:14646 的缺省路径）。
// 例外：开着的通道里已经有绘制的着色器写了存储缓冲 / 存储图像（rp_pass_note_draw），游戏又发了带顺序位的屏障（ORDER_PRIMITIVES 管顶点 / 几何阶段的写，
// ORDER_FRAGMENTS / ORDER_FRAGMENTS_TILED 管片元阶段的写，ORDER_INDIRECT_DATA 管间接参数）：同一个通道里分块渲染的 GPU（Adreno / Mali / Apple）不保证
// 着色器写先于后面绘制的读——先给整个通道的全部绘制做一遍分块归属 / 低分辨率深度，再逐块重放；后面绘制的分块归属读到的是写之前的旧数据。
// 所以屏障之后的第一笔绘制另开通道（rp_pass_prepare_draw 结束这个通道），屏障位在新通道开头交给后端。
// 对齐：iOS nvn_mtl.m OP_BARRIER（g_pass_swrite + ORDER_FRAGMENTS*，rp_end）；Ryujinx BarrierBatch.Flush（高通私有驱动 SupportsRenderPassBarrier = false → endRenderPass）。
// 只有「屏障之前通道里已经有着色器写」才拆：没有写、或写在屏障之后的，屏障照旧只记位、不拆通道。
void rp_pass_barrier(uint32_t bits) {
    if (rp_tex_clear_active && tex_clear_delay_on())
        rp_pass_land_tex_clear(g_tex_clear_cmd, RP_TF_FALL_BARRIER);
    P.barrier_bits |= bits;
    if (bits & (NVN_BARRIER_INVALIDATE_TEXTURE_BIT | NVN_BARRIER_ORDER_FRAGMENTS_BIT | NVN_BARRIER_ORDER_FRAGMENTS_TILED_BIT)) P.tex_bar_pend = 1;   // 反馈快照到屏障才重拍（见 nvn_gpu_note_texture_barrier）
    if (P.open && P.sw_pend && (bits & (NVN_BARRIER_ORDER_PRIMITIVES_BIT | NVN_BARRIER_ORDER_FRAGMENTS_BIT | NVN_BARRIER_ORDER_FRAGMENTS_TILED_BIT | NVN_BARRIER_ORDER_INDIRECT_DATA_BIT))) P.sw_split = 1;
}
// 前光栅阶段（顶点 / 几何 / 细分）写存储的先后（010074F013262000 过场冻帧：同一通道里先一笔四边形读存储缓冲里的视频帧，后一笔点的顶点着色器写存储，
//   Adreno 830 上四边形整笔丢，过场停在上一帧；把写的那笔另开通道后视频照常动）。分块渲染的 GPU（Adreno / Mali / Apple）先给整个通道的
//   全部绘制跑一遍前光栅阶段（分块归属），再逐块光栅，所以后一笔的前光栅写可能先于前一笔的读 / 写生效。NVN 在立即渲染的 GPU 上按绘制先后执行，
//   游戏不为「先读后写」发屏障（「先写后读」它照规矩发，见上面 rp_pass_barrier）。
//   本笔前光栅阶段要写的地址段与本通道已有绘制访问过的相交：先结束通道，下一个通道开头补顺序屏障；不相交的照常同通道，不多拆。
int rp_pass_has_draws(void) { return P.open && P.ndraw > 0; }
int rp_pass_sb_hit(uint64_t lo, uint64_t hi) {
    if (!P.open || !P.ndraw || lo >= hi) return 0;
    if (P.sb_over) return 1;
    for (int i = 0; i < P.nsb; i++) if (lo < P.sb[i].hi && P.sb[i].lo < hi) return 1;
    return 0;
}
void rp_pass_sb_note(uint64_t lo, uint64_t hi) {
    if (!P.open || lo >= hi || P.sb_over) return;
    for (int i = 0; i < P.nsb; i++) if (lo <= P.sb[i].hi && P.sb[i].lo <= hi) {   // 相交或首尾相接：并成一段
        if (lo < P.sb[i].lo) P.sb[i].lo = lo;
        if (hi > P.sb[i].hi) P.sb[i].hi = hi;
        return;
    }
    if (P.nsb == (int)(sizeof P.sb / sizeof P.sb[0])) { P.sb_over = 1; return; }
    P.sb[P.nsb].lo = lo; P.sb[P.nsb].hi = hi; P.nsb++;
}
void rp_pass_order_split(nvn_gpu_cmd c) {
    rp_perf_add(RP_PERF_P_CUT_VSW, 1);
    rp_pass_end(c);
    P.barrier_bits |= NVN_BARRIER_ORDER_PRIMITIVES_BIT;   // 下一个通道开头交后端：前一个通道的读 / 写做完，这一笔的前光栅写才开始
}
// 通道外的计算派发开工前取走待发的游戏屏障位（#978）：调用方交给后端，之后的通道开头不再重发
uint32_t rp_pass_take_barrier(void) { uint32_t b = P.barrier_bits; P.barrier_bits = 0; return b; }

// 现在挂着几条待折清除。绘制路径拿它做快路的门：0 时不必为「读之前落地」收集这一笔的贴图（稳态下几乎总是 0）。
int rp_pass_parked(void) {
    int n = rp_tex_clear_active;
    if (!park_on()) return n;
    if (misc_fast_on()) return n + g_pk_used;
    for (int e = 0; e < PK_ENT; e++) if (g_pk[e].used) n++;
    return n;
}
void rp_pass_reset(void) {
    rp_tex_clear_active = 0;
    g_tex_clear_write_count = 0;
    for (int i = 0; i < RP_TF_N; i++) __atomic_store_n(&g_tex_fold_stats.counts[i], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tex_fold_stats.delayed, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tex_fold_stats.delayed_hit, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tex_fold_stats.delayed_fallback, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tex_fold_stats.crossed_passes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tex_fold_stats.read_cuts, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tex_fold_stats.other_cuts, 0, __ATOMIC_RELAXED);
    memset(&P, 0, sizeof P); memset(g_shu, 0, sizeof g_shu); park_drop_all(); sel_drop(); g_fl_park = g_fl_area = g_fl_misc = -1;
    P.want_colors = 0xff; P.rs = 1.0f; P.ds_next_use = 1; g_rs_bound = 1.0f;   // 同 P 的初值：清零会把「下一笔用深度模板」变成「不用」
    for (int i = 0; i < 8; i++) { if (g_sh[i].v) nvn_gpu_view_release(g_sh[i].v); if (g_sh[i].g) nvn_gpu_tex_release(g_sh[i].g); }
    memset(g_sh, 0, sizeof g_sh);
}
int rp_pass_is_open(void) { return P.open; }
int rp_pass_draws(void) { return P.open ? P.ndraw : 0; }
// 当前通道能不能在两笔之间切开、下一笔按 LOAD 续开（rp_exec.c pass_split）。存储恒为 STORE、续开时没有清除负载才算；
// 影子附件、多重采样目标即使正确也不划算，一并不切。
int rp_pass_split_ok(void) {
    if (!P.open || park_here() || P.shape_smp > 1) return 0;
    for (int i = 0; i < 8; i++) if (g_shu[i].base) return 0;
    if (misc_fast_on() ? (g_fl_diag_load || g_fl_diag_store) : (nvn_plat_flag("nvk_diag_load_dontcare", 0) || nvn_plat_flag("nvk_diag_store_dontcare", 0))) return 0;
    return 1;
}
const p_set_rt *rp_pass_target(void) { return P.has_rt ? &P.rt : NULL; }

// ---------- 首遇推演（rp_draw.c rp_peek.inc）：从回放此刻的通道往后推，一笔绘制开通道会挂哪些颜色槽、挂不挂深度 ----------
// 与上面真开通道同一套判据（超集挂法 rp_pass_superset_extra + rp_pass_prepare_draw、深度按需 rp_pass_ds_next + pass_begin_colors），只是目标与通道都是推演态，
//   一个全局也不写。推演假定这一笔不采样超集多挂的槽（真绘制判出采样了就只挂它要写的那几槽，配方对不上 = 白建一条，不影响回放）。
void rp_pass_peek_init(struct rp_pass_peek *k) {
    memset(k, 0, sizeof *k);
    if (P.has_rt) { k->rt_buf = P.rt; k->rt = &k->rt_buf; }
    k->open = P.open; k->colors = P.colors; k->ds_none = (uint8_t)P.ds_none;
    memcpy(k->shape_c, P.shape_c, sizeof k->shape_c); k->shape_d = P.shape_d; k->shape_s = P.shape_s; k->shape_smp = P.shape_smp; k->shape_ok = (uint8_t)P.shape_ok;
}
int rp_pass_peek_set_rt(struct rp_pass_peek *k, const p_set_rt *r) {
    // 同 rp_pass_set_rt：槽数 / 有效格式变了（着色器变体请求跟着变）回放立 rp_pso_dirty（返回 1）；
    //   通道开着、同一组目标（nvk_rt_cont 缺省 1）就接着用，否则通道结束
    const int fmt = !k->rt || !rt_shader_same(k->rt, r);
    const int cont = k->open && k->rt && (misc_fast_on() ? g_fl_rt_cont : nvn_plat_flag("nvk_rt_cont", 1)) && rt_same(k->rt, r);
    k->rt_buf = *r; k->rt = &k->rt_buf;
    if (!cont) k->open = 0;
    return fmt;
}
void rp_pass_peek_end(struct rp_pass_peek *k, int ds_cleared) { k->open = 0; if (ds_cleared) k->pk_ds = 1; }
int rp_pass_peek_draw(struct rp_pass_peek *k, uint32_t color_write_mask, int uses_ds, const void *rec, uint32_t chmask, uint8_t *colors, int *ds_att) {
    *colors = 0; *ds_att = 0;
    const p_set_rt *rt = k->rt;
    if (!rt) return 0;
    const uint8_t w0 = select_colors_rt(rt, mask_slots(color_write_mask)), all = sup_all_rt(rt, select_colors_rt(rt, 0xff));
    uint8_t set = 0;
    if (all && !(w0 & ~all)) {   // rp_pass_superset_extra
        if (k->open && !(w0 & ~k->colors)) set = (uint8_t)(k->colors & all);
        else if (g_plan_full && w0 == all) set = all;
        else set = (uint8_t)(select_colors_rt(rt, plan_writes(rec, chmask, w0, all)) & all);
        set |= w0;
        if (set & ~all) set = 0;
    }
    uint8_t wanted = w0;   // rp_pass_prepare_draw
    if (!wanted && !rt->depth && !noatt_ok()) wanted = select_colors_rt(rt, 0xff);
    if (set && set != w0 && (wanted & ~set) == 0 && (wanted || rt->depth)) wanted = set;
    if (k->open && k->colors != wanted) k->open = 0;
    if (uses_ds && k->open && k->ds_none) k->open = 0;   // rp_pass_ds_next
    uint8_t att = 0;
    for (int i = 0; i < rt->n && i < 8; i++) if ((wanted >> i & 1) && rt->color[i] && slot_kind_rt(rt, i, NULL, NULL) >= 0) att |= (uint8_t)(1u << i);
    int r = 0;
    if (!k->open) {   // pass_begin_colors：至少挂了一个颜色附件才能把深度摘掉；管线形状变了（同 pass_begin_colors 末尾）要重取管线
        k->open = 1; k->colors = wanted; r = RP_PEEK_OPENED;
        k->ds_none = (uint8_t)(rt->depth && att && !uses_ds && !k->pk_ds && ds_none_on());
        k->pk_ds = 0;
        uint32_t cf[8], df, sf, smp; pipe_shape_rt(rt, att, !k->ds_none, cf, &df, &sf, &smp);
        if (!k->shape_ok || k->shape_d != df || k->shape_s != sf || k->shape_smp != smp || memcmp(k->shape_c, cf, sizeof cf)) {
            memcpy(k->shape_c, cf, sizeof cf); k->shape_d = df; k->shape_s = sf; k->shape_smp = smp; k->shape_ok = 1; r |= RP_PEEK_SHAPE;
        }
    }
    *colors = att;
    *ds_att = rt->depth && !k->ds_none;
    return r;
}
