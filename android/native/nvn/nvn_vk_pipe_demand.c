// 首用管线后台构建（安卓新回放层）。合同见 nvn_vk_pipe_demand.h。
#include "nvn_vk_pipe_demand.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#if defined(__linux__)
#include <sched.h>
#endif

#include "nvn_pipe_pend.h"
#include "nvn_plat.h"     // nvn_plat_flag（debug.s2a.*）
#include "rp_pipe_norm.h"
#include "rp_shader.h"    // rp_shader_prog_borrow/return / struct rp_prog
#include "nvn_plat.h"     // 已有；nvn_plat_log / nvn_plat_flag
#include "nvn_hitch.h"    // 逐帧 hitch 拆账（nvk_hitch_log）
// 弱链接[pipedemand]：s2a_fu_rt_reset（nvn_first_use.c 提供；android/tools/nvn_vk_pipe_demand_test.sh 不链它）
// 弱链接[pipedemand,replay]：nvn_vk_pipe_try_cached（backend_vulkan.c 提供；android/tools/nvn_vk_pipe_demand_test.sh 与 nvk_pipe_async_draw_test.sh 可不链后端）
void s2a_fu_rt_reset(void) __attribute__((weak));   // 首用 fresh/seen 历史清表（nvn_first_use.c；弱引用，宿主缺实现就跳过）
int nvn_vk_pipe_try_cached(const nvn_gpu_pipe_desc *d, const uint8_t identity[32], nvn_gpu_pipe *out) __attribute__((weak));

// 弱链接[pipedemand,replay]：nvn_vk_pipe_vids_on（宿主夹具可不链 Vulkan 后端）
int nvn_vk_pipe_vids_on(void) __attribute__((weak));

#define DEM_MAX NVK_PP_MAX
#define DEM_STAGES 5

// 待定键：管线描述（阶段着色器句柄置空）＋ 程序内容身份。必须带身份，见头文件「关键」。
struct dem_key {
    nvn_gpu_pipe_desc desc;
    uint8_t ident[32], variant_sha[32];
};
struct dem_job {
    int used;
    nvn_gpu_pipe_desc desc;   // st[].sh 置空；后台线程用借到的程序填
    uint8_t ident[32];
    uint8_t stagemask, cold;
    uint8_t variant_sha[32];
    uint64_t gen, key_hash;             // 入队时的会话代号：停局后迟到的结果按它丢弃
};

static nvk_pp g_pp;
static _Atomic int g_pp_init;
static _Atomic int g_running, g_accepting, g_stop, g_worker_done;
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
static _Atomic int g_workers;
#endif
static pthread_t g_th;
static pthread_mutex_t g_q_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_q_cv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_life_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_stop_mu = PTHREAD_MUTEX_INITIALIZER;
static int q[DEM_MAX], qh, qn;
// 首遇在编（s2a_warm_progress 的 pending_first）：已入队（qn）＋ worker 手里正在建的那一条。入队 +1、建完 −1、
//   停局丢弃队列时减去丢掉的条数；改 qn 的地方都在 g_q_mu 下同步改它，读的一侧只读这个原子量（任何线程、不取锁）
static _Atomic long g_pend;
static struct dem_job g_jobs[DEM_MAX];
static struct nvn_pipe_demand_stats g_st;   // 原子累加
static _Atomic uint64_t g_start_lock_denials;
// 停局走了哪条路（只计数，供宿主测试按事件判，不按墙钟）：
//   busy = 另一个 stop 正持着生命周期锁，本次只关入口、不再排第二次有界等待；timeout = 有界等待到点、worker 还没退，保留归属
static _Atomic uint64_t g_stop_busy_returns, g_stop_timeouts;
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
static _Atomic int g_test_on = -1;
static _Atomic int g_test_worker_pause;
void nvn_vk_pipe_demand_test_worker_pause(int on) { atomic_store_explicit(&g_test_worker_pause, on != 0, memory_order_release); }
#endif
// 会话代号：每次 start / stop 加一。迟到的结果不会发布进下一局的待定表。
static _Atomic uint64_t g_gen;
static _Atomic int g_fu_reflection;
int nvk_fu_reflect_on(void) { return atomic_load_explicit(&g_fu_reflection, memory_order_relaxed); }
static int dem_gen_live(uint64_t gen) { return atomic_load_explicit(&g_gen, memory_order_acquire) == gen; }

