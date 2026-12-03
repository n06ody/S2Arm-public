// 首用管线后台构建（安卓新回放层）。合同见 nvn_vk_pipe_demand.h。
#include "nvn_vk_pipe_demand.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "nvn_pipe_pend.h"
#include "nvn_plat.h"     // nvn_plat_flag（debug.s2a.*）
#include "rp_shader.h"    // rp_shader_prog_borrow/return / struct rp_prog
// 弱链接[pipedemand]：s2a_fu_rt_reset（nvn_first_use.c 提供；android/tools/nvn_vk_pipe_demand_test.sh 不链它）
// 弱链接[pipedemand,replay]：nvn_vk_pipe_try_cached（backend_vulkan.c 提供；android/tools/nvn_vk_pipe_demand_test.sh 与 nvk_pipe_async_draw_test.sh 可不链后端）
void s2a_fu_rt_reset(void) __attribute__((weak));   // 首用 fresh/seen 历史清表（nvn_first_use.c；弱引用，宿主缺实现就跳过）
int nvn_vk_pipe_try_cached(const nvn_gpu_pipe_desc *d, nvn_gpu_pipe *out) __attribute__((weak));

#define DEM_MAX NVK_PP_MAX
#define DEM_STAGES 5
enum { DEM_MAX_WORKERS = 4, DEM_STOP_MS = 500 };

// 待定键：管线描述（阶段着色器句柄置空）＋ 程序内容身份。必须带身份，见头文件「关键」。
struct dem_key {
    nvn_gpu_pipe_desc desc;
    uint8_t ident[32], variant_sha[32];
};
struct dem_job {
    nvn_gpu_pipe_desc desc;   // st[].sh 置空；后台线程用借到的程序填
    uint8_t ident[32];
    uint8_t stagemask, cold, speculative;
    uint8_t variant_sha[32];
    uint64_t gen;             // 入队时的会话代号：停局后迟到的结果按它丢弃
};

