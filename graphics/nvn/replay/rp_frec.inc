// 帧录（鸿蒙 / 安卓 Vulkan 回放核；rp_entry.c 末尾包含，同苹果端 nvn_frame_rec.inc 包含进 nvn_mtl.m）：真机录一帧，离线在 Linux 容器（lavapipe）里回放，
//   画面问题的定位不用一步一局占设备。设计见维护者笔记「画面线_帧录放_设计_1129」。
// 开：debug-env DEBUG_S2A_NVK_FREC=1（缺省关：nvn_frec_on 恒 0，前端每次出图 / 提交只多一次读开关）。
// 触发：上屏线程每 30 次出图看一次缓存目录（nvn_plat_dir CACHE，鸿蒙 states/<程序号>/nvk-cache）有没有 frec-trigger 文件，有就删掉它：
//   下一次出图（K）记下「帧开头」的状态并开始收提交，再下一次出图（K+1）落盘到 <缓存目录>/frec/f<K+1 的帧号>/：
//   state.bin   帧开头的回放核状态（12-05 起在这一帧第 1 次提交进回放核时存；之前在上屏 K 时存，K 到这次提交之间游戏新登记的贴图 / 采样器号丢了，
//               f5611 回放用着旧登记、整屏粉红）：池表、全局开关、登记表（rp_res_frec_save）、rp_S / rp_R、GPU 地址表（nvn_gva_snapshot）
//   front.bin   前端快照（hle_snap_save：描述符池基址表等，回放宿主按格式读前段）
//   subs.bin    K 到 K+1 之间每次提交：队列对象地址 + 命令句柄数组；出图贴图对象地址、间隔、裁剪框
//   mem.bin     游戏地址窗口（s2a_window_get）里可读、非全 0 的页，存的是这一帧第一次提交进回放核那一刻的内容（GPU 这一帧读到的就是它）。
//               12-05 之前存的是上屏落盘时（帧末）的内容：提交之后游戏线程已在写下一帧，帧末的常量 / 顶点不是这一帧用的（f5521 回放第 17 笔起分叉）
//   memd.bin    同一帧第 2 次起每次提交前，与上一次相比变了的页 {提交序号, 0, 地址, 长度, 内容}*：回放在对应那次提交前写回
//   gpu_tex.bin 录制开始时内容只在 GPU 上的贴图（渲染目标、GPU 写过的图）逐级逐层的线性内容：{贴图对象副本 tex_t, 级, 层, 字节, 内容}*。
//               存对象副本、不存对象地址：有的贴图对象在宿主堆上（不在游戏窗口里），回放进程里那个地址没恢复（11-30 play13：序号读成 0）
//               这些不在游戏内存里，回放进程里它们从空白开始（11-30 play7–11：第 1 遍场景纯红、三遍不一致）；回放每遍前逐条直接传进后端存储、归 GPU（rp_res_frec_tex_put），不经游戏内存：
//               它们大量同址（临时渲染目标堆），经游戏内存会互相盖掉（12-04 f6001 回放 3D 场景整片横条噪点，见 rp_res.c）
//   vpool.bin   虚拟池的地址段与页表（hle_nvn.c s2a_hle_vpool_save，同苹果端 nvn_frame_rec.inc）：回放在登记池之前同址重建（s2a_hle_vpool_load）。
//               没有它时虚拟池里的贴图（稀疏贴图）存储在回放进程里是虚拟池区的空保留（11-30 play14：序号 120458 存储 0x1980550000 在虚拟池区）
//   segs.bin    窗口里可读的映射段 {地址, 长度}（不带内容）：mem.bin 不存全 0 页，回放先把这些段整段映成全 0 可读写，再放 mem.bin 的内容；
//               只放 mem.bin 时全 0 页在回放进程里是窗口保留区（不可访问），一读就段错误（11-29 设备上帧回放 play6：CPU 解贴图读到 0x32f646e000）
//   shadow.bin  命令影子块（s2a_hle_cmdshadow_list，宿主堆上、按原地址）
//   progkeys.bin 前端的程序键表与按序号的程序快照表（s2a_hle_pk_save，同苹果端 nvn_frame_rec.inc）：命令流里的绑定程序只有序号，回放靠它取程序与各阶段键
//   env.tsv     录时进程环境里 DEBUG_S2A_* / S2A_* 的变量（开关与路径原值；回放宿主照设开关，路径换成宿主上的）
//   manifest.tsv 帧号、窗口基址 / 大小、各文件字节数、库翻译链号
//   gpu_end.bin 这一帧里被 GPU 写过的贴图存储，帧末的第 0 级逐层线性内容 + 写序：{贴图对象副本 tex_t, 写序第几张, 层, 首写笔数, 末写笔数, 字节, 内容}*。
//               回放第 0 遍帧末同一批存储读回比，按录制写序打出第一张分叉的（play_end_cmp）：画面错时定是本帧第几张图开始不一样
//   rec.ppm     这一帧真机上屏的画面（出图贴图整张读回，P6，与回放出图 play_<遍>.ppm 同一口径）：回放每遍出图在裁剪框内与它比（play_vs_rec），对不上报红
// 不用 open_memstream：鸿蒙 libc 上写和关都回 EBADF（11-29 真机）。帧开头状态与提交记录直接写进缓存目录 frec/pending-*.bin，落盘时改名进录像目录。
// 范围（第一版）：不存 GPU 私有贴图内容与程序结果（第二步再加）；录像是游戏数据，只留本机，不进仓库、不外发。
#include <dirent.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>   // 帧录：新录前报盘上剩余空间
void s2a_window_get(uint64_t *base, uint64_t *size) __attribute__((weak));
int s2a_hle_cmdshadow_list(void (*cb)(void *ctx, const void *mem, size_t size), void *ctx) __attribute__((weak));
int nvn_gva_snapshot(uint64_t *out, int cap) __attribute__((weak));
int hle_snap_save(FILE *f) __attribute__((weak));
int s2a_hle_vpool_save(FILE *f) __attribute__((weak)); int s2a_hle_vpool_load(FILE *f) __attribute__((weak)); int s2a_hle_vpool_alias_replay(void) __attribute__((weak));
uint64_t nvn_gpu_ts_total_ns(uint64_t *pre) __attribute__((weak));   // 后端：GPU 时间戳累计（开 nvk_gputime 才有；没链 / 没开 = 不报）   // hle_nvn.c：虚拟池地址段与页表
int s2a_vp_arena_has(const void *p, uint64_t n) __attribute__((weak));   // runtime 命令记录区：虚拟池区归属（runtime/src/cmd_arena_cut.inc）
int s2a_hle_pk_save(FILE *f) __attribute__((weak));
void rp_read_texels_lock_held(int held);   // rp_read_texels.inc：调用方已持提交锁时读回不再拿锁
void rp_tm_reset(void);   // rp_draw.c：逐笔分时计时（帧回放没有上屏，不开就一直不计）
extern int rp_draw_same_force;   // rp_draw_same.inc：帧回放逐遍交替「沿用上一笔」
extern uint64_t rp_draw_resid_ns[11], rp_draw_resid_n[11];   // rp_draw.c：rp_draw 出口余量按最后到达的那一步归账
void rp_draw_same_stats(uint64_t took[5], uint64_t same[5], uint64_t *draws);
int rp_res_frec_save(FILE *f) __attribute__((weak));
int rp_res_frec_load(FILE *f);
#include "../../../android/native/direct/compile_request.h"   // struct s2a_direct_compile_context
int s2a_direct_provider_compile_context(struct s2a_direct_compile_context *out) __attribute__((weak));
int s2a_source_export(int (*cb)(void *ctx, const uint8_t key[8], uint32_t array_index, const uint8_t *code, uint32_t code_bytes,
                                const uint8_t *control, uint32_t control_bytes), void *ctx) __attribute__((weak));

enum { FREC_MAGIC = 0x31435246u /* "FRC1" */, FREC_POOL = 1, FREC_GLOB = 2, FREC_RES = 3, FREC_RPS = 4, FREC_GVA = 5, FREC_END = 0xff };
static int g_frec_on = -1;
static int g_frec_phase;               // 0 = 没在录；1 = 收这一帧的提交（K 之后）
static uint64_t g_frec_presents;
static char g_frec_root[1000];          // <缓存目录>/frec
static FILE *g_frec_subs_f; static uint32_t g_frec_nsub; static uint64_t g_frec_state_n;
// 本帧用到的程序身份（去重）：回放进程按身份从跨局缓存 / 出包库取同一份结果；录完拉这些身份对应的文件
enum { FREC_PROG_MAX = 16384 };
static struct { uint8_t id[32]; uint8_t compute, lib; } *g_frec_prog; static uint32_t g_frec_nprog; static pthread_mutex_t g_frec_prog_mu = PTHREAD_MUTEX_INITIALIZER;

int nvn_frec_on(void) { if (g_frec_on < 0) g_frec_on = nvn_plat_flag("nvk_frec", 0) != 0; return g_frec_on; }
void nvn_frec_submit(const uint64_t *h, int n) { (void)h; (void)n; }   // 提交在回放核入口记（rp_frec_note_submit 带队列对象），前端这一路不用

static int frec_w(FILE *f, const void *p, size_t n) { return fwrite(p, 1, n, f) == n ? 0 : -1; }
static int frec_sec(FILE *f, uint32_t tag, const void *p, uint64_t n) { return frec_w(f, &tag, 4) | frec_w(f, &n, 8) | (n ? frec_w(f, p, (size_t)n) : 0); }

// 帧开头的状态：K 那次出图时（持提交锁，帧内提交还没开始）存进内存流
static void frec_fail(const char *what) { char m[200]; snprintf(m, sizeof m, "帧录：%s 失败（errno %d %s）", what, errno, strerror(errno)); nvn_plat_log(NVN_PLAT_LOG_RED, "frec", m); }
static int frec_state_capture(void) {
    char path[1100]; snprintf(path, sizeof path, "%s/pending-state.bin", g_frec_root);
    errno = 0; FILE *f = fopen(path, "wb"); if (!f) { frec_fail("帧开头状态 打开 pending-state.bin"); return -1; }
    uint32_t mg = FREC_MAGIC; int e = frec_w(f, &mg, 4);
    pthread_mutex_lock(&g_mu);
    e |= frec_sec(f, FREC_POOL, g_pool, (uint64_t)g_npool * sizeof g_pool[0]);
    pthread_mutex_unlock(&g_mu);
    if (e) { frec_fail("池表"); fclose(f); return -1; }
    { int64_t gl[5] = {g_depth_zero, g_origin_ll, g_present_ll, (int64_t)g_frame, 0}; e |= frec_sec(f, FREC_GLOB, gl, sizeof gl); }
    if (rp_res_frec_save) {   // 段长先占位，写完回填
        uint32_t tag = FREC_RES; uint64_t len = 0; e |= frec_w(f, &tag, 4); long at = ftell(f); e |= frec_w(f, &len, 8);
        int r = rp_res_frec_save(f); long end = ftell(f);
        if (r || at < 0 || end < 0) { frec_fail("登记表 rp_res_frec_save"); e = -1; }
        else { len = (uint64_t)(end - at - 8); e |= fseek(f, at, SEEK_SET) | frec_w(f, &len, 8) | fseek(f, end, SEEK_SET); }
    }
    { uint64_t sz[2] = {sizeof rp_S, sizeof rp_R}; e |= frec_w(f, &(uint32_t){FREC_RPS}, 4) | frec_w(f, &(uint64_t){16 + sizeof rp_S + sizeof rp_R}, 8) | frec_w(f, sz, 16) | frec_w(f, &rp_S, sizeof rp_S) | frec_w(f, &rp_R, sizeof rp_R); }
    if (nvn_gva_snapshot) {
        int cap = 1 << 16; uint64_t *t = malloc((size_t)cap * 24);
        int n = t ? nvn_gva_snapshot(t, cap) : 0;
        e |= frec_sec(f, FREC_GVA, t, (uint64_t)n * 24); free(t);
    }
    e |= frec_sec(f, FREC_END, NULL, 0);
    long sz = ftell(f); g_frec_state_n = sz > 0 ? (uint64_t)sz : 0;
    if (fclose(f)) { frec_fail("帧开头状态 fclose"); e = -1; }
    else if (e) frec_fail("帧开头状态（某一段写不进内存流）");
    return e;
}

// 取程序出口（android/native/gfx_plat/nvk_shader.c rp_shader_resolve / _compute）在录这一帧时调
void rp_frec_note_prog(const uint8_t identity[32], int compute, int lib_sourced) {
    if (g_frec_phase != 1 || !identity) return;
    pthread_mutex_lock(&g_frec_prog_mu);
    if (!g_frec_prog) g_frec_prog = calloc(FREC_PROG_MAX, sizeof *g_frec_prog);
    int dup = !g_frec_prog;
    for (uint32_t i = 0; i < g_frec_nprog && !dup; i++) if (!memcmp(g_frec_prog[i].id, identity, 32)) dup = 1;   // 一帧几百个程序，线性查够用
    if (!dup && g_frec_nprog < FREC_PROG_MAX) { memcpy(g_frec_prog[g_frec_nprog].id, identity, 32); g_frec_prog[g_frec_nprog].compute = (uint8_t)compute; g_frec_prog[g_frec_nprog].lib = (uint8_t)lib_sourced; g_frec_nprog++; }
    pthread_mutex_unlock(&g_frec_prog_mu);
}
struct frec_src { FILE *f; int e; uint64_t bytes; };
static int frec_src_cb(void *ctx, const uint8_t key[8], uint32_t ai, const uint8_t *code, uint32_t cb, const uint8_t *ctl, uint32_t clb) {
    struct frec_src *s = ctx;
    s->e |= frec_w(s->f, key, 8) | frec_w(s->f, &ai, 4) | frec_w(s->f, &cb, 4) | frec_w(s->f, &clb, 4) | frec_w(s->f, code, cb) | frec_w(s->f, ctl, clb);
    s->bytes += cb + clb; return s->e;
}