// 逐帧 hitch 拆账（nvk_hitch_log）：等管线 / 队列深度 / 编译线程核号 / 单条编译毫秒。
// 关态只判一次缓存标志；累计量由 nvn_vk_pipe_demand_hitch_take 每帧取走。
static int g_hitch_on = -1;
static int dem_hitch_on(void) { if (g_hitch_on < 0) g_hitch_on = nvn_plat_flag("nvk_hitch_log", 0) != 0; return g_hitch_on; }
static uint64_t dem_now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static uint64_t g_h_wait_ns, g_h_wait_n, g_h_qmax, g_h_cmp_ns, g_h_cmp_n, g_h_cmp_max, g_h_cpu_bits;
void nvn_vk_pipe_demand_hitch_take(nvn_hitch_frame *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!dem_hitch_on()) return;
    out->demand_wait_ns = __atomic_exchange_n(&g_h_wait_ns, 0, __ATOMIC_RELAXED);
    out->demand_wait_n = __atomic_exchange_n(&g_h_wait_n, 0, __ATOMIC_RELAXED);
    out->demand_qmax = __atomic_exchange_n(&g_h_qmax, 0, __ATOMIC_RELAXED);
    out->demand_compile_ns = __atomic_exchange_n(&g_h_cmp_ns, 0, __ATOMIC_RELAXED);
    out->demand_compile_n = __atomic_exchange_n(&g_h_cmp_n, 0, __ATOMIC_RELAXED);
    out->demand_compile_max_ns = __atomic_exchange_n(&g_h_cmp_max, 0, __ATOMIC_RELAXED);
    out->demand_cpu_bits = __atomic_exchange_n(&g_h_cpu_bits, 0, __ATOMIC_RELAXED);
}
static void dem_hitch_q(uint64_t qd) {
    uint64_t old = __atomic_load_n(&g_h_qmax, __ATOMIC_RELAXED);
    if (qd > old) __atomic_store_n(&g_h_qmax, qd, __ATOMIC_RELAXED);
}
#if defined(__linux__)
extern int sched_getcpu(void);   // bionic 在 _GNU_SOURCE 下才声明；符号本身 API 23+ 可用
#endif
static uint32_t dem_cpu(void) {
#if defined(__linux__)
    int c = sched_getcpu(); return c >= 0 && c < 64 ? 1u << c : 0;
#else
    return 0;
#endif
}
static void dem_publish(uint64_t gen, int h, void *obj, int code, const char *why) {
    pthread_mutex_lock(&g_life_mu);   // start 在这把锁下换代 + reset：判代号与发布之间不会插进换代
    if (atomic_load_explicit(&g_accepting, memory_order_acquire) && dem_gen_live(gen)) {
        nvk_pp_publish(&g_pp, h, obj, code, why);
        __atomic_fetch_add(&g_st.published, 1, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&g_life_mu);
}

static int dem_eq(const void *a, const void *b) { return memcmp(a, b, sizeof(struct dem_key)) == 0; }
static uint64_t dem_hash(const struct dem_key *k) {
    const uint8_t *p = (const uint8_t *)k; uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < sizeof *k; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

int nvn_vk_pipe_demand_on(void) {
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
    int test_on = atomic_load_explicit(&g_test_on, memory_order_acquire);
    if (test_on >= 0) return test_on;
#endif
    static int v = -1;
    if (v < 0) v = nvn_plat_flag("nvk_pipe_async", 1) ? 1 : 0;   // 缺省开（同 iOS）：首遇管线后台建、有界等待，玩家不因同步建管线卡帧
    return v;
}
uint32_t nvk_fu_item_ms(void)   { static int v = -2; if (v == -2) v = nvn_plat_flag("fu_item_ms", 2000); return v > 0 ? (uint32_t)v : 0; }
uint32_t nvk_fu_frame_ms(void)  { static int v = -2; if (v == -2) v = nvn_plat_flag("fu_frame_ms", 100); return v > 0 ? (uint32_t)v : 0; }
uint32_t nvk_fu_unsafe_ms(void) { static int v = -2; if (v == -2) v = nvn_plat_flag("fu_unsafe_ms", 10000); return v > 0 ? (uint32_t)v : 0; }

static void dem_key(const nvn_gpu_pipe_desc *d, const uint8_t ident[32], struct dem_key *k) {
    memset(k, 0, sizeof *k);
    k->desc = *d;
    if (nvn_vk_pipe_vids_on && nvn_vk_pipe_vids_on()) nvn_gpu_pipe_vertex_key_norm(&k->desc);
    for (int st = 0; st < DEM_STAGES; st++) k->desc.st[st].sh = NULL;
    memcpy(k->ident, ident, 32);
}

static void dem_build(int h) {
    struct dem_job j = g_jobs[h];   // 入队前写好，取到后独占读
    g_jobs[h].used = 0;
    if (!dem_gen_live(j.gen)) return;   // 上一局的活：不建、不发布
    const struct rp_prog *prog = NULL;
    int br = rp_shader_prog_borrow(j.ident, &prog);
    if (br == 0) {
        __atomic_fetch_add(&g_st.failed, 1, __ATOMIC_RELAXED);
        dem_publish(j.gen, h, NULL, NVN_GPU_E_COMPILE, "程序还没发布（借用失败；下一笔现场建）");
        return;
    }
    if (br < 0 || !prog) {
        __atomic_fetch_add(&g_st.failed, 1, __ATOMIC_RELAXED);
        dem_publish(j.gen, h, NULL, NVN_GPU_E_STOPPED, "程序借用不可用（停局 / 借用表满）");
        return;
    }
    if (j.cold && (!prog->cold || memcmp(prog->cold->variant_sha, j.variant_sha, sizeof j.variant_sha))) {
        rp_shader_prog_return(j.ident);
        __atomic_fetch_add(&g_st.failed, 1, __ATOMIC_RELAXED);
        dem_publish(j.gen, h, NULL, NVN_GPU_E_COMPILE, "cold fragment identity changed");
        return;
    }
    nvn_gpu_pipe_desc pd = j.desc;
    for (int st = 0; st < DEM_STAGES; st++) pd.st[st].sh = (j.stagemask >> st & 1u) ? prog->sh[st] : NULL;
    if (j.cold) pd.st[NVN_GPU_SH_FS].sh = prog->cold->fragment;
    nvn_gpu_pipe pipe = NULL;
    nvn_gpu_err err = {0};
    const uint64_t ht0 = dem_hitch_on() ? dem_now_ns() : 0;
    const uint32_t hcpu = ht0 ? dem_cpu() : 0;
    nvn_gpu_rc r = nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err);
    if (ht0) {
        const uint64_t dt = dem_now_ns() - ht0;
        __atomic_fetch_add(&g_h_cmp_ns, dt, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_h_cmp_n, 1, __ATOMIC_RELAXED);
        __atomic_fetch_or(&g_h_cpu_bits, hcpu, __ATOMIC_RELAXED);
        uint64_t mx = __atomic_load_n(&g_h_cmp_max, __ATOMIC_RELAXED);
        while (dt > mx && !__atomic_compare_exchange_n(&g_h_cmp_max, &mx, dt, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        if (dt > 3000000ull) {   // 冷编译慢行：prog_hash + rp_mask + stages + compile_ms + 核号，便于按时间序对账
            char ph[17]; for (int i = 0; i < 8; i++) snprintf(ph + i * 2, 3, "%02x", j.ident[i]);
            uint32_t rp_mask = 0;
            for (int i = 0; i < 8; i++) if (j.desc.cfmt[i]) rp_mask |= 1u << i;
            if (j.desc.dfmt) rp_mask |= 1u << 8;
            if (j.desc.sfmt) rp_mask |= 1u << 9;
            char lb[220];
            snprintf(lb, sizeof lb, "cold prog=%s rp_mask=0x%x stages=0x%x compile=%.1fms cpu=%u", ph, rp_mask, j.stagemask, (double)dt / 1e6, hcpu ? (unsigned)__builtin_ctz(hcpu) : 64u);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pipe-demand", lb);
        }
    }
    rp_shader_prog_return(j.ident);
    if (nvn_gpu_ok(r) && pipe) {
        __atomic_fetch_add(&g_st.built, 1, __ATOMIC_RELAXED);
        dem_publish(j.gen, h, pipe, 0, NULL);
    } else {
        __atomic_fetch_add(&g_st.failed, 1, __ATOMIC_RELAXED);
        dem_publish(j.gen, h, NULL, r.code ? r.code : NVN_GPU_E_COMPILE, err.why[0] ? err.why : "后台建管线失败");
    }
}

static void *dem_main(void *arg) {
    nvk_pipe_demand_worker_enter();
    const uint64_t mine = (uint64_t)(uintptr_t)arg;
    for (;;) {
        pthread_mutex_lock(&g_q_mu);
        while (qn == 0 && !atomic_load_explicit(&g_stop, memory_order_acquire) && dem_gen_live(mine)) pthread_cond_wait(&g_q_cv, &g_q_mu);
        if (!dem_gen_live(mine) || (atomic_load_explicit(&g_stop, memory_order_acquire) && qn == 0)) { pthread_mutex_unlock(&g_q_mu); break; }
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
        while (atomic_load_explicit(&g_test_worker_pause, memory_order_acquire) && dem_gen_live(mine) &&
               !atomic_load_explicit(&g_stop, memory_order_acquire)) {
            pthread_mutex_unlock(&g_q_mu);
            struct timespec ts = {0, 1000000L}; nanosleep(&ts, NULL);
            pthread_mutex_lock(&g_q_mu);
        }
#endif
        int h = q[qh]; qh = (qh + 1) % DEM_MAX; qn--;
        pthread_mutex_unlock(&g_q_mu);
        dem_build(h);
        atomic_fetch_sub_explicit(&g_pend, 1, memory_order_relaxed);
    }
    atomic_store_explicit(&g_worker_done, 1, memory_order_release);
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
    atomic_fetch_sub_explicit(&g_workers, 1, memory_order_release);
#endif
    return NULL;
}

static void dem_reap_locked(void) {
    if (atomic_load_explicit(&g_running, memory_order_acquire) &&
        atomic_load_explicit(&g_worker_done, memory_order_acquire)) {
        if (pthread_join(g_th, NULL) == 0) {
            atomic_store_explicit(&g_running, 0, memory_order_release);
            atomic_store_explicit(&g_worker_done, 0, memory_order_release);
        }
    }
}

void nvn_vk_pipe_demand_start(void) {
    if (!nvn_vk_pipe_demand_on()) return;
    int lock_rc = pthread_mutex_trylock(&g_stop_mu);
    if (lock_rc != 0) {
        uint64_t denials = atomic_fetch_add_explicit(&g_start_lock_denials, 1, memory_order_relaxed) + 1;
        char msg[160];
        snprintf(msg, sizeof msg, "nvn_vk_pipe_demand_start skipped: g_stop_mu trylock failed rc=%d denials=%llu",
                 lock_rc, (unsigned long long)denials);
        nvn_plat_log(NVN_PLAT_LOG_WARN, "pipe-demand", msg);
        return;
    }
    pthread_mutex_lock(&g_life_mu);
    dem_reap_locked();
    if (atomic_load_explicit(&g_running, memory_order_acquire)) {
        pthread_mutex_unlock(&g_life_mu);
        pthread_mutex_unlock(&g_stop_mu);
        return;
    }
    const uint64_t gen = atomic_fetch_add_explicit(&g_gen, 1, memory_order_acq_rel) + 1;
    if (!atomic_load_explicit(&g_pp_init, memory_order_acquire)) { nvk_pp_init(&g_pp, sizeof(struct dem_key)); atomic_store_explicit(&g_pp_init, 1, memory_order_release); }
    else nvk_pp_reset(&g_pp);
    if (s2a_fu_rt_reset) s2a_fu_rt_reset();   // 跨会话：清 fresh/seen 历史，别依赖帧号单调
    memset(&g_st, 0, sizeof g_st);
    memset(g_jobs, 0, sizeof g_jobs);
    pthread_mutex_lock(&g_q_mu);
    atomic_fetch_sub_explicit(&g_pend, qn, memory_order_relaxed);
    qh = qn = 0;
    pthread_mutex_unlock(&g_q_mu);
    atomic_store_explicit(&g_stop, 0, memory_order_release);
    atomic_store_explicit(&g_accepting, 0, memory_order_release);
    atomic_store_explicit(&g_worker_done, 0, memory_order_release);
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
    atomic_store_explicit(&g_test_worker_pause, 0, memory_order_release);
#endif
    atomic_store_explicit(&g_fu_reflection, nvn_plat_flag("nvk_fu_reflect_safe", 1) == 1, memory_order_relaxed);
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
    atomic_fetch_add_explicit(&g_workers, 1, memory_order_release);
#endif
    if (pthread_create(&g_th, NULL, dem_main, (void *)(uintptr_t)gen) != 0) {
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
        atomic_fetch_sub_explicit(&g_workers, 1, memory_order_release);
#endif
        atomic_store_explicit(&g_stop, 1, memory_order_release);
        pthread_mutex_unlock(&g_life_mu);
        pthread_mutex_unlock(&g_stop_mu);
        return;
    }
    atomic_store_explicit(&g_running, 1, memory_order_release);
    atomic_store_explicit(&g_accepting, 1, memory_order_release);
    pthread_mutex_unlock(&g_life_mu);
    pthread_mutex_unlock(&g_stop_mu);
}

void nvn_vk_pipe_demand_stop(void) {
    int owns_wait = pthread_mutex_trylock(&g_stop_mu) == 0;
    pthread_mutex_lock(&g_life_mu);
    atomic_store_explicit(&g_accepting, 0, memory_order_release);
    atomic_store_explicit(&g_stop, 1, memory_order_release);
    atomic_fetch_add_explicit(&g_gen, 1, memory_order_acq_rel);
    pthread_mutex_lock(&g_q_mu);
    atomic_fetch_sub_explicit(&g_pend, qn, memory_order_relaxed);
    qn = 0;   // 丢弃未开工的队列：只等当前一条建完（有界）
    pthread_cond_broadcast(&g_q_cv);
    pthread_mutex_unlock(&g_q_mu);
    int running = atomic_load_explicit(&g_running, memory_order_acquire);
    pthread_mutex_unlock(&g_life_mu);
    if (!owns_wait) { atomic_fetch_add_explicit(&g_stop_busy_returns, 1, memory_order_relaxed); return; }
    if (!running) { pthread_mutex_unlock(&g_stop_mu); return; }
    // 有界等待：超时后保留 joinable worker，直到之后确认退出再回收。
    int done = 0;
    for (int i = 0; i < 500; i++) {
        if (atomic_load_explicit(&g_worker_done, memory_order_acquire)) { done = 1; break; }
        struct timespec ts = {0, 1000000L}; nanosleep(&ts, NULL);
    }
    if (done) {
        pthread_mutex_lock(&g_life_mu);
        dem_reap_locked();
        pthread_mutex_unlock(&g_life_mu);
    } else atomic_fetch_add_explicit(&g_stop_timeouts, 1, memory_order_relaxed);
    pthread_mutex_unlock(&g_stop_mu);
}

int nvn_vk_pipe_demand_quiescent(void) {
    if (pthread_mutex_trylock(&g_stop_mu) != 0) return 0;
    if (pthread_mutex_trylock(&g_life_mu) != 0) {
        pthread_mutex_unlock(&g_stop_mu);
        return 0;
    }
    dem_reap_locked();
    int idle = !atomic_load_explicit(&g_running, memory_order_acquire);
    pthread_mutex_unlock(&g_life_mu);
    pthread_mutex_unlock(&g_stop_mu);
    return idle;
}

#if defined(S2A_NVN_PIPE_DEMAND_TEST)
int nvn_vk_pipe_demand_worker_count(void) {
    return atomic_load_explicit(&g_workers, memory_order_acquire);
}

uint64_t nvn_vk_pipe_demand_test_start_lock_denials(void) {
    return atomic_load_explicit(&g_start_lock_denials, memory_order_acquire);
}

uint64_t nvn_vk_pipe_demand_test_stop_busy_returns(void) {
    return atomic_load_explicit(&g_stop_busy_returns, memory_order_acquire);
}

uint64_t nvn_vk_pipe_demand_test_stop_timeouts(void) {
    return atomic_load_explicit(&g_stop_timeouts, memory_order_acquire);
}

void nvn_vk_pipe_demand_test_set_on(int on) {
    atomic_store_explicit(&g_test_on, on ? 1 : 0, memory_order_release);
}

int nvn_vk_pipe_demand_test_lifecycle_busy(void) {
    if (pthread_mutex_trylock(&g_stop_mu) != 0) return 1;
    pthread_mutex_unlock(&g_stop_mu);
    return 0;
}

int nvn_vk_pipe_demand_test_lock_lifecycle(void) {
    return pthread_mutex_lock(&g_stop_mu);
}

void nvn_vk_pipe_demand_test_unlock_lifecycle(void) {
    pthread_mutex_unlock(&g_stop_mu);
}
#endif

static int dem_kick(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32],
                    const uint8_t *variant_sha, nvn_gpu_pipe *cached) {
    if (cached) *cached = NULL;
    if (!d || !prog_identity) return NVK_DEMAND_NONE;
    if (nvn_gpu_pipe_lookup(d, cached)) return NVK_DEMAND_READY;
    if (!nvn_vk_pipe_demand_on()) return NVK_DEMAND_NONE;
    pthread_mutex_lock(&g_life_mu);
    if (!atomic_load_explicit(&g_accepting, memory_order_acquire) ||
        !atomic_load_explicit(&g_running, memory_order_acquire)) {
        pthread_mutex_unlock(&g_life_mu);
        return NVK_DEMAND_NONE;
    }

    // 只产生 VS/FS/GS：带 TCS/TES 的描述本层不建，回退 SYNC（不静默截阶段）。
    uint8_t mask = 0;
    for (int st = 0; st < DEM_STAGES; st++) if (d->st[st].sh) mask |= (uint8_t)(1u << st);
    if (mask & ~0x7u) { pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_NONE; }

    struct dem_key key; dem_key(d, prog_identity, &key);
    if (variant_sha) memcpy(key.variant_sha, variant_sha, sizeof key.variant_sha);
    int h = -1;
    int r = nvk_pp_enter(&g_pp, &key, dem_eq, &h);
    if (r == NVK_PP_ENTER_FOLLOW) {
        void *obj = NULL; int code = 0; char why[NVK_PP_WHY];
        int st = nvk_pp_state(&g_pp, &key, dem_eq, &obj, &code, why, sizeof why);
        if (st == NVK_PP_READY) { if (cached) *cached = (nvn_gpu_pipe)obj; pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_READY; }
        if (st == NVK_PP_FAILED) { pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_FAILED; }
        if (st == NVK_PP_COMPILING) { __atomic_fetch_add(&g_st.dedup, 1, __ATOMIC_RELAXED); pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_PENDING; }
        pthread_mutex_unlock(&g_life_mu);
        return NVK_DEMAND_NONE;
    }
    if (r != NVK_PP_ENTER_BUILDER) { __atomic_fetch_add(&g_st.full, 1, __ATOMIC_RELAXED); pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_NONE; }

    struct dem_job *j = &g_jobs[h];
    if (j->used) { nvk_pp_abandon(&g_pp, h); pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_NONE; }
    const uint64_t gen = atomic_load_explicit(&g_gen, memory_order_acquire);

    // 仅本配方首次成为 BUILDER 时在 g_life_mu 锁外探测驱动 VkPipelineCache；
    // 已在途的后续重复 kick 在上面 FOLLOW 分支直接计 dedup 返回 PENDING，绝不重复探测。
    if (!variant_sha && nvn_vk_pipe_try_cached) {
        pthread_mutex_unlock(&g_life_mu);
        nvn_gpu_pipe hit = NULL;
        int cached_ok = nvn_vk_pipe_try_cached(d, prog_identity, &hit);
        pthread_mutex_lock(&g_life_mu);
        const int live = atomic_load_explicit(&g_accepting, memory_order_acquire) &&
                         atomic_load_explicit(&g_running, memory_order_acquire) &&
                         dem_gen_live(gen);
        if (cached_ok && hit) {
            if (live) {
                nvk_pp_publish(&g_pp, h, hit, 0, NULL);
                __atomic_fetch_add(&g_st.published, 1, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_st.cache_hits, 1, __ATOMIC_RELAXED);
                if (cached) *cached = hit;
                pthread_mutex_unlock(&g_life_mu);
                return NVK_DEMAND_READY;
            }
            pthread_mutex_unlock(&g_life_mu);
            return NVK_DEMAND_NONE;
        }
        if (!live) {
            pthread_mutex_unlock(&g_life_mu);
            return NVK_DEMAND_NONE;
        }
        j = &g_jobs[h];
        if (j->used) { nvk_pp_abandon(&g_pp, h); pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_NONE; }
    }

    j->used = 1;
    j->desc = *d;
    for (int st = 0; st < DEM_STAGES; st++) j->desc.st[st].sh = NULL;
    memcpy(j->ident, prog_identity, 32);
    j->stagemask = (uint8_t)(mask & 0x7u);
    j->cold = variant_sha != NULL;
    memcpy(j->variant_sha, key.variant_sha, sizeof j->variant_sha);
    j->gen = gen;
    j->key_hash = dem_hash(&key);

    pthread_mutex_lock(&g_q_mu);
    if (qn == DEM_MAX || (variant_sha && qn >= 8)) {
        pthread_mutex_unlock(&g_q_mu);
        nvk_pp_abandon(&g_pp, h);
        j->used = 0;
        __atomic_fetch_add(&g_st.full, 1, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&g_life_mu);
        return NVK_DEMAND_NONE;
    }
    q[(qh + qn) % DEM_MAX] = h;
    qn++;
    atomic_fetch_add_explicit(&g_pend, 1, memory_order_relaxed);
    pthread_cond_signal(&g_q_cv);
    pthread_mutex_unlock(&g_q_mu);
    __atomic_fetch_add(&g_st.kicked, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_life_mu);
    return NVK_DEMAND_PENDING;
}

int nvn_vk_pipe_demand_kick(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], nvn_gpu_pipe *cached) {
    return dem_kick(d, prog_identity, NULL, cached);
}

int nvn_vk_pipe_demand_cold_kick(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32],
                                const uint8_t variant_sha[32], nvn_gpu_pipe *cached) {
    return variant_sha ? dem_kick(d, prog_identity, variant_sha, cached) : NVK_DEMAND_NONE;
}