static nvk_pp g_pp;
static _Atomic int g_pp_init;
static _Atomic int g_running, g_accepting, g_stop, g_worker_done;
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
static _Atomic int g_workers;
#endif
static pthread_t g_th[DEM_MAX_WORKERS];
static int g_threads;   // g_life_mu, includes joinable exited workers
static _Atomic unsigned g_waiters;   // Current generation, writes under g_life_mu
static pthread_mutex_t g_q_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_q_cv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_life_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_stop_mu = PTHREAD_MUTEX_INITIALIZER;
// g_q_mu: foreground FIFO before speculative FIFO, with explicit wait promotion.
static int q[DEM_MAX], qh, qn, q_foreground, g_speculative_active, g_speculative_limit;
static struct dem_job g_jobs[DEM_MAX];
static struct nvn_pipe_demand_stats g_st;   // 原子累加
static _Atomic uint64_t g_start_lock_denials;
// 停局走了哪条路（只计数，供宿主测试按事件判，不按墙钟）：
//   busy = 另一个 stop 正持着生命周期锁，本次只关入口、不再排第二次有界等待；timeout = 有界等待到点、worker 还没退，保留归属
static _Atomic uint64_t g_stop_busy_returns, g_stop_timeouts;
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
static _Atomic int g_test_on = -1;
#endif
// 会话代号：每次 start / stop 加一。迟到的结果不会发布进下一局的待定表。
static _Atomic uint64_t g_gen;
static _Atomic int g_fu_reflection;
int nvk_fu_reflect_on(void) { return atomic_load_explicit(&g_fu_reflection, memory_order_relaxed); }
static int dem_gen_live(uint64_t gen) { return atomic_load_explicit(&g_gen, memory_order_acquire) == gen; }
static void dem_publish(uint64_t gen, int h, void *obj, int code, const char *why) {
    pthread_mutex_lock(&g_life_mu);   // start 在这把锁下换代 + reset：判代号与发布之间不会插进换代
    if (atomic_load_explicit(&g_accepting, memory_order_acquire) && dem_gen_live(gen)) {
        nvk_pp_publish(&g_pp, h, obj, code, why);
        __atomic_fetch_add(&g_st.published, 1, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&g_life_mu);
}

static int dem_eq(const void *a, const void *b) { return memcmp(a, b, sizeof(struct dem_key)) == 0; }

int nvn_vk_pipe_demand_on(void) {
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
    int test_on = atomic_load_explicit(&g_test_on, memory_order_acquire);
    if (test_on >= 0) return test_on;
#endif
    static _Atomic int v = -1;
    int on = atomic_load_explicit(&v, memory_order_relaxed);
    if (on >= 0) return on;
    const int configured = nvn_plat_flag("nvk_pipe_async", 1) != 0;
    return atomic_compare_exchange_strong_explicit(&v, &on, configured, memory_order_relaxed, memory_order_relaxed)
               ? configured : on;
}
uint32_t nvk_fu_item_ms(void)   { static int v = -2; if (v == -2) v = nvn_plat_flag("fu_item_ms", 2000); return v > 0 ? (uint32_t)v : 0; }
uint32_t nvk_fu_frame_ms(void)  { static int v = -2; if (v == -2) v = nvn_plat_flag("fu_frame_ms", 100); return v > 0 ? (uint32_t)v : 0; }
uint32_t nvk_fu_unsafe_ms(void) { static int v = -2; if (v == -2) v = nvn_plat_flag("fu_unsafe_ms", 10000); return v > 0 ? (uint32_t)v : 0; }

static void dem_key(const nvn_gpu_pipe_desc *d, const uint8_t ident[32], struct dem_key *k) {
    memset(k, 0, sizeof *k);
    k->desc = *d;
    for (int st = 0; st < DEM_STAGES; st++) k->desc.st[st].sh = NULL;
    memcpy(k->ident, ident, 32);
}

// Caller holds g_life_mu so a wait cannot move a job in a different session.
static void queue_promote(const struct dem_key *key) {
    pthread_mutex_lock(&g_q_mu);
    for (int i = 0; i < qn; i++) {
        const int handle = q[(qh + i) % DEM_MAX];
        struct dem_job *job = &g_jobs[handle];
        if (job->cold || memcmp(job->ident, key->ident, sizeof job->ident) ||
            memcmp(&job->desc, &key->desc, sizeof job->desc)) continue;
        for (int at = i; at > 0; at--) q[(qh + at) % DEM_MAX] = q[(qh + at - 1) % DEM_MAX];
        q[qh] = handle;
        q_foreground += job->speculative;
        job->speculative = 0;
        pthread_cond_signal(&g_q_cv);
        break;
    }
    pthread_mutex_unlock(&g_q_mu);
}

static void dem_build(int h, struct dem_job j) {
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
    nvn_gpu_rc r = nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err);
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
        // Reserve one demand worker for the current draw. Predictions still
        // use the other workers, and a foreground wait can promote a queued one.
        while (!atomic_load_explicit(&g_stop, memory_order_acquire) && dem_gen_live(mine) &&
               (!qn || (!q_foreground && g_speculative_active >= g_speculative_limit)))
            pthread_cond_wait(&g_q_cv, &g_q_mu);
        if (!dem_gen_live(mine) || atomic_load_explicit(&g_stop, memory_order_acquire)) {
            pthread_mutex_unlock(&g_q_mu);
            break;
        }
        const int handle = q[qh];
        const struct dem_job job = g_jobs[handle];
        qh = (qh + 1) % DEM_MAX;
        qn--;
        if (job.speculative) g_speculative_active++;
        else q_foreground--;
        pthread_mutex_unlock(&g_q_mu);
        dem_build(handle, job);
        if (job.speculative) {
            pthread_mutex_lock(&g_q_mu);
            g_speculative_active--;
            if (qn) pthread_cond_signal(&g_q_cv);
            pthread_mutex_unlock(&g_q_mu);
        }
    }
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
    atomic_fetch_sub_explicit(&g_workers, 1, memory_order_release);
#endif
    atomic_fetch_add_explicit(&g_worker_done, 1, memory_order_release);
    return NULL;
}

static void dem_reap_locked(void) {
    if (!g_threads || atomic_load_explicit(&g_worker_done, memory_order_acquire) != g_threads) return;
    while (g_threads > 0) {
        if (pthread_join(g_th[g_threads - 1], NULL) != 0) return;
        g_threads--;
        atomic_fetch_sub_explicit(&g_worker_done, 1, memory_order_relaxed);
    }
    atomic_store_explicit(&g_running, 0, memory_order_release);
}

static int dem_worker_target(long online) {
    const int override = nvn_plat_flag("nvk_pipe_demand_workers", 0);
    if (override >= 1 && override <= DEM_MAX_WORKERS) return override;
    if (online < 4) return 1;
    return online >= 2 * DEM_MAX_WORKERS ? DEM_MAX_WORKERS : (int)(online / 2);
}

