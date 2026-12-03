// 回放核心 ↔ 着色器来源的接口。
// 核心只知道「给这一笔绘制的事实，要这组阶段的后端着色器和它的绑定布局」；翻译、离线库、跨局缓存、现场编译都在来源那一侧。
// 来源的实现不在核心里：现在在 android/native/gfx_plat/nvk_shader.c（它用的编译链零件搬进共用目录后，这个实现跟着搬，鸿蒙共用）。
#pragma once
#include "nvn_backend.h"

enum { RP_PROG_STAGES = 5, RP_PROG_INLINE_STAGES = 3, RP_PROG_ENT_MAX = 128 };   // 0 顶点 1 片元 2 几何 3 细分控制 4 细分求值
// 句柄放在游戏用户常量缓冲里的绑定（NVN_RB_TEXU / NVN_RB_TBUFU，语义照 iOS nvn_refl.h / nvn_mtl.m ubo_packed）的来源。
//   一个字：用户常量槽 reg 的字节 off 处的 32 位字；sid = 它是采样器号（读出后左移 20）；pair = 同一 Ryujinx 句柄的另一半
//   （pair_reg / pair_off 处的字，pair_sid 时左移 20），两半相或 = 打包句柄：低 20 位纹理号、高 12 位采样器号。
struct rp_uword { uint8_t reg, sid, pair, pair_sid, pair_reg; uint16_t off, pair_off; };
// 一项的完整来源：tex = 贴图句柄字；samp_kind = 组合采样的采样器来源（0 = 着色器没有采样器半边；NVN_RB_SAMPU = samp 处的字；
//   NVN_RB_SAMPI = 常量采样器号 samp_reg；NVN_RB_SAMP = NVN 采样器槽 samp_reg 绑的句柄）。布局项的 src_reg2 = 本表下标。
//   SAMPI 有两种口径，用 samp_pool 分开（不挤进 samp_reg 的某一位：samp_reg 的 16 位全是号）：
//     samp_pool = 0：宿主登记的采样器号原值（离线库 {"source":"id"}，iOS 口径），不加采样器池起点；
//     samp_pool = 1：着色器里的立即数采样器池下标（#1594 片 3，类型 3 句柄，硬件的 12 位采样器号），采样器号 = 贴图字高 12 位 | samp_reg
//                    （Ryujinx ReadPackedId；字高位为 0 时就是 samp_reg），登记号 = 采样器号 + 当前采样器池起点，
//                    与 NVN_RB_SAMPU 读出的句柄高 12 位、c2 常量采样器（布局项 src_reg2 的 NVN_GPU_SAMP2_CONST）同口径。
struct rp_usrc { struct rp_uword tex, samp; uint8_t samp_kind; uint16_t samp_reg; uint8_t samp_pool; };
enum { RP_PROG_USRC_MAX = 64 };
// Optional verified fragment specialization. Its owner is the shader source.
struct rp_cold_proof {
    nvn_gpu_shader fragment;
    uint8_t variant_sha[32];
    uint32_t fragment_ent, first_word, stride_words, count;
    uint32_t prefix_ent, prefix_byte, prefix_mask;
};
struct rp_tess_layout {
    nvn_gpu_layout_ent ent[RP_PROG_ENT_MAX];
    uint8_t dtt[RP_PROG_ENT_MAX], dcls[RP_PROG_ENT_MAX], difmt[RP_PROG_ENT_MAX];
};
enum rp_draw_layout_kind {
    RP_DRAW_LAYOUT_MIRROR,
    RP_DRAW_LAYOUT_CBUF,
    RP_DRAW_LAYOUT_VIEW,
    RP_DRAW_LAYOUT_UBOA,
    RP_DRAW_LAYOUT_KINDS
};
#ifdef S2A_TEST_DRAW_LAYOUT
enum { RP_TEST_HISTORY_VISIT = RP_DRAW_LAYOUT_KINDS, RP_TEST_RELEASE_VISIT, RP_TEST_VISIT_KINDS };
#endif
struct rp_draw_ent_mask { uint64_t word[2]; };
_Static_assert(RP_PROG_ENT_MAX == 128, "draw layout mask covers exactly one stage");
struct rp_draw_layout {
    struct rp_draw_ent_mask stage[RP_PROG_STAGES][RP_DRAW_LAYOUT_KINDS];
    uint8_t writes_storage, pre_raster_image_or_global_write, drv0_stages;
};
struct rp_prog {
    nvn_gpu_shader sh[RP_PROG_STAGES];                        // 0 顶点 1 片元 2 几何 3 细分控制 4 细分求值
    nvn_gpu_layout_ent ent[RP_PROG_INLINE_STAGES][RP_PROG_ENT_MAX];  // 与交给后端装载的布局同一份：核心按 src_kind / src_reg 逐项绑定
    uint8_t dtt[RP_PROG_INLINE_STAGES][RP_PROG_ENT_MAX];             // 声明目标 + 1；0 = 未知，沿用登记视图
    uint8_t dcls[RP_PROG_INLINE_STAGES][RP_PROG_ENT_MAX];            // 0 float，1 uint，2 sint，3 depth 比较
    uint8_t difmt[RP_PROG_INLINE_STAGES][RP_PROG_ENT_MAX];           // 存储图像声明的 SPIR-V Image Format（0 = Unknown；计算阶段与图形阶段的 imageBuffer 填，见 nvk_shader.c sampled_decl）
    uint8_t sampler_unused[RP_PROG_INLINE_STAGES][RP_PROG_ENT_MAX];   // 已从 SPIR-V 证明该组合描述符不读取采样器
    struct rp_tess_layout *tess;   // 仅有 TCS/TES 的程序持有两阶段的绑定表
    const struct rp_draw_layout *draw_layout;   // 与程序同寿命；NULL 表示来源仅提供绑定表
    uint32_t nent[RP_PROG_STAGES];
    uint32_t support_bytes;                                   // NVN_RB_SUPPORT 那一项的缓冲长度
    uint32_t attr_mask;                                       // 顶点着色器实际读的属性位
    uint32_t color_out_mask;                                  // 片元着色器写了哪些输出分量：每个颜色目标 4 位（RGBA）。没有片元阶段 / 不知道 = 全 1
    const uint8_t *c1[RP_PROG_STAGES];                         // NVN_RB_C1：着色器自带的整段常量，着色器可读到末尾（同 iOS c1_store）
    uint32_t c1_len[RP_PROG_STAGES];                           // 源长度至少 0x100，存储与绑定长度向上补齐到 16 字节，填充为 0
    uint32_t spill_bytes;                                    // 计算：每个线程组的共享内存溢出长度（NVN_RB_SPILL），0 = 没有
    uint32_t nusrc;                                          // usrc 中有效的句柄来源数
    uint8_t c1_ok;                                           // 位 i = 阶段 i 有自带常量
    // 最终模块的存储副作用。两位均未设置表示未证明。
    uint8_t fu_readonly_stages, fu_storage_stages;
    uint8_t is_compute;                                       // 计算程序：只有 sh[0] / ent[0]，绑定取 NVN 阶段 5 的状态
    uint8_t binst_unread;                                     // 位 i = 阶段 i 已证不读 c0 + 0x644（编译器 c0Reads）：间接绘制不用把 GPU 侧的 base instance 拷进它的驱动段。0 = 读或未知（照旧拷）
    uint8_t z_raw;                                            // 顶点出口 z 原样（不随深度模式改写，出包预编库的程序）：near = -w 时管线设裁剪深度 [-1, 1]
    uint8_t lib_sourced;                                      // 来自出包预编库（libpack）。绑定核对发现声明与实际绑定不符时，rp_shader_lib_reject 据此走现编回退
    uint8_t lib_bad;                                          // 这份程序身份已按绑定核对拒收：解析路径（含事实复用 / 结果合并）绕过它，下次取现编版
    uint8_t adv_blend;                                        // 片元自算颜色目标 0 的高级混合（布局里有 NVN_RB_FBC 目标快照）：管线对目标 0 不再混合（rp_draw.c）
    uint8_t layer_out;                                        // 顶点 / 几何阶段写渲染目标层号（BuiltIn Layer）：这笔按分层通道画，图元按层号落到附件对应层（iOS nvn_mtl.m layer_out → renderTargetArrayLength）
    struct rp_usrc usrc[RP_PROG_USRC_MAX];    // NVN_RB_TEXU / TBUFU 项的句柄来源（布局项 src_reg2 指向这里）
    // 内容身份：S2AI1 v3 规范输入的 SHA-256，也就是来源缓存（g_progs）的键。管线配方与跨会话预热清单
    // 用它跨会话定位「同一份程序」；全 0 = 没有身份（失败项 / 还没算出来），这种程序不进任何清单。
    uint8_t identity[32];
    // 预热清单里代表这组着色器句柄的身份：后端按内容共用句柄，许多身份（只差绑定事实）共用同一组句柄、建出来是同一条管线，
    // 清单只记第一个发布的那个；全 0 = 就用 identity（没有可代表的：还没发布 / 失败项 / 单测替身）。
    uint8_t warm_identity[32];
    const struct rp_cold_proof *cold;
};
static inline const nvn_gpu_layout_ent *rp_prog_ent(const struct rp_prog *p, unsigned st) {
    return st < RP_PROG_INLINE_STAGES ? p->ent[st] : p->tess[st - RP_PROG_INLINE_STAGES].ent;
}
static inline const uint8_t *rp_prog_dtt(const struct rp_prog *p, unsigned st) {
    return st < RP_PROG_INLINE_STAGES ? p->dtt[st] : p->tess[st - RP_PROG_INLINE_STAGES].dtt;
}
static inline const uint8_t *rp_prog_dcls(const struct rp_prog *p, unsigned st) {
    return st < RP_PROG_INLINE_STAGES ? p->dcls[st] : p->tess[st - RP_PROG_INLINE_STAGES].dcls;
}
static inline const uint8_t *rp_prog_difmt(const struct rp_prog *p, unsigned st) {
    return st < RP_PROG_INLINE_STAGES ? p->difmt[st] : p->tess[st - RP_PROG_INLINE_STAGES].difmt;
}
// Compute the index before a program can be borrowed by the replay thread.
static inline void rp_prog_index_draw_layout(struct rp_prog *p, struct rp_draw_layout *layout) {
    *layout = (struct rp_draw_layout){0};
    for (unsigned st = 0; st < RP_PROG_STAGES; st++) {
        for (unsigned i = 0; i < p->nent[st] && i < RP_PROG_ENT_MAX; i++) {
            enum rp_draw_layout_kind kind;
            const nvn_gpu_layout_ent *e = &rp_prog_ent(p, st)[i];
            if (e->src_kind == NVN_RB_DRV0) layout->drv0_stages |= 1u << st;
            if (e->access & NVN_GPU_ACC_W) {
                switch (e->src_kind) {
                    case NVN_RB_IMG: case NVN_RB_IMGU: case NVN_RB_IMGA: case NVN_RB_GMEM:
                        if (st != NVN_GPU_SH_FS) layout->pre_raster_image_or_global_write = 1;
                        layout->writes_storage = 1;
                        break;
                    case NVN_RB_SBUFP:
                        layout->writes_storage = 1;
                        break;
                }
            }
            switch (e->src_kind) {
                case NVN_RB_SBUFP: case NVN_RB_UBOP:
                    kind = RP_DRAW_LAYOUT_MIRROR; break;
                case NVN_RB_CBUF:
                    kind = RP_DRAW_LAYOUT_CBUF; break;
                case NVN_RB_UBOA:
                    kind = RP_DRAW_LAYOUT_UBOA; break;
                case NVN_RB_TBUF: case NVN_RB_FBC: case NVN_RB_TEXU:
                case NVN_RB_TEXP: case NVN_RB_SAMPP: case NVN_RB_IMG: case NVN_RB_TEX:
                    kind = RP_DRAW_LAYOUT_VIEW; break;
                default: continue;
            }
            layout->stage[st][kind].word[i / 64] |= UINT64_C(1) << (i % 64);
        }
    }
    p->draw_layout = layout;
}
static inline struct rp_draw_ent_mask rp_prog_draw_mask(const struct rp_prog *p, unsigned st,
                                                       enum rp_draw_layout_kind kind) {
    if (p->draw_layout) return p->draw_layout->stage[st][kind];
    // Legacy providers and isolated fixtures can still supply only the ordered binding table.
    unsigned n = p->nent[st];
    uint64_t lo = n >= 64 ? UINT64_MAX : (UINT64_C(1) << n) - 1;
    uint64_t hi = n >= 128 ? UINT64_MAX : n > 64 ? (UINT64_C(1) << (n - 64)) - 1 : 0;
    return (struct rp_draw_ent_mask){{lo, hi}};
}
static inline unsigned rp_draw_ent_pop(struct rp_draw_ent_mask *mask) {
    unsigned w = !mask->word[0];
    uint64_t bits = mask->word[w];
    mask->word[w] = bits & (bits - 1);
    return w * 64 + (unsigned)__builtin_ctzll(bits);
}
struct rp_shader_req {
    uint32_t prim;              // NVNdrawPrimitive
    int rt_count;               // 当前颜色目标个数
    uint32_t rt_format[8];      // 各颜色目标的 NVN 格式（视图改了格式的取视图的）；0 = 空槽
};
// 当前绘制生效的图形阶段（bit = NVN 阶段 0..4）与各阶段的着色器键。核心按「程序实际有哪些阶段」
// 窄化后的结果（同 iOS bind_stages：VS/FS 不能被关，GS/TCS/TES 程序没有就解绑）；着色器来源只消费这份结果。
uint32_t rp_shader_graphics_stages(void);
int rp_shader_stage_key(unsigned st, uint8_t key[8]);   // 1 = 该阶段已绑定且有键；0 = 没绑定 / 键缺失
// 取当前回放状态（rp_S）下这笔绘制的程序。0 = 得到；-1 = 取不到（已记账）。线程：[提交]。
int rp_shader_resolve(const struct rp_shader_req *q, const struct rp_prog **out);
// 取当前回放状态下计算阶段（NVN 阶段 5）绑着的程序。返回值同上。
int rp_shader_resolve_compute(const struct rp_prog **out);
uint64_t rp_shader_compiled_programs(void);   // 前台解析取得的设备现编程序；每份程序一笔
// 程序的内容身份（见 struct rp_prog.identity）。1 = 有；0 = 没有（p 为空 / 失败项 / 计算旧路径没记）。
// 线程：[任意]（只读，不加锁）。生命周期：p 有效期间有效。
int rp_shader_prog_identity(const struct rp_prog *p, uint8_t out[32]);
// 按内容身份取已发布到来源缓存的程序：1 = 有；0 = 还没发布 / 这份身份不在本局。
// 给预热后台线程按管线配方找程序用（建管线要拿程序阶段的着色器句柄）。
// 线程：[后台]。生命周期：借用指针，到会话收尾（rp_shader_reset）前有效：取到之后不允许再等编译。
int rp_shader_prog_by_identity(const uint8_t identity[32], const struct rp_prog **out);

