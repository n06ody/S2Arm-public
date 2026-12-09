// 上屏（对齐 nvn_mtl.m present_now @15500 一带的裁剪与等比贴合；nvn_present_fit.h 两端共用）。
// 现在的做法：游戏调上屏时在调用线程上直接取一张交换链图、把游戏的贴图按比例贴上去、呈现。
// 还没接：独立的上屏线程与显示节拍（按住 N 拍、选帧、虚拟拍）、实际上屏时刻（后端没有这项能力时按交给呈现引擎的时刻记）、后处理与抗锯齿缩放。
#include <dlfcn.h>
#include <time.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include "rp_exec.h"
#include "rp_shader.h"
#include "rp_fps_seg.h"
#include "rp_res.h"
#include "nvn_hitch.h"
// 弱链接[replay]：nvn_gpu_hitch_take
// 弱链接[replay]：nvn_vk_pipe_demand_hitch_take
// 弱链接[replay]：nvn_gpu_memory_budget
#pragma weak nvn_gpu_hitch_take
#pragma weak nvn_vk_pipe_demand_hitch_take
#pragma weak nvn_gpu_memory_budget
// 弱链接[replay]：rp_tex_afbc_take
#pragma weak rp_tex_afbc_take
#include "nvn_unimpl.h"
#include "nvn_plat.h"
#include "nvn_dirty.h"
#include "nvn_present_fit.h"
#include "nvn_mtl.h"
#include "platform/plat.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// 弱链接[replay]：rp_shader_live_compile_take
#pragma weak rp_shader_live_compile_take
// 弱链接[replay]：nvn_gpu_seg_cost_take
void nvn_gpu_seg_cost_take(uint64_t out[8]) __attribute__((weak));   // 后端命令段成本读数（安卓 Vulkan 后端提供；没有就全 0）
// 弱链接[replay]：nvn_vk_diag_report_window
void nvn_vk_diag_report_window(void) __attribute__((weak));

// 弱链接登记（tools/weak_link_decl.py，场合 replay = 回放核心宿主单测）：后端 / 首用模块的可选件，缺实现时地址为空、走不到调用
// 弱链接[replay]：s2a_direct_diag_frame
__attribute__((weak)) void s2a_direct_diag_frame(void);
// 弱链接[replay]：rp_shader_tally_window
__attribute__((weak)) void rp_shader_tally_window(void);
// 弱链接[replay]：nvn_gpu_stats
// 弱链接[replay]：s2a_cpatch_present_aspect（runtime/src/cpatch.c：社区满屏补丁开着时游戏按这个画幅画世界、出 16:9 尺寸的图，上屏拉满到它；没开 0。回放核心宿主单测不链运行时）
__attribute__((weak)) double s2a_cpatch_present_aspect(void);

enum { PT_RING = 256 };
// 上屏线程的线程 CPU 时间（#1501 差距 9，旧层 nvn_vk_frame_stats.c 的「墙钟 vs 线程 CPU」）：相邻两次成功上屏之间，
// 墙钟走了多少、这条线程自己用了多少 CPU。两者接近 = 线程一直在跑（游戏 CPU 模拟与回放都在这条线程上）；
// CPU 远小于墙钟 = 线程被换出、在等锁或在等 GPU。只比同一线程的两次上屏：跨线程相减没有意义（旧层实测出过 22839 毫秒的假数），记成跨线程样本、不计。
static pthread_mutex_t g_tc_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_tc_tid; static int g_tc_have;
static uint64_t g_tc_wall0, g_tc_cpu0;                           // 上一次上屏时的墙钟 / 线程 CPU（纳秒）
static uint64_t g_tc_wall, g_tc_cpu, g_tc_n, g_tc_cross;          // 窗口累计：同线程样本的墙钟、CPU、样本数；跨线程样本数
// 弱链接[replay]：nvn_gpu_gputime_win_take（后端调试读数 nvk_diag 的 GPUTIME 位 的窗口累计：GPU 段内纳秒 / 段间空着纳秒 / 段数，取走清零）
void nvn_gpu_gputime_win_take(uint64_t out[3]) __attribute__((weak));
static uint64_t tc_thread_cpu_ns(void) { struct timespec t; return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) ? 0 : (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static pthread_mutex_t g_pmu = PTHREAD_MUTEX_INITIALIZER;
static nvn_gpu_surface g_surf; static int g_hz;
static uint64_t g_ticket;                     // 已发出的票号（从 1 起）
static double g_shown[PT_RING];               // 票号 → 上屏时刻（秒）；0 = 还没结果，-1 = 丢了
static uint64_t g_n_shown, g_n_dropped;
// 诊断读数：相邻两次交上屏隔了多久，按显示节拍分桶（30 帧的游戏在 120 Hz 屏上应当全落在 29–37.5 毫秒那一桶；
// 落到 37.5–46 毫秒 = 这一帧晚了一个刷新周期）。平均帧率看不出「多数帧准点、少数帧晚一拍」和「每帧都慢一点」的区别。
static uint64_t g_gap_last, g_gap_bucket[5];
// 帧间隔直方图（1 毫秒一格，最后一格 = 255 毫秒及以上）：窗口末尾算 p50 / p99 / 最长 / >33 毫秒帧数。
// 验收要「平均帧、p99、>33 ms 帧数」，分桶只能看个大概，直方图能直接出这三个数。
static uint32_t g_gap_hist[256];
static uint64_t g_gap_over33;   // 超过 33 毫秒的帧数（精确按纳秒判，不走直方图取整）
// 管线缓存局中写盘在触发线程上的耗时：后端 nvn_gpu_stats 报的进程累计纳秒（pipe_cache_save_trigger_ns），
// 帧边界取一次差分。nvn_gpu_stats 是后端契约里的诊断入口（线程 [任意]）；宿主回放单测不链后端，
// 这里按弱引用处理（同 rp_entry.c 的 nvn_ft_written）：没有实现时这一项显示 0，不改变既有日志与回放语义。
// 只在上屏线程、只在长帧日志打开时查（nvn_gpu_stats 要锁后端、走一遍统计表）。
extern void nvn_gpu_stats(nvn_gpu_stat_fn fn, void *user, int take) __attribute__((weak));
struct plc_ns_rd { uint64_t ns; int got; };
static uint64_t g_plc_ns_last;   // 上次取到的累计值（只在 [上屏] 动）
static void plc_ns_cb(void *user, const char *name, uint64_t value) {
    if (strcmp(name, "pipe_cache_save_trigger_ns")) return;
    ((struct plc_ns_rd *)user)->ns = value;
    ((struct plc_ns_rd *)user)->got = 1;
}
static uint64_t plc_save_ns_frame(void) {
    if (!nvn_gpu_stats) return 0;   // 没有后端读数（宿主单测 / 后端没开）：这一项显示 0
    struct plc_ns_rd rd = {0, 0};
    nvn_gpu_stats(plc_ns_cb, &rd, 0);   // take = 0：后端别的读数还有消费者，别在这里清零
    if (!rd.got) return 0;
    uint64_t d = rd.ns - g_plc_ns_last;   // 进程累计只增
    g_plc_ns_last = rd.ns;
    return d;
}
static void frame_gap_note(void) {
    uint64_t now = plat_now_ns(), d = g_gap_last ? now - g_gap_last : 0; g_gap_last = now;
    if (!d) return;
    int k = d < 29000000ull ? 0 : d < 37500000ull ? 1 : d < 46000000ull ? 2 : d < 54000000ull ? 3 : 4;
    __atomic_fetch_add(&g_gap_bucket[k], 1, __ATOMIC_RELAXED);
    uint32_t ms = (uint32_t)(d / 1000000ull); if (ms > 255) ms = 255;
    __atomic_fetch_add(&g_gap_hist[ms], 1, __ATOMIC_RELAXED);
    if (d > 33333333ull) __atomic_fetch_add(&g_gap_over33, 1, __ATOMIC_RELAXED);
    // 长帧日志（缺省关，排查顿卡时开）：一次超过 80 毫秒就把上一帧的账打出来——回放花了多久、画了多少笔、提交几次，
    // 以及本帧回放各分项花在哪（分项账见 rp_exec.c「逐帧分项账」；每帧只取一次、取即清零）。
    // 开关与逐帧分项账共用 rp_fr_perf_on() 缓存的那一个值（nvk_hitch_log）。
    static int hl = -1;
    uint64_t ex = 0, dr = 0, sb = 0; rp_frame_take(&ex, &dr, &sb);   // 每帧都取（不清账时相邻两帧会累加，读数会虚高）
    if (hl < 0) hl = rp_fr_perf_on();
    if (hl) {
        uint64_t fr[RP_FR_N]; rp_fr_perf_take(fr);   // 本帧分项：与回放账同一个帧边界，每帧只取一次
        fr[RP_FR_PLC] = plc_save_ns_frame();          // 管线缓存写盘：后端统计项的帧差分
        {   // 缺页：ru_minflt 帧差分（与 S3 微基准同口径）
            static long lf;
            struct rusage ru;
            if (getrusage(RUSAGE_SELF, &ru) == 0) { fr[RP_FR_MINFLT] = ru.ru_minflt >= lf ? (uint64_t)(ru.ru_minflt - lf) : (uint64_t)ru.ru_minflt; lf = ru.ru_minflt; }
        }
        nvn_hitch_frame hb = {0}, hd = {0};
        if (nvn_gpu_hitch_take) nvn_gpu_hitch_take(&hb);
        if (nvn_vk_pipe_demand_hitch_take) nvn_vk_pipe_demand_hitch_take(&hd);
        fr[RP_FR_IMG_N] = hb.img_n; fr[RP_FR_IMG_NS] = hb.img_ns;
        fr[RP_FR_BUF_ALLOC_NS] = hb.buf_alloc_ns; fr[RP_FR_BUF_MAP_NS] = hb.buf_map_ns; fr[RP_FR_VIEW_NS] = hb.view_ns;
        fr[RP_FR_STG_CP_NS] = hb.stg_memcpy_ns; fr[RP_FR_STG_REC_NS] = hb.stg_record_ns;
        fr[RP_FR_STG_NEW_N] = hb.stg_new_n; fr[RP_FR_STG_NEW_B] = hb.stg_new_bytes;
        fr[RP_FR_STG_HIT] = hb.stg_hit; fr[RP_FR_STG_MISS] = hb.stg_miss; fr[RP_FR_STG_EVICT] = hb.stg_evict;
        fr[RP_FR_DEM_WAIT_NS] = hd.demand_wait_ns; fr[RP_FR_DEM_WAIT_N] = hd.demand_wait_n; fr[RP_FR_DEM_QMAX] = hd.demand_qmax;
        fr[RP_FR_DEM_CMP_NS] = hd.demand_compile_ns; fr[RP_FR_DEM_CMP_N] = hd.demand_compile_n; fr[RP_FR_DEM_CMP_MAX] = hd.demand_compile_max_ns;
        fr[RP_FR_DEM_CPU] = hd.demand_cpu_bits;
        static int hms = -1; if (hms < 0) { hms = nvn_plat_flag("nvk_hitch_ms", 80); if (hms < 1) hms = 80; }   // 长帧日志的门槛（毫秒，缺省 80）：查 25–30 毫秒级的顿卡时调低
        if (d > (uint64_t)hms * 1000000ull) {
            char lb[2048], db[1024];
            rp_hitch_line(lb, sizeof lb, d, ex, dr, sb, fr);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "present", lb);
            rp_hitch_detail_line(db, sizeof db, fr);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "present", db);
        }
        static uint64_t hf;
        if (++hf % 300 == 0) {   // 每 300 帧一行：贴图建→首用帧差 + 只读显存预算
            uint64_t n = 0, p50 = 0, p90 = 0;
            if (rp_tex_gap_take(&n, &p50, &p90) > 0) {
                char tb[220];
                snprintf(tb, sizeof tb, "texfirst(近300帧)：n=%llu p50=%lluf p90=%lluf（≥2 帧 %s）", (unsigned long long)n,
                         (unsigned long long)p50, (unsigned long long)p90, p50 >= 2 ? "满足 tp_tick 门槛" : "不足 2 帧");
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", tb);
            }
            uint64_t use = 0, bud = 0;
            if (nvn_gpu_memory_budget && nvn_gpu_memory_budget(&use, &bud)) {
                char mb[160];
                snprintf(mb, sizeof mb, "membudget: usage=%lluMiB budget=%lluMiB", (unsigned long long)(use >> 20), (unsigned long long)(bud >> 20));
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", mb);
            }
        }
    }
}
static void rp_frame_gap_take(uint64_t out[5]) { for (int i = 0; i < 5; i++) out[i] = __atomic_exchange_n(&g_gap_bucket[i], 0, __ATOMIC_RELAXED); }
// 取走直方图并算 p50 / p99 / 最长 / >33 毫秒帧数（毫秒；空窗口返回 0）
static void rp_frame_hist_take(double *p50, double *p99, double *mx, uint64_t *over33) {
    uint64_t h[256], tot = 0; *p50 = *p99 = *mx = 0;
    *over33 = __atomic_exchange_n(&g_gap_over33, 0, __ATOMIC_RELAXED);
    for (int i = 0; i < 256; i++) { h[i] = __atomic_exchange_n(&g_gap_hist[i], 0, __ATOMIC_RELAXED); tot += h[i]; }
    if (!tot) return;
    uint64_t acc = 0, n50 = (tot + 1) / 2, n99 = (tot * 99 + 99) / 100;
    for (int i = 0; i < 256; i++) {
        if (!h[i]) continue;
        acc += h[i];
        if (!*p50 && acc >= n50) *p50 = (double)i;
        if (!*p99 && acc >= n99) *p99 = (double)i;
        if (h[i]) *mx = (double)i;
    }
}