static uint64_t dem_now_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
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
    __atomic_store_n(&g_st.kicked, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_st.dedup, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_st.published, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_st.built, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_st.failed, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_st.timeouts, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_st.full, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_st.cache_hits, 0, __ATOMIC_RELAXED);
    qh = qn = q_foreground = g_speculative_active = 0;
    atomic_store_explicit(&g_stop, 0, memory_order_release);
    atomic_store_explicit(&g_worker_done, 0, memory_order_release);
    atomic_store_explicit(&g_fu_reflection, nvn_plat_flag("nvk_fu_reflect_safe", 1) == 1, memory_order_relaxed);
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    const int wanted = dem_worker_target(online);
    while (g_threads < wanted) {
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
        atomic_fetch_add_explicit(&g_workers, 1, memory_order_release);
#endif
        const int create_rc = pthread_create(&g_th[g_threads], NULL, dem_main, (void *)(uintptr_t)gen);
        if (create_rc) {
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
            atomic_fetch_sub_explicit(&g_workers, 1, memory_order_release);
#endif
            char msg[128];
            snprintf(msg, sizeof msg, "后台建管线启动 %d/%d 个工人，pthread_create=%d", g_threads, wanted, create_rc);
            nvn_plat_log(g_threads ? NVN_PLAT_LOG_WARN : NVN_PLAT_LOG_RED, "pipe-demand", msg);
            break;
        }
        g_threads++;
    }
    pthread_mutex_lock(&g_q_mu);
    g_speculative_limit = g_threads > 1 ? g_threads - 1 : 1;
    pthread_mutex_unlock(&g_q_mu);
    atomic_store_explicit(&g_stop, g_threads == 0, memory_order_release);
    atomic_store_explicit(&g_running, g_threads, memory_order_release);
    atomic_store_explicit(&g_accepting, g_threads != 0, memory_order_release);
    pthread_mutex_unlock(&g_life_mu);
    pthread_mutex_unlock(&g_stop_mu);
}

void nvn_vk_pipe_demand_stop(void) {
    int owns_wait = pthread_mutex_trylock(&g_stop_mu) == 0;
    pthread_mutex_lock(&g_life_mu);
    atomic_store_explicit(&g_accepting, 0, memory_order_release);
    atomic_store_explicit(&g_stop, 1, memory_order_release);
    atomic_fetch_add_explicit(&g_gen, 1, memory_order_acq_rel);
    atomic_store_explicit(&g_waiters, 0, memory_order_release);
    pthread_mutex_lock(&g_q_mu);
    qn = q_foreground = 0;   // Discard queued jobs; only driver calls already in progress can outlive stop.
    pthread_cond_broadcast(&g_q_cv);
    pthread_mutex_unlock(&g_q_mu);
    if (atomic_load_explicit(&g_pp_init, memory_order_acquire)) nvk_pp_reset(&g_pp);
    const int running = g_threads;
    pthread_mutex_unlock(&g_life_mu);
    if (!owns_wait) { atomic_fetch_add_explicit(&g_stop_busy_returns, 1, memory_order_relaxed); return; }
    if (!running) { pthread_mutex_unlock(&g_stop_mu); return; }
    // 有界等待：超时后保留 joinable worker，直到之后确认退出再回收。
    const uint64_t deadline = dem_now_ns() + DEM_STOP_MS * 1000000ull;
    while (atomic_load_explicit(&g_worker_done, memory_order_acquire) != running) {
        const uint64_t now = dem_now_ns();
        if (now >= deadline) break;
        const uint64_t left = deadline - now;
        const struct timespec ts = {0, left < 1000000 ? (long)left : 1000000L};
        nanosleep(&ts, NULL);
    }
    if (atomic_load_explicit(&g_worker_done, memory_order_acquire) == running) {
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
                    const uint8_t *variant_sha, int allow_probe, nvn_gpu_pipe *cached, int *queued) {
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

    const uint64_t gen = atomic_load_explicit(&g_gen, memory_order_acquire);

    // 仅本配方首次成为 BUILDER 时在 g_life_mu 锁外探测驱动 VkPipelineCache；
    // 已在途的后续重复 kick 在上面 FOLLOW 分支直接计 dedup 返回 PENDING，绝不重复探测。
    if (allow_probe && nvn_vk_pipe_try_cached) {
        pthread_mutex_unlock(&g_life_mu);
        nvn_gpu_pipe hit = NULL;
        int cached_ok = nvn_vk_pipe_try_cached(d, &hit);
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
    }

    pthread_mutex_lock(&g_q_mu);
    if (qn == DEM_MAX || (!allow_probe && qn >= 8)) {
        pthread_mutex_unlock(&g_q_mu);
        nvk_pp_abandon(&g_pp, h);
        __atomic_fetch_add(&g_st.full, 1, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&g_life_mu);
        return NVK_DEMAND_NONE;
    }
    struct dem_job *j = &g_jobs[h];
    j->desc = key.desc;
    memcpy(j->ident, key.ident, sizeof j->ident);
    j->stagemask = (uint8_t)(mask & 0x7u);
    j->cold = variant_sha != NULL;
    j->speculative = !allow_probe;
    memcpy(j->variant_sha, key.variant_sha, sizeof j->variant_sha);
    j->gen = gen;
    int at = qn;
    if (!j->speculative) {
        for (; at > q_foreground; at--) q[(qh + at) % DEM_MAX] = q[(qh + at - 1) % DEM_MAX];
        q_foreground++;
    }
    q[(qh + at) % DEM_MAX] = h;
    qn++;
    pthread_cond_signal(&g_q_cv);
    pthread_mutex_unlock(&g_q_mu);
    __atomic_fetch_add(&g_st.kicked, 1, __ATOMIC_RELAXED);
    if (queued) *queued = 1;
    pthread_mutex_unlock(&g_life_mu);
    return NVK_DEMAND_PENDING;
}

int nvn_vk_pipe_demand_kick(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], nvn_gpu_pipe *cached) {
    return dem_kick(d, prog_identity, NULL, 1, cached, NULL);
}