// 程序借用：后台消费者（管线预热、预取）从 rp_shader_prog_by_identity 拿到 rp_prog* 之后，整段使用期间
// 必须持有借用。收尾（rp_shader_reset）与预热静默判据都等借用归零才允许释放程序记录：代际判断只能决定
// 「迟到结果还能不能安装」，不能证明对象仍存活。
//   1 = 借到（*out 有效，跨线程只读）；0 = 这个身份还没发布；-1 = 会话已停 / 参数问题。
int rp_shader_prog_borrow(const uint8_t identity[32], const struct rp_prog **out);
void rp_shader_prog_return(const uint8_t identity[32]);
int  rp_shader_prog_borrowed(void);   // 当前未归还的借用数（静默 / 收尾判据）
// 绑定核对（声明 vs 实际绑定）在绘制 / 派发时失败：这份程序若是出库版（lib_sourced），把它的身份标记
// 为「不再取出包库、不再按已发布项 / 别名命中」——调用方再调一次 resolve 即得现编版（同一笔换程序重新绑定）。
//   1 = 已标记，值得重取；0 = 不是出库版（没有可退的替代，照旧具名跳过）。线程：[提交]。
int rp_shader_lib_reject(const struct rp_prog *p);
void rp_shader_reset(void);     // 会话收尾：放掉全部着色器
// 游戏常量缓冲里的贴图句柄指向没登记的号、按默认描述符给了编译事实的次数（信息计数，不是未接；会话收尾清零）。#1594 片 4
uint64_t rp_shader_ubo_default_fact_count(void);