// 平台件在窗口挂上 / 摘下时调。摘下时保证返回后核心不再用旧的面。
static void on_shown_dup(void *ctx, const nvn_gpu_shown *sh) { (void)ctx; (void)sh; }   // nvk_diag_present_dup 多交的那几次：不回调
// 上屏补帧（开关 nvk_present_pump = 目标 Hz，缺省 0 = 关）：系统调频（GameFpsDetect / AISched 的 agpFPS）按看到的上屏节奏定目标帧率，
//   再把 GPU 频率压到「忙时 ≈ 当前帧间隔」——9 帧时它认为 9 帧够了，GPU 越省频率越低，自我锁定（01-路线/帧率杠杆重评_2026-11-23.md）。
//   补帧线程在没有新帧的时候按目标节奏把最近一帧再交一次（同一张图，画面不变），让系统看到目标帧率的上屏节奏，从而给够频率。
//   交上屏和真帧共用 g_pmu（取窗口图 / 交上屏对同一个窗口必须串行）。补的那几次不回调、不计入我们自己的帧数。
static int g_pump_ready; static uint64_t g_pump_last_ns; static int g_pump_hz = -1; static uint64_t g_pump_n;
static uint64_t pump_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void *pump_main(void *arg) {
    (void)arg;
    for (;;) {
        const int hz = g_pump_hz > 0 ? g_pump_hz : 30; const uint64_t iv = 1000000000ull / (uint64_t)hz;
        struct timespec ts = {0, (long)(iv / 2)}; nanosleep(&ts, NULL);   // 半个间隔看一次，补帧落在间隔的 1.0–1.5 倍之间
        pthread_mutex_lock(&g_pmu);
        const uint64_t now = pump_now();
        if (g_surf && g_pump_ready && now - g_pump_last_ns >= iv) {   // 后端按留底再交一次（repeat_last）：不碰游戏贴图（游戏每帧都画进同一张，直接再交会交出半成品）
            nvn_gpu_drawable dr; nvn_gpu_err e = {0}; nvn_gpu_present_desc rd; memset(&rd, 0, sizeof rd); rd.repeat_last = 1;
            if (nvn_gpu_ok(nvn_gpu_drawable_acquire(g_surf, 5000000ull, NULL, &dr, &e))) {
                if (nvn_gpu_ok(nvn_gpu_present(g_surf, &dr, &rd, g_ticket, on_shown_dup, NULL, &e))) g_pump_n++;   // 失败时 present 已把 drawable 收回（契约：只交回一次）
            }
            g_pump_last_ns = now;
        }
        pthread_mutex_unlock(&g_pmu);
    }
    return NULL;
}
void rp_present_set_surface(nvn_gpu_surface s, int display_hz) {
    pthread_mutex_lock(&g_pmu);
    g_surf = s; g_hz = s ? display_hz : 0;
    if (!s) g_pump_ready = 0;
    // 补帧开关在挂窗口时（平台线程）读一次。不能在上屏路径里读：上屏跑在游戏线程上，在那条线程上第一次读一个新开关名，
    //   会改写线程局部的开关表——11-23 实测这样会让画面整体发白（原因没查清，疑似和游戏线程的线程局部存储冲突），见 02-知识库 补帧一文
    if (s && g_pump_hz < 0) { g_pump_hz = nvn_plat_flag("nvk_present_pump", 0);   /* 缺省关：跨帧重叠之后叠加无收益；30 = 开 */ if (g_pump_hz < 0) g_pump_hz = 0; if (g_pump_hz > 120) g_pump_hz = 120;
        if (g_pump_hz) { pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&th, &at, pump_main, NULL) != 0) g_pump_hz = 0;
            pthread_attr_destroy(&at);
            char b[120]; snprintf(b, sizeof b, "上屏补帧：%s（nvk_present_pump=%d Hz）", g_pump_hz ? "开" : "线程起不来，关", g_pump_hz); nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b); } }
    { extern int nvn_gpu_present_keep_last; nvn_gpu_present_keep_last = g_pump_hz > 0; }
    pthread_mutex_unlock(&g_pmu);
}
int nvn_be_has_window(void) { pthread_mutex_lock(&g_pmu); int r = g_surf != NULL; pthread_mutex_unlock(&g_pmu); return r; }
int nvn_be_display_hz(void) { pthread_mutex_lock(&g_pmu); int r = g_hz; pthread_mutex_unlock(&g_pmu); return r; }

static void on_shown(void *user, const nvn_gpu_shown *s) {   // 持 g_pmu 的 present 里被后端回调，或后端的回调线程：只写自己的槽
    (void)user;
    double at = s->status == NVN_GPU_SHOWN_AT ? s->at : s->status == NVN_GPU_SHOWN_UNKNOWN ? (double)plat_now_ns() / 1e9 : -1;
    __atomic_store(&g_shown[s->ticket % PT_RING], &at, __ATOMIC_RELEASE);
}

// This backend resolves initial storage synchronously in rp_present_view below;
// there is no handoff to a separate presentation thread to prepare for.
void nvn_be_present_prepare(const tex_t *t) { (void)t; }
// 按游戏申请的帧率分段（rp_fps_seg.h）：前端每次上屏前交来此刻的交换间隔与设它的时刻；只进「分时（目标帧率）」日志，不改上屏节拍。
static _Atomic int g_tgt_itv = 1;
static _Atomic uint64_t g_tgt_set_ns;
static struct fseg_win g_fseg;   // [上屏] 线程独占
void nvn_be_present_target(int interval, uint64_t set_ns) { atomic_store_explicit(&g_tgt_itv, interval, memory_order_relaxed); atomic_store_explicit(&g_tgt_set_ns, set_ns, memory_order_relaxed); }
static void fseg_out(const char *line) { nvn_plat_log(NVN_PLAT_LOG_INFO, "present", line); }