static void frec_mem_at_submit(uint32_t sub);   // 下面：游戏内存按提交那一刻存
static int g_frec_state_e = -1; static uint64_t g_frec_reg0;   // 帧开头状态（第 1 次提交时存）成没成；上屏 K 时的登记变化计数
// 回放核提交入口（rp_exec.c nvn_be_submit）在收提交时调：队列对象地址 + 句柄数组
void rp_frec_note_submit(void *q, const uint64_t *h, int n) {
    if (g_frec_phase != 1 || !g_frec_subs_f || n < 0) return;
    frec_mem_at_submit(g_frec_nsub);   // 游戏内存按这一次提交那一刻存（GPU 这次读到的就是它）
    uint64_t qa = (uint64_t)(uintptr_t)q; uint32_t nn = (uint32_t)n;
    if (frec_w(g_frec_subs_f, &qa, 8) | frec_w(g_frec_subs_f, &nn, 4) | (n ? frec_w(g_frec_subs_f, h, (size_t)n * 8) : 0)) { g_frec_phase = 0; frec_fail("提交记录写盘"); return; }
    g_frec_nsub++;
}

// 读回路径失败时只具名记账、不动输出：按这些名字的计数前后差认失败
static uint64_t frec_rt_fail_count(void) {
    static const char *const be[] = {"read_texels", "read_texels_bad_args", "read_texels_bad_region", "read_texels_bad_stride", "read_texels_gpu_format", "read_texels_gpu_no_storage",
                                     "read_texels_gpu_no_submit_lock", "read_texels_gpu_target", "read_texels_gpu_unaligned", "read_texels_gpu_wait", "read_texels_inside_submit"};
    uint64_t n = nvn_unimpl_count("fmt", "read_texels_unknown_format") + nvn_unimpl_count("limit", "read_texels_gpu_staging") + nvn_unimpl_count("limit", "read_texels_alloc");
    for (size_t i = 0; i < sizeof be / sizeof *be; i++) n += nvn_unimpl_count("be", be[i]);
    return n;
}
// 出图贴图整张读回（每像素 4 字节，行距 宽 × 4）：录制画面 rec.ppm 与回放出图 play_<遍>.ppm 同一口径，逐像素可比。调用方 free；读不回返回 NULL、*why 写原因
static uint8_t *frec_present_px(const tex_t *t, const char **why) {
    int bw = 1, bh = 1; const int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (bpb != 4 || bw != 1 || bh != 1 || !t->d.width || !t->d.height) { *why = "出图格式不是每像素 4 字节，本版不会存"; return NULL; }
    const size_t row = (size_t)t->d.width * 4; uint8_t *px = calloc(row, t->d.height);
    if (!px) { *why = "读回缓冲分配不了"; return NULL; }
    NVNcopyRegion r = {0, 0, 0, (int)t->d.width, (int)t->d.height, 1};
    const uint64_t f0 = frec_rt_fail_count();
    nvn_be_read_texels_linear_gpu(1); nvn_be_read_texels(t, 0, 0, &r, px, row, row * t->d.height); nvn_be_read_texels_linear_gpu(0);
    if (frec_rt_fail_count() != f0) { free(px); *why = "读回路径拒"; return NULL; }
    return px;
}
// px（每像素 4 字节）的前 3 字节写成 P6；sum 非空时累加三通道和（平均亮度）
static int frec_ppm(const char *path, const uint8_t *px, uint32_t w, uint32_t h, uint64_t *sum) {
    FILE *o = fopen(path, "wb"); if (!o) return -1;
    int e = fprintf(o, "P6\n%u %u\n255\n", w, h) < 0;
    for (size_t i = 0; i < (size_t)w * h * 4; i += 4) { e |= frec_w(o, px + i, 3); if (sum) *sum += px[i] + px[i + 1] + px[i + 2]; }
    if (fclose(o)) e = 1;
    return e ? -1 : 0;
}
struct frec_gt { FILE *f; int e; uint32_t n, bad; uint64_t bytes; };
// 帧末：本帧被 GPU 写过的存储，第 0 级各层（三维一条装整级各片）读回存 gpu_end.bin，带写序
static void frec_gpuend_cb(void *ctx, const tex_t *t, uint32_t wev, uint64_t fw, uint64_t lw) {
    struct frec_gt *g = ctx; int bw = 1, bh = 1; const int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    const int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    const uint32_t layers = is3d ? 1 : (t->L.layers ? t->L.layers : 1), lw0 = t->d.width ? t->d.width : 1, lh0 = rp_tex_height(t) ? rp_tex_height(t) : 1, ld = is3d ? (t->d.depth ? t->d.depth : 1) : 1;
    if (!bpb || t->d.samples > 1) { g->bad++; return; }
    const uint64_t row = (uint64_t)((lw0 + (uint32_t)bw - 1) / (uint32_t)bw) * (uint64_t)bpb, img = row * ((lh0 + (uint32_t)bh - 1) / (uint32_t)bh), n = img * ld;
    uint8_t *buf = malloc((size_t)n); if (!buf) { g->e = -1; return; }
    for (uint32_t ly = 0; ly < layers; ly++) {
        NVNcopyRegion r = {0, 0, 0, (int)lw0, (int)lh0, (int)ld};
        const uint64_t f0 = frec_rt_fail_count();
        nvn_be_read_texels(t, 0, ly, &r, buf, (size_t)row, (size_t)img);
        if (frec_rt_fail_count() != f0) { g->bad++; break; }
        g->e |= frec_w(g->f, t, sizeof *t) | frec_w(g->f, &wev, 4) | frec_w(g->f, &ly, 4) | frec_w(g->f, &fw, 8) | frec_w(g->f, &lw, 8) | frec_w(g->f, &n, 8) | frec_w(g->f, buf, (size_t)n);
        g->bytes += n;
    }
    free(buf); g->n++;
}
static void frec_gputex_bad(const tex_t *t, const char *why) {   // 读不回的逐份打一行：格式 / 尺寸 / 目标 / 采样 / 原因（回放时它从空白开始，三遍对不上时先看它是不是本帧先读的）
    char m[220]; snprintf(m, sizeof m, "【红】帧录：只在 GPU 上的贴图读不回：序号 %llu 格式 %#x %ux%ux%u 层 %u 级 %u 目标 %d 采样 %u 标志 %#x（%s）", (unsigned long long)t->serial, (unsigned)t->d.format,
                          t->d.width, rp_tex_height(t), t->d.depth, t->L.layers, t->d.levels, t->d.target, t->d.samples, (unsigned)t->d.flags, why);
    nvn_plat_log(NVN_PLAT_LOG_RED, "frec", m);
}
static void frec_gputex_cb(void *ctx, const tex_t *t) {
    struct frec_gt *g = ctx; int bw = 1, bh = 1; const int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    const int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    const uint32_t levels = t->d.levels ? t->d.levels : 1, layers = is3d ? 1 : (t->L.layers ? t->L.layers : 1);
    if (!bpb) { g->bad++; frec_gputex_bad(t, "格式块字节未知"); return; }
    for (uint32_t lv = 0; lv < levels; lv++) for (uint32_t ly = 0; ly < layers; ly++) {
        const uint32_t lw = t->d.width >> lv ? t->d.width >> lv : 1, lh = rp_tex_height(t) >> lv ? rp_tex_height(t) >> lv : 1, ld = is3d ? (t->d.depth >> lv ? t->d.depth >> lv : 1) : 1;
        const uint64_t row = (uint64_t)((lw + (uint32_t)bw - 1) / (uint32_t)bw) * (uint64_t)bpb, img = row * ((lh + (uint32_t)bh - 1) / (uint32_t)bh), n = img * ld;
        uint8_t *buf = malloc((size_t)n); if (!buf) { g->e = -1; return; }
        NVNcopyRegion r = {0, 0, 0, (int)lw, (int)lh, (int)ld};
        const uint64_t f0 = frec_rt_fail_count();
        nvn_be_read_texels(t, lv, ly, &r, buf, (size_t)row, (size_t)img);
        if (frec_rt_fail_count() != f0) { free(buf); g->bad++; frec_gputex_bad(t, t->d.samples > 1 ? "多重采样" : "读回路径拒（稀疏 / 缓冲贴图 / 不支持读回的格式 / 目标）"); return; }   // 这份读不回：整份不存（回放时它照旧从空白开始，PLAY 读数里能看到这条）
        g->e |= frec_w(g->f, t, sizeof *t) | frec_w(g->f, &lv, 4) | frec_w(g->f, &ly, 4) | frec_w(g->f, &n, 8) | frec_w(g->f, buf, (size_t)n);
        g->bytes += n; free(buf);
    }
    g->n++;
}
// 新录一帧之前把 frec/ 下旧的帧目录（f<帧号>）整个删掉：一份录像约 2.5 GB（游戏内存 + 只在 GPU 上的贴图），沙箱里外面的 shell 删不了，
//   只能由录的进程自己删；只留最新一份。返回删掉的字节
static uint64_t frec_rm_tree(const char *p) {
    struct stat st; if (lstat(p, &st)) return 0;
    if (!S_ISDIR(st.st_mode)) { const uint64_t n = (uint64_t)st.st_size; return unlink(p) ? 0 : n; }
    uint64_t n = 0; DIR *d = opendir(p); if (!d) return 0;
    struct dirent *e; char c[1300];
    while ((e = readdir(d))) { if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue; snprintf(c, sizeof c, "%s/%s", p, e->d_name); n += frec_rm_tree(c); }
    closedir(d); rmdir(p); return n;
}
static void frec_prune(const char *root) {
    DIR *d = opendir(root); if (!d) return;
    struct dirent *e; char c[1300]; uint64_t freed = 0; unsigned nd = 0;
    while ((e = readdir(d))) if (e->d_name[0] == 'f' && e->d_name[1] >= '0' && e->d_name[1] <= '9') { snprintf(c, sizeof c, "%s/%s", root, e->d_name); freed += frec_rm_tree(c); nd++; }
    closedir(d);
    struct statvfs vs; const uint64_t avail = statvfs(root, &vs) ? 0 : (uint64_t)vs.f_bavail * vs.f_frsize;
    char m[200]; snprintf(m, sizeof m, "%s帧录：删掉旧录像 %u 份 %llu MB；盘上剩 %llu GB%s", avail && avail < (4ull << 30) ? "【红】" : "", nd, (unsigned long long)(freed >> 20),
                          (unsigned long long)(avail >> 30), avail && avail < (4ull << 30) ? "（不到 4 GB，一份录像约 2.5 GB，可能录不完）" : "");
    nvn_plat_log(avail && avail < (4ull << 30) ? NVN_PLAT_LOG_RED : NVN_PLAT_LOG_INFO, "frec", m);
}
static int frec_file(const char *dir, const char *name, const void *p, size_t n) {
    char path[1200]; snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb"); if (!f) return -1;
    int e = n ? frec_w(f, p, n) : 0; if (fclose(f)) e = -1; return e;
}
// 页摘要（按 8 字节一步）：录 mem.bin 时逐页记下，之后的提交 / 落盘时再算一遍，就知道哪些页变了
static uint64_t frec_page_hash(const uint8_t *p, uint64_t pg) {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (uint64_t i = 0; i + 8 <= pg; i += 8) { uint64_t w; memcpy(&w, p + i, 8); h = (h ^ w) * 0xFF51AFD7ED558CCDull; h ^= h >> 29; }
    return h;
}
// 一组段（{起点, 长度}，页对齐）里与 hash 记的不同的页：f 非空时连续的变页合成一条 {sub, 0, 地址, 长度, 内容} 写出，并把 hash 更新成现在的；
//   f 为空只数不改（落盘时量「提交之后又改了多少」）。返回变了的页数，*bytes 累加写出的字节。单测直接调
uint64_t rp_frec_pages_delta(FILE *f, const uint64_t (*seg)[2], uint32_t nseg, uint64_t pg, uint64_t *hash, uint32_t sub, uint64_t *bytes);
uint64_t rp_frec_pages_delta(FILE *f, const uint64_t (*seg)[2], uint32_t nseg, uint64_t pg, uint64_t *hash, uint32_t sub, uint64_t *bytes) {
    uint64_t nchg = 0, hi = 0; const uint32_t zero = 0;
    for (uint32_t k = 0; k < nseg; k++) {
        uint64_t run = 0, run_n = 0;
        for (uint64_t p = seg[k][0]; p < seg[k][0] + seg[k][1]; p += pg, hi++) {
            const uint64_t h = frec_page_hash((const uint8_t *)(uintptr_t)p, pg); const int chg = h != hash[hi];   // 负对照锚点：frec-memd
            if (chg) { nchg++; if (f) { hash[hi] = h; if (!run_n) run = p; run_n += pg; } }
            if ((!chg || p + pg >= seg[k][0] + seg[k][1]) && run_n) {
                if (frec_w(f, &sub, 4) | frec_w(f, &zero, 4) | frec_w(f, &run, 8) | frec_w(f, &run_n, 8) | frec_w(f, (const void *)(uintptr_t)run, (size_t)run_n)) return UINT64_MAX;
                *bytes += run_n; run_n = 0;
            }
        }
    }
    return nchg;
}
// 回放：memd.bin 里提交序号等于 sub 的条目写回游戏内存（普通写：池的写跟踪照常记下，这次提交按变化重传）。条目按提交序号递增，读到更大的就退回去留给下一次
int rp_frec_memd_apply(FILE *f, uint32_t sub, uint64_t *bytes);
int rp_frec_memd_apply(FILE *f, uint32_t sub, uint64_t *bytes) {
    uint32_t s, pad; uint64_t a, n; static uint8_t *tmp; static uint64_t cap;
    for (;;) {
        const long at = ftell(f);
        if (fread(&s, 4, 1, f) != 1 || fread(&pad, 4, 1, f) != 1 || fread(&a, 8, 1, f) != 1 || fread(&n, 8, 1, f) != 1) return 0;   // 读完
        if (s != sub) { if (fseek(f, at, SEEK_SET)) return -1; return s < sub ? -1 : 0; }
        if (n > cap) { free(tmp); cap = n; if (!(tmp = malloc((size_t)cap))) { cap = 0; return -1; } }
        if (fread(tmp, 1, (size_t)n, f) != n) return -1;
        memcpy((void *)(uintptr_t)a, tmp, (size_t)n); *bytes += n;   // 先读进临时块再拷：写跟踪设成只读的页由用户态写触发（同 play_regions 的写回）
    }
}
// 一段内存按页写：全 0 的页不写；连续的非 0 页合成一条 {地址, 长度, 内容}。ph 非空时逐页记摘要（与写出的内容同一次读）
static int frec_mem_range(FILE *f, uint64_t a, uint64_t e, uint64_t *bytes, uint64_t *ph) {
    const uint64_t pg = (uint64_t)getpagesize(); int err = 0;
    uint64_t run = 0, run_n = 0;
    for (uint64_t p = a; p < e; p += pg) {
        const uint64_t *w = (const uint64_t *)(uintptr_t)p; int zero = 1;
        if (ph) *ph++ = frec_page_hash((const uint8_t *)(uintptr_t)p, pg);
        for (uint64_t i = 0; i < pg / 8; i++) if (w[i]) { zero = 0; break; }
        if (!zero) { if (!run_n) run = p; run_n += pg; }
        if ((zero || p + pg >= e) && run_n) {
            err |= frec_w(f, &run, 8) | frec_w(f, &run_n, 8) | frec_w(f, (const void *)(uintptr_t)run, (size_t)run_n);
            *bytes += run_n; run_n = 0;
        }
    }
    return err;
}
// 窗口里可读的映射段（/proc/self/maps）逐页存进 pending-mem.bin / pending-segs.bin，段表与逐页摘要留在内存（之后的提交、落盘按它找变了的页）
static uint64_t (*g_fm_seg)[2]; static uint32_t g_fm_nseg; static uint64_t *g_fm_hash; static uint64_t g_fm_bytes; static int g_fm_e = -1;
static int frec_mem(uint64_t wb, uint64_t ws) {
    free(g_fm_seg); free(g_fm_hash); g_fm_seg = NULL; g_fm_hash = NULL; g_fm_nseg = 0; g_fm_bytes = 0; g_fm_e = -1;
    char path[1200], spath[1200]; snprintf(path, sizeof path, "%s/pending-mem.bin", g_frec_root); snprintf(spath, sizeof spath, "%s/pending-segs.bin", g_frec_root);
    FILE *m = fopen("/proc/self/maps", "r"); if (!m) return -1;
    char line[512]; uint32_t cap = 0; uint64_t npg = 0; const uint64_t pg = (uint64_t)getpagesize();
    while (fgets(line, sizeof line, m)) {   // 先收段表、数页（之后整段写的时候不再读 maps：写盘时映射可能在变）
        unsigned long long lo, hi; char perm[8];
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perm) != 3 || perm[0] != 'r') continue;
        uint64_t a = lo > wb ? lo : wb, z = hi < wb + ws ? hi : wb + ws;
        if (a >= z) continue;
        if (g_fm_nseg == cap) { cap = cap ? 2 * cap : 1024; uint64_t (*t)[2] = realloc(g_fm_seg, (size_t)cap * sizeof *t); if (!t) { fclose(m); return -1; } g_fm_seg = t; }
        g_fm_seg[g_fm_nseg][0] = a; g_fm_seg[g_fm_nseg][1] = z - a; g_fm_nseg++; npg += (z - a + pg - 1) / pg;
    }
    fclose(m);
    if (!(g_fm_hash = malloc((size_t)(npg ? npg : 1) * 8))) return -1;
    FILE *f = fopen(path, "wb"), *sf = fopen(spath, "wb");
    if (!f || !sf) { if (f) fclose(f); if (sf) fclose(sf); return -1; }
    uint32_t mg = FREC_MAGIC; int e = frec_w(f, &mg, 4) | frec_w(sf, &mg, 4); uint64_t hi = 0;
    for (uint32_t k = 0; k < g_fm_nseg; k++) {
        e |= frec_w(sf, &g_fm_seg[k][0], 8) | frec_w(sf, &g_fm_seg[k][1], 8);
        e |= frec_mem_range(f, g_fm_seg[k][0], g_fm_seg[k][0] + g_fm_seg[k][1], &g_fm_bytes, g_fm_hash + hi); hi += (g_fm_seg[k][1] + pg - 1) / pg;
    }
    if (fclose(f)) e = -1;
    if (fclose(sf)) e = -1;
    g_fm_e = e; return e;
}
// 回放核提交入口（录这一帧时）：第 1 次提交前存整份游戏内存；第 2 次起只存与上一次相比变了的页（memd）
static void frec_mem_at_submit(uint32_t sub) {
    if (!sub) {
        // 帧开头的回放核状态（登记表、池表、GPU 地址表、rp_S / rp_R）与游戏内存同一刻存：上屏 K 之后、这次提交之前游戏还会登记 / 注销贴图与采样器
        g_frec_state_e = frec_state_capture();
        { char m[260]; snprintf(m, sizeof m, "帧录：帧开头状态在第 1 次提交前存；上屏到这次提交之间贴图 / 采样器登记变了 %llu 处（12-05 之前的录像在上屏时存，这些对不上）",
                                (unsigned long long)(rp_res_reg_changes() - g_frec_reg0)); nvn_plat_log(g_frec_state_e ? NVN_PLAT_LOG_RED : NVN_PLAT_LOG_INFO, "frec", m); }
        uint64_t wb = 0, ws = 0; if (s2a_window_get) s2a_window_get(&wb, &ws);
        if (!ws) { nvn_plat_log(NVN_PLAT_LOG_RED, "frec", "帧录：拿不到游戏窗口（s2a_window_get），mem.bin 不录"); return; }
        if (frec_mem(wb, ws)) frec_fail("游戏内存（第 1 次提交前）写盘");
        return;
    }
    if (g_fm_e || !g_fm_hash) return;
    char path[1200]; snprintf(path, sizeof path, "%s/pending-memd.bin", g_frec_root);
    FILE *f = fopen(path, sub == 1 ? "wb" : "ab"); uint64_t b = 0;
    if (!f || rp_frec_pages_delta(f, (const uint64_t (*)[2])g_fm_seg, g_fm_nseg, (uint64_t)getpagesize(), g_fm_hash, sub, &b) == UINT64_MAX) { frec_fail("游戏内存变页 pending-memd.bin 写盘"); g_fm_e = -1; }
    if (f && fclose(f)) g_fm_e = -1;
}
struct frec_sh { FILE *f; int e; uint64_t bytes; uint32_t n; };
static void frec_shadow_cb(void *ctx, const void *mem, size_t size) {
    struct frec_sh *s = ctx; uint64_t a = (uint64_t)(uintptr_t)mem, n = size;
    s->e |= frec_w(s->f, &a, 8) | frec_w(s->f, &n, 8) | frec_w(s->f, mem, size); s->bytes += size; s->n++;
}