#if defined(S2A_NVN_PIPE_DEMAND_TEST)
int nvn_vk_pipe_demand_test_queue_background(const nvn_gpu_pipe_desc *d, const uint8_t id[32], int *queued) {
    nvn_gpu_pipe cached = NULL;
    *queued = 0;
    return dem_kick(d, id, NULL, 0, &cached, queued);
}
#endif

int nvn_vk_pipe_demand_cold_kick(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32],
                                const uint8_t variant_sha[32], nvn_gpu_pipe *cached) {
    return variant_sha ? dem_kick(d, prog_identity, variant_sha, 0, cached, NULL) : NVK_DEMAND_NONE;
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

int nvn_vk_pipe_demand_wait(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], uint32_t wait_ms, nvn_gpu_pipe *out, char *why, size_t why_cap) {
    if (out) *out = NULL;
    if (why && why_cap) why[0] = 0;
    if (!d || !prog_identity) return 3;
    if (nvn_gpu_pipe_lookup(d, out)) return 0;
    if (!nvn_vk_pipe_demand_on()) return 3;
    struct dem_key key; dem_key(d, prog_identity, &key);
    pthread_mutex_lock(&g_life_mu);
    if (!atomic_load_explicit(&g_accepting, memory_order_acquire)) {
        pthread_mutex_unlock(&g_life_mu);
        return 3;
    }
    const uint64_t gen = atomic_load_explicit(&g_gen, memory_order_acquire);
    const uint64_t pending_generation = g_pp.reset_seq;   // Reset also requires g_life_mu.
    if (wait_ms) {
        atomic_fetch_add_explicit(&g_waiters, 1, memory_order_release);
        queue_promote(&key);
    }
    pthread_mutex_unlock(&g_life_mu);

    void *obj = NULL; int code = 0;
    const int w = nvk_pp_wait_since(&g_pp, pending_generation, &key, dem_eq, wait_ms, &obj, &code, why, why_cap);
    pthread_mutex_lock(&g_life_mu);
    const int live = dem_gen_live(gen);
    if (live && wait_ms) atomic_fetch_sub_explicit(&g_waiters, 1, memory_order_release);
    if (live && w == NVK_PP_WAIT_TIMEOUT) __atomic_fetch_add(&g_st.timeouts, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_life_mu);
    if (!live) { if (why && why_cap) why[0] = 0; return 3; }
    if (w == NVK_PP_WAIT_READY) { if (out) *out = (nvn_gpu_pipe)obj; return 0; }
    if (w == NVK_PP_WAIT_FAILED) return 2;
    if (w == NVK_PP_WAIT_TIMEOUT) return 1;
    return 3;
}

int nvn_vk_pipe_demand_waiting(void) {
    return atomic_load_explicit(&g_waiters, memory_order_acquire) != 0;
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