// ---------- 诊断：池查找统计（开关 debug.s2a.pool_stats=1，缺省关；#1368 三档读数）----------
// 每 1024 帧（上屏的帧边界，回放线程）打一行，会话收尾再打一行；开着时 0 值也打。行形态（nvn_plat_log：logcat + 宿主日志）：
//   S2A_POOLSTATS v=1 why=frame|end frames=<开着以来的帧数> fast_hits=<n> memo_hits=<n> lookups=<n> span_index_hits=<n> exec_ns=<n> submits=<n>
// 各项口径（都是累计值，差分由离线算）：
//   fast_hits       = rp_pool_fast_hits()：池查找「上次命中的池」快路命中（rp_entry.c 的计数，线程内）
//   memo_hits       = 线程内备忘命中（rp_pool_memo_stats 的 hits）
//   lookups         = 池查找总次数（rp_pool_memo_stats 的 lookups：备忘开着时每次查找都先进备忘计一次；备忘关着时为 0）
//   span_index_hits = 写跟踪取范围有序索引（#1133，nvn_dirty_span_stats）答的次数——这是另一张索引，不是池查找快路，单列不混
//   exec_ns / submits = 开着以来最外层回放（每条提交的命令列表）的累计用时，与队列提交次数（rp_exec_totals 的差：与长帧日志同源，回放侧不另记）
// 计数都是回放线程自己的（线程内）；收尾那一行用最后一帧的快照（收尾可能不在回放线程上跑）。
static struct { int on; unsigned frames; uint64_t fast, memo_h, memo_l, span_h, ns0, sb0; } g_ps;
static void ps_snap(void) {
    g_ps.fast = rp_pool_fast_hits();
    rp_pool_memo_stats(&g_ps.memo_h, &g_ps.memo_l);
    uint64_t xs = 0, xn = 0; nvn_dirty_span_stats(&g_ps.span_h, &xs, &xn);
}
static void ps_line(const char *why) {
    uint64_t ens = 0, en = 0; rp_exec_totals(&ens, &en); ens -= g_ps.ns0; en -= g_ps.sb0;
    char b[320]; snprintf(b, sizeof b, "S2A_POOLSTATS v=1 why=%s frames=%u fast_hits=%llu memo_hits=%llu lookups=%llu span_index_hits=%llu exec_ns=%llu submits=%llu",
                          why, g_ps.frames, (unsigned long long)g_ps.fast, (unsigned long long)g_ps.memo_h, (unsigned long long)g_ps.memo_l, (unsigned long long)g_ps.span_h,
                          (unsigned long long)ens, (unsigned long long)en);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "poolstats", b);
}
void rp_pool_stats_frame(void) {
    const int on = nvn_plat_flag("pool_stats", 0) == 1;   // 帧边界读一次开关
    if (on != g_ps.on) {
        if (on) { g_ps.frames = 0; rp_exec_totals(&g_ps.ns0, &g_ps.sb0); }
        g_ps.on = on;
    }
    if (!on) return;
    ps_snap();
    if (!(++g_ps.frames & 1023)) ps_line("frame");
}
void rp_pool_stats_end(void) {
    if (!g_ps.on) return;
    ps_line("end");
    g_ps.on = 0;
}
// 弱链接[replay]：nvn_gpu_pass_store_take
void nvn_gpu_pass_store_take(uint64_t out[12]) __attribute__((weak));   // 后端推迟定存储（backend_vulkan.c）的读数，取走即清零；各项含义见该函数
// 弱链接[replay]：nvn_gpu_thin_take
void nvn_gpu_thin_take(uint64_t out[12]) __attribute__((weak));   // 后端薄通道（backend_vulkan.c「薄通道」）的读数，取走即清零；各项含义见该函数
// 后端回写暂存自动选择（android/native/nvn/backend_vulkan_land_auto.inc）：每次上屏交一次取图 / 上屏耗时与累计绘制笔数；没有这个后端的平台地址为空就不调。
// 弱链接[replay]：nvn_gpu_land_auto_present
void nvn_gpu_land_auto_present(uint64_t now, uint64_t acquire, uint64_t present, uint64_t draws, int target, double period_s) __attribute__((weak));
// 逐帧帧日志（android/native/nvn/nvn_vk_frame_log.c，debug.s2a.frame_log，缺省关；#1501 D①）：成功上屏记一条，带取图 / 交上屏的 CPU 耗时。
//   原先只有旧层（mtl_vk_shim.c）在上屏点调，新回放层这里不调，nvk 直连下帧日志整份是空的。
//   弱引用：回放核心宿主单测与鸿蒙不链帧日志，地址为空就不调；开关关着时函数里只判一次缓存标志。
// 弱链接[replay]：s2a_frame_log_present_timed
void s2a_frame_log_present_timed(uint64_t acquire_ns, uint64_t present_ns) __attribute__((weak));
// ADPF 帧负载上报（android/native/adpf_hint.c；原先只接在旧层 mtl_vk_shim.c，缺省的新回放层构建不编它，CPU 调度器一直拿不到帧负载）：
//   上一次出图返回标记生产起点。这次出图前更新目标，接受呈现后按同一帧号登记 CPU 工作。
//   图形会话等对应呈现段 GPU 完成才上报端到端工作。没有显示面时关会话。
//   序号独立计（不借票号：票号在出图锁里发，ADPF 不该在出图锁里调）。弱引用：回放核心宿主单测与鸿蒙不链 ADPF，地址为空就不调。
// 弱链接[replay]：s2a_adpf_work_begin
void s2a_adpf_work_begin(uint64_t seq) __attribute__((weak));
// 弱链接[replay]：s2a_adpf_frame_end
void s2a_adpf_frame_end(int64_t target_ns, uint64_t seq) __attribute__((weak));
// 弱链接[replay]：s2a_adpf_present_result
void s2a_adpf_present_result(uint64_t seq, int accepted) __attribute__((weak));
// 弱链接[replay]：s2a_adpf_invisible
void s2a_adpf_invisible(void) __attribute__((weak));
static _Atomic uint64_t g_adpf_seq;
static void tex_fold_log_window(void) {
    struct rp_tex_fold_stats stats;
    rp_tex_fold_stats_take(&stats);
    const uint64_t *counts = stats.counts;
    uint64_t rejected = 0, fallback = 0;
    for (int i = RP_TF_DISABLED; i < RP_TF_FALL_ALIAS; i++) rejected += counts[i];
    for (int i = RP_TF_FALL_ALIAS; i < RP_TF_N; i++) fallback += counts[i];
    const uint64_t hit = counts[RP_TF_HIT];
    char line[1024];
    // 原路径整图清除在通道外，固定录一个 full_barrier，不另开通道。
    // 这里记回放计划实际替掉的命令，不估算 GPU 执行耗时或全帧净屏障数。
    snprintf(line, sizeof line,
             "window attempts=%llu parked=%llu whole_hit=%llu rejected=%llu fallback=%llu "
             "saved_clear=%llu saved_full_barrier=%llu saved_pass=0 "
             "disabled=%llu shape=%llu storage=%llu view_policy=%llu format_value=%llu "
             "view_failed=%llu park_order=%llu park_ref=%llu "
             "alias=%llu capacity=%llu clear_boundary=%llu read=%llu buffer=%llu transfer=%llu "
             "boundary=%llu list_end=%llu subrect_RenderArea=%llu subrect_expanded=0 subrect_fallback=%llu pass_mode=%llu target=%llu "
             "open_pass_cuts=%llu read_pass_cuts=%llu barrier=%llu delayed=%llu delayed_hit=%llu "
             "delayed_fallback=%llu crossed_passes=%llu",
             (unsigned long long)(hit + rejected + fallback), (unsigned long long)(hit + fallback),
             (unsigned long long)hit, (unsigned long long)rejected, (unsigned long long)fallback,
             (unsigned long long)hit, (unsigned long long)hit,
             (unsigned long long)counts[RP_TF_DISABLED], (unsigned long long)counts[RP_TF_SHAPE],
             (unsigned long long)counts[RP_TF_STORAGE], (unsigned long long)counts[RP_TF_VIEW_POLICY],
             (unsigned long long)counts[RP_TF_FORMAT_VALUE], (unsigned long long)counts[RP_TF_VIEW_FAILED],
             (unsigned long long)counts[RP_TF_PARK_ORDER], (unsigned long long)counts[RP_TF_PARK_REF],
             (unsigned long long)counts[RP_TF_FALL_ALIAS], (unsigned long long)counts[RP_TF_FALL_FULL],
             (unsigned long long)counts[RP_TF_FALL_CLEAR], (unsigned long long)counts[RP_TF_FALL_READ],
             (unsigned long long)counts[RP_TF_FALL_BUFFER], (unsigned long long)counts[RP_TF_FALL_TRANSFER],
             (unsigned long long)counts[RP_TF_FALL_BOUNDARY], (unsigned long long)counts[RP_TF_FALL_END],
             (unsigned long long)counts[RP_TF_FALL_AREA], (unsigned long long)counts[RP_TF_FALL_AREA],
             (unsigned long long)counts[RP_TF_FALL_PASS], (unsigned long long)counts[RP_TF_FALL_TARGET],
             (unsigned long long)(stats.read_cuts + stats.other_cuts), (unsigned long long)stats.read_cuts,
             (unsigned long long)counts[RP_TF_FALL_BARRIER], (unsigned long long)stats.delayed,
             (unsigned long long)stats.delayed_hit, (unsigned long long)stats.delayed_fallback,
             (unsigned long long)stats.crossed_passes);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "tex-clear-fold", line);
}