static void frec_dump(const tex_t *t, double period, const int crop[4]) {
    const char *root = nvn_plat_dir(NVN_PLAT_DIR_CACHE);
    if (!root || !*root) { nvn_plat_log(NVN_PLAT_LOG_RED, "frec", "帧录：没有缓存目录，不录"); return; }
    char dir[1100]; snprintf(dir, sizeof dir, "%s/f%llu", g_frec_root, (unsigned long long)g_frame);
    if (mkdir(dir, 0700) && errno != EEXIST) { nvn_plat_log(NVN_PLAT_LOG_RED, "frec", "帧录：建不了录像目录"); return; }
    nvn_be_finish();   // 在途的 GPU 写回落进游戏内存 / 镜像之后再读内存
    int e = 0;
    // rec.ppm：这一帧真机上屏的画面（裁剪框在 subs.bin），回放每遍出图拿它比。存不下不算录像不完整（性能读数照样能用），回放那边按「没有录制画面」报红
    { const char *why = "写盘失败"; char path[1200]; snprintf(path, sizeof path, "%s/rec.ppm", dir);
      rp_read_texels_lock_held(1); uint8_t *px = frec_present_px(t, &why); rp_read_texels_lock_held(0);   // 这里持着提交锁（nvn_frec_present）
      if (!px || frec_ppm(path, px, t->d.width, t->d.height, NULL)) { char m[300]; snprintf(m, sizeof m, "【红】帧录：录制画面 rec.ppm 存不下（%s），回放出图无从核对", why); nvn_plat_log(NVN_PLAT_LOG_RED, "frec", m); }
      free(px); }
    // gpu_end.bin：本帧被 GPU 写过的存储帧末内容 + 写序。读不回的只计数（回放那边按「录制没有这张」不比）
    { char path[1200]; snprintf(path, sizeof path, "%s/gpu_end.bin", dir); struct frec_gt ge = {0}; ge.f = fopen(path, "wb"); uint32_t mg = FREC_MAGIC;
      if (!ge.f || frec_w(ge.f, &mg, 4)) { frec_fail("帧末贴图 打开 gpu_end.bin"); if (ge.f) fclose(ge.f); }
      else { rp_read_texels_lock_held(1); nvn_be_read_texels_linear_gpu(1);
             rp_res_frec_written_each(frec_gpuend_cb, &ge);
             nvn_be_read_texels_linear_gpu(0); rp_read_texels_lock_held(0);
             if (fclose(ge.f)) ge.e = -1;
             char m[260]; snprintf(m, sizeof m, "%s帧录：帧末贴图（本帧被 GPU 写过的）存下 %u 份 %llu MB、读不回 %u 份%s", ge.e ? "【红】" : "", ge.n - ge.bad, (unsigned long long)(ge.bytes >> 20), ge.bad, ge.e ? "，写盘失败" : "");
             nvn_plat_log(ge.e ? NVN_PLAT_LOG_RED : NVN_PLAT_LOG_INFO, "frec", m); } }
    rp_res_frec_epoch(0);
    // subs.bin：pending-subs.bin（头里的提交数回填）+ 出图信息；state.bin：pending-state.bin 改名
    { uint64_t ta = (uint64_t)(uintptr_t)t; int32_t cr[4] = {crop ? crop[0] : 0, crop ? crop[1] : 0, crop ? crop[2] : 0, crop ? crop[3] : 0};
      FILE *f = g_frec_subs_f; g_frec_subs_f = NULL;
      if (!f) e = -1;
      else { e |= frec_w(f, &ta, 8) | frec_w(f, &period, 8) | frec_w(f, cr, 16) | fseek(f, 4, SEEK_SET) | frec_w(f, &g_frec_nsub, 4); if (fclose(f)) e = -1; }
      char a[1200], b[1200]; snprintf(a, sizeof a, "%s/pending-subs.bin", g_frec_root); snprintf(b, sizeof b, "%s/subs.bin", dir); if (rename(a, b)) { frec_fail("subs.bin 改名"); e = -1; }
      snprintf(a, sizeof a, "%s/pending-state.bin", g_frec_root); snprintf(b, sizeof b, "%s/state.bin", dir); if (rename(a, b)) { frec_fail("state.bin 改名"); e = -1; }
      snprintf(a, sizeof a, "%s/pending-gputex.bin", g_frec_root); snprintf(b, sizeof b, "%s/gpu_tex.bin", dir); if (rename(a, b)) { frec_fail("gpu_tex.bin 改名"); e = -1; } }
    if (hle_snap_save) { char path[1200]; snprintf(path, sizeof path, "%s/front.bin", dir); FILE *f = fopen(path, "wb"); e |= !f || hle_snap_save(f) ? -1 : 0; if (f && fclose(f)) e = -1; }
    if (!s2a_hle_vpool_save) { frec_fail("虚拟池（前端没有 s2a_hle_vpool_save）"); e = -1; }
    else { char path[1200]; snprintf(path, sizeof path, "%s/vpool.bin", dir); FILE *f = fopen(path, "wb"); e |= !f || s2a_hle_vpool_save(f) < 0 ? -1 : 0; if (f && fclose(f)) e = -1; }
    if (!s2a_hle_pk_save) { frec_fail("程序键表（前端没有 s2a_hle_pk_save）"); e = -1; }
    else { char path[1200]; snprintf(path, sizeof path, "%s/progkeys.bin", dir); FILE *f = fopen(path, "wb"); e |= !f || s2a_hle_pk_save(f) < 0 ? -1 : 0; if (f && fclose(f)) e = -1; }
    uint64_t wb = 0, ws = 0, mem_bytes = g_fm_bytes; uint32_t nseg = g_fm_nseg; if (s2a_window_get) s2a_window_get(&wb, &ws);
    // mem.bin / segs.bin / memd.bin 在提交时已写好（frec_mem_at_submit）：改名进录像目录；再量一次「最后一次提交之后到落盘 CPU 又改了多少页」——旧做法存的正是改过的这些
    if (g_frec_state_e) { nvn_plat_log(NVN_PLAT_LOG_RED, "frec", "【红】帧录：帧开头状态（第 1 次提交时）没存成"); e = -1; }
    if (g_fm_e || !g_frec_nsub) { nvn_plat_log(NVN_PLAT_LOG_RED, "frec", g_frec_nsub ? "【红】帧录：提交时的游戏内存没存成（见上面的红行）" : "【红】帧录：这一帧没有提交，游戏内存没存"); e = -1; }
    else {
        static const char *const nm[3][2] = {{"pending-mem.bin", "mem.bin"}, {"pending-segs.bin", "segs.bin"}, {"pending-memd.bin", "memd.bin"}};
        for (int i = 0; i < 3; i++) { char a[1200], b[1200]; snprintf(a, sizeof a, "%s/%s", g_frec_root, nm[i][0]); snprintf(b, sizeof b, "%s/%s", dir, nm[i][1]);
            if (rename(a, b) && (i < 2 || errno != ENOENT)) { frec_fail(nm[i][1]); e = -1; } }
        uint64_t nb = 0; const uint64_t pg = (uint64_t)getpagesize(), nchg = rp_frec_pages_delta(NULL, (const uint64_t (*)[2])g_fm_seg, g_fm_nseg, pg, g_fm_hash, 0, &nb);
        char m[300]; snprintf(m, sizeof m, "帧录：游戏内存按提交那一刻存 %llu MB（%u 次提交）；最后一次提交之后到落盘，CPU 又改了 %llu 页 %llu MB（12-05 之前的录像存的是改过之后的）",
                              (unsigned long long)(mem_bytes >> 20), g_frec_nsub, (unsigned long long)nchg, (unsigned long long)(nchg * pg >> 20));
        nvn_plat_log(NVN_PLAT_LOG_INFO, "frec", m);
    }
    free(g_fm_seg); free(g_fm_hash); g_fm_seg = NULL; g_fm_hash = NULL; g_fm_e = -1;
    struct frec_sh sh = {0};
    if (s2a_hle_cmdshadow_list) {
        char path[1200]; snprintf(path, sizeof path, "%s/shadow.bin", dir); sh.f = fopen(path, "wb");
        if (!sh.f) e = -1; else { uint32_t mg = FREC_MAGIC; sh.e = frec_w(sh.f, &mg, 4); s2a_hle_cmdshadow_list(frec_shadow_cb, &sh); if (fclose(sh.f)) sh.e = -1; e |= sh.e; }
    }
    // compile_ctx.bin：编译上下文原值（档案 JSON、档案摘要、ABI、翻译闭包、离线库可用、绘制参数、存储缓冲对齐）——回放宿主按它答，不在容器里重新合成档案
    { struct s2a_direct_compile_context pc; memset(&pc, 0, sizeof pc);
      if (!s2a_direct_provider_compile_context || s2a_direct_provider_compile_context(&pc)) { frec_fail("编译上下文取不到"); e = -1; }
      else { char path[1200]; snprintf(path, sizeof path, "%s/compile_ctx.bin", dir); FILE *f = fopen(path, "wb");
             uint32_t mg = FREC_MAGIC, cl = pc.translator_closure ? (uint32_t)strlen(pc.translator_closure) : 0, ph = pc.profile_hash ? (uint32_t)strlen(pc.profile_hash) : 0;
             uint64_t pj = pc.profile_json ? pc.profile_bytes : 0; int32_t v[4] = {(int32_t)pc.direct_abi, pc.offline_profile_available, pc.shader_draw_parameters, (int32_t)pc.storage_buffer_offset_alignment};
             if (!f) e = -1;
             else { e |= frec_w(f, &mg, 4) | frec_w(f, &pc.session, 8) | frec_w(f, &pc.generation, 8) | frec_w(f, v, 16) | frec_w(f, &cl, 4) | (cl ? frec_w(f, pc.translator_closure, cl) : 0)
                         | frec_w(f, &ph, 4) | (ph ? frec_w(f, pc.profile_hash, ph) : 0) | frec_w(f, &pj, 8) | (pj ? frec_w(f, pc.profile_json, (size_t)pj) : 0);
                    if (fclose(f)) e = -1; } } }
    { extern char **environ; char path[1200]; snprintf(path, sizeof path, "%s/env.tsv", dir); FILE *f = fopen(path, "w");
      if (!f) e = -1;
      else { for (char **v = environ; v && *v; v++) if (!strncmp(*v, "DEBUG_S2A_", 10) || !strncmp(*v, "S2A_", 4)) { const char *eq = strchr(*v, '='); if (eq) fprintf(f, "%.*s\t%s\n", (int)(eq - *v), *v, eq + 1); }
             if (fclose(f)) e = -1; } }
    uint32_t nprog = 0;
    { char path[1200]; snprintf(path, sizeof path, "%s/progs.tsv", dir); FILE *f = fopen(path, "w");
      if (!f) e = -1;
      else { pthread_mutex_lock(&g_frec_prog_mu); nprog = g_frec_nprog;
             for (uint32_t i = 0; i < g_frec_nprog; i++) { for (int k = 0; k < 32; k++) fprintf(f, "%02x", g_frec_prog[i].id[k]); fprintf(f, "\t%s\t%s\n", g_frec_prog[i].compute ? "cs" : "gfx", g_frec_prog[i].lib ? "lib" : "live"); }
             g_frec_nprog = 0; pthread_mutex_unlock(&g_frec_prog_mu); if (fclose(f)) e = -1; } }
    struct frec_src src = {0}; int nsrc = -1;
    if (s2a_source_export) {
        char path[1200]; snprintf(path, sizeof path, "%s/sources.bin", dir); src.f = fopen(path, "wb");
        if (!src.f) e = -1; else { uint32_t mg = FREC_MAGIC; src.e = frec_w(src.f, &mg, 4); nsrc = s2a_source_export(frec_src_cb, &src); if (fclose(src.f)) src.e = -1; e |= src.e | (nsrc < 0 ? -1 : 0); }
    }
    { char path[1200]; snprintf(path, sizeof path, "%s/manifest.tsv", dir); FILE *f = fopen(path, "w");
      if (!f) e = -1;
      else { fprintf(f, "schema\ts2h-frec-v1\nframe\t%llu\nwindow_base\t0x%llx\nwindow_size\t%llu\nsubmits\t%u\nmem_bytes\t%llu\nmem_segs\t%u\nshadow_blocks\t%u\nshadow_bytes\t%llu\nstate_bytes\t%llu\npage_size\t%d\nprograms\t%u\nsources\t%d\nsource_bytes\t%llu\n",
                     (unsigned long long)g_frame, (unsigned long long)wb, (unsigned long long)ws, g_frec_nsub, (unsigned long long)mem_bytes, nseg, sh.n, (unsigned long long)sh.bytes, (unsigned long long)g_frec_state_n, getpagesize(), nprog, nsrc, (unsigned long long)src.bytes);
             if (fclose(f)) e = -1; } }
    char m[1400]; snprintf(m, sizeof m, "帧录：%s 第 %llu 帧，%u 次提交、游戏内存 %llu MB、影子块 %u 个 %llu KB%s", e ? "【红】写盘有失败，" : "已落盘", (unsigned long long)g_frame, g_frec_nsub,
                           (unsigned long long)(mem_bytes >> 20), sh.n, (unsigned long long)(sh.bytes >> 10), e ? "（录像不完整，别用）" : "");
    nvn_plat_log(e ? NVN_PLAT_LOG_RED : NVN_PLAT_LOG_INFO, "frec", m);
    if (e) frec_file(dir, "INCOMPLETE", "1", 1);   // 回放宿主见到这个文件就拒收
}