int nvn_vk_pipe_demand_state(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], nvn_gpu_pipe *cached) {
    if (cached) *cached = NULL;
    if (!d || !prog_identity) return NVK_DEMAND_NONE;
    if (nvn_gpu_pipe_lookup(d, cached)) return NVK_DEMAND_READY;
    if (!nvn_vk_pipe_demand_on() || !atomic_load_explicit(&g_accepting, memory_order_acquire)) return NVK_DEMAND_NONE;
    struct dem_key key; dem_key(d, prog_identity, &key);
    void *obj = NULL; int code = 0; char why[NVK_PP_WHY];
    int st = nvk_pp_state(&g_pp, &key, dem_eq, &obj, &code, why, sizeof why);
    if (st == NVK_PP_READY) { *cached = (nvn_gpu_pipe)obj; return NVK_DEMAND_READY; }
    if (st == NVK_PP_FAILED) return NVK_DEMAND_FAILED;
    if (st == NVK_PP_COMPILING) return NVK_DEMAND_PENDING;
    return NVK_DEMAND_NONE;
}

// PR-F1：目标仍在队列、worker 还没取走开工时，提交线程直接摘出来同步建。
// 只在 wait_ms > 0 时做（wait_ms = 0 的「只看一眼」不抢活）；抢到后仍走 dem_build 的发布路径，
// g_pend 与 worker 一样减一。找不到 / 已被 worker 取走返回 -1，照旧进 nvk_pp_wait。
static int dem_steal_on(void) { static int v = -1; if (v < 0) v = nvn_plat_flag("nvk_demand_steal", 0) != 0; return v; }   // 公仓缺省关：三机 ABAB 实证后再翻 1
static int dem_steal_queued(const struct dem_key *key) {
#if defined(S2A_DEMAND_NO_STEAL)
    (void)key;
    return -1;
#else
    int h = -1;
    const uint64_t key_hash = dem_hash(key);
    pthread_mutex_lock(&g_q_mu);
    for (int k = 0; k < qn; k++) {
        int i = q[(qh + k) % DEM_MAX];
        struct dem_job *j = &g_jobs[i];
        if (!j->used || j->key_hash != key_hash) continue;
        struct dem_key jk; dem_key(&j->desc, j->ident, &jk);
        if (!dem_eq(key, &jk)) continue;
        for (int m = k; m < qn - 1; m++) q[(qh + m) % DEM_MAX] = q[(qh + m + 1) % DEM_MAX];
        qn--; h = i; break;
    }
    pthread_mutex_unlock(&g_q_mu);
    return h;
#endif
}

int nvn_vk_pipe_demand_wait(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], uint32_t wait_ms, nvn_gpu_pipe *out, char *why, size_t why_cap) {
    if (out) *out = NULL;
    if (why && why_cap) why[0] = 0;
    if (!d || !prog_identity) return 3;
    if (nvn_gpu_pipe_lookup(d, out)) return 0;
    if (!nvn_vk_pipe_demand_on() || !atomic_load_explicit(&g_accepting, memory_order_acquire)) return 3;
    struct dem_key key; dem_key(d, prog_identity, &key);
    if (wait_ms && dem_steal_on()) {
        int h = dem_steal_queued(&key);
        if (h >= 0) {
            dem_build(h);
            atomic_fetch_sub_explicit(&g_pend, 1, memory_order_relaxed);
            if (nvn_gpu_pipe_lookup(d, out)) return 0;
        }
    }
    void *obj = NULL; int code = 0;
    const int h = dem_hitch_on();
    const uint64_t ht0 = h ? dem_now_ns() : 0;
    if (h) { pthread_mutex_lock(&g_q_mu); dem_hitch_q((uint64_t)qn); pthread_mutex_unlock(&g_q_mu); }
    int w = nvk_pp_wait(&g_pp, &key, dem_eq, wait_ms, &obj, &code, why, why_cap);
    if (h) { __atomic_fetch_add(&g_h_wait_ns, dem_now_ns() - ht0, __ATOMIC_RELAXED); __atomic_fetch_add(&g_h_wait_n, 1, __ATOMIC_RELAXED); }
    if (w == NVK_PP_WAIT_READY) { *out = (nvn_gpu_pipe)obj; return 0; }
    if (w == NVK_PP_WAIT_FAILED) return 2;
    if (w == NVK_PP_WAIT_TIMEOUT) { __atomic_fetch_add(&g_st.timeouts, 1, __ATOMIC_RELAXED); return 1; }
    return 3;
}