#if defined(__ANDROID__)
int s2a_android_set_thread_nice(int nice_value) __attribute__((weak));
#endif
static uint64_t present_impl(const tex_t *t, double period_s, const int crop[4], int *accepted);
// 弱链接[replay]：nvk_warm_gate_wait（android/native/nvn/nvn_warm.c，首次预热：贵的计算管线建完再出第一帧；放行后只读一个标志）
void nvk_warm_gate_wait(void) __attribute__((weak));
uint64_t nvn_be_present(const tex_t *t, double period_s, const int crop[4]) {
    // 首次预热的首帧等待放在这里最前面、不持任何锁。原先在后端 nvn_gpu_present 里等，那时 present_impl_ 正握着 g_pmu，
    //   宿主页面每 250 毫秒取一次上屏计数（rp_present_stats 要 g_pmu）就卡住，整个 ArkTS 主线程冻在等待前那一帧：
    //   加载页不动、「先开始玩」点不了（11-30 真机：首帧前等 11.7 秒，进度条从 +3 到 +17 秒一动不动）
    if (nvk_warm_gate_wait) nvk_warm_gate_wait();
#if defined(__ANDROID__)
    static _Thread_local int t_pres_qos_set;
    if (!t_pres_qos_set) { t_pres_qos_set = 1; if (s2a_android_set_thread_nice) s2a_android_set_thread_nice(-4); }
#endif
    pthread_mutex_lock(&g_pmu); const int surf = g_surf != NULL; pthread_mutex_unlock(&g_pmu);
    const uint64_t seq = atomic_load_explicit(&g_adpf_seq, memory_order_relaxed);
    if (!surf) { if (s2a_adpf_invisible) s2a_adpf_invisible(); }
    else if (seq && s2a_adpf_frame_end) {
        const double ns = period_s * 1e9;
        s2a_adpf_frame_end(ns > 0 && ns < 9.0e18 ? (int64_t)ns : 0, seq);
    }
    int accepted = 0;
    const uint64_t ticket = present_impl(t, period_s, crop, &accepted);
    if (surf && seq && s2a_adpf_present_result) s2a_adpf_present_result(seq, accepted);
    const uint64_t next = atomic_fetch_add_explicit(&g_adpf_seq, 1, memory_order_relaxed) + 1;
    if (surf && s2a_adpf_work_begin) s2a_adpf_work_begin(next);
    return ticket;
}
static uint64_t present_impl_(const tex_t *t, double period_s, const int crop[4], int *accepted);
static uint64_t present_impl(const tex_t *t, double period_s, const int crop[4], int *accepted) {
    static long n; RP_TC("s2a.frame", ++n); RP_TB("s2a:present"); uint64_t r = present_impl_(t, period_s, crop, accepted); RP_TE(); return r;
}
static uint64_t present_impl_(const tex_t *t, double period_s, const int crop[4], int *accepted) {   // period_s：交给回写暂存自动选择（nvn_gpu_land_auto_present）
    rp_pool_stats_frame();   // 池统计（开关 pool_stats；关着每帧只读一次开关，回放与池查找路径不动）
    rp_tm_frame_end();   // 一帧结束：刚结束的是采样帧就记一帧，再定下一帧要不要逐步计时（分时抽样，#1103）
    pthread_mutex_lock(&g_pmu);
    uint64_t ticket = ++g_ticket; double zero = 0;
    __atomic_store(&g_shown[ticket % PT_RING], &zero, __ATOMIC_RELEASE);
    nvn_gpu_shown drop = {ticket, NVN_GPU_SHOWN_DROPPED, 0};
    if (!g_surf || !t) { on_shown(NULL, &drop); g_n_dropped++; pthread_mutex_unlock(&g_pmu); if (t) nvn_unimpl("present", "no_window", t); return ticket; }
    nvn_gpu_view v = rp_present_view(t);   // 上屏视图不走可淘汰缓存：iOS present 直接拿贴图对象
    if (!v) { on_shown(NULL, &drop); g_n_dropped++; pthread_mutex_unlock(&g_pmu); return ticket; }
    nvn_gpu_err err = {0}; nvn_gpu_drawable dr; nvn_gpu_rc r = {NVN_GPU_OK};
    struct timespec a0, a1; clock_gettime(CLOCK_MONOTONIC, &a0);
    for (int attempt = 0; attempt < 2; attempt++) {
        r = nvn_gpu_drawable_acquire(g_surf, 100000000ull, NULL, &dr, &err);
        if (r.code != NVN_GPU_E_OUTDATED) break;
        nvn_gpu_rc rb = nvn_gpu_surface_rebuild(g_surf, &err);   // 窗口尺寸 / 旋转变了：换一代交换链再取
        if (!nvn_gpu_ok(rb)) { r = rb; break; }
    }
    clock_gettime(CLOCK_MONOTONIC, &a1);
    const uint64_t acquire_ns = (uint64_t)(a1.tv_sec - a0.tv_sec) * 1000000000ull + (uint64_t)a1.tv_nsec - (uint64_t)a0.tv_nsec;
    if (!nvn_gpu_ok(r)) {
        on_shown(NULL, &drop); g_n_dropped++;
        pthread_mutex_unlock(&g_pmu);
        if (r.code == NVN_GPU_E_DEVICE) {
            // 设备丢失：之后每帧都取不到图。不能和「没空闲图」一样悄悄丢——首次与 2 的幂次报红、带累计帧数，计数进未接表（present / device_lost）
            uint64_t k = nvn_unimpl("present", "device_lost", t);
            if (k && !(k & (k - 1))) {
                char b[320]; snprintf(b, sizeof b, "设备已丢失，本帧不上屏（累计第 %llu 帧）：%s", (unsigned long long)k, err.why);
                nvn_plat_log(NVN_PLAT_LOG_RED, "present", b);
            }
        } else if (r.code != NVN_GPU_E_TIMEOUT && nvn_unimpl("present", "acquire_failed", t) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "present", err.why);
        return ticket;
    }
    { extern uint64_t g_rp_present_fence, g_rp_present_prev_fence; extern uint64_t nvn_be_last_fence(void);
      __atomic_store_n(&g_rp_present_prev_fence, __atomic_load_n(&g_rp_present_fence, __ATOMIC_RELAXED), __ATOMIC_RELEASE); __atomic_store_n(&g_rp_present_fence, nvn_be_last_fence(), __ATOMIC_RELEASE); }   // nvk_wait_log：分本帧 / 上一帧
    nvn_gpu_present_desc d; memset(&d, 0, sizeof d);
    // 缩放滤镜：缺省双线性。玩家选「画质提升 = 2D 专用」（S2A_SCALING_FILTER=Nearest）时的最近邻由后端按平台设置定
    //   （backend_vulkan_wsi.inc wsi_compose_blit）：回放核心按分层规矩不读环境变量（native-test-nvn_replay 的分层扫描）
    d.src = v; d.filter = 1;
    // 窗口原点在左下（NVN 默认）时窗口图是自下而上存的：呈现时翻过来。裁剪按存储的行号给，不用换算
    d.flip_y = (uint8_t)(rp_present_lower_left() != 0);   // 被上屏窗口建时的原点（rp_entry.c）
    int c[4]; int fit = pf_crop_fit(crop, t->d.width, t->d.height, c);
    if (fit >= 0) memcpy(d.crop, c, sizeof c);   // 非法裁剪：按整张显示
    double cw = d.crop[2] > 0 ? (double)d.crop[2] : (double)t->d.width, ch = d.crop[3] > 0 ? (double)d.crop[3] : (double)t->d.height;
    // 社区满屏补丁开着（自适应画幅 / 定画幅变体）：游戏按补丁画幅画世界、出的仍是 16:9 尺寸的图，按补丁画幅拉满（同 Metal 上屏 nvn_mtl.m present_blit）；
    //   这时画面本就按屏幕比例画好，不再走下面的显示层铺满选项
    const double ca = s2a_cpatch_present_aspect ? s2a_cpatch_present_aspect() : 0;
    pf_vp vp = ca > 0 ? pf_viewport(dr.w, dr.h, ca, 1) : pf_viewport(dr.w, dr.h, cw, ch);
    // 游戏这一帧的画面矩形（铺满方式裁之前；游戏没给裁剪 = 整张），交给宿主把触点换回游戏坐标
    const int32_t game_rect[4] = {d.crop[2] > 0 ? d.crop[0] : 0, d.crop[3] > 0 ? d.crop[1] : 0, (int32_t)cw, (int32_t)ch};
    if (!(ca > 0)) {   // 铺满方式（nvk_present_fill，缺省 0 = 等比加黑边，与改前相同）：1 = 拉伸到整屏（画面与屏的比例差 ≤ 15% 才拉）；
        //   2 = 等比放大、裁掉多出的边（窄屏裁左右、宽屏裁上下，角上的界面可能被裁；比例差 1%–30% 才裁）。
        //   这是显示层的选项：游戏自己没有按屏幕比例出图时用，不改游戏的出图尺寸。矩形怎么算见 nvn_present_fit.h pf_fill。
        static int fill = -1; static unsigned tick;
        if (fill < 0 || !(++tick & 255)) fill = nvn_plat_flag("nvk_present_fill", 0);   // 每 256 帧重读一次，局中可切
        if (fill > 0) {
            const int src[4] = {d.crop[2] > 0 ? d.crop[0] : 0, d.crop[3] > 0 ? d.crop[1] : 0, (int)cw, (int)ch}; int fc[4];
            if (pf_fill(fill, dr.w, dr.h, src, fc, &vp) == 2) { d.crop[0] = fc[0]; d.crop[1] = fc[1]; d.crop[2] = fc[2]; d.crop[3] = fc[3]; }
        }
    }
    d.dst[0] = (int32_t)(vp.x + 0.5); d.dst[1] = (int32_t)(vp.y + 0.5); d.dst[2] = (int32_t)(vp.w + 0.5); d.dst[3] = (int32_t)(vp.h + 0.5);
    if (d.dst[0] + d.dst[2] > (int32_t)dr.w) d.dst[2] = (int32_t)dr.w - d.dst[0];
    if (d.dst[1] + d.dst[3] > (int32_t)dr.h) d.dst[3] = (int32_t)dr.h - d.dst[1];
    {   // 宿主触屏（可选，弱符号；没有的宿主为空）：画面最终摆在交换链图的哪个矩形、显示的是游戏画面的哪一块。
        //   宿主拿它把窗口里的点换算成游戏触点，与上屏同一套算式，不另算一遍（铺满方式 1 / 2、加黑边都随它）
        // 弱链接[replay]：s2a_present_placed
        extern void s2a_present_placed(const int32_t dst[4], uint32_t target_w, uint32_t target_h,
                                       const int32_t game_rect[4], const int32_t shown_rect[4]) __attribute__((weak));
        if (s2a_present_placed) {
            const int32_t shown[4] = {d.crop[2] > 0 ? d.crop[0] : game_rect[0], d.crop[3] > 0 ? d.crop[1] : game_rect[1],
                                      d.crop[2] > 0 ? d.crop[2] : game_rect[2], d.crop[3] > 0 ? d.crop[3] : game_rect[3]};
            s2a_present_placed(d.dst, dr.w, dr.h, game_rect, shown);
        }
    }
    uint64_t present_ns;
    { struct timespec p0, p1; clock_gettime(CLOCK_MONOTONIC, &p0);
      r = nvn_gpu_present(g_surf, &dr, &d, ticket, on_shown, NULL, &err);
      clock_gettime(CLOCK_MONOTONIC, &p1); present_ns = (uint64_t)(p1.tv_sec - p0.tv_sec) * 1000000000ull + (uint64_t)p1.tv_nsec - (uint64_t)p0.tv_nsec; rp_perf_add(RP_PERF_PRESENT_NS, present_ns); }
    {   // 判别实验（debug.s2a.nvk_diag_present_dup，缺省 0）：同一张图再多交 N 次上屏。只用来看系统的游戏调度是不是按「看到的上屏次数」猜目标帧率；
        // 多交的不回调、不计入我们自己的帧数（「分时」那行的帧率仍是真帧率），但系统和帧率角标看到的是 (1+N) 倍。
        static int dup = -1; if (dup < 0) dup = nvn_plat_flag("nvk_diag_present_dup", 0);
        for (int k = 0; k < dup && k < 3 && nvn_gpu_ok(r); k++) {
            nvn_gpu_drawable dr2; nvn_gpu_err e2 = {0};
            if (!nvn_gpu_ok(nvn_gpu_drawable_acquire(g_surf, 100000000ull, NULL, &dr2, &e2))) break;
            if (!nvn_gpu_ok(nvn_gpu_present(g_surf, &dr2, &d, ticket, on_shown_dup, NULL, &e2))) break;
        }
    }
    if (g_pump_hz > 0 && nvn_gpu_ok(r)) { g_pump_ready = 1; g_pump_last_ns = pump_now(); }   // 后端已顺手留底（持 g_pmu）
    nvn_gpu_view_release(v);   // 录完就放：后端段按引用保活到段完成
    if (nvn_gpu_ok(r)) {
        *accepted = 1;
        if (s2a_direct_diag_frame) s2a_direct_diag_frame();
        if (s2a_frame_log_present_timed) s2a_frame_log_present_timed(acquire_ns, present_ns);
        if (rp_shader_live_compile_take) {
            struct rp_shader_live_compile_stats live;
            rp_shader_live_compile_take(&live);
            if (live.enqueued || live.wait_ns || live.pending || live.fallback || live.timeout || live.compiled) {
                char b[400];
                snprintf(b, sizeof b, "现编帧 %llu：排队 %llu、提交等待 %.3f ms、暂缓 %llu、启动失败回退 %llu、无结果 %llu；编译线程跑完 %llu 份、合计 %.3f ms、最长 %.3f ms",
                         (unsigned long long)rp_frame(), (unsigned long long)live.enqueued, live.wait_ns / 1e6,
                         (unsigned long long)live.pending, (unsigned long long)live.fallback, (unsigned long long)live.timeout,
                         (unsigned long long)live.compiled, live.compile_ns / 1e6, live.compile_max_ns / 1e6);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
            }
        }
        {   // 分时读数：每 5 秒一行（帧率低的时候「每 600 帧」等不到）
            static uint64_t t_last, n_last, d_last; struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
            if (nvn_gpu_land_auto_present) {
                nvn_gpu_land_auto_present(now, acquire_ns, present_ns, rp_present_draw_count(),
                                          atomic_load_explicit(&g_tgt_itv, memory_order_relaxed), period_s);
            }
            if (!t_last) t_last = now;
            { const uint64_t cpu = tc_thread_cpu_ns(); if (cpu) rp_present_tc_note(now, cpu); }
            rp_perf_add(rp_sub_tid() == (long)(uintptr_t)pthread_self() ? RP_PERF_SUB_TID_SAME : RP_PERF_SUB_TID_OTHER, 1);   // 三条时间线：最近一次提交是不是也在上屏这条线程上
            fseg_frame(&g_fseg, now, atomic_load_explicit(&g_tgt_itv, memory_order_relaxed), atomic_load_explicit(&g_tgt_set_ns, memory_order_relaxed));
            if (now - t_last >= 5000000000ull) {
                if (nvn_vk_diag_report_window) nvn_vk_diag_report_window();
                uint64_t pf[RP_PERF_N], nd = 0, nsk = 0; rp_perf_take(pf); rp_draw_stats(&nd, &nsk);
                { char pb[1024]; if (rp_pipe_fail_summary(pb, sizeof pb)) nvn_plat_log(NVN_PLAT_LOG_INFO, "present", pb); }   // 图形管线失败分类：有新失败 / 新挡下的窗口才打
                uint64_t fr = g_n_shown + 1 - n_last; double sec = (double)(now - t_last) / 1e9, f = fr ? (double)fr : 1.0;
                const double fs = pf[RP_PERF_TM_FRAMES] ? (double)pf[RP_PERF_TM_FRAMES] : 1.0;   // 逐步计时那几项只在采样帧里计：按计时过的帧数求每帧值（#1103）
                // b 也给下面「分时（通道，每帧）」用：那一行格式串就有 600 多字节、填数后最坏约 770，原来 768 时行尾的结束原因分账被截
                char b[1024]; snprintf(b, sizeof b, "分时：%.1f 秒上屏 %llu 帧（每秒 %.1f）；每帧：绘制 %.0f 笔、队列提交 %.1f 次共 %.1f 毫秒（其中交后端 %.1f）、等围栏 %.1f 次共 %.1f 毫秒（其中等同步 %.1f 次 %.1f 毫秒、Finish %.1f 次 %.1f 毫秒）；段从提交到完成平均 %.1f 毫秒；回放分三段：开段 %.1f / 回放 %.1f / 收尾 %.1f 毫秒、等已完成 %.1f 次、没真等 %.1f 次；GPU 忙 %.1f 毫秒；通道 %.1f 个、交上屏 %.1f 毫秒",
                                      sec, (unsigned long long)fr, (double)fr / sec, (double)(nd - d_last) / f, (double)pf[RP_PERF_SUBS] / f, (double)pf[RP_PERF_SUBMIT_NS] / 1e6 / f, (double)pf[RP_PERF_COMMIT_NS] / 1e6 / f,
                                      (double)(pf[RP_PERF_WAIT_N] + pf[RP_PERF_WAIT_FIN_N]) / f, (double)(pf[RP_PERF_WAIT_NS] + pf[RP_PERF_WAIT_FIN_NS]) / 1e6 / f,
                                      (double)pf[RP_PERF_WAIT_N] / f, (double)pf[RP_PERF_WAIT_NS] / 1e6 / f,
                                      (double)pf[RP_PERF_WAIT_FIN_N] / f, (double)pf[RP_PERF_WAIT_FIN_NS] / 1e6 / f,
                                      pf[RP_PERF_DONE_N] ? (double)pf[RP_PERF_DONE_NS] / 1e6 / (double)pf[RP_PERF_DONE_N] : 0.0,
                                      (double)pf[RP_PERF_SUB_PRE_NS] / 1e6 / f, (double)pf[RP_PERF_SUB_EXEC_NS] / 1e6 / f, (double)pf[RP_PERF_SUB_POST_NS] / 1e6 / f,
                                      (double)pf[RP_PERF_WAIT_ALREADY_N] / f, (double)pf[RP_PERF_WAIT_FAKED_N] / f, (double)pf[RP_PERF_GPU_BUSY_NS] / 1e6 / f,
                                      (double)pf[RP_PERF_PASSES] / f, (double)pf[RP_PERF_PRESENT_NS] / 1e6 / f);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                {   // 命令段固定成本（剖面 11-28：开段 / 交段约占回放线程 17%）：各种段每帧几个、开段与交段的墙钟、其中取池重置、时间戳查询池新建 / 复用
                    uint64_t sc[8] = {0}; if (nvn_gpu_seg_cost_take) nvn_gpu_seg_cost_take(sc);
                    char sb[512]; snprintf(sb, sizeof sb, "分时（命令段，每帧）：主段 %.1f、前置传输段 %.1f、中途交段 按笔数 %.1f / 超长通道 %.1f / 遮挡复位 %.1f、旁路段 %.2f、补点亮 %.2f；"
                        "后端 开段 %.1f 次共 %.2f 毫秒（新建命令池 %.2f 个、取池加重置 %.2f 毫秒）、交段 %.1f 次共 %.2f 毫秒；时间戳查询池 新建 %.2f / 复用 %.2f 个",
                        (double)pf[RP_PERF_SEG_MAIN] / f, (double)pf[RP_PERF_SEG_PRE] / f, (double)pf[RP_PERF_SEG_CUT_DRAWS] / f, (double)pf[RP_PERF_SEG_CUT_PASS] / f, (double)pf[RP_PERF_SEG_CUT_OCC] / f,
                        (double)pf[RP_PERF_SEG_SIDE] / f, (double)pf[RP_PERF_SEG_LIGHT] / f,
                        (double)sc[0] / f, (double)sc[1] / 1e6 / f, (double)sc[3] / f, (double)sc[2] / 1e6 / f, (double)sc[4] / f, (double)sc[5] / 1e6 / f, (double)sc[6] / f, (double)sc[7] / f);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", sb);
                }
                snprintf(b, sizeof b, "分时（异步回放估算，每帧）：回放 %.1f 毫秒、同线程两次提交之间游戏自己 %.1f 毫秒；回放挪出游戏线程后可省：1 档（每次提交前跑空）%.1f、2 档上限 %.1f 毫秒；"
                                      "等的是最近一次提交的栅栏 %.1f 次（异步后要整条跑空）",
                         (double)pf[RP_PERF_SUBMIT_NS] / 1e6 / f, (double)pf[RP_PERF_AR_GAP_NS] / 1e6 / f, (double)pf[RP_PERF_AR_OVL1_NS] / 1e6 / f,
                         (double)pf[RP_PERF_AR_OVL2_NS] / 1e6 / f, (double)pf[RP_PERF_WAIT_LATEST_N] / f);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                if (rp_shader_tally_window) rp_shader_tally_window();   // 「程序累计」随分时窗口打（有变化才打）：全靠预热建好的局里也读得到
                {   // 上屏线程 CPU（见 rp_present_tc_note）：每样本 = 相邻两次上屏
                    uint64_t tc[4]; rp_present_tc_take(tc); const double tn = tc[2] ? (double)tc[2] : 1.0;
                    snprintf(b, sizeof b, "分时（上屏线程 CPU，每帧）：两次上屏之间墙钟 %.1f 毫秒、本线程 CPU %.1f 毫秒（占 %.0f%%）；同线程样本 %llu、跨线程样本 %llu（不计）",
                             (double)tc[0] / 1e6 / tn, (double)tc[1] / 1e6 / tn, tc[0] ? 100.0 * (double)tc[1] / (double)tc[0] : 0.0, (unsigned long long)tc[2], (unsigned long long)tc[3]);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                    // 三条时间线（同一个 5 秒窗口、每帧）：游戏线程（提交 + 上屏都在它上面时）CPU 用在哪 / GPU 真正执行多久（段首尾时间戳，开关 nvk_diag 的 GPUTIME 位）/ 谁在等谁。
                    //   游戏线程不在 CPU 上 = 墙钟 − CPU；其中等 GPU（同步 + Finish）= 等待墙钟 − 等待里的 CPU。GPU 段间空着 = GPU 在等下一段交上来。
                    { uint64_t gw[3] = {0, 0, 0}; if (nvn_gpu_gputime_win_take) nvn_gpu_gputime_win_take(gw);
                      const double wall = (double)tc[0] / 1e6 / tn, cpu = (double)tc[1] / 1e6 / tn;
                      const double sw = (double)pf[RP_PERF_SUBMIT_NS] / 1e6 / f, sc = (double)pf[RP_PERF_SUBMIT_CPU_NS] / 1e6 / f;
                      const double ww = (double)(pf[RP_PERF_WAIT_NS] + pf[RP_PERF_WAIT_FIN_NS]) / 1e6 / f, wc = (double)pf[RP_PERF_WAIT_CPU_NS] / 1e6 / f;
                      char tl[600];
                      snprintf(tl, sizeof tl, "三条时间线（每帧）：墙钟 %.1f 毫秒；游戏线程 CPU %.1f（提交回放 CPU %.1f / 墙钟 %.1f，等 GPU 墙钟 %.1f / CPU %.1f，其余 CPU %.1f）、不在 CPU 上 %.1f（其中等 GPU %.1f）；"
                               "GPU 段内 %.1f、段间空着 %.1f（%.1f 段，%s）；提交与上屏同线程 %llu / 不同 %llu",
                               wall, cpu, sc, sw, ww, wc, cpu - sc - wc, wall - cpu, ww - wc,
                               (double)gw[0] / 1e6 / f, (double)gw[1] / 1e6 / f, (double)gw[2] / f, nvn_gpu_gputime_win_take && gw[2] ? "时间戳" : "无时间戳读数（需开启 debug.s2a.nvk_diag 的 GPUTIME 位）",
                               (unsigned long long)pf[RP_PERF_SUB_TID_SAME], (unsigned long long)pf[RP_PERF_SUB_TID_OTHER]);
                      nvn_plat_log(NVN_PLAT_LOG_INFO, "present", tl); } }
                snprintf(b, sizeof b, "分时（绘制各步，每帧毫秒）：取程序 %.1f、顶点流与索引 %.1f、取贴图视图 %.1f、开通道与取管线 %.1f、动态状态与顶点缓冲 %.1f、绑定 %.1f、后端绘制 %.1f、收尾 %.1f；回放按命令分：绘制类 %.1f、其余 %.1f",
                         (double)pf[RP_PERF_D_PROG] / 1e6 / fs, (double)pf[RP_PERF_D_PREP] / 1e6 / fs, (double)pf[RP_PERF_D_TEX] / 1e6 / fs, (double)(pf[RP_PERF_D_PASS] + pf[RP_PERF_D_PIPE]) / 1e6 / fs, (double)pf[RP_PERF_D_DYN] / 1e6 / fs, (double)pf[RP_PERF_D_BIND] / 1e6 / fs, (double)pf[RP_PERF_D_DRAW] / 1e6 / fs, (double)pf[RP_PERF_D_TAIL] / 1e6 / fs,
                          (double)pf[RP_PERF_EXEC_DRAW_NS] / 1e6 / f, (double)pf[RP_PERF_EXEC_OTHER_NS] / 1e6 / f);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                if (g_pump_hz > 0) { static uint64_t pn0; snprintf(b, sizeof b, "上屏补帧：每秒补 %.1f 次（目标 %d Hz），真帧每秒 %.1f", (double)(g_pump_n - pn0) / sec, g_pump_hz, (double)fr / sec); pn0 = g_pump_n; nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b); }
                { extern void rp_view_memo_stats(uint64_t *, uint64_t *); static uint64_t vh0, vm0; uint64_t vh, vm; rp_view_memo_stats(&vh, &vm);
                  if (vh + vm > vh0 + vm0) { extern void rp_view_memo_why(uint64_t *); static uint64_t w0[5]; uint64_t w[5]; rp_view_memo_why(w);
                    snprintf(b, sizeof b, "取视图备忘：每帧命中 %.0f、未中 %.0f；作废原因每帧 登记 %.0f 序号 %.0f 放存储等 %.0f 钉轮 %.0f，窗口外 %.0f", (double)(vh - vh0) / f, (double)(vm - vm0) / f,
                             (double)(w[0] - w0[0]) / f, (double)(w[1] - w0[1]) / f, (double)(w[2] - w0[2]) / f, (double)(w[3] - w0[3]) / f, (double)(w[4] - w0[4]) / f); memcpy(w0, w, sizeof w0); nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b); }
                  vh0 = vh; vm0 = vm; }
                { char ops[420]; rp_exec_dump_ops(ops, sizeof ops); char lb[1200];
                  snprintf(lb, sizeof lb, "分时（其余命令里最费时的）：%s；派发 %.1f 次共 %.1f 毫秒（取程序 %.1f、取资源 %.1f、间接携程 %.1f、收通道 %.1f、取管线与绑定与交后端 %.1f；每次扫 %.1f 项）、换目标 %.1f 次（其中收通道共 %.1f 毫秒）、收通道 %.1f 次",
                           ops[0] ? ops : "（开关 nvk_exec_tm 关着）", (double)pf[RP_PERF_DISP_N] / f, (double)pf[RP_PERF_DISP_TOT_NS] / 1e6 / fs, (double)pf[RP_PERF_DISP_SHADER_NS] / 1e6 / fs, (double)pf[RP_PERF_DISP_RESOLVE_NS] / 1e6 / fs, (double)pf[RP_PERF_DISP_IND_NS] / 1e6 / fs, (double)pf[RP_PERF_DISP_FLUSH_NS] / 1e6 / fs, (double)pf[RP_PERF_DISP_BIND_NS] / 1e6 / fs,
                           pf[RP_PERF_DISP_N] ? (double)pf[RP_PERF_DISP_ENTS] / (double)pf[RP_PERF_DISP_N] : 0.0, (double)pf[RP_PERF_SETRT_N] / f,
                           (double)pf[RP_PERF_SETRT_END_NS] / 1e6 / fs, (double)pf[RP_PERF_PASSEND_N] / f);
                  nvn_plat_log(NVN_PLAT_LOG_INFO, "present", lb); }
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                {   // 游戏发的丢弃（前端计数，弱符号：单测不链前端时不打）
                    // 弱链接[replay]：g_nvn_discard_col
                    // 弱链接[replay]：g_nvn_discard_ds
                    extern uint64_t g_nvn_discard_col __attribute__((weak)), g_nvn_discard_ds __attribute__((weak));
                    static uint64_t dc0, dd0;
                    if (&g_nvn_discard_col && &g_nvn_discard_ds) {
                        uint64_t dc = __atomic_load_n(&g_nvn_discard_col, __ATOMIC_RELAXED), dd = __atomic_load_n(&g_nvn_discard_ds, __ATOMIC_RELAXED);
                        char db[160]; snprintf(db, sizeof db, "分时（游戏发的丢弃）：每帧丢颜色 %.1f 次、丢深度模板 %.1f 次", (double)(dc - dc0) / f, (double)(dd - dd0) / f);
                        nvn_plat_log(NVN_PLAT_LOG_INFO, "present", db); dc0 = dc; dd0 = dd; } }
                if ((pf[RP_PERF_SPLIT_RESERVED] || pf[RP_PERF_SUB_MID_EXHAUSTED])) {
                    char msg[192];
                    snprintf(msg, sizeof msg, "分时（提交中间值）：保留余量而未切段 %llu 次，落回或遮挡复位无可用中间值 %llu 次",
                             (unsigned long long)pf[RP_PERF_SPLIT_RESERVED], (unsigned long long)pf[RP_PERF_SUB_MID_EXHAUSTED]);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", msg);
                }
                { char sb[260]; snprintf(sb, sizeof sb, "分时（交段）：显卡空着时提早交 %.1f 段/帧（nvk_split_idle）、通道中间交 %.1f 段/帧（nvk_split_pass，因反馈快照没交 %.1f 次）；显卡空等（CPU 侧估计）每帧：等游戏 %.1f、等回放 %.1f、交后端 %.1f 毫秒", (double)pf[RP_PERF_SPLIT_IDLE] / f, (double)pf[RP_PERF_SPLIT_PASS] / f, (double)pf[RP_PERF_SPLIT_PASS_FB] / f, (double)pf[RP_PERF_IDLE_GAME_NS] / 1e6 / f, (double)pf[RP_PERF_IDLE_REPLAY_NS] / 1e6 / f, (double)pf[RP_PERF_IDLE_SUBMIT_NS] / 1e6 / f); nvn_plat_log(NVN_PLAT_LOG_INFO, "present", sb); }
                {   // 抽样说明（另起一行、不改原有各行的格式）：绘制各步 / 开通道细分 / 贴图解析的等锁与持锁三处按计时过的帧数求每帧值（#1103）
                    char tb[260]; snprintf(tb, sizeof tb, "分时（计时抽样）：每 %u 帧（最长隔 1 秒）完整计 1 帧，本窗口计了 %llu 帧；绘制各步、开通道细分、贴图解析的等锁与持锁按计时的帧数求每帧毫秒（nvk_tm_full=1 每帧都计）",
                                           rp_tm_stride(), (unsigned long long)pf[RP_PERF_TM_FRAMES]);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", tb); }
                snprintf(b, sizeof b, "分时（开通道与取管线细分，每帧毫秒）：开通道 %.2f、取管线 %.2f（其中后端取与设 %.2f）；全部通道开始：取附件视图 %.2f、屏障 %.2f、后端开通道 %.2f、记写过 %.2f",
                         (double)pf[RP_PERF_D_PASS] / 1e6 / fs, (double)pf[RP_PERF_D_PIPE] / 1e6 / fs, (double)pf[RP_PERF_D_PGET] / 1e6 / fs,
                         (double)pf[RP_PERF_PB_VIEW] / 1e6 / fs, (double)pf[RP_PERF_PB_BAR] / 1e6 / fs, (double)pf[RP_PERF_PB_BE] / 1e6 / fs, (double)pf[RP_PERF_PB_MARK] / 1e6 / fs);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                snprintf(b, sizeof b, "分时（贴图解析，每帧）：等锁 %.2f 毫秒、持锁 %.2f 毫秒、没见过的序号 %.1f 个、新建视图 %.1f 个、内容检查按纪元跳过 %.0f 次；影子附件 %.2f 毫秒；新贴图：后端建 %.2f 毫秒、扫存储 %.2f 毫秒、上传 %.1f 张 %.2f 毫秒、填零 %.1f 张 %.2f 毫秒、改由通道清零 %.1f 张",
                         (double)pf[RP_PERF_RES_LOCK] / 1e6 / fs, (double)pf[RP_PERF_RES_INIT] / 1e6 / fs, (double)pf[RP_PERF_RES_NEW] / f, (double)pf[RP_PERF_RES_VIEWMAKE] / f, (double)pf[RP_PERF_TEX_EPOCH] / f, (double)pf[RP_PERF_PB_SHADOW] / 1e6 / f,
                         (double)pf[RP_PERF_RES_MAKE] / 1e6 / f, (double)pf[RP_PERF_RES_SCAN] / 1e6 / f, (double)pf[RP_PERF_RES_UPN] / f, (double)pf[RP_PERF_RES_UP] / 1e6 / f, (double)pf[RP_PERF_RES_ZERON] / f, (double)pf[RP_PERF_RES_ZERO] / 1e6 / f, (double)pf[RP_PERF_RES_ZDEFER] / f);
                snprintf(b + strlen(b), sizeof b - strlen(b), "；内容检查：纪元没命中 %.0f 次、逐页比对 %.0f 页", (double)pf[RP_PERF_TEX_EPOCH_MISS] / f, (double)pf[RP_PERF_TEX_CHECK_PAGES] / f);   // 缺省常开、只计数：纪元快路没跳成的次数与逐页比的页数（上限）
                if (pf[RP_PERF_TEX_LOG_N] || pf[RP_PERF_TEX_LOG_FALLBACK])   // 脏页日志（nvk_buf_dirtylog）开着才有
                    snprintf(b + strlen(b), sizeof b - strlen(b), "；按脏页日志核对 %.0f 次（读事件 %.0f 条）、日志不可用退回逐页 %.2f 次", (double)pf[RP_PERF_TEX_LOG_N] / f, (double)pf[RP_PERF_TEX_LOG_EV] / f, (double)pf[RP_PERF_TEX_LOG_FALLBACK] / f);
                if (pf[RP_PERF_TEX_UNARMED])   // 上传时加保护没落地（下一次必重传）
                    snprintf(b + strlen(b), sizeof b - strlen(b), "；上传时加保护没落地 %llu 次（窗口合计，下一次重传）", (unsigned long long)pf[RP_PERF_TEX_UNARMED]);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                snprintf(b, sizeof b, "分时（通道，每帧）：%.1f 个，共 %.1f 百万像素；颜色附件载入 %.1f 个；挂深度模板的 %.1f 个，其中整个通道没用到它的 %.1f 个；只有 0–1 笔绘制的 %.1f 个（挂深度模板 %.1f / 不挂 %.1f，共 %.1f 百万像素；一笔都没画的 %.1f 个）；同目标续接 %.1f 次、挂起清除 %.1f 条、缩小区域 %.1f 个（共 %.1f 百万像素）、影子附件 %.1f 个（影子图新建 %.1f、其中换格式或尺寸重建 %.1f、复用 %.1f）；开着的通道被结束的原因：换目标 %.1f、通道中途的整屏清除 %.1f、同一提交里第二次同步 %.1f、超长通道中途先交 %.1f、着色器写之后的游戏屏障 %.1f",
                         (double)pf[RP_PERF_PASSES] / f, (double)pf[RP_PERF_P_KPIX] / 1e3 / f, (double)pf[RP_PERF_P_LOADC] / f, (double)pf[RP_PERF_P_DS] / f, (double)pf[RP_PERF_P_DS_IDLE] / f, (double)pf[RP_PERF_P_ONE] / f, (double)pf[RP_PERF_P_TINY_DS] / f, (double)pf[RP_PERF_P_TINY_NODS] / f, (double)pf[RP_PERF_P_TINY_KPIX] / 1e3 / f, (double)pf[RP_PERF_P_CLEARONLY] / f, (double)pf[RP_PERF_P_CONT] / f, (double)pf[RP_PERF_P_PARK] / f, (double)pf[RP_PERF_P_AREA] / f, (double)pf[RP_PERF_P_AREA_KPIX] / 1e3 / f, (double)pf[RP_PERF_P_SHADOW] / f, (double)pf[RP_PERF_P_SHADOW_NEW] / f, (double)pf[RP_PERF_P_SHADOW_SWAP] / f, (double)pf[RP_PERF_P_SHADOW_REUSE] / f, (double)pf[RP_PERF_P_CUT_RT] / f, (double)pf[RP_PERF_P_CUT_CLEAR] / f, (double)pf[RP_PERF_P_CUT_XFER] / f, (double)pf[RP_PERF_P_CUT_LONG] / f, (double)pf[RP_PERF_P_CUT_BAR] / f);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                if (nvn_gpu_pass_store_take) {   // 推迟定存储（常开计数，nvk_defer_store / nvk_ro_depth）：省掉保存 = 改 NONE；改 DONT_CARE 恒 0（没有「之后不读」的证据来源）；省掉载入 = 深度不挂（nvk_ds_none）
                    uint64_t q[12] = {0}; nvn_gpu_pass_store_take(q);
                    snprintf(b, sizeof b, "分时（推迟定存储，每帧）：定过 %.1f 个通道（排成待定 %.1f、按实际定 %.1f；强制保守：等录制线程前 %.1f、录制线程见清空 %.1f、超时 %.1f；没排成 %.1f、槽用完 %.1f）；"
                             "省掉保存（改 NONE）%.1f 面 %.0f KB；改 DONT_CARE 0 面；只读深度 %.1f 个 %.0f KB；省掉载入（深度不挂）%.1f 个 %.0f KB",
                             (double)q[0] / f, (double)q[6] / f, (double)q[7] / f, (double)q[8] / f, (double)q[9] / f, (double)q[10] / f, (double)q[5] / f, (double)q[11] / f,
                             (double)q[1] / f, (double)q[2] / f, (double)q[3] / f, (double)q[4] / f, (double)pf[RP_PERF_P_DSNONE] / f, (double)pf[RP_PERF_P_DSNONE_KB] / f);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b); }
                if (nvn_gpu_thin_take) {   // 薄通道（常开计数）：a 空通道整段不开（nvk_thin_empty）；b 挂起清除单独落地的原因、纯清除通道改通道外清（nvk_thin_clear）；c 第一笔整片盖满的颜色不载入（nvk_thin_fs）
                    uint64_t q[12] = {0}; nvn_gpu_thin_take(q);
                    snprintf(b, sizeof b, "分时（薄通道，每帧）：空通道不开 %.1f 段（省掉载入 %.1f 面、保存 %.1f 面，共 %.0f KB）；挂起清除单独落地 %.1f 组（提交收尾 %.1f、通道外操作 %.1f、被读 %.1f、换到别名目标 %.1f、挂起表满 %.1f），其中改通道外清 %.1f 个（省掉白载入 %.1f 面）；第一笔整片盖满的颜色不载入 %.1f 面 %.0f KB（候选笔 %.1f：状态不行 %.1f、位置判不出 %.1f、没盖满 %.1f）",
                             (double)q[0] / f, (double)q[1] / f, (double)q[2] / f, (double)q[3] / f,
                             (double)(pf[RP_PERF_P_LAND_SUBMIT] + pf[RP_PERF_P_LAND_OUT] + pf[RP_PERF_P_LAND_READ] + pf[RP_PERF_P_LAND_ALIAS] + pf[RP_PERF_P_LAND_FULL]) / f,
                             (double)pf[RP_PERF_P_LAND_SUBMIT] / f, (double)pf[RP_PERF_P_LAND_OUT] / f, (double)pf[RP_PERF_P_LAND_READ] / f, (double)pf[RP_PERF_P_LAND_ALIAS] / f, (double)pf[RP_PERF_P_LAND_FULL] / f,
                             (double)pf[RP_PERF_P_THIN_CLR] / f, (double)pf[RP_PERF_P_THIN_CLR_LOADS] / f,
                             (double)q[8] / f, (double)q[9] / f, (double)q[4] / f, (double)q[5] / f, (double)q[6] / f, (double)q[7] / f);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b); }
                { static uint64_t sup0; uint64_t s1 = rp_pass_superset_count(); if (s1 != sup0) { snprintf(b, sizeof b, "超集通道：每帧 %.1f 笔因此没收通道", (double)(s1 - sup0) / f); nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b); sup0 = s1; } }
                if (pf[RP_PERF_P_CUT_VSW] || pf[RP_PERF_P_CUT_BAR]) {   // 为着色器写的先后结束的通道（rp_pass.c rp_pass_barrier / rp_pass_sb_hit）；行格式照安卓（跑局脚本在读），游戏屏障拆的次数也在上面「通道」读数行尾
                    snprintf(b, sizeof b, "分时（通道顺序，每帧）：着色器写之后游戏屏障拆 %.2f 次、前光栅写与本通道已有访问同址拆 %.2f 次",
                             (double)pf[RP_PERF_P_CUT_BAR] / f, (double)pf[RP_PERF_P_CUT_VSW] / f);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                }
                if (pf[RP_PERF_BINST_HZ] || pf[RP_PERF_BINST_ONE] || pf[RP_PERF_BINST_SCAN]) {
                    snprintf(b, sizeof b, "分时（间接绘制 base instance 拷贝，每帧）：批量前移拷贝 %.1f 笔、回退逐笔 %.1f 笔（其中为它收了开着的通道 %.1f 次）、前移扫描 %.1f 次、前移了没用上 %.1f 笔",
                             (double)pf[RP_PERF_BINST_HZ] / f, (double)pf[RP_PERF_BINST_ONE] / f, (double)pf[RP_PERF_BINST_CUT] / f, (double)pf[RP_PERF_BINST_SCAN] / f, (double)pf[RP_PERF_BINST_WASTE] / f);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                }
                rp_pass_reload_report();
                snprintf(b, sizeof b, "分时（绑定，每帧）：整组没重建直接沿用 %.0f 个、整组重建后没发的阶段 %.0f 个、段内切片表命中 %.0f 块；可沿用却没用成：命令变 %.0f、段变 %.0f、全局写代号变 %.0f、贴图登记代号变 %.0f、程序变 %.0f、base_instance 变 %.0f、换过管线 %.0f、逐项校验不过 %.0f", (double)pf[RP_PERF_BIND_FAST] / f, (double)pf[RP_PERF_BIND_SKIP] / f, (double)pf[RP_PERF_BIND_SLICE_HIT] / f,
                         (double)pf[RP_PERF_KEEP_F_CMD] / f, (double)pf[RP_PERF_KEEP_F_SEG] / f, (double)pf[RP_PERF_KEEP_F_GEN] / f, (double)pf[RP_PERF_KEEP_F_REG] / f,
                         (double)pf[RP_PERF_KEEP_F_PG] / f, (double)pf[RP_PERF_KEEP_F_BI] / f, (double)pf[RP_PERF_KEEP_F_PIPESET] / f, (double)pf[RP_PERF_KEEP_F_ITEMS] / f);
                tex_fold_log_window();
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                { uint64_t bt_tot = 0, bt_be = 0, bt_n = 0; rp_bind_tm_take(&bt_tot, &bt_be, &bt_n);
                  uint64_t bt_drv = 0, bt_buf = 0, bt_rest = 0; rp_bind_tm_take2(&bt_drv, &bt_buf, &bt_rest);
                  uint64_t bt_alloc = 0, bt_copy = 0; rp_bind_tm_take3(&bt_alloc, &bt_copy);
                  snprintf(b, sizeof b, "分时（绑定重建，每帧）：重建 %.0f 次共 %.2f 毫秒（交后端 %.2f；暂存与构造 %.2f，其中驱动段 %.2f、常量缓冲与支持块 %.2f、其它 %.2f；暂存里申请 %.2f、拷贝 %.2f）；常量缓冲暂存 %.0f 次共 %.0f KB（去重后真落暂存 %.0f KB；其中程序自带常量段 %.0f 次；交后端异步填 %.0f 次、改内存前等填完 %.0f 次（代拷 %.0f 笔共 %.0f KB、撞上录制线程正在拷 %.0f 次）；有还没落地的 GPU 写、直接绑镜像 %.0f 次）、段内切片表命中 %.0f 块；改 / 拷游戏内存的命令改在 GPU 上做 %.0f 次",
                           (double)bt_n / f, (double)bt_tot / 1e6 / f, (double)bt_be / 1e6 / f, (double)(bt_tot - bt_be) / 1e6 / f,
                           (double)bt_drv / 1e6 / f, (double)bt_buf / 1e6 / f, (double)bt_rest / 1e6 / f,
                           (double)bt_alloc / 1e6 / f, (double)bt_copy / 1e6 / f,
                           (double)pf[RP_PERF_UBO_N] / f, (double)pf[RP_PERF_UBO_KB] / f, (double)pf[RP_PERF_UBO_STAGED_B] / 1024.0 / f, (double)pf[RP_PERF_UBO_C1_N] / f,
                           (double)pf[RP_PERF_UBO_FILL_N] / f, (double)pf[RP_PERF_UBO_FILL_WAIT_N] / f, (double)pf[RP_PERF_UBO_FILL_STEAL_N] / f, (double)pf[RP_PERF_UBO_FILL_STEAL_B] / 1024.0 / f, (double)pf[RP_PERF_UBO_FILL_BUSY_N] / f,
                           (double)pf[RP_PERF_UBO_MIRROR_N] / f, (double)pf[RP_PERF_BIND_SLICE_HIT] / f, (double)pf[RP_PERF_BUF_GPU_ORDER_N] / f);
                  nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b); }
                { uint64_t hb[5]; rp_frame_gap_take(hb); uint64_t ht = hb[0] + hb[1] + hb[2] + hb[3] + hb[4]; if (!ht) ht = 1;
                  snprintf(b, sizeof b, "分时（上屏间隔分布）：不到 29 毫秒 %.0f%%、29–37.5 毫秒 %.0f%%、37.5–46 毫秒 %.0f%%、46–54 毫秒 %.0f%%、更长 %.0f%%",
                           100.0 * (double)hb[0] / (double)ht, 100.0 * (double)hb[1] / (double)ht, 100.0 * (double)hb[2] / (double)ht, 100.0 * (double)hb[3] / (double)ht, 100.0 * (double)hb[4] / (double)ht);
                  nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b); }
                {   // 验收口径：平均帧（上面的每秒帧数）、p50 / p99 / 最长、>33 毫秒帧数
                    double p50 = 0, p99 = 0, mx = 0; uint64_t ov = 0; rp_frame_hist_take(&p50, &p99, &mx, &ov);
                    snprintf(b, sizeof b, "分时（帧间隔）：p50 %.1f 毫秒、p99 %.1f 毫秒、最长 %.1f 毫秒、超过 33 毫秒 %.0f 帧（占 %.0f%%）",
                             p50, p99, mx, (double)ov, 100.0 * (double)ov / (double)f);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b); }
                snprintf(b, sizeof b, "分时（上传，每帧）：贴图整张上传 %.1f 次共 %.0f KB；池镜像同步 %.0f KB（其中直接写 %.0f KB）；缓冲解析：快路 %.0f 次、逐页慢路 %.0f 次（共查 %.0f 页）、不受写跟踪 %.0f 次（其中本次提交已同步免传 %.0f 次）", (double)pf[RP_PERF_TEX_UP_N] / f, (double)pf[RP_PERF_TEX_UP_KB] / f, (double)pf[RP_PERF_BUF_SYNC_KB] / f, (double)pf[RP_PERF_BUF_SYNC_DIRECT_KB] / f,
                         (double)pf[RP_PERF_BUF_FAST_N] / f, (double)pf[RP_PERF_BUF_SLOW_N] / f, (double)pf[RP_PERF_BUF_PAGES_N] / f, (double)pf[RP_PERF_BUF_NOSPAN_N] / f, (double)pf[RP_PERF_BUF_NOSPAN_FRESH_N] / f);
                if (pf[RP_PERF_BUF_LOG_EV] || pf[RP_PERF_BUF_LOG_WORDS] || pf[RP_PERF_BUF_LOG_REBUILD])   // 脏页追加日志（nvk_buf_dirtylog）开着才有
                    snprintf(b + strlen(b), sizeof b - strlen(b), "；脏页日志：事件 %.0f 条、求交看位图 %.0f 字、重建 %.2f 次", (double)pf[RP_PERF_BUF_LOG_EV] / f, (double)pf[RP_PERF_BUF_LOG_WORDS] / f, (double)pf[RP_PERF_BUF_LOG_REBUILD] / f);
                if (pf[RP_PERF_TEX_UP_PART])   // 线性 CPU 贴图只传脏行（upload_linear_dirty）
                    snprintf(b + strlen(b), sizeof b - strlen(b), "；线性贴图按脏行传 %.1f 次共 %.0f 行", (double)pf[RP_PERF_TEX_UP_PART] / f, (double)pf[RP_PERF_TEX_UP_ROWS] / f);
                if (pf[RP_PERF_TEX_BL_PART] || pf[RP_PERF_TEX_BL_SAME])   // 块线性 CPU 贴图：只传字节真变了的页装的矩形 / 被写的页全没变不传（upload_bl_dirty）
                    snprintf(b + strlen(b), sizeof b - strlen(b), "；块线性贴图按页传 %.1f 次共 %.0f KB、被写但没变不传 %.1f 次", (double)pf[RP_PERF_TEX_BL_PART] / f, (double)pf[RP_PERF_TEX_BL_KB] / f, (double)pf[RP_PERF_TEX_BL_SAME] / f);
                if (pf[RP_PERF_RES_N])
                    snprintf(b + strlen(b), sizeof b - strlen(b), "；解析分段：取镜像与快检 %.1f、锁等待 %.1f、慢路尾 %.1f 毫秒（%.0f 段/帧）；落地 %.0f 次共 %.0f KB、新建镜像 %.0f 次",
                             (double)pf[RP_PERF_RES_FIND_NS] / 1e6 / f, (double)pf[RP_PERF_RES_LW_NS] / 1e6 / f, (double)pf[RP_PERF_RES_LA_NS] / 1e6 / f, (double)pf[RP_PERF_RES_N] / f,
                             (double)pf[RP_PERF_LAND_N] / f, (double)pf[RP_PERF_LAND_KB] / f, (double)pf[RP_PERF_MIRROR_N] / f);
                if (pf[RP_PERF_BUF_SYNC_GW_KB])
                    snprintf(b + strlen(b), sizeof b - strlen(b), "；显卡写区间里不搬 %.0f KB", (double)pf[RP_PERF_BUF_SYNC_GW_KB] / f);
                if (pf[RP_PERF_GW_REG_N])   // 显卡写登记：收到多少条、同段合并掉多少条（落地次数 = 登记 − 合并）
                    snprintf(b + strlen(b), sizeof b - strlen(b), "；显卡写登记 %.0f 条共 %.0f KB、同段合并 %.0f 条省 %.0f KB",
                             (double)pf[RP_PERF_GW_REG_N] / f, (double)pf[RP_PERF_GW_REG_KB] / f, (double)pf[RP_PERF_GW_MERGED_N] / f, (double)pf[RP_PERF_GW_MERGED_KB] / f);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                uint64_t afbc[4];
                if (rp_tex_afbc_take && rp_tex_afbc_take(afbc)) {
                    snprintf(b, sizeof b, "afbc_rt created_no_storage=%llu upgraded_storage=%llu upgraded_view_fmt=%llu premarked_storage=%llu",
                             (unsigned long long)afbc[0], (unsigned long long)afbc[1],
                             (unsigned long long)afbc[2], (unsigned long long)afbc[3]);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                }
                if (pf[RP_PERF_MIRROR_HOIST] || pf[RP_PERF_MIRROR_OVERLAP] || pf[RP_PERF_MIRROR_FALLBACK]) {
                    snprintf(b, sizeof b, "镜像同步（本窗口）disjoint_hoisted=%llu true_overlap_split=%llu fallback_split=%llu",
                             (unsigned long long)pf[RP_PERF_MIRROR_HOIST], (unsigned long long)pf[RP_PERF_MIRROR_OVERLAP],
                             (unsigned long long)pf[RP_PERF_MIRROR_FALLBACK]);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                    rp_buf_mirror_hoist_report(b, sizeof b); nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                }
                if (pf[RP_PERF_TEX_BYTE_EQUAL] || pf[RP_PERF_TEX_BYTE_CHANGED] || nvn_plat_flag("nvk_tex_byte_equal", 2)) {
                    snprintf(b, sizeof b, "窗口合计 byte_equal_skipped=%llu byte_changed=%llu skipped_bytes=%llu",
                             (unsigned long long)pf[RP_PERF_TEX_BYTE_EQUAL], (unsigned long long)pf[RP_PERF_TEX_BYTE_CHANGED],
                             (unsigned long long)pf[RP_PERF_TEX_BYTE_SKIPPED]);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "tex-byte-equal", b);
                }
                snprintf(b, sizeof b, "缺省生效（本窗口）：clear-only 通道裁附件 %llu 个；计算写边界只回写前缀 %llu 次、少回写 %llu KB",
                         (unsigned long long)pf[RP_PERF_P_TRIM], (unsigned long long)pf[RP_PERF_LAND_PREFIX_N], (unsigned long long)(pf[RP_PERF_LAND_PREFIX_SAVED] >> 10));
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                snprintf(b, sizeof b, "分时（回写，每帧）：Finish 没等的提交 %.1f 次；做完要写回的提交 %.1f 次；事件 %.1f、计数器报告 %.1f（类型位图 %#llx）、遮挡事件 %.1f、显卡写缓冲 %.1f；这一窗口新建贴图的宽高 %d 种；本可放行、因回写改成真等的同步：所等区间带时间戳 %.1f、带事件或别的计数器或遮挡 %.1f、带显卡写缓冲 %.1f、只有之后的提交带回写 %.1f", (double)pf[RP_PERF_FIN_SKIP] / f, (double)pf[RP_PERF_FX_SUBS] / f, (double)pf[RP_PERF_FX_EVENT] / f, (double)pf[RP_PERF_FX_REPORT] / f, (unsigned long long)rp_fx_report_types(), (double)pf[RP_PERF_FX_OCC] / f, (double)pf[RP_PERF_FX_GW] / f, rp_res_new_sizes_take(), (double)pf[RP_PERF_WAIT_EFX_TS] / f, (double)pf[RP_PERF_WAIT_EFX_FX] / f, (double)pf[RP_PERF_WAIT_EFX_GW] / f, (double)pf[RP_PERF_WAIT_EFX_LATER] / f);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                {   // 写跟踪的开销：游戏写到被保护的页要走一次缺页处理，改保护要进内核
                    static uint64_t f0, p0, c0, g0, n0; uint64_t fl = 0, pr = 0, mc = 0, mpg = 0, mns = 0; nvn_dirty_stats(&fl, &pr); nvn_dirty_mp_stats(&mc, &mpg, &mns);
                    snprintf(b, sizeof b, "分时（写跟踪）：每帧缺页 %.0f 次、宿主写前解保护 %.0f 页、改保护 %.0f 次共 %.0f 页 %.1f 毫秒", (double)(fl - f0) / f, (double)(pr - p0) / f, (double)(mc - c0) / f, (double)(mpg - g0) / f, (double)(mns - n0) / 1e6 / f);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                    f0 = fl; p0 = pr; c0 = mc; g0 = mpg; n0 = mns; }
                {   // 进程段数（VMA）采样：运行时 svc_mem.c 的 s2a_android_vma_report，缺省关（S2A_VMA_REPORT=1 / debug.s2a.vma=1 开）；
                    // 每个读数窗口一行 [vma]，看段数是否只增不减（鸿蒙内核不合并相邻段）。没有运行时（单测）时 dlsym 拿不到，跳过
                    static void (*vr)(const char *); static int looked;
                    if (!looked) { vr = (void (*)(const char *))dlsym(RTLD_DEFAULT, "s2a_android_vma_report"); looked = 1; }
                    if (vr) vr("读数窗口"); }
                {   // 写跟踪取范围的有序索引（#1133）：索引答了多少次、每次访问几个节点、退回线性扫几次；池数与这一窗口的登记数。
                    // 计数是调用线程自己的，这里读到的是打印这一行的线程（回放线程）的；池数 / 登记数是全局的
                    static uint64_t xh0, xs0, xn0, ad0; uint64_t xh = 0, xs = 0, xn = 0; nvn_dirty_span_stats(&xh, &xs, &xn);
                    int dl = 0, du = 0; uint64_t da = 0; nvn_dirty_slot_stats(&dl, &du, &da);
                    snprintf(b, sizeof b, "分时（取范围索引，每帧）：索引答 %.0f 次（平均每次访问 %.1f 个节点）、退回线性扫 %.0f 次；池 %d 个（占用槽 %d）、本窗口登记 %.1f 次",
                             (double)(xh - xh0) / f, xh > xh0 ? (double)(xn - xn0) / (double)(xh - xh0) : 0.0, (double)(xs - xs0) / f, dl, du, (double)(da - ad0) / f);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                    xh0 = xh; xs0 = xs; xn0 = xn; ad0 = da; }
                {   // 线程内备忘（#974）：池查找命中多少；计数是调用线程自己的，这里读到的是打印这一行的线程（回放线程）的
                    static uint64_t ph0, pl0; uint64_t ph = 0, pl = 0; rp_pool_memo_stats(&ph, &pl);
                    snprintf(b, sizeof b, "分时（线程内备忘，每帧）：池查找 备忘命中 %.0f 次 / 共 %.0f 次", (double)(ph - ph0) / f, (double)(pl - pl0) / f);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
                    ph0 = ph; pl0 = pl; }
                fseg_emit(&g_fseg, now, fseg_out);   // 本窗口按游戏申请的交换间隔分段：每段一行（目标 / 实际帧率、达标比例、慢帧），然后开下一窗口
                t_last = now; n_last = g_n_shown + 1; d_last = nd;
            }
        }
        rp_sync_lag_present();   // 开关 nvk_sync_lag=3：补一次「本帧只放行一次同步等待」的额度
        rp_lrw_present();        // 开关 nvk_lwb_readwait：每 600 帧一行读数（缺省关直接返回）
        frame_gap_note();
        rp_capture_on_present(g_n_shown + 1);   // 调试开关 nvk_capture_frame：缺省关，先读开关就返回
        if (!g_n_shown++ || g_n_shown % 600 == 0) {   // 首帧一行，之后每 600 帧一行
            uint64_t nd = 0, ns = 0; rp_draw_stats(&nd, &ns);
            char b[300]; snprintf(b, sizeof b, "第 %llu 帧已交给呈现：源 #%llu（格式 %#x，%s）%ux%u 裁剪 %d,%d %dx%d → 屏 %ux%u 的 %d,%d %dx%d（丢 %llu）；累计绘制 %llu 笔、跳过 %llu 笔", (unsigned long long)g_n_shown,
                                  (unsigned long long)t->serial, (unsigned)t->d.format, nvn_be_tex_gpu_owned(t->serial) == 1 ? "GPU 写过" : "GPU 没写过", t->d.width, t->d.height, d.crop[0], d.crop[1], d.crop[2], d.crop[3], dr.w, dr.h, d.dst[0], d.dst[1], d.dst[2], d.dst[3], (unsigned long long)g_n_dropped,
                                  (unsigned long long)nd, (unsigned long long)ns);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
            if (nvn_unimpl_kinds()) {   // 未接项各出现了多少次（首次出现时只打一行，量级要看这里）
                char u[700], line[760]; size_t n = nvn_unimpl_dump(u, sizeof u);
                for (size_t i = 0; i < n; i++) if (u[i] == '\n') u[i] = ';'; else if (u[i] == '\t') u[i] = ' ';
                snprintf(line, sizeof line, "未接计数：%s", u); nvn_plat_log(NVN_PLAT_LOG_INFO, "present", line);
            }
            if (nvn_plat_flag("nvk_drawlog", 0)) rp_draw_log_arm(nvn_plat_flag("nvk_drawlog", 0) > 1 ? nvn_plat_flag("nvk_drawlog", 0) : 160);
            if (nvn_plat_flag("nvk_dump", 0)) rp_debug_dump_request(t->serial, g_n_shown);   // 调试开关：把这张图和它上游的贴图读回落盘   // 调试开关：接下来的 160 笔绘制逐笔出日志
        }
    } else g_n_dropped++;
    pthread_mutex_unlock(&g_pmu);
    if (!nvn_gpu_ok(r) && r.code != NVN_GPU_E_OUTDATED && nvn_unimpl("present", "present_failed", t) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "present", err.why);
    return ticket;
}
void nvn_be_present_wait(uint64_t ticket) { (void)ticket; }   // 上屏在调用线程上同步做完，返回时已交给后端
double nvn_be_presented_time(uint64_t n) {
    pthread_mutex_lock(&g_pmu); uint64_t last = g_ticket; pthread_mutex_unlock(&g_pmu);
    if (!n || n > last || last - n >= PT_RING) return n && n <= last ? -1 : 0;
    double at; __atomic_load(&g_shown[n % PT_RING], &at, __ATOMIC_ACQUIRE);
    return at;
}
// 记一次成功上屏：wall_ns = CLOCK_MONOTONIC，cpu_ns = 本线程 CLOCK_THREAD_CPUTIME_ID（调用线程即上屏线程）。
void rp_present_tc_note(uint64_t wall_ns, uint64_t cpu_ns) {
    const pthread_t me = pthread_self();
    pthread_mutex_lock(&g_tc_mu);
    if (g_tc_have) {
        if (pthread_equal(me, g_tc_tid) && wall_ns >= g_tc_wall0 && cpu_ns >= g_tc_cpu0) { g_tc_wall += wall_ns - g_tc_wall0; g_tc_cpu += cpu_ns - g_tc_cpu0; g_tc_n++; }
        else g_tc_cross++;
    }
    g_tc_tid = me; g_tc_wall0 = wall_ns; g_tc_cpu0 = cpu_ns; g_tc_have = 1;
    pthread_mutex_unlock(&g_tc_mu);
}
// 取走窗口累计（out：墙钟纳秒、CPU 纳秒、同线程样本数、跨线程样本数），取走即清零；起点保留（下一次上屏接着算）
void rp_present_tc_take(uint64_t out[4]) {
    pthread_mutex_lock(&g_tc_mu);
    out[0] = g_tc_wall; out[1] = g_tc_cpu; out[2] = g_tc_n; out[3] = g_tc_cross;
    g_tc_wall = g_tc_cpu = g_tc_n = g_tc_cross = 0;
    pthread_mutex_unlock(&g_tc_mu);
}
void rp_present_stats(uint64_t *shown, uint64_t *dropped) { pthread_mutex_lock(&g_pmu); if (shown) *shown = g_n_shown; if (dropped) *dropped = g_n_dropped; pthread_mutex_unlock(&g_pmu); }
void rp_present_reset(void) { atomic_store(&g_adpf_seq, 0);
    pthread_mutex_lock(&g_tc_mu); g_tc_have = 0; g_tc_wall = g_tc_cpu = g_tc_n = g_tc_cross = 0; pthread_mutex_unlock(&g_tc_mu);   // 新会话不与上一局的最后一次上屏配对
    pthread_mutex_lock(&g_pmu); g_surf = NULL; g_hz = 0; g_ticket = 0; g_n_shown = g_n_dropped = 0; memset(g_shown, 0, sizeof g_shown); memset(&g_fseg, 0, sizeof g_fseg); pthread_mutex_unlock(&g_pmu); }