// 帧回放按 state.bin 恢复帧开头的回放核状态：池表逐个 nvn_be_pool_add（同前端建池；pool_cb 给宿主另做前端那半：登记写跟踪 nvn_dirty_add_range）、全局开关、
//   登记表（rp_res_frec_load）、rp_S / rp_R（两份大小与录时不同就拒收：结构变了）。GPU 地址表段由宿主自己读（地址换算在前端）。返回 0 成功；err 写原因
int rp_frec_load_state(const char *path, void (*pool_cb)(const void *mem, uint64_t size), char *err, size_t errn);
int rp_frec_load_state(const char *path, void (*pool_cb)(const void *mem, uint64_t size), char *err, size_t errn) {
    FILE *f = fopen(path, "rb"); if (!f) { snprintf(err, errn, "打不开 %s", path); return -1; }
    uint32_t mg = 0, tag; uint64_t len; int got = 0, e = 0;
    if (fread(&mg, 4, 1, f) != 1 || mg != FREC_MAGIC) { snprintf(err, errn, "state.bin 魔数不对"); fclose(f); return -1; }
    while (!e && fread(&tag, 4, 1, f) == 1 && fread(&len, 8, 1, f) == 1) {
        if (tag == FREC_END) { got |= 1; break; }
        long at = ftell(f);
        if (tag == FREC_POOL) {
            if (len % sizeof g_pool[0]) { snprintf(err, errn, "池表段长 %llu 不是池项的整数倍", (unsigned long long)len); e = -1; break; }
            for (uint64_t i = 0; i < len / sizeof g_pool[0]; i++) {
                __typeof__(g_pool[0]) p; if (fread(&p, sizeof p, 1, f) != 1) { snprintf(err, errn, "池表读不全"); e = -1; break; }
                nvn_be_pool_add(p.mem, p.size); if (pool_cb) pool_cb(p.mem, p.size);
            }
            got |= 2;
        } else if (tag == FREC_GLOB && len == 40) {
            int64_t gl[5]; if (fread(gl, 8, 5, f) != 5) { snprintf(err, errn, "全局开关读不全"); e = -1; break; }
            g_depth_zero = (int)gl[0]; g_origin_ll = (int)gl[1]; g_present_ll = (int)gl[2]; g_frame = (uint64_t)gl[3]; got |= 4;
        } else if (tag == FREC_RES) {
            if (rp_res_frec_load(f)) { snprintf(err, errn, "登记表 rp_res_frec_load 失败"); e = -1; break; }
            got |= 8;
        } else if (tag == FREC_RPS) {
            uint64_t sz[2]; if (fread(sz, 8, 2, f) != 2) { e = -1; break; }
            if (sz[0] != sizeof rp_S || sz[1] != sizeof rp_R) { snprintf(err, errn, "rp_S / rp_R 大小 %llu / %llu ≠ 本树 %zu / %zu（结构变了，录像与回放不是同一版）", (unsigned long long)sz[0], (unsigned long long)sz[1], sizeof rp_S, sizeof rp_R); e = -1; break; }
            if (fread(&rp_S, sizeof rp_S, 1, f) != 1 || fread(&rp_R, sizeof rp_R, 1, f) != 1) { snprintf(err, errn, "rp_S / rp_R 读不全"); e = -1; break; }
            // rp_S 是整份写的：旧录像里状态记录的空位带着录时的残留，按绘制路径同一口径（nvn_state_canon）清掉，否则同一状态多建管线
            for (int i = 0; i < 8; i++) nvn_state_canon(0, &rp_S.blend[i]);
            nvn_state_canon(1, &rp_S.color); nvn_state_canon(4, &rp_S.poly); nvn_state_canon(5, &rp_S.ds);
            got |= 16;
        }
        if (fseek(f, at + (long)len, SEEK_SET)) { snprintf(err, errn, "段 %u 越界", tag); e = -1; }
    }
    fclose(f);
    if (!e && got != 31) { snprintf(err, errn, "state.bin 缺段（位图 %#x，要 0x1f）", got); e = -1; }
    return e;
}

// 前端出图（hle_nvn.c，持提交锁）
void nvn_frec_present(const tex_t *t, double period, const int crop[4]) {
    g_frec_presents++;
    static uint64_t ts_ring[31]; uint64_t ts_now = nvn_gpu_ts_total_ns ? nvn_gpu_ts_total_ns(NULL) : 0;   // 录制前 30 帧的 GPU 时间戳（真实帧，同回放口径）
    ts_ring[g_frec_presents % 31] = ts_now;
    if (g_frec_phase == 1) {
        frec_dump(t, period, crop);
        if (g_frec_subs_f) fclose(g_frec_subs_f);
        g_frec_subs_f = NULL;
        g_frec_phase = 0;
        return;
    }
    if (g_frec_presents % 30) return;
    const char *root = nvn_plat_dir(NVN_PLAT_DIR_CACHE); if (!root || !*root) return;
    char p[1100]; snprintf(p, sizeof p, "%s/frec-trigger", root);
    if (access(p, F_OK)) return;
    unlink(p);
    snprintf(g_frec_root, sizeof g_frec_root, "%s/frec", root); mkdir(g_frec_root, 0700);
    frec_prune(g_frec_root);
    g_frec_nsub = 0;
    pthread_mutex_lock(&g_frec_prog_mu); g_frec_nprog = 0; pthread_mutex_unlock(&g_frec_prog_mu);
    char sp[1100]; snprintf(sp, sizeof sp, "%s/pending-subs.bin", g_frec_root);
    errno = 0; g_frec_subs_f = fopen(sp, "w+b");
    if (!g_frec_subs_f) frec_fail("提交记录 打开 pending-subs.bin");
    else { uint32_t hdr[2] = {FREC_MAGIC, 0}; if (frec_w(g_frec_subs_f, hdr, 8)) { frec_fail("提交记录 写头"); fclose(g_frec_subs_f); g_frec_subs_f = NULL; } }
    if (!g_frec_subs_f) { nvn_plat_log(NVN_PLAT_LOG_RED, "frec", "帧录：提交记录开不了，这次不录"); return; }
    g_frec_state_e = -1; g_frec_reg0 = rp_res_reg_changes();   // 帧开头状态在第 1 次提交进回放核时存（frec_mem_at_submit）
    g_frec_phase = 1;
    nvn_plat_log(NVN_PLAT_LOG_INFO, "frec", "帧录：收到触发，从下一次提交起录这一帧");
    { const uint64_t old = ts_ring[(g_frec_presents + 1) % 31];   // 30 次上屏之前那一份
      if (ts_now && old && g_frec_presents > 31) { char m[160]; snprintf(m, sizeof m, "帧录：触发前 30 帧 GPU 时间戳（除前置传输段）平均每帧 %.2f 毫秒", (double)(ts_now - old) / 30 / 1e6); nvn_plat_log(NVN_PLAT_LOG_INFO, "frec", m); } }
    { int rp_res_gpu_tex_each(void (*cb)(void *ctx, const tex_t *t), void *ctx);
      char gp[1100]; snprintf(gp, sizeof gp, "%s/pending-gputex.bin", g_frec_root);
      struct frec_gt gt = {0}; gt.f = fopen(gp, "wb"); uint32_t mg = FREC_MAGIC;
      if (!gt.f || frec_w(gt.f, &mg, 4)) frec_fail("只在 GPU 上的贴图 打开 pending-gputex.bin");
      else { void rp_read_texels_lock_held(int held);
             rp_read_texels_lock_held(1); nvn_be_read_texels_linear_gpu(1);   // 线性、内容只在 GPU 上的也要读得回（诊断读回，游戏路径照旧拒）
             rp_res_gpu_tex_each(frec_gputex_cb, &gt);
             nvn_be_read_texels_linear_gpu(0); rp_read_texels_lock_held(0);   // 这里由 nvn_frec_present 调、已持提交锁
             if (fclose(gt.f)) gt.e = -1;
             int rp_buf_gpu_unlanded(void); const int ul = rp_buf_gpu_unlanded();
             char m[260]; snprintf(m, sizeof m, "%s帧录：只在 GPU 上的贴图存下 %u 份 %llu MB、读不回 %u 份（多重采样 / 深度等读回不了的都在这里，回放时从空白开始）；只在 GPU 上的缓冲（未落地 GPU 写）%d 份%s",
                                   gt.bad || gt.e || ul ? "【红】" : "", gt.n, (unsigned long long)(gt.bytes >> 20), gt.bad, ul, gt.e ? "，写盘失败" : "");
             nvn_plat_log(gt.bad || gt.e || ul ? NVN_PLAT_LOG_RED : NVN_PLAT_LOG_INFO, "frec", m); } }
    { void rp_res_gpu_tex_stats(uint32_t *n, uint64_t *bytes); uint32_t gn = 0; uint64_t gb = 0; rp_res_gpu_tex_stats(&gn, &gb);
      char m[200]; snprintf(m, sizeof m, "帧录：录制开始时内容只在 GPU 上的贴图存储 %u 份、约 %llu MB（存下 / 读不回的份数见上一行）", gn, (unsigned long long)(gb >> 20));
      nvn_plat_log(NVN_PLAT_LOG_INFO, "frec", m); }
    rp_res_frec_epoch(1);   // 写序从这里起记：之后到落盘的提交就是录的这一帧
}