void nvn_vk_pipe_demand_mark(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], int is_stuck) {
    if (!d || !prog_identity || !atomic_load_explicit(&g_pp_init, memory_order_acquire)) return;
    struct dem_key key; dem_key(d, prog_identity, &key);
    nvk_pp_mark(&g_pp, &key, dem_eq, is_stuck);
}
int nvn_vk_pipe_demand_marks(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], int *late, int *stuck) {
    if (late) *late = 0;
    if (stuck) *stuck = 0;
    if (!d || !prog_identity || !atomic_load_explicit(&g_pp_init, memory_order_acquire)) return 0;
    struct dem_key key; dem_key(d, prog_identity, &key);
    return nvk_pp_marks(&g_pp, &key, dem_eq, late, stuck);
}

long nvn_vk_pipe_demand_pending(void) { return atomic_load_explicit(&g_pend, memory_order_relaxed); }

void nvn_vk_pipe_demand_stats(struct nvn_pipe_demand_stats *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->kicked = __atomic_load_n(&g_st.kicked, __ATOMIC_RELAXED);
    out->dedup = __atomic_load_n(&g_st.dedup, __ATOMIC_RELAXED);
    out->published = __atomic_load_n(&g_st.published, __ATOMIC_RELAXED);
    out->built = __atomic_load_n(&g_st.built, __ATOMIC_RELAXED);
    out->failed = __atomic_load_n(&g_st.failed, __ATOMIC_RELAXED);
    out->timeouts = __atomic_load_n(&g_st.timeouts, __ATOMIC_RELAXED);
    out->full = __atomic_load_n(&g_st.full, __ATOMIC_RELAXED);
    out->cache_hits = __atomic_load_n(&g_st.cache_hits, __ATOMIC_RELAXED);
}