// ---------- 设备上帧回放（11-29）：真机 Vulkan（驱动就是设备自己的）重放录下的一帧，读回出图 ----------
// 开：debug-env DEBUG_S2A_NVK_FREC_PLAY=1，缓存目录放 frec-play 文件（内容 = 录像目录名，如 f3330，在 <缓存目录>/frec/ 下）。
// 时机：运行时（android/native/runtime/runtime.c）服务与直连会话就绪之后、起游戏线程之前调 nvn_frec_play_maybe：游戏模块已装载、地址窗口已占、
//   Vulkan 设备 / 会话 / 编译器都是真的，游戏一条指令都没跑。放完返回 1，运行时不起游戏线程、按停止收局。
// 恢复：窗口基址必须与录时相同；mem.bin 按段 MAP_FIXED 覆盖进窗口（只许落在窗口内）；命令影子块按原址 MAP_FIXED_NOREPLACE（占不到当场报红，不换别的路）；
//   front.bin / progkeys.bin / state.bin / GPU 地址表 / sources.bin 用前端与回放核现成的取回函数。
// 放：subs.bin 的提交执行 N 遍（nvk_frec_play_n，缺省 3），每遍之后等 GPU 空闲、读回本帧出图贴图存 <录像>/play_<遍>.ppm、打内容摘要；遍与遍之间比摘要。
//   写回开着的遍（第 0 遍总开）出图在裁剪框内对录制画面 rec.ppm 比（play_vs_rec），对不上报红「出图与录制画面不符」。
//   任一步失败写 <录像>/PLAY_RED（原因）并报红。
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
int hle_snap_restore(FILE *f) __attribute__((weak));
int s2a_hle_pk_load(FILE *f) __attribute__((weak));
int s2a_cmd_arena_has(const void *p, uint64_t n) __attribute__((weak));   // 命令记录区（runtime/src/vawin.c）：回放进程只占不切，区内的块按原址 MAP_FIXED 放回
void s2a_maps_overlap(uint64_t a, uint64_t n, char *out, size_t cap) __attribute__((weak));   // 占不到时打出谁占着（/proc/self/maps）
void nvn_gva_restore(const uint64_t *t, int n) __attribute__((weak));
int s2a_source_keep(const uint8_t key[8], uint32_t array_index, const void *code, uint32_t code_bytes, const void *control, uint32_t control_bytes) __attribute__((weak));
#include "nvn_program_pins.h"   // struct s2a_source_pin_ref
int s2a_source_pin_key(const uint8_t key[8], struct s2a_source_pin_ref *out) __attribute__((weak));
void nvn_dirty_add_range(const void *mem, size_t size) __attribute__((weak));
int nvn_fmt_bpb(int format, int *bw, int *bh);
int nvn_frec_play_maybe(void);

static char g_play_dir[1200];
static int play_red(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int play_red(const char *fmt, ...) {
    char m[600]; va_list ap; va_start(ap, fmt); int o = snprintf(m, sizeof m, "帧回放：【红】"); vsnprintf(m + o, sizeof m - (size_t)o, fmt, ap); va_end(ap);
    nvn_plat_log(NVN_PLAT_LOG_RED, "frec", m);
    if (g_play_dir[0]) frec_file(g_play_dir, "PLAY_RED", m, strlen(m));
    return 1;
}
static void play_log(const char *m) { nvn_plat_log(NVN_PLAT_LOG_INFO, "frec", m); }
// 自带版式的文件（manifest.tsv 文本、front.bin 是 hle_snap_save 原样输出、以 HLS1 开头）不带帧录魔数，用 play_open_raw；其余 .bin 以 FRC1 开头，用 play_open
static FILE *play_open_raw(const char *name) {
    char p[1300]; snprintf(p, sizeof p, "%s/%s", g_play_dir, name);
    return fopen(p, "rb");
}
static FILE *play_open(const char *name) {
    FILE *f = play_open_raw(name); if (!f) return NULL;
    uint32_t mg = 0; if (fread(&mg, 4, 1, f) != 1 || mg != FREC_MAGIC) { fclose(f); return NULL; }
    return f;
}
static uint64_t play_manifest(const char *key) {
    FILE *f = play_open_raw("manifest.tsv"); if (!f) return 0;
    char k[64], v[128]; uint64_t r = 0;
    while (fscanf(f, "%63s %127s", k, v) == 2) if (!strcmp(k, key)) { r = strtoull(v, NULL, 0); break; }
    fclose(f); return r;
}
// {地址, 长度, 内容}*：in_window = 1 只许落在窗口内、MAP_FIXED 覆盖（游戏线程没起，原来那里是装载器 / 运行时的映射）；0 = 窗口外的宿主地址（命令影子块）：
//   落在本进程的命令记录区里（录时从区里切的，s2a_cmd_arena_late）MAP_FIXED 盖自己的保留；区外 MAP_FIXED_NOREPLACE，占不到报红并打出占着那段的映射
static int play_regions(const char *name, int in_window, uint64_t wb, uint64_t ws, uint64_t *nrec, uint64_t *bytes, int rewrite) {
    FILE *f = play_open(name); if (!f) return play_red("%s 打不开或魔数不对", name);
    const int fd = fileno(f);
    uint64_t a, n; const uint64_t pg = (uint64_t)getpagesize();
    while (fread(&a, 8, 1, f) == 1 && fread(&n, 8, 1, f) == 1) {
        const uint64_t b = a & ~(pg - 1), e = (a + n + pg - 1) & ~(pg - 1);
        if (in_window && (b < wb || e > wb + ws)) { fclose(f); return play_red("%s：0x%llx +%llu 落在游戏窗口外", name, (unsigned long long)a, (unsigned long long)n); }
        const int own = in_window || (s2a_cmd_arena_has && s2a_cmd_arena_has((const void *)(uintptr_t)b, e - b));
        // rewrite = 1：段已经映好（第 1 遍之前放过），只把内容按录像写回（普通写：池的写跟踪照常记下，下一次提交按变化重传镜像）
        void *p = rewrite ? (void *)(uintptr_t)b : mmap((void *)(uintptr_t)b, e - b, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | (own ? MAP_FIXED : MAP_FIXED_NOREPLACE), -1, 0);
        if (p != (void *)(uintptr_t)b) {
            const int er = errno; char who[1024] = ""; if (s2a_maps_overlap) s2a_maps_overlap(b, e - b, who, sizeof who);
            fclose(f); return play_red("%s：0x%llx +%llu 按原址占不到（errno %d；%s；占着的映射：%s）", name, (unsigned long long)a, (unsigned long long)n, er,
                                       own ? "在命令记录区内" : "不在命令记录区内（录时没有区，块是 mmap(NULL) 的）", *who ? who : "无");
        }
        for (uint64_t o = 0; o < n;) {
            const uint64_t k = n - o < (64ull << 20) ? n - o : (64ull << 20);
            // 写回（rewrite）时池页被写跟踪设成只读：fread 由内核 read() 直接往里写会 EFAULT（不进用户态的写跟踪），先读进临时块再 memcpy（用户态写，跟踪照常记下）
            if (rewrite) {
                static uint8_t *tmp; if (!tmp && !(tmp = malloc(64ull << 20))) { fclose(f); return play_red("%s：写回临时块分配不了", name); }
                if (fread(tmp, 1, (size_t)k, f) != k) { fclose(f); return play_red("%s：0x%llx 内容读不全", name, (unsigned long long)a); }
                memcpy((void *)(uintptr_t)(a + o), tmp, (size_t)k);
            } else if (fread((void *)(uintptr_t)(a + o), 1, (size_t)k, f) != k) { fclose(f); return play_red("%s：0x%llx 内容读不全", name, (unsigned long long)a); }
            o += k;
#ifdef POSIX_FADV_DONTNEED   // 苹果的单测宿主没有
            const long at = ftell(f); if (at > 0) (void)posix_fadvise(fd, 0, at, POSIX_FADV_DONTNEED);
#else
            (void)fd;
#endif
        }
        (*nrec)++; *bytes += n;
    }
    fclose(f); return 0;
}
// 只在 GPU 上的贴图载回（每遍开始前）：gpu_tex.bin 逐条直接传进后端存储、归 GPU（rp_res_frec_tex_put），游戏内存保持 mem.bin 的样子。
//   不再交织写回游戏内存：同址的存储写回时互相盖掉、标 CPU 写过的存储不与同一存储的别的贴图对象共用（12-04 f6001，见 rp_res.c）。
//   wb / ws：游戏窗口（存储得在窗口或虚拟池区里，同录时）；nt：载回了几份存储。0 = 成功；失败已 play_red
//   vc（第 0 遍给，其余遍 NULL）：每条载回后从后端存储读回、与录下的字节逐字节比（载回核对）。对不上 / 读不回的逐条打红行（前 12 条），汇总一行；
//   不中止回放（出图照出、对录制画面的判据照判），只写 PLAY_RED。BC 现解的存储读回的是压缩影子（上传时留的原字节），只核得到「传进去了」。vc 回填 {核了几条, 字节不同几条, 读不回几条}
int rp_frec_gputex_load(FILE *gf, uint64_t wb, uint64_t ws, uint32_t *nt, uint32_t vc[3]);
int rp_frec_gputex_load(FILE *gf, uint64_t wb, uint64_t ws, uint32_t *nt, uint32_t vc[3]) {
    const int verify = vc != NULL;
    uint64_t n, cap = 0, last = 0; uint32_t lv, ly; uint8_t *buf = NULL, *chk = NULL; static tex_t tc; int e = 0;
    uint32_t nchk = 0, nbad = 0, nfail = 0;
    *nt = 0;
    if (nvn_hle_submit_lock) nvn_hle_submit_lock();   // 旁路段要持提交锁（同 ReadTexels）；回放进程里游戏线程没起，这把锁只防自己
    while (!e && fread(&tc, sizeof tc, 1, gf) == 1 && fread(&lv, 4, 1, gf) == 1 && fread(&ly, 4, 1, gf) == 1 && fread(&n, 8, 1, gf) == 1) {
        const tex_t *t = &tc;
        if (n > cap) { free(buf); cap = n; if (!(buf = malloc((size_t)cap))) { e = play_red("gpu_tex.bin：%llu 字节分配不了", (unsigned long long)n); break; } }
        if (fread(buf, 1, (size_t)n, gf) != n) { e = play_red("gpu_tex.bin 内容读不全"); break; }
        const int in_win = (uint64_t)(uintptr_t)t->mem >= wb && (uint64_t)(uintptr_t)t->mem + t->L.size <= wb + ws;
        const int in_vp = s2a_vp_arena_has && s2a_vp_arena_has(t->mem, t->L.size);   // 虚拟池里的贴图：存储在命令记录区之后的虚拟池区（vpool.bin 已同址重建）
        if (!t->serial || !t->mem || (!in_win && !in_vp)) {
            e = play_red("gpu_tex.bin：序号 %llu 的存储 %p +%llu 既不在游戏窗口、也不在虚拟池区", (unsigned long long)t->serial, (void *)t->mem, (unsigned long long)t->L.size); break; }
        // 行距 / 片距同录制（frec_gputex_cb）：一级按块紧排，三维一条装整级各片
        int bw = 1, bh = 1; const int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh), is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
        const uint32_t lw = t->d.width >> lv ? t->d.width >> lv : 1, lh = rp_tex_height(t) >> lv ? rp_tex_height(t) >> lv : 1, ld = is3d ? (t->d.depth >> lv ? t->d.depth >> lv : 1) : 1;
        const uint64_t row = (uint64_t)((lw + (uint32_t)bw - 1) / (uint32_t)bw) * (uint64_t)(bpb > 0 ? bpb : 0), img = row * ((lh + (uint32_t)bh - 1) / (uint32_t)bh);
        if (!bpb || n != img * ld) {
            e = play_red("gpu_tex.bin：序号 %llu 级 %u 层 %u 有 %llu 字节，按格式 %#x %ux%ux%u 应为 %llu", (unsigned long long)t->serial, lv, ly, (unsigned long long)n, (unsigned)t->d.format, lw, lh, ld, (unsigned long long)(img * ld)); break; }
        const NVNcopyRegion r = {0, 0, 0, (int)lw, (int)lh, (int)ld};
        if (rp_res_frec_tex_put(t, lv, ly, &r, buf, (size_t)row, (size_t)img)) {
            e = play_red("gpu_tex.bin：序号 %llu 级 %u 层 %u 传不进后端存储（开不了旁路段 / 建不出存储 / 缩放存储退不回原尺寸，见上面的红行）", (unsigned long long)t->serial, lv, ly); break; }
        nvn_be_finish();   // 一条一段、做完再下一条：在途的暂存不越堆越多
        if (verify) {   // 载回核对：读回这一级这一层，逐字节比
            uint8_t *nc = realloc(chk, (size_t)n); if (!nc) { e = play_red("载回核对：%llu 字节分配不了", (unsigned long long)n); break; }
            chk = nc; for (uint64_t i = 0; i < n; i++) chk[i] = (uint8_t)~buf[i];   // 先填录下字节的反码：读回什么都没写也比得出来
            const uint64_t f0 = frec_rt_fail_count();
            rp_read_texels_lock_held(1); nvn_be_read_texels_linear_gpu(1);   // 这里持着提交锁（上面拿的）
            nvn_be_read_texels(t, lv, ly, &r, chk, (size_t)row, (size_t)img);
            nvn_be_read_texels_linear_gpu(0); rp_read_texels_lock_held(0);
            const int fail = frec_rt_fail_count() != f0; uint64_t nd = 0, first = 0;
            for (uint64_t i = 0; !fail && i < n; i++) if (chk[i] != buf[i]) { if (!nd++) first = i; }
            nchk++; nfail += (uint32_t)fail; nbad += (uint32_t)(!fail && nd);
            if ((fail || nd) && nfail + nbad <= 12) {
                char m[400]; snprintf(m, sizeof m, "【红】帧回放：载回核对 序号 %llu 格式 %#x 目标 %d %ux%ux%u 级 %u 层 %u 标志 %#x：%s", (unsigned long long)t->serial, (unsigned)t->d.format, t->d.target,
                                      lw, lh, ld, lv, ly, (unsigned)t->d.flags, fail ? "读不回" : "");
                if (!fail) { const size_t o = strlen(m); snprintf(m + o, sizeof m - o, "%llu / %llu 字节不同，第一处偏移 %llu（录 %02x 读回 %02x）", (unsigned long long)nd, (unsigned long long)n,
                                                                  (unsigned long long)first, buf[first], chk[first]); }
                nvn_plat_log(NVN_PLAT_LOG_RED, "frec", m);
            }
        }
        if (t->serial != last) { last = t->serial; (*nt)++; }
    }
    if (nvn_hle_submit_unlock) nvn_hle_submit_unlock();
    if (verify && !e) {
        char m[300]; snprintf(m, sizeof m, "帧回放：载回核对 %u 条：逐字节对上 %u 条、不同 %u 条、读不回 %u 条", nchk, nchk - nbad - nfail, nbad, nfail);
        play_log(m);
        vc[0] = nchk; vc[1] = nbad; vc[2] = nfail;
        if (nbad || nfail) play_red("载回核对：%u 条读回与录下的字节不同、%u 条读不回（逐条见上面的红行）", nbad, nfail);
    }
    free(chk); free(buf); return e;
}
// 出图对录制画面（rec.ppm）：裁剪框内（同上屏，宽高 ≤ 0 = 整张）逐像素取 RGB 三通道差的最大值，差 > PLAY_REC_DIFF 的像素占比超过 PLAY_REC_BAD_PCT% 判
//   「出图与录制画面不符」（PLAY_RED + 红行；私有工具 frp.sh 读到这行判整局无效）。阈值依据（12-04 鸿蒙 MateBook 实测，裁剪框 1280x720，按这一口径算）：
//   同一回放进程同一帧放 4 遍，遍与遍之间差 > 32 的像素 1.6%（平均差 4.5）——回放自身的不确定性；
//   走动中相邻两帧真机画面（f6600 录像里帧开头的两张出图贴图）3.9%（平均差 7.6）——录制画面与回放之间最多该有的量级（mem.bin 是帧末内存，帧内被 CPU 改过的常量对不上）；
//   同址贴图互相盖掉的坏回放出图（f6001 play_0）对同一路线的真机画面 98.9%（平均差 176）。
//   10% 在相邻帧差的 2.5 倍以上、离坏图差一个数量级：回放本身的抖动与帧内常量差落在线下，场景内容错一大块就过线
enum { PLAY_REC_DIFF = 32, PLAY_REC_BAD_PCT = 10 };
// 裁剪框内逐像素差（纯函数，单测直接调）：px 每像素 4 字节、rec 每像素 3 字节，同为 w x h；裁剪框同上屏（宽高 ≤ 0 = 整张），夹到图内写进 box {x, y, 宽, 高}。
//   返回框内像素数（0 = 框空）；*bad = RGB 三通道差的最大值 > PLAY_REC_DIFF 的像素数，*sumd = 各像素这个最大值的和
uint64_t rp_frec_img_diff(const uint8_t *px, const uint8_t *rec, uint32_t w, uint32_t h, const int32_t crop[4], uint64_t *bad, uint64_t *sumd, int64_t box[4]);
uint64_t rp_frec_img_diff(const uint8_t *px, const uint8_t *rec, uint32_t w, uint32_t h, const int32_t crop[4], uint64_t *bad, uint64_t *sumd, int64_t box[4]) {
    int64_t x0 = crop[2] > 0 ? crop[0] : 0, y0 = crop[3] > 0 ? crop[1] : 0, x1 = crop[2] > 0 ? x0 + crop[2] : (int64_t)w, y1 = crop[3] > 0 ? y0 + crop[3] : (int64_t)h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int64_t)w) x1 = w;
    if (y1 > (int64_t)h) y1 = h;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    box[0] = x0; box[1] = y0; box[2] = x1 - x0; box[3] = y1 - y0;
    uint64_t tot = 0; *bad = *sumd = 0;
    for (int64_t y = y0; y < y1; y++) for (int64_t x = x0; x < x1; x++) {
        const uint8_t *p = px + ((size_t)y * w + (size_t)x) * 4, *q = rec + ((size_t)y * w + (size_t)x) * 3; int d = 0;
        for (int k = 0; k < 3; k++) { const int dk = p[k] > q[k] ? p[k] - q[k] : q[k] - p[k]; if (dk > d) d = dk; }
        *sumd += (uint64_t)d; *bad += d > PLAY_REC_DIFF; tot++;
    }
    return tot;
}
static void play_vs_rec(const uint8_t *px, uint32_t w, uint32_t h, const int32_t crop[4], int pass) {
    static uint8_t *rec; static int state;   // 0 = 还没读；1 = 读到了；-1 = 没有 / 坏（已报红，之后的遍不再报）
    if (!state) {
        state = -1; unsigned a = 0, b = 0, mx = 0;
        FILE *f = play_open_raw("rec.ppm");
        if (!f) { play_red("出图与录制画面不符：录像里没有录制画面 rec.ppm（录像早于录制画面存档，出图无从核对；重录）"); return; }
        const int ok = fscanf(f, "P6 %u %u %u", &a, &b, &mx) == 3 && mx == 255 && fgetc(f) != EOF && a == w && b == h &&
                       (rec = malloc((size_t)a * b * 3)) && fread(rec, 3, (size_t)a * b, f) == (size_t)a * b;
        fclose(f);
        if (!ok) { free(rec); rec = NULL; play_red("出图与录制画面不符：rec.ppm 读不了或尺寸 %ux%u ≠ 出图 %ux%u", a, b, w, h); return; }
        state = 1;
    }
    if (state < 0) return;
    uint64_t bad = 0, sumd = 0; int64_t box[4]; const uint64_t tot = rp_frec_img_diff(px, rec, w, h, crop, &bad, &sumd, box);
    if (!tot) { play_red("出图与录制画面不符：裁剪框 %d,%d %dx%d 在出图 %ux%u 里是空的", crop[0], crop[1], crop[2], crop[3], w, h); return; }
    const double pct = 100.0 * (double)bad / (double)tot, mean = (double)sumd / (double)tot;
    char m[300]; snprintf(m, sizeof m, "帧回放：第 %d 遍 出图对录制画面（裁剪 %lld,%lld %lldx%lld）：差超过 %d 的像素 %.2f%%（判红线 %d%%）、平均差 %.2f", pass,
                          (long long)box[0], (long long)box[1], (long long)box[2], (long long)box[3], PLAY_REC_DIFF, pct, PLAY_REC_BAD_PCT, mean);
    play_log(m);
    if (bad * 100 > tot * PLAY_REC_BAD_PCT)
        play_red("出图与录制画面不符：第 %d 遍裁剪框内 %.2f%% 的像素差超过 %d（判红线 %d%%）、平均差 %.2f；对着看 rec.ppm 与 play_%d.ppm", pass, pct, PLAY_REC_DIFF, PLAY_REC_BAD_PCT, mean, pass);
}
// ---------- 帧末对照：按录制写序找第一张分叉的贴图 ----------
// 两段等长内容按块（未压缩 = 一个纹素，压缩 = 一个压缩块，bpb 字节）比，返回有字节不同的块数
uint64_t rp_frec_texel_diff(const uint8_t *a, const uint8_t *b, uint64_t n, uint32_t bpb) {
    uint64_t d = 0; if (!bpb) bpb = 1;
    for (uint64_t o = 0; o < n; o += bpb) if (memcmp(a + o, b + o, (size_t)(n - o < bpb ? n - o : bpb))) d++;
    return d;
}
// gpu_end.bin（已读过魔数）逐条：本遍（rp_res_frec_epoch 开的这一轮）里同一序号的存储写过没有、写序，读回同一级同一层比。res 最多 cap 条，*n 回填条数。0 = 成功
int rp_frec_end_compare(FILE *f, struct rp_frec_endres *res, uint32_t cap, uint32_t *n) {
    static tex_t tc; uint32_t wev, ly; uint64_t fw, lw, nb; uint8_t *rec = NULL, *got = NULL; uint64_t cap_b = 0; int e = 0;
    *n = 0;
    while (*n < cap && fread(&tc, sizeof tc, 1, f) == 1 && fread(&wev, 4, 1, f) == 1 && fread(&ly, 4, 1, f) == 1 && fread(&fw, 8, 1, f) == 1 && fread(&lw, 8, 1, f) == 1 && fread(&nb, 8, 1, f) == 1) {
        const tex_t *t = &tc;
        if (nb > cap_b) { free(rec); free(got); cap_b = nb; rec = malloc((size_t)nb); got = malloc((size_t)nb); if (!rec || !got) { e = -1; break; } }
        if (fread(rec, 1, (size_t)nb, f) != nb) { e = -1; break; }
        struct rp_frec_endres *r = &res[(*n)++]; memset(r, 0, sizeof *r);
        int bw = 1, bh = 1; const int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh), is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
        r->serial = t->serial; r->fmt = t->d.format; r->target = t->d.target; r->w = t->d.width; r->h = rp_tex_height(t); r->d = is3d ? t->d.depth : 1; r->ly = ly;
        r->rwev = wev; r->rfw = fw; r->rlw = lw; r->texels = bpb > 0 ? nb / (uint64_t)bpb : nb;
        static tex_t rd;
        if (!rp_res_frec_wstamp(t, &r->pwev, &r->pfw, &r->plw, &rd)) { r->st = 1; continue; }
        const uint32_t lw0 = t->d.width ? t->d.width : 1, lh0 = r->h ? r->h : 1, ld = r->d ? r->d : 1;
        const uint64_t row = (uint64_t)((lw0 + (uint32_t)bw - 1) / (uint32_t)bw) * (uint64_t)(bpb > 0 ? bpb : 0), img = row * ((lh0 + (uint32_t)bh - 1) / (uint32_t)bh);
        NVNcopyRegion rg = {0, 0, 0, (int)lw0, (int)lh0, (int)ld};
        for (uint64_t i = 0; i < nb; i++) got[i] = (uint8_t)~rec[i];
        const uint64_t f0 = frec_rt_fail_count();
        nvn_be_read_texels_linear_gpu(1); nvn_be_read_texels(&rd, 0, ly, &rg, got, (size_t)row, (size_t)img); nvn_be_read_texels_linear_gpu(0);   // 按回放里指着这份存储的对象读
        if (!bpb || img * ld != nb || frec_rt_fail_count() != f0) { r->st = 2; continue; }
        r->diff = rp_frec_texel_diff(rec, got, nb, (uint32_t)bpb);
    }
    free(rec); free(got); return e;
}
// 第一张分叉：「回放没写」或「不同的块超过 pct%」的条目里，录制末写笔数最小的（同笔按写序）；没有返回 -1。
//   按末写排而不按首写：帧末内容在末写那一笔就定了，末写最早的那张不同，分叉一定不晚于那一笔；首写早、一直写到帧尾的主场景目标
//   （f5521 序号 2666，首写第 17 笔、末写第 3487 笔）帧末不同说明不了第 17 笔就错了
int rp_frec_first_split(const struct rp_frec_endres *r, uint32_t n, uint32_t pct) {
    int best = -1;
    for (uint32_t i = 0; i < n; i++) {
        const int split = r[i].st == 1 || (r[i].st == 0 && r[i].texels && r[i].diff * 100 > r[i].texels * pct);
        if (split && (best < 0 || r[i].rlw < r[best].rlw || (r[i].rlw == r[best].rlw && r[i].rwev < r[best].rwev))) best = (int)i;
    }
    return best;
}
// 回放第 0 遍帧末：对 gpu_end.bin，汇总一行 + 按录制写序前 16 张逐行 + 第一张分叉（末写最早的不同那张）一行。只定位、不判本局（判本局的是出图对录制画面）。
//   「分叉」取不同的块超过 10%：同一回放进程里遍与遍之间出图有 1.6% 的像素差（12-04 读数），帧末中间贴图也会有零星不同，
//   10% 把这类零星差挡在外面，又远低于整张换了内容（f5611 场景纯红时出图 99.6% 不同）
enum { FREC_SPLIT_PCT = 10, FREC_END_CAP = 8192 };
static int endres_by_wev(const void *a, const void *b) { const struct rp_frec_endres *x = a, *y = b; return x->rwev < y->rwev ? -1 : x->rwev > y->rwev; }
static void play_end_cmp(int pass) {
    FILE *f = play_open("gpu_end.bin");
    if (!f) { play_log("帧回放：录像里没有帧末贴图 gpu_end.bin（录像早于帧末对照），找不了第一张分叉的贴图；要定位就重录"); return; }
    struct rp_frec_endres *r = calloc(FREC_END_CAP, sizeof *r); uint32_t n = 0;
    const int e = r ? rp_frec_end_compare(f, r, FREC_END_CAP, &n) : -1; fclose(f);
    if (e) { play_red("gpu_end.bin 读不全或分配不了"); free(r); return; }
    qsort(r, n, sizeof *r, endres_by_wev);
    uint32_t same = 0, dif = 0, nw = 0, nr = 0;
    for (uint32_t i = 0; i < n; i++) { if (r[i].st == 1) nw++; else if (r[i].st == 2) nr++; else if (r[i].diff) dif++; else same++; }
    char m[600]; snprintf(m, sizeof m, "帧回放：第 %d 遍 帧末对照 %u 条（录制这一帧被 GPU 写过的存储逐层）：逐块一致 %u、有不同 %u、回放没写 %u、回放读不回 %u", pass, n, same, dif, nw, nr); play_log(m);
    for (uint32_t i = 0; i < n && i < 16 && !pass; i++) {   // 逐张只在第 0 遍打（后面几遍看汇总与分叉行）
        snprintf(m, sizeof m, "帧回放：帧末对照 写序第 %u 张 序号 %llu 格式 %#x 目标 %d %ux%ux%u 层 %u：录制首写第 %llu 笔、末写第 %llu 笔；%s", r[i].rwev, (unsigned long long)r[i].serial, (unsigned)r[i].fmt, r[i].target,
                 r[i].w, r[i].h, r[i].d, r[i].ly, (unsigned long long)r[i].rfw, (unsigned long long)r[i].rlw, r[i].st == 1 ? "回放本遍没写" : r[i].st == 2 ? "回放读不回" : "");
        if (!r[i].st) { const size_t o = strlen(m); snprintf(m + o, sizeof m - o, "回放写序第 %u 张、首写第 %llu 笔；不同的块 %.2f%%", r[i].pwev, (unsigned long long)r[i].pfw, r[i].texels ? 100.0 * (double)r[i].diff / (double)r[i].texels : 0.0); }
        play_log(m);
    }
    const int k = rp_frec_first_split(r, n, FREC_SPLIT_PCT);
    if (k < 0) snprintf(m, sizeof m, "帧回放：第 %d 遍 帧末对照 没有分叉的贴图（不同的块都在 %d%% 以下）", pass, FREC_SPLIT_PCT);
    else snprintf(m, sizeof m, "帧回放：【分叉】第 %d 遍 第一张分叉的贴图（末写最早的不同那张）：录制写序第 %u 张 序号 %llu 格式 %#x 目标 %d %ux%ux%u 层 %u，录制首写第 %llu 笔、末写第 %llu 笔；%s%.2f%%",
                  pass, r[k].rwev, (unsigned long long)r[k].serial, (unsigned)r[k].fmt, r[k].target, r[k].w, r[k].h, r[k].d, r[k].ly, (unsigned long long)r[k].rfw, (unsigned long long)r[k].rlw,
                  r[k].st == 1 ? "回放本遍没写这张 " : "不同的块 ", r[k].st == 1 ? 0.0 : 100.0 * (double)r[k].diff / (double)r[k].texels);
    play_log(m);
    free(r);
}
static void play_pool_track(const void *mem, uint64_t size) { if (nvn_dirty_add_range) nvn_dirty_add_range(mem, (size_t)size); }
static int play_gva(void) {
    FILE *f = play_open("state.bin"); if (!f) return play_red("state.bin 打不开");
    uint32_t tag; uint64_t len; int done = 0;
    while (!done && fread(&tag, 4, 1, f) == 1 && fread(&len, 8, 1, f) == 1 && tag != FREC_END) {
        if (tag != FREC_GVA) { if (fseek(f, (long)len, SEEK_CUR)) break; continue; }
        uint64_t *t = malloc(len ? (size_t)len : 8);
        if (t && fread(t, 1, (size_t)len, f) == len) { nvn_gva_restore(t, (int)(len / 24)); done = 1; }
        free(t);
    }
    fclose(f);
    return done ? 0 : play_red("state.bin 没有 GPU 地址表段");
}
// 录像里的源快照全是录制那一刻活程序 pin 着的（导出只出在用的条目）。载回时照样 pin 住：不 pin 的话它们落进「可淘汰」区，
//   超过 S2A_SOURCE_MAX_ENTRIES（4096）就按最旧淘汰——f6600 载回 6129 条、淘汰 2033 条，每遍 1894 / 2886 笔缺源没画（12-03）。
//   回放进程里这些 pin 不解：同录制时活程序整局持有一样。
static int play_sources(uint32_t *ok) {
    FILE *f = play_open("sources.bin"); if (!f) return play_red("sources.bin 打不开");
    uint8_t key[8]; uint32_t ai, cb, clb; int e = 0; uint32_t nopin = 0;
    while (!e && fread(key, 8, 1, f) == 1 && fread(&ai, 4, 1, f) == 1 && fread(&cb, 4, 1, f) == 1 && fread(&clb, 4, 1, f) == 1) {
        uint8_t *code = malloc(cb ? cb : 1), *ctl = malloc(clb ? clb : 1);
        if (!code || !ctl || fread(code, 1, cb, f) != cb || fread(ctl, 1, clb, f) != clb) e = 1;
        else if (!s2a_source_keep(key, ai, code, cb, ctl, clb)) {
            struct s2a_source_pin_ref pr;
            if (s2a_source_pin_key && !s2a_source_pin_key(key, &pr)) (*ok)++; else nopin++;
        }
        free(code); free(ctl);
    }
    fclose(f);
    if (nopin) return play_red("sources.bin：%u 条存进去了但 pin 不住（会被淘汰，回放会缺源跳笔）", nopin);
    return e ? play_red("sources.bin 读不全") : 0;
}
static uint64_t play_hash(const uint8_t *p, size_t n) { uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; } return h; }

static uint64_t play_now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
int nvn_frec_play_maybe(void) {
    if (!nvn_plat_flag("nvk_frec_play", 0)) return 0;
    rp_perf_replay = 1; __atomic_store_n(&rp_perf_active, 1, __ATOMIC_RELAXED);   // 帧回放逐遍读分时账：计数器门打开
    const char *root = nvn_plat_dir(NVN_PLAT_DIR_CACHE);
    if (!root || !*root) return play_red("没有缓存目录");
    char p[1200], name[256] = "";
    snprintf(p, sizeof p, "%s/frec-play", root);
    { FILE *f = fopen(p, "r"); if (!f || !fgets(name, sizeof name, f)) { if (f) fclose(f); return play_red("开了 nvk_frec_play 却没有 %s（内容 = 录像目录名）", p); } fclose(f); }
    name[strcspn(name, "\r\n")] = 0;
    if (!name[0] || strchr(name, '/') || strstr(name, "..")) return play_red("frec-play 里的录像名不合法");
    snprintf(g_play_dir, sizeof g_play_dir, "%s/frec/%s", root, name);
    { char inc[1300]; snprintf(inc, sizeof inc, "%s/INCOMPLETE", g_play_dir); if (!access(inc, F_OK)) return play_red("录像标了 INCOMPLETE（录时写盘失败）"); }
    char m[1800];   // 末尾带出图路径（op 最长 1300）
    // ① 窗口
    uint64_t wb = 0, ws = 0; if (s2a_window_get) s2a_window_get(&wb, &ws);
    const uint64_t rwb = play_manifest("window_base"), rws = play_manifest("window_size");
    if (!rwb || rwb != wb || rws != ws) return play_red("游戏窗口 0x%llx +%llu ≠ 录时 0x%llx +%llu（要同址才能放）", (unsigned long long)wb, (unsigned long long)ws, (unsigned long long)rwb, (unsigned long long)rws);
    // ② 内存与命令影子块
    uint64_t n = 0, b = 0;
    // 先把录时窗口里可读的段整段映成全 0 可读写（mem.bin 不存全 0 页），再放 mem.bin 的内容
    { FILE *sf = play_open("segs.bin"); if (!sf) return play_red("segs.bin 打不开或魔数不对（录像早于窗口可读段清单：全 0 页放不回、读到就段错误，重录）");
      uint64_t a, l, ns = 0; const uint64_t pg = (uint64_t)getpagesize();
      while (fread(&a, 8, 1, sf) == 1 && fread(&l, 8, 1, sf) == 1) {
          const uint64_t sb = a & ~(pg - 1), se = (a + l + pg - 1) & ~(pg - 1);
          if (sb < wb || se > wb + ws) { fclose(sf); return play_red("segs.bin：0x%llx +%llu 落在游戏窗口外", (unsigned long long)a, (unsigned long long)l); }
          if (mmap((void *)(uintptr_t)sb, se - sb, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != (void *)(uintptr_t)sb) {
              const int er = errno; fclose(sf); return play_red("segs.bin：0x%llx +%llu 映不上（errno %d）", (unsigned long long)a, (unsigned long long)l, er); }
          ns++;
      }
      fclose(sf);
      if (ns != play_manifest("mem_segs")) return play_red("segs.bin %llu 段 ≠ manifest mem_segs %llu", (unsigned long long)ns, (unsigned long long)play_manifest("mem_segs")); }
    if (play_regions("mem.bin", 1, wb, ws, &n, &b, 0)) return 1;
    if (b != play_manifest("mem_bytes")) return play_red("mem.bin %llu 字节 ≠ manifest %llu", (unsigned long long)b, (unsigned long long)play_manifest("mem_bytes"));
    snprintf(m, sizeof m, "帧回放：游戏内存 %llu 段 %llu MB 写回窗口", (unsigned long long)n, (unsigned long long)(b >> 20)); play_log(m);
    n = b = 0;
    if (play_regions("shadow.bin", 0, wb, ws, &n, &b, 0)) return 1;
    if (n != play_manifest("shadow_blocks")) return play_red("影子块 %llu ≠ manifest %llu", (unsigned long long)n, (unsigned long long)play_manifest("shadow_blocks"));
    snprintf(m, sizeof m, "帧回放：命令影子块 %llu 块 %llu KB 按原址映射", (unsigned long long)n, (unsigned long long)(b >> 10)); play_log(m);
    // ③ 前端 / 回放核状态
    if (!hle_snap_restore || !s2a_hle_pk_load || !nvn_gva_restore || !s2a_source_keep) return play_red("这个构建没链前端取回函数（hle_snap_restore / s2a_hle_pk_load / nvn_gva_restore / s2a_source_keep）");
    { FILE *f = play_open_raw("front.bin"); if (!f) return play_red("front.bin 打不开（errno %d）", errno);
      const int r = hle_snap_restore(f); fclose(f); if (r) return play_red("front.bin 恢复失败（hle_snap_restore %d）", r); }
    { char kp[1300]; snprintf(kp, sizeof kp, "%s/progkeys.bin", g_play_dir); FILE *f = fopen(kp, "rb"); int r = f ? s2a_hle_pk_load(f) : -1; if (f) fclose(f); if (r < 0) return play_red("progkeys.bin 恢复失败"); }
    // 虚拟池在登记池之前同址重建（同苹果端回放）：虚拟池的段由这里登记，state.bin 的池表里没有它们
    { if (!s2a_hle_vpool_load) return play_red("这个构建没链 s2a_hle_vpool_load");
      char vp[1300]; snprintf(vp, sizeof vp, "%s/vpool.bin", g_play_dir); FILE *vf = fopen(vp, "rb"); const int nv = vf ? s2a_hle_vpool_load(vf) : -1; if (vf) fclose(vf);
      if (nv < 0) return play_red("vpool.bin 读不了（录像早于虚拟池存档，重录）");
      char m[120]; snprintf(m, sizeof m, "帧回放：虚拟池 %d 个同址重建", nv); play_log(m); }
    { char sp[1300], why[240] = ""; snprintf(sp, sizeof sp, "%s/state.bin", g_play_dir); if (rp_frec_load_state(sp, play_pool_track, why, sizeof why)) return play_red("state.bin：%s", why); }
    // 安卓 / 鸿蒙：虚拟池段按拷贝放回，GPU 侧的物理池缓冲别名要等上面登记完物理池才登记得上（苹果端没有这一步：弱符号为空）
    if (s2a_hle_vpool_alias_replay) { const int b = s2a_hle_vpool_alias_replay(); if (b) return play_red("虚拟池 %d 段登记不成回放缓冲别名（见上面的红行）", b); }
    if (play_gva()) return 1;
    uint32_t nsrc = 0; if (play_sources(&nsrc)) return 1;
    snprintf(m, sizeof m, "帧回放：前端 / 回放核状态已恢复，源快照 %u 条", nsrc); play_log(m);
    // ④ 执行 N 遍、读回
    FILE *sf = play_open("subs.bin"); if (!sf) return play_red("subs.bin 打不开");
    uint32_t nsub = 0; if (fread(&nsub, 4, 1, sf) != 1) { fclose(sf); return play_red("subs.bin 读不全"); }
    const long subs_at = ftell(sf);
    const int N = nvn_plat_flag("nvk_frec_play_n", 3) > 0 ? nvn_plat_flag("nvk_frec_play_n", 3) : 1;
    uint64_t first = 0; int same = 1;
    rp_tm_reset();   // 帧回放没有上屏线程翻抽样帧：按 nvk_tm_full 重读一次，开着就从第 0 遍起逐笔计时（分项行）
    for (int pass = 0; pass < N; pass++) {
        // 每遍开始前把录制开始时只在 GPU 上的贴图载回：直接传进后端存储、归 GPU（rp_frec_gputex_load），不经游戏内存
        // 开关 nvk_frec_play_rewrite（缺省 1）：0 = 第 1 遍起不再写回游戏内存 / 影子块 / 只在 GPU 上的贴图——量翻译毫秒用（写回让整窗变脏、贴图按 CPU 内容重传，
        //   12-03 实测串行一遍 240 ms 里大半是它）。出图可能与录时不同，只作计时
        const int rewrite = !pass || nvn_plat_flag("nvk_frec_play_rewrite", 1) != 0;
        // 开关 nvk_frec_play_alt_same（缺省 0）：1 = 双数遍 nvk_draw_same=0、单数遍 =1（同一进程同一帧比「沿用上一笔」的收益）；2 = 双数遍 0、单数遍比对档 2
        { const int as = nvn_plat_flag("nvk_frec_play_alt_same", 0); if (as == 1 || as == 2) rp_draw_same_force = (pass & 1) ? as : 0; }
        if (rewrite) { uint32_t pr[3]; rp_res_frec_pass_reset(pr);   // 各遍开头与第 0 遍一致：先清上一遍的落回账，再写回游戏内存
            if (pass) { char m[240]; snprintf(m, sizeof m, "帧回放：第 %d 遍开头清掉上一遍留下的 GPU 内容待落回游戏内存 %u 项（其中已暂存待落 %u 项）、线性目标回写 %u 项", pass, pr[0], pr[1], pr[2]); play_log(m); } }
        if (pass && rewrite) { uint64_t rn = 0, rb = 0; if (play_regions("mem.bin", 1, wb, ws, &rn, &rb, 1) || play_regions("shadow.bin", 0, wb, ws, &rn, &rb, 1)) { fclose(sf); return 1; } }
        if (rewrite) { FILE *gf = play_open("gpu_tex.bin"); if (!gf) { fclose(sf); return play_red("gpu_tex.bin 打不开或魔数不对（录像早于只在 GPU 上的贴图存档，重录）"); }
          uint32_t nt = 0, vc[3] = {0, 0, 0}; const int ge = rp_frec_gputex_load(gf, wb, ws, &nt, pass ? NULL : vc); fclose(gf);
          if (ge) { fclose(sf); return 1; }
          if (!pass) { char m[200]; snprintf(m, sizeof m, "帧回放：只在 GPU 上的贴图 %u 份直接载回后端存储、归 GPU（不经游戏内存；每遍开始前）", nt); play_log(m); } }
        rp_res_frec_epoch(1);   // 写序：本遍的提交从这里起记（载回不算本帧的写）
        fseek(sf, subs_at, SEEK_SET);
        FILE *md = rewrite ? play_open("memd.bin") : NULL;   // 第 2 次起每次提交前变了的页（只有一次提交 / 旧录像没有这个文件）
        uint64_t rp_gpu_busy_total_ns(uint64_t *pre); uint64_t pre0 = 0; const uint64_t busy0 = rp_gpu_busy_total_ns(&pre0), wall0 = play_now_ns();
        // 回放 CPU（12-03）：提交循环墙钟、本线程 CPU、分时分项（帧回放没有上屏取分时账：本遍开头清一次、结尾取）
        struct timespec ct0; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ct0); uint64_t sub_wall = 0;
        uint64_t pf0[RP_PERF_N]; rp_perf_take(pf0);
        uint64_t smt0[5], sms0[5], smd0; rp_draw_same_stats(smt0, sms0, &smd0);
        const uint64_t ts0 = nvn_gpu_ts_total_ns ? nvn_gpu_ts_total_ns(NULL) : 0;   // GPU 时间戳（开 nvk_gputime）：本帧段的段内首尾合计，不含前置传输段   // 这一遍的 GPU 忙（与帧率线「GPU 忙」同口径：提交到完成里显卡真在跑的区间）
        for (uint32_t i = 0; i < nsub; i++) {
            uint64_t q; uint32_t hn;
            if (fread(&q, 8, 1, sf) != 1 || fread(&hn, 4, 1, sf) != 1) { fclose(sf); return play_red("subs.bin 第 %u 次提交读不全", i); }
            uint64_t *h = malloc(8 * (size_t)(hn ? hn : 1));
            if (!h || fread(h, 8, hn, sf) != hn) { free(h); fclose(sf); return play_red("subs.bin 第 %u 次提交句柄读不全", i); }
            if (md && i) { uint64_t mb = 0; if (rp_frec_memd_apply(md, i, &mb)) { free(h); fclose(md); fclose(sf); return play_red("memd.bin 第 %u 次提交前的变页读不全或顺序不对", i); } }
            const uint64_t w0 = play_now_ns(); nvn_be_submit((void *)(uintptr_t)q, h, (int)hn); sub_wall += play_now_ns() - w0; free(h);
        }
        if (md) fclose(md);
        uint64_t ta; double period; int32_t crop[4];
        if (fread(&ta, 8, 1, sf) != 1 || fread(&period, 8, 1, sf) != 1 || fread(crop, 4, 4, sf) != 4) { fclose(sf); return play_red("subs.bin 没有出图信息"); }
        {   struct timespec ct1; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ct1);
            const double thr = (double)(ct1.tv_sec - ct0.tv_sec) * 1e3 + (double)(ct1.tv_nsec - ct0.tv_nsec) / 1e6;
            uint64_t pf[RP_PERF_N]; rp_perf_take(pf);
            uint64_t smt[5], sms[5], smd; rp_draw_same_stats(smt, sms, &smd);
            char cm[700]; snprintf(cm, sizeof cm, "帧回放：第 %d 遍 回放 提交循环墙钟 %.2f 毫秒（其中主回放循环 %.2f）、本线程 CPU %.2f 毫秒；沿用上一笔档 %d：绘制 %llu 笔，"
                                   "判相同 / 真沿用 顶点流 %llu/%llu、存储 %llu/%llu、常量待写回 %llu/%llu、贴图 %llu/%llu、动态 %llu/%llu；写回 %s",
                                   pass, (double)sub_wall / 1e6, (double)pf[RP_PERF_SUB_EXEC_NS] / 1e6, thr, rp_draw_same_force, (unsigned long long)(smd - smd0),
                                   (unsigned long long)(sms[0] - sms0[0]), (unsigned long long)(smt[0] - smt0[0]), (unsigned long long)(sms[1] - sms0[1]), (unsigned long long)(smt[1] - smt0[1]),
                                   (unsigned long long)(sms[2] - sms0[2]), (unsigned long long)(smt[2] - smt0[2]), (unsigned long long)(sms[3] - sms0[3]), (unsigned long long)(smt[3] - smt0[3]),
                                   (unsigned long long)(sms[4] - sms0[4]), (unsigned long long)(smt[4] - smt0[4]), rewrite ? "开" : "关（只作计时）");
            play_log(cm);
            char dm[700]; snprintf(dm, sizeof dm, "帧回放：第 %d 遍 回放分项（毫秒，开 nvk_tm_full）：取程序 %.2f、准备 %.2f、取贴图 %.2f、取管线 %.2f、动态状态 %.2f、发绑定 %.2f、交后端绘制 %.2f、收尾 %.2f、开通道 %.2f；"
                                   "回放循环里绘制类命令 %.2f、其余命令 %.2f（开 nvk_exec_tm）；rp_draw 整段 %.2f、绘制前 pass_split %.2f", pass,
                                   (double)pf[RP_PERF_D_PROG] / 1e6, (double)pf[RP_PERF_D_PREP] / 1e6, (double)pf[RP_PERF_D_TEX] / 1e6, (double)pf[RP_PERF_D_PIPE] / 1e6,
                                   (double)pf[RP_PERF_D_DYN] / 1e6, (double)pf[RP_PERF_D_BIND] / 1e6, (double)pf[RP_PERF_D_DRAW] / 1e6, (double)pf[RP_PERF_D_TAIL] / 1e6,
                                   (double)pf[RP_PERF_D_PASS] / 1e6, (double)pf[RP_PERF_EXEC_DRAW_NS] / 1e6, (double)pf[RP_PERF_EXEC_OTHER_NS] / 1e6,
                                   (double)pf[RP_PERF_D_TOTAL] / 1e6, (double)pf[RP_PERF_PSPLIT_NS] / 1e6);
            play_log(dm);
            {   static uint64_t rn0[11], rc0[11]; uint64_t rn[11], rc[11]; for (int i = 0; i < 11; i++) { rn[i] = __atomic_load_n(&rp_draw_resid_ns[i], __ATOMIC_RELAXED); rc[i] = __atomic_load_n(&rp_draw_resid_n[i], __ATOMIC_RELAXED); }
                static const char *const nm[11] = {"没到任何计时点", "取程序后", "准备后", "取贴图后", "开通道后", "取管线后", "动态后", "绑定后", "交后端后", "收尾后", "别的"};
                char rm[900]; int o = snprintf(rm, sizeof rm, "帧回放：第 %d 遍 rp_draw 出口余量（最后到达的计时点之后到出口，毫秒 / 笔数）：", pass);
                for (int i = 0; i < 11 && o < (int)sizeof rm - 60; i++) if (rc[i] - rc0[i]) o += snprintf(rm + o, sizeof rm - (size_t)o, "%s %.2f / %llu；", nm[i], (double)(rn[i] - rn0[i]) / 1e6, (unsigned long long)(rc[i] - rc0[i]));
                memcpy(rn0, rn, sizeof rn0); memcpy(rc0, rc, sizeof rc0); play_log(rm); }
            {   // 未接 / 跳过的累计表（每遍打一次，读方取差）：核这一帧里有多少笔被跳过、为什么（12-03：1894 / 2886 笔在取程序之前离开 rp_draw）
                static char ut[4096]; const size_t un = nvn_unimpl_dump(ut, sizeof ut); ut[un < sizeof ut ? un : sizeof ut - 1] = 0;
                for (char *q = ut; *q; q++) if (*q == '\n') *q = ';';
                char um[4300]; snprintf(um, sizeof um, "帧回放：第 %d 遍 未接累计（类\t名\t次数;…）：%s", pass, ut); play_log(um); }
            }
        nvn_be_finish();   // 等到本遍最后一段完成：完成回调先记 GPU 忙、再推完成围栏，所以这里读到的是整遍
        uint64_t pre1 = 0; const uint64_t busy1 = rp_gpu_busy_total_ns(&pre1);
        const uint64_t ts1 = nvn_gpu_ts_total_ns ? nvn_gpu_ts_total_ns(NULL) : 0;
        const double busy_ms = (double)(busy1 - busy0) / 1e6, pre_ms = (double)(pre1 - pre0) / 1e6, wall_ms = (double)(play_now_ns() - wall0) / 1e6;
        const tex_t *t = (const tex_t *)(uintptr_t)ta;
        const char *why = NULL; uint8_t *px = frec_present_px(t, &why);
        if (!px) { fclose(sf); return play_red("出图 格式 %d %ux%u 读不回（%s）", t->d.format, t->d.width, t->d.height, why); }
        const size_t row = (size_t)t->d.width * 4;
        const uint64_t hsh = play_hash(px, row * t->d.height); uint64_t sum = 0;
        char op[1300]; snprintf(op, sizeof op, "%s/play_%d.ppm", g_play_dir, pass);
        const int wr = frec_ppm(op, px, t->d.width, t->d.height, &sum);
        if (rewrite) play_vs_rec(px, t->d.width, t->d.height, crop, pass);
        { char sm[200]; snprintf(sm, sizeof sm, "帧回放：第 %d 遍 与载回存储同址同描述却另建一份的 累计 %llu 次（应为 0，有则前 8 次逐条红行在上）", pass, (unsigned long long)rp_res_frec_share_miss()); play_log(sm); }   // 写回关的遍（只作计时）出图本来就可能与录时不同，不比
        free(px);
        if (rewrite) play_end_cmp(pass);   // 写回开着的每遍帧末：找第一张分叉的贴图（越放越偏时定哪一张先漂）
        if (pass == 0) first = hsh; else if (hsh != first) same = 0;
        if (ts1 > ts0) { char tm[160]; snprintf(tm, sizeof tm, "帧回放：第 %d 遍 GPU 时间戳 帧内段 %.2f 毫秒", pass, (double)(ts1 - ts0) / 1e6); play_log(tm); }
        snprintf(m, sizeof m, "帧回放：第 %d 遍 %u 次提交执行完，GPU 忙 帧内段 %.2f 毫秒 + 前置传输 %.2f 毫秒、提交到完成墙钟 %.2f 毫秒，出图 %ux%u 格式 %d 摘要 %016llx 平均亮度 %.1f → %s", pass, nsub, busy_ms, pre_ms, wall_ms,
                 t->d.width, t->d.height, t->d.format, (unsigned long long)hsh, (double)sum / 3 / ((double)t->d.width * t->d.height), !wr ? op : "（存不了）");
        play_log(m);
    }
    fclose(sf);
    snprintf(m, sizeof m, "帧回放：%d 遍出图摘要%s", N, same ? "逐遍相同" : "【不同】（同一帧放几遍结果不一样：有跨遍状态没恢复或不确定性）"); play_log(m);
    return 1;
}
