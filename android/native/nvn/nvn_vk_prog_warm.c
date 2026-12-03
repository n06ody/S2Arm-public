#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1   // open/fsync/mkdir/rename 在严格 -std=c11 下也要可见（同 compile_worker.c）
#endif
// 程序预热清单（nvn_vk_prog_warm.h 的实现）：跨会话保存「本机真实用过的程序内容身份」，
// 开局由预热线程按 uses 热点顺序把程序提前读盘 / 解析 / 建设备对象并发布到 g_progs。
//
// 本文件只做清单本身（纯逻辑 + 文件层，无 GPU、无 Vulkan 类型）：读/写/去重/有界/排序/有效性过滤。
// 真正「按记录发布程序」的 nvk_prog_warm_build 与收尾静默 nvk_shader_warm_quiesce 在
// android/native/gfx_plat/nvk_shader.c（它们要拿 g_progs、build() 与后端着色器装载）。
//
// 线程：note 在提交线程（真实 resolve 成功后）；load/take/pending/save 由预热线程调用（Lead 的
// nvn_warm.c，先程序后管线）；stats/contains 任意线程。内部一把清单锁保护全部可变状态；落盘另有一把
// 串行锁（30 秒定期落盘与收尾落盘可能相撞），写盘用临时文件 + fsync + rename + 目录 fsync。
//
// 有效性：文件头带 profile_sha / direct_abi / translator closure 摘要（闭包只存 SHA-256 前 8 字节，
// 隐私上不多留原文）。任一与当前会话不一致就整份拒绝——那是另一台设备 / 另一版翻译器的清单，拿来做
// 预热只会白读盘。条目的阶段键只作日志/定位：开局 source_store 还是空的，预热不依赖它（c1 随记录落盘）。
//
// 有界：上限 debug.s2a.nvk_warm_max（缺省 8192 条，一条 88 字节头 + 各阶段 c1 整段，常见约 0.9 KB，约 7 MB）。满了淘汰 uses 最低
// （同 uses 淘汰最久没用）的一条，不拒绝新条目：热点优先才让常见路线先安全。
// 缺省为什么是 8192：真机同进程 45 秒里出现 4430 个不同身份；世界场景一条路线（站着、前走、折返、转视角，约 6 分钟）
// 一局出现 6533 个。缺省 4096 时只有走动才会用到的程序排在 uses 低位被挤掉，每次走进新区域都要在回放线程上
// 读盘 / 现场编；读数见 docs/坑记录.md「预热清单上限 4096 → 8192」一条。
#include "direct/installed_seed.h"
#include "nvn_vk_prog_warm.h"
#include "nvn_vk_warm_options.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nvn_plat.h"
#include "direct/compile_request.h"
#include "direct/sha256.h"

#define NVK_PROG_WARM_FILE "programs-v1.bin"   // 旧名（一款一份）：只读作过渡，落盘后删
// 按翻译器闭包分文件：programs-v1-<闭包 SHA-256 前 8 字节 hex>.bin。A/B 两臂 closure 不同时各用各的，交替跑不再互相覆盖；
// 同目录最多留 NVK_PROG_WARM_KEEP 份（本局这份 + 最近改过的另一份），多的落盘时删（offline-shader-miss 调查：ABAB 每局都冷启动）。
#define NVK_PROG_WARM_PREFIX "programs-v1-"
#define NVK_PROG_WARM_KEEP 2
#define NVK_PROG_WARM_MAGIC 0x31575053u     // "SPW1" little-endian：S P W 1
#define NVK_PROG_WARM_VERSION 4u            // 4：只记代表身份。五个 NVN 图形槽（含空槽），c1 仍按整段记。旧版整份拒收。
#define NVK_PROG_WARM_HDR_FIELDS 60u        // magic4 版本4 条目头大小4 条数4 profile32 ABI4 闭包摘要8
#define NVK_PROG_WARM_SUM 8u                // 末尾 FNV-1a 64
enum {
    REC_KEYS = 36,
    REC_C1_OK = REC_KEYS + NVK_PROG_REC_STAGES * 8,
    REC_LP_OK = REC_C1_OK + 1,
    REC_LP_SSBO_WINDOW = REC_LP_OK + 1,
    REC_C1_LEN = REC_C1_OK + 4,
    REC_USES = REC_C1_LEN + NVK_PROG_REC_STAGES * 4,
    REC_LAST_USE = REC_USES + 4,
    NVK_PROG_WARM_ENTRY = REC_LAST_USE + 8,   // 112 字节 + 有效阶段按顺序补齐到 4 字节的 c1
};
#define NVK_PROG_WARM_FILE_MAX (64u << 20)  // 读文件的体积硬顶（8192 条 × 平均 c1 约 1 KB ≈ 9 MB；硬顶留余量，超了整份拒）
#define NVK_PROG_WARM_ABS_MAX 16384u        // 上限的硬顶（flag 调再大也不超过它）
#define NVK_PROG_WARM_DEFAULT_MAX 8192      // 缺省上限（真机走一圈 6533 个身份；一条约 0.9 KB，约 7 MB）
#define NVK_PROG_WARM_MAX_PATH 640

// c1 只读副本：只追加、按内容去重、进程内不释放。记录按值拷给预热线程 / 冻结快照 / 落盘排序，指针一直有效，
//   不随会话复位作废（复位后预热线程手上残留的记录也不会读到释放过的内存）。量级 = 本进程见过的不同 c1 的总字节（几 MB）。
static pthread_mutex_t g_c1_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t h; uint32_t len; uint8_t *p; } *g_c1v;
static uint32_t g_c1n, g_c1cap, *g_c1tab, g_c1tab_n;   // g_c1tab：开放寻址表，值 = 下标 + 1（0 = 空）
static uint64_t c1_hash(const uint8_t *p, uint32_t len) {
    uint64_t h = 1469598103934665603ull ^ len;
    for (uint32_t i = 0; i < len; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h ? h : 1;
}
static int c1_tab_put(uint32_t idx) {   // 调用方持 g_c1_mu；表至少半空
    uint32_t m = g_c1tab_n - 1, i = (uint32_t)g_c1v[idx].h & m;
    while (g_c1tab[i]) i = (i + 1) & m;
    g_c1tab[i] = idx + 1;
    return 0;
}
static const uint8_t *c1_intern(const uint8_t *p, uint32_t len) {
    if (!p || len < NVK_PROG_REC_C1_MIN || len > NVK_PROG_REC_C1_MAX) return NULL;
    const uint64_t h = c1_hash(p, len);
    pthread_mutex_lock(&g_c1_mu);
    if (g_c1tab_n) {
        for (uint32_t m = g_c1tab_n - 1, i = (uint32_t)h & m; g_c1tab[i]; i = (i + 1) & m) {
            uint32_t k = g_c1tab[i] - 1;
            if (g_c1v[k].h == h && g_c1v[k].len == len && !memcmp(g_c1v[k].p, p, len)) { const uint8_t *r = g_c1v[k].p; pthread_mutex_unlock(&g_c1_mu); return r; }
        }
    }
    if (g_c1n == g_c1cap) {
        uint32_t cap = g_c1cap ? g_c1cap * 2 : 256;
        void *v = realloc(g_c1v, (size_t)cap * sizeof *g_c1v);
        if (!v) { pthread_mutex_unlock(&g_c1_mu); return NULL; }
        g_c1v = v; g_c1cap = cap;
    }
    if ((uint64_t)(g_c1n + 1) * 2 > g_c1tab_n) {   // 装载率 ≤ 1/2：翻倍重建
        uint32_t n = g_c1tab_n ? g_c1tab_n * 2 : 512;
        uint32_t *t = calloc(n, sizeof *t);
        if (!t) { pthread_mutex_unlock(&g_c1_mu); return NULL; }
        free(g_c1tab); g_c1tab = t; g_c1tab_n = n;
        for (uint32_t k = 0; k < g_c1n; k++) c1_tab_put(k);
    }
    uint8_t *q = malloc(len);
    if (!q) { pthread_mutex_unlock(&g_c1_mu); return NULL; }
    memcpy(q, p, len);
    g_c1v[g_c1n].h = h; g_c1v[g_c1n].len = len; g_c1v[g_c1n].p = q;
    c1_tab_put(g_c1n++);
    pthread_mutex_unlock(&g_c1_mu);
    return q;
}
// 把记录里有效阶段的 c1 换成本模块的只读副本；长度越界 / 指针空 / 内存不足的阶段清掉有效位（那一段按没捕获处理，同 build 的判据）。
static void rec_intern_c1(struct nvk_prog_rec *r) {
    for (int st = 0; st < NVK_PROG_REC_STAGES; st++) {
        const uint8_t *q = (r->c1_ok & (1u << st)) ? c1_intern(r->c1[st], r->c1_len[st]) : NULL;
        if (!q) { r->c1_ok &= (uint8_t)~(1u << st); r->c1[st] = NULL; r->c1_len[st] = 0; }
        else r->c1[st] = q;
    }
}
static uint32_t pad4(uint32_t n) { return (n + 3u) & ~3u; }

struct slot {
    struct nvk_prog_rec rec;
    uint64_t last_use_rank;
};

// Registration order is guest-defined, while manifest keys use NVN stage slots.
struct stage_index { uint64_t sum; uint32_t at; };

static uint64_t stage_sum(const uint8_t (*keys)[8], unsigned slots) {
    uint64_t sum = 0;
    for (unsigned i = 0; slots; slots >>= 1, i++) {
        if (slots & 1u) {
            uint64_t key;
            memcpy(&key, keys[i], sizeof key);
            sum += key;
        }
    }
    return sum;
}

static int stage_index_cmp(const void *left, const void *right) {
    const struct stage_index *a = left, *b = right;
    if (a->sum != b->sum) return a->sum < b->sum ? -1 : 1;
    return (a->at > b->at) - (a->at < b->at);
}

static struct {
    pthread_mutex_t mu;
    struct slot *v;
    uint32_t n, cap;
    // 本局预热集：load 时冻结的一份不可变快照（身份 + 阶段键 + C1）。运行期的 note / 淘汰 / 热点排序只写 g.v、
    // 只影响下一局清单，**绝不改这份快照**——否则 take 的游标会走在「正在被 qsort / 淘汰的数组」上，同一身份
    // 被取两次、另一个身份永远漏掉（外部复核 prog_order_probe / pipe_order_probe 复现的 A→A）。
    struct nvk_prog_rec *plan;
    struct stage_index *by_stages;
    uint32_t plan_n, plan_i, pending;
    uint32_t limit;
    int dirty;                    // 上次落盘以来有变化（save 的快路径）
    int have_facts;               // 载入过本局有效性事实（save 的头需要它）
    uint8_t profile_sha[32];
    int32_t direct_abi;
    uint8_t closure_sha[32];
    uint64_t max_rank;
    uint64_t reset_seq;           // 只由会话 reset 推进；锁外读盘不能跨会话提交
    // 随包种子（首局预热，nvn_vk_prog_warm.h「随包种子」）：-1 = 本局还没定（load 没走到能定的那一步）；
    // 0 = 本局没用随包种子（有本机清单 / 包里没带 / 坏了）；1 = 用了，seed_dir 是那一对种子所在目录（管线种子同目录）
    int seed_state;
    char seed_dir[NVK_PROG_WARM_MAX_PATH];
    struct nvk_prog_warm_stats st;
} g = { .mu = PTHREAD_MUTEX_INITIALIZER, .limit = NVK_PROG_WARM_DEFAULT_MAX, .seed_state = -1 };
// 落盘串行：预热线程的 30 秒定期写与收尾写不并发（否则两个临时文件抢同一个 rename 目标）。
static pthread_mutex_t g_save_mu = PTHREAD_MUTEX_INITIALIZER;

static void warm_sha256(const void *p, size_t n, uint8_t out[32]) {
    s2a_sha256 c; s2a_sha256_init(&c); s2a_sha256_update(&c, p, n); s2a_sha256_final(&c, out);
}
static uint64_t fnv1a64(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
static int identity_zero(const uint8_t id[32]) {
    uint8_t acc = 0;
    for (int i = 0; i < 32; i++) acc |= id[i];
    return acc == 0;
}
// 清单条目的结构合法性（profile/ABI/闭包在 load 里整份判）。
static int rec_well_formed(const struct nvk_prog_rec *r) {
    if (!r || identity_zero(r->identity)) return 0;
    const uint32_t slots = r->stage_mask == 32u ? 1u : r->stage_mask;   // CS 仍用记录槽 0
    if ((r->stage_mask != 32u && !s2a_direct_graphics_stage_span(slots)) || (r->c1_ok & ~slots)) return 0;
    if (r->lp_ssbo_window && (r->lp_ssbo_window != 1 || r->lp_ok != 2)) return 0;
    for (int st = 0; st < NVK_PROG_REC_STAGES; st++)
        if ((r->c1_ok & (1u << st)) && (!r->c1[st] || r->c1_len[st] < NVK_PROG_REC_C1_MIN || r->c1_len[st] > NVK_PROG_REC_C1_MAX)) return 0;
    return 1;
}
static void ix_clear_locked(void);   // 身份索引（见 find_locked 上方）
static void stats_reset(void) { memset(&g.st, 0, sizeof g.st); }
static void reset_locked(void) {
    g.reset_seq++;
    free(g.v); g.v = NULL;
    free(g.plan); g.plan = NULL;
    free(g.by_stages); g.by_stages = NULL;
    g.n = g.cap = 0;
    ix_clear_locked();
    g.plan_n = g.plan_i = g.pending = 0;
    g.limit = 0;   // 下一局（或下一个 load）按当时的 flag 重读上限
    g.dirty = 0; g.have_facts = 0; g.max_rank = 0;
    memset(g.profile_sha, 0, sizeof g.profile_sha); memset(g.closure_sha, 0, sizeof g.closure_sha);
    g.direct_abi = 0;
    g.seed_state = -1; g.seed_dir[0] = 0;
    stats_reset();
}
static int ensure_cap_locked(uint32_t need) {
    if (need <= g.cap) return 0;
    uint32_t cap = g.cap ? g.cap : 64;
    while (cap < need) cap *= 2;
    struct slot *v = (struct slot *)realloc(g.v, (size_t)cap * sizeof *v);
    if (!v) return -1;
    g.v = v; g.cap = cap;
    return 0;
}
// 本局有效性事实：provider 还没就绪（activate 之前）返回 -1，由调用方决定重试还是先不写。
static int fetch_facts(uint8_t profile_sha[32], uint8_t closure_sha[32], int32_t *abi) {
    struct s2a_direct_compile_context pc;
    memset(&pc, 0, sizeof pc);
    if (s2a_direct_provider_compile_context(&pc) || !pc.profile_json || !pc.profile_bytes ||
        !pc.translator_closure || !pc.translator_closure[0]) return -1;
    warm_sha256(pc.profile_json, pc.profile_bytes, profile_sha);
    warm_sha256(pc.translator_closure, strlen(pc.translator_closure), closure_sha);
    *abi = pc.direct_abi;
    return 0;
}
// 本局清单路径（按闭包摘要命名）。0 = 好；-1 = 路径过长
static int warm_path(char *out, size_t n, const char *dir, const uint8_t closure_sha[32]) {
    char hx[17]; for (int i = 0; i < 8; i++) snprintf(hx + 2 * i, 3, "%02x", closure_sha[i]);
    return snprintf(out, n, "%s/" NVK_PROG_WARM_PREFIX "%s.bin", dir, hx) >= (int)n ? -1 : 0;
}
// 随包种子目录：<安装 revision 根>/shaders/direct/warm-vk/<闭包摘要前 8 字节 hex>-<profile 摘要前 8 字节 hex>
//   （revision 根与出包预编库同一个来源：环境变量 S2A_SHADER_REVISION_ROOT，nvk_shader.c libpack_fetch）。目录名带闭包与 profile：
//   一份种子只给记下它的那一类设备 + 那一版翻译器用（文件头还会再整份核一遍）；管线种子没有自己的有效性头，靠同目录配对。
//   0 = 拼好；-1 = 没有 revision 根 / 路径过长（= 没有随包种子）
static int seed_dir_of(char *out, size_t n, const uint8_t closure_sha[32], const uint8_t profile_sha[32]) {
    const char *root = getenv("S2A_SHADER_REVISION_ROOT");
    if (!root || !root[0]) return -1;
    char c[17], p[17];
    for (int i = 0; i < 8; i++) { snprintf(c + 2 * i, 3, "%02x", closure_sha[i]); snprintf(p + 2 * i, 3, "%02x", profile_sha[i]); }
    return snprintf(out, n, "%s/shaders/direct/warm-vk/%s-%s", root, c, p) >= (int)n ? -1 : 0;
}
static int seed_key_valid(const char *name) {
    const char *hex = "0123456789abcdef";
    return strspn(name, hex) == 16 && name[16] == '-' && strspn(name + 17, hex) == 16 && !name[33];
}

// 仅作缺件归因。须在其他合法目录找到可安全打开的程序清单，才把这次 ENOENT 记为随包失配。
static void seed_missing_warning(const char *seed_dir) {
    const char *live_key = strrchr(seed_dir, '/') + 1;   // seed_dir_of 的最后一段
    char root[NVK_PROG_WARM_MAX_PATH];
    const size_t root_len = (size_t)(live_key - seed_dir - 1);
    memcpy(root, seed_dir, root_len);
    root[root_len] = 0;
    int fd = s2a_installed_seed_open_dir(root);
    if (fd < 0) return;
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return; }

    struct stat exact;
    const int have_exact_dir = !fstatat(fd, live_key, &exact, AT_SYMLINK_NOFOLLOW) && S_ISDIR(exact.st_mode);
    char sibling[34] = "";
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        const char *key = entry->d_name;
        if (!seed_key_valid(key) || !strcmp(key, live_key)) continue;
        const int same_closure = !strncmp(live_key, key, 16);
        if (sibling[0] && !same_closure) continue;
        char candidate[NVK_PROG_WARM_MAX_PATH];
        int n = snprintf(candidate, sizeof candidate, "%s/%s/" NVK_PROG_WARM_PREFIX "%.16s.bin", root, key, key);
        if (n < 0 || n >= (int)sizeof candidate) continue;
        int program = s2a_installed_seed_open(candidate);
        if (program < 0) continue;
        close(program);
        memcpy(sibling, key, sizeof sibling);
        if (same_closure || have_exact_dir) break;
    }
    closedir(dir);
    if (!sibling[0]) return;

    const char *reason = "warm_seed_closure_mismatch 仅找到其他翻译器闭包的种子";
    if (have_exact_dir) reason = "warm_seed_program_missing 精确目录内程序清单缺失";
    else if (!strncmp(sibling, live_key, 16)) reason = "warm_seed_profile_mismatch 同闭包随包种子的 profile 不符";
    char message[288];
    snprintf(message, sizeof message, "【黄】程序清单随包种子不用：%s（本局 %s，包内 %s）", reason, live_key, sibling);
    nvn_plat_log(NVN_PLAT_LOG_WARN, "warm", message);
}

static int warm_name_is_ours(const char *name) {   // programs-v1-<16 位小写 hex>.bin
    const size_t pl = sizeof NVK_PROG_WARM_PREFIX - 1;
    if (strncmp(name, NVK_PROG_WARM_PREFIX, pl) || strlen(name) != pl + 16 + 4 || strcmp(name + pl + 16, ".bin")) return 0;
    for (size_t i = pl; i < pl + 16; i++) if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return 0;
    return 1;
}
// 落盘后修剪：本局这份留着；别的闭包的清单按修改时间只留最新的 KEEP-1 份；旧名文件删掉（它的内容已并进本局这份或已作废）。
static void warm_prune(const char *dir, const char *keep_path) {
    const char *keep = strrchr(keep_path, '/'); keep = keep ? keep + 1 : keep_path;
    DIR *d = opendir(dir); if (!d) return;
    char names[32][64]; time_t mt[32]; int n = 0; struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!warm_name_is_ours(e->d_name) || !strcmp(e->d_name, keep) || n >= 32) continue;
        char pth[NVK_PROG_WARM_MAX_PATH]; struct stat st;
        if (snprintf(pth, sizeof pth, "%s/%s", dir, e->d_name) >= (int)sizeof pth || stat(pth, &st)) continue;
        memcpy(names[n], e->d_name, sizeof NVK_PROG_WARM_PREFIX - 1 + 16 + 4 + 1); mt[n] = st.st_mtime; n++;   // 名字长度已由 warm_name_is_ours 定死（32 + NUL）
    }
    closedir(d);
    for (int k = 0; k < NVK_PROG_WARM_KEEP - 1 && k < n; k++) {   // 最新的几份挪到前面（n 很小，选择排序）
        int best = k; for (int i = k + 1; i < n; i++) if (mt[i] > mt[best]) best = i;
        if (best != k) { char t[64]; memcpy(t, names[k], 64); memcpy(names[k], names[best], 64); memcpy(names[best], t, 64); time_t tm = mt[k]; mt[k] = mt[best]; mt[best] = tm; }
    }
    for (int i = NVK_PROG_WARM_KEEP - 1; i < n; i++) { char pth[NVK_PROG_WARM_MAX_PATH]; if (snprintf(pth, sizeof pth, "%s/%s", dir, names[i]) < (int)sizeof pth) unlink(pth); }
    { char pth[NVK_PROG_WARM_MAX_PATH]; if (snprintf(pth, sizeof pth, "%s/%s", dir, NVK_PROG_WARM_FILE) < (int)sizeof pth) unlink(pth); }
}
static uint32_t warm_limit(void) {
    int v = nvn_plat_flag("nvk_warm_max", NVK_PROG_WARM_DEFAULT_MAX);
    if (v < 1) return 1;
    if ((unsigned)v > NVK_PROG_WARM_ABS_MAX) return NVK_PROG_WARM_ABS_MAX;
    return (uint32_t)v;
}
static int rank_ref_cmp(const void *pa, const void *pb) {
    const struct slot *a = *(struct slot * const *)pa;
    const struct slot *b = *(struct slot * const *)pb;
    return (a->last_use_rank > b->last_use_rank) - (a->last_use_rank < b->last_use_rank);
}
// Rebase only the ranks, keeping slot order and preserving equal ranks. Old v1
// wall-clock values are ordered, not interpreted as time. `refs` has n slots.
static uint64_t rebase_ranks(struct slot *v, uint32_t n, struct slot **refs, uint64_t start) {
    if (!n) return start;
    for (uint32_t i = 0; i < n; i++) refs[i] = &v[i];
    qsort(refs, n, sizeof *refs, rank_ref_cmp);
    uint64_t prev = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t old = refs[i]->last_use_rank;
        if (i == 0 || old != prev) start++;
        refs[i]->last_use_rank = start;
        prev = old;
    }
    return start;
}
// uses 降序；同 uses 用 last_use 降序（谁最近用过谁先）；再同按 identity 升序，保证同一份清单两次落盘逐字节一致。
// 落盘排序只排一份下标表，不动 g.v：本局实时表可能正被 note / 淘汰改（虽然都在锁里，就地 qsort 会让
// 「这一份快照」和「take 看到的东西」分家，外部复核就是这个 repro 的根因之一）。
static const struct slot *g_cmp_base;
static int slot_cmp_idx(const void *pa, const void *pb) {
    const struct slot *a = &g_cmp_base[*(const uint32_t *)pa], *b = &g_cmp_base[*(const uint32_t *)pb];
    if (a->rec.uses != b->rec.uses) return a->rec.uses < b->rec.uses ? 1 : -1;
    if (a->last_use_rank != b->last_use_rank) return a->last_use_rank < b->last_use_rank ? 1 : -1;
    return memcmp(a->rec.identity, b->rec.identity, 32);
}
static int slot_cmp(const void *pa, const void *pb) {
    const struct slot *a = (const struct slot *)pa, *b = (const struct slot *)pb;
    if (a->rec.uses != b->rec.uses) return a->rec.uses < b->rec.uses ? 1 : -1;
    if (a->last_use_rank != b->last_use_rank) return a->last_use_rank < b->last_use_rank ? 1 : -1;
    return memcmp(a->rec.identity, b->rec.identity, 32);
}
// 身份 → 下标索引（g.mu 下读写）。find_locked 原先线性扫 g.v，而每取一次程序 note、contains 各查一遍：
//   11-26 一款大型开放世界游戏室外一局约 3 万个身份，回放线程上 nvk_prog_warm_note 自身 2.7%、contains 0.4%。
//   开放寻址，表项 = 下标 + 1（0 = 空），表长保持 ≥ 2 × 条目数；删除用回移，不留墓碑。
//   g_ix_ok 为 0（建表时内存不足）时 find_locked 退回线性扫，结果不变；下一次增删时再试着重建。
static uint32_t *g_ix, g_ix_n; static int g_ix_ok;
static uint32_t ix_home(const uint8_t id[32]) { uint32_t h; memcpy(&h, id, 4); return h & (g_ix_n - 1); }   // 身份是 SHA-256，前 4 字节已经均匀
static void ix_clear_locked(void) { free(g_ix); g_ix = NULL; g_ix_n = 0; g_ix_ok = 0; }
static void ix_rebuild_locked(void) {
    uint32_t want = 64;
    while (want < 2u * g.n + 2u) want *= 2;
    uint32_t *t = (uint32_t *)calloc(want, sizeof *t);
    free(g_ix); g_ix = t; g_ix_n = t ? want : 0; g_ix_ok = t != NULL;
    if (!t) return;
    for (uint32_t i = 0; i < g.n; i++) {
        uint32_t j = ix_home(g.v[i].rec.identity);
        while (g_ix[j]) j = (j + 1) & (g_ix_n - 1);
        g_ix[j] = i + 1;
    }
}
static void ix_add_locked(uint32_t idx) {   // g.v[idx] 已写好、g.n 已含它
    if (!g_ix_ok || 2u * g.n + 2u > g_ix_n) { ix_rebuild_locked(); return; }
    uint32_t j = ix_home(g.v[idx].rec.identity);
    while (g_ix[j]) j = (j + 1) & (g_ix_n - 1);
    g_ix[j] = idx + 1;
}
static void ix_del_locked(uint32_t idx) {   // g.v[idx] 还是要删的那个身份
    if (!g_ix_ok) return;
    const uint32_t m = g_ix_n - 1;
    uint32_t i = ix_home(g.v[idx].rec.identity);
    while (g_ix[i] && g_ix[i] != idx + 1) i = (i + 1) & m;
    if (!g_ix[i]) { g_ix_ok = 0; return; }   // 表与数组对不上：不猜，退回线性扫，下次增删时重建
    g_ix[i] = 0;
    for (uint32_t j = (i + 1) & m; g_ix[j]; j = (j + 1) & m) {   // 回移：j 的家位不在 (i, j] 之内的，挪到空位 i
        const uint32_t k = ix_home(g.v[g_ix[j] - 1].rec.identity);
        if (i <= j ? (i < k && k <= j) : (i < k || k <= j)) continue;
        g_ix[i] = g_ix[j]; g_ix[j] = 0; i = j;
    }
}
static int find_locked(const uint8_t identity[32], uint32_t *at) {
    if (g_ix_ok) {
        for (uint32_t j = ix_home(identity); g_ix[j]; j = (j + 1) & (g_ix_n - 1))
            if (!memcmp(g.v[g_ix[j] - 1].rec.identity, identity, 32)) { if (at) *at = g_ix[j] - 1; return 1; }
        return 0;
    }
    for (uint32_t i = 0; i < g.n; i++)
        if (!memcmp(g.v[i].rec.identity, identity, 32)) { if (at) *at = i; return 1; }
    return 0;
}

// ---------------- 读 ----------------
static int read_file(const char *path, int installed, uint8_t **out, size_t *out_len) {
    *out = NULL; *out_len = 0;
    int fd = installed ? s2a_installed_seed_open(path) : open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); errno = EINVAL; return -1; }
    // 上限按硬顶算：上一次会话的 nvk_warm_max 可能比本局大，文件更大也要能读，读后按本局上限截。
    size_t cap = NVK_PROG_WARM_FILE_MAX;
    if (st.st_size < (off_t)NVK_PROG_WARM_HDR_FIELDS || (uint64_t)st.st_size > (uint64_t)cap) { close(fd); errno = EFBIG; return -1; }
    uint8_t *buf = (uint8_t *)malloc((size_t)st.st_size);
    if (!buf) { close(fd); errno = ENOMEM; return -1; }
    size_t off = 0, want = (size_t)st.st_size;
    while (off < want) {
        ssize_t n = read(fd, buf + off, want - off);
        if (n < 0) { if (errno == EINTR) continue; free(buf); close(fd); return -1; }
        if (n == 0) { free(buf); close(fd); errno = EIO; return -1; }   // 短读：文件在脚下被改
        off += (size_t)n;
    }
    close(fd);
    *out = buf; *out_len = want;
    return 0;
}
static uint32_t get_u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t get_u64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

int nvk_prog_warm_load(void) {
    pthread_mutex_lock(&g.mu);
    uint64_t reset_seq = g.reset_seq;
    pthread_mutex_unlock(&g.mu);
    // 本局有效性事实：拿不到（provider 还没激活）就返回 -1 让调度器重试，不拿“没有清单”糊弄过去。
    const char *dir = nvn_plat_dir(NVN_PLAT_DIR_CACHE);
    if (!dir || !dir[0]) return -1;
    uint8_t profile_sha[32], closure_sha[32];
    int32_t direct_abi = 0;
    if (fetch_facts(profile_sha, closure_sha, &direct_abi)) return -1;
    const int32_t pc_abi = direct_abi;

    char path[NVK_PROG_WARM_MAX_PATH];
    if (warm_path(path, sizeof path, dir, closure_sha)) {   // 路径过长：本局没有清单，种子也不用（定下来，管线那边不用再等）
        pthread_mutex_lock(&g.mu); if (g.reset_seq == reset_seq) g.seed_state = 0; pthread_mutex_unlock(&g.mu);
        return 0;
    }
    uint8_t *buf = NULL; size_t len = 0;
    // 采集局的记录只来自本局实际绘制；历史配方不能作普通程序的管线真值。
    int capture = nvk_warm_capture_enabled();
    int rf = capture ? -1 : read_file(path, 0, &buf, &len);
    int e = capture ? ENOENT : rf ? errno : 0;
    if (!capture && rf && e == ENOENT) {   // 本闭包还没有清单：读旧名那份（升级后第一局；闭包对得上才收，见下面的有效性检查）
        char legacy[NVK_PROG_WARM_MAX_PATH];
        if (snprintf(legacy, sizeof legacy, "%s/%s", dir, NVK_PROG_WARM_FILE) < (int)sizeof legacy) { rf = read_file(legacy, 0, &buf, &len); e = rf ? errno : 0; }
    }
    // 首局（本机这一版翻译器连旧名清单都没有）：读随包种子。有本机清单一律用本机的，种子不读。
    // 读不动、坏或不属于本局要给原因，按「本局没有清单」继续。包内没有种子走常规提示。
    int from_seed = 0, missing_seed = 0;
    char seed_dir[NVK_PROG_WARM_MAX_PATH] = "", seed_file[NVK_PROG_WARM_MAX_PATH] = "";
    if (!capture && rf && e == ENOENT && !seed_dir_of(seed_dir, sizeof seed_dir, closure_sha, profile_sha)) {
        const char *nm = strrchr(path, '/');
        if (snprintf(seed_file, sizeof seed_file, "%s/%s", seed_dir, nm ? nm + 1 : path) < (int)sizeof seed_file) {
            uint8_t *sb = NULL; size_t sl = 0;
            int sr = read_file(seed_file, 1, &sb, &sl), se = sr ? errno : 0;
            if (!sr) { buf = sb; len = sl; rf = 0; e = 0; from_seed = 1; }
            else if (se == ENOENT) missing_seed = 1;
            else {
                char m[200]; snprintf(m, sizeof m, "【黄】程序清单随包种子读不动（%d），本局不用种子", se);
                nvn_plat_log(NVN_PLAT_LOG_WARN, "warm", m);
            }
        }
    }
    if (rf) {
        pthread_mutex_lock(&g.mu);
        const int report_seed_miss = missing_seed && g.reset_seq == reset_seq && g.seed_state < 0;
        if (g.reset_seq == reset_seq && !g.have_facts) {
            g.have_facts = 1; memcpy(g.profile_sha, profile_sha, 32); g.direct_abi = pc_abi; memcpy(g.closure_sha, closure_sha, 32);
        }
        if (g.reset_seq == reset_seq) g.seed_state = 0;
        pthread_mutex_unlock(&g.mu);
        if (report_seed_miss) seed_missing_warning(seed_dir);
        if (e == ENOENT) {
            const char *nm = strrchr(path, '/');
            char m[200]; snprintf(m, sizeof m, "程序清单：目录里还没有这一版翻译器的清单 %.48s（保留本局记录）", nm ? nm + 1 : path);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "warm", m);
            return 0;
        }
        { char m[192]; snprintf(m, sizeof m, "【红】程序清单读取失败（%d），整份拒绝", e); nvn_plat_log(NVN_PLAT_LOG_RED, "warm", m); }
        return 0;
    }
    // 整份校验：magic / 版本 / 条目大小 / 条数 / 长度 / FNV，任一不符就不喂给运行时。
    int mismatch = 0;   // 1 = 文件本身好、只是不属于本局（换版本 / 换设备是正常情形，打黄不打红）
    const char *bad = NULL;
    uint32_t count = 0;
    if (len < (size_t)NVK_PROG_WARM_HDR_FIELDS + NVK_PROG_WARM_SUM) bad = "文件太短";
    else if (get_u32(buf) != NVK_PROG_WARM_MAGIC) bad = "magic 不符";
    else if (get_u32(buf + 4) < NVK_PROG_WARM_VERSION) { bad = "旧版清单，作废重采"; mismatch = 1; }   // 换版后的正常情形：打黄，不算坏
    else if (get_u32(buf + 4) != NVK_PROG_WARM_VERSION) bad = "版本不符";
    else if (get_u32(buf + 8) != NVK_PROG_WARM_ENTRY) bad = "条目大小不符";
    else {
        count = get_u32(buf + 12);
        if (count > NVK_PROG_WARM_ABS_MAX) bad = "条数超过硬顶";
        else {   // 变长条目：逐条走一遍，每条的 c1 长度在 [MIN, MAX]、合计正好落到校验和之前
            uint64_t off = NVK_PROG_WARM_HDR_FIELDS, end = (uint64_t)len - NVK_PROG_WARM_SUM;
            for (uint32_t i = 0; i < count && !bad; i++) {
                if (off + NVK_PROG_WARM_ENTRY > end) { bad = "长度与条数不符"; break; }
                const uint8_t *e = buf + off; off += NVK_PROG_WARM_ENTRY;
                for (int st = 0; st < NVK_PROG_REC_STAGES && !bad; st++) {
                    if (!(e[REC_C1_OK] & (1u << st))) { if (get_u32(e + REC_C1_LEN + 4 * st)) bad = "条目 c1 长度与有效位不符"; continue; }
                    uint32_t cl = get_u32(e + REC_C1_LEN + 4 * st);
                    if (cl < NVK_PROG_REC_C1_MIN || cl > NVK_PROG_REC_C1_MAX) bad = "条目 c1 长度越界";
                    else if (off + pad4(cl) > end) bad = "长度与条数不符";
                    else off += pad4(cl);
                }
            }
            if (!bad && off != end) bad = "长度与条数不符";
            if (!bad && get_u64(buf + len - NVK_PROG_WARM_SUM) != fnv1a64(buf, len - NVK_PROG_WARM_SUM)) bad = "FNV 校验不符";
        }
    }
    const uint8_t *hdr_profile = buf + 16, *hdr_closure = buf + 52;
    int32_t hdr_abi = (int32_t)get_u32(buf + 48);
    if (!bad) {
        // 本局有效性：另一台设备 / 另一版翻译器的清单整份不要（预热上去也只会编出对不上的东西）。
        // 先比闭包、再比接口版本、最后比 profile：profile 原文里就有 translatorClosure，先比 profile 的话
        // 「只换了 APK」也会被报成「换设备 / 驱动」（offline-shader-miss 调查：12 次整份拒绝全是换 APK）。
        if (memcmp(hdr_closure, closure_sha, 8)) { bad = "翻译器闭包不同（换了 APK / 编译器版本，清单是另一版翻译器记的）"; mismatch = 1; }
        else if (hdr_abi != pc_abi) { bad = "directABI 不同（换了直连接口版本）"; mismatch = 1; }
        else if (memcmp(hdr_profile, profile_sha, 32)) { bad = "设备 profile 不同（同一版翻译器；设备能力 / 驱动 / 画质开关变了）"; mismatch = 1; }
    }
    pthread_mutex_lock(&g.mu);
    if (g.reset_seq != reset_seq || (g.have_facts &&
        (memcmp(g.profile_sha, profile_sha, 32) || g.direct_abi != pc_abi ||
         memcmp(g.closure_sha, closure_sha, 32)))) {
        pthread_mutex_unlock(&g.mu); free(buf); return 0;
    }
    if (!g.have_facts) {
        g.have_facts = 1; memcpy(g.profile_sha, profile_sha, 32); g.direct_abi = pc_abi; memcpy(g.closure_sha, closure_sha, 32);
    }
    g.seed_state = 0;   // 走到这里本局就定了：下面只有「种子整份收下」才改成 1
    if (bad) {
        pthread_mutex_unlock(&g.mu);
        free(buf);
        if (from_seed) {   // 随包种子坏 / 不属于本局：锦上添花，打黄一行、不用，不算本机清单坏
            char m[288]; snprintf(m, sizeof m, "【黄】程序清单随包种子不用：%s（%u 条）；本局按没有清单走，首遇照常准备", bad, (unsigned)count);
            nvn_plat_log(NVN_PLAT_LOG_WARN, "warm", m);
            return 0;
        }
        { char m[288]; snprintf(m, sizeof m, "%s程序清单整份拒绝：%s（%u 条）", mismatch ? "【黄】" : "【红】", bad, (unsigned)count);
          nvn_plat_log(mismatch ? NVN_PLAT_LOG_WARN : NVN_PLAT_LOG_RED, "warm", m); }
        return 0;
    }
    // 逐条：结构合法性；本局上限内按 uses 热点保留。超过本局上限的（上次上限更大）按 rejected 记。
    uint32_t usable = 0, filtered = 0;
    uint32_t limit = warm_limit();
    uint32_t keep_cap = count < limit ? count : limit;
    struct slot *disk = keep_cap ? (struct slot *)malloc((size_t)keep_cap * sizeof *disk) : NULL;
    if (keep_cap && !disk) { pthread_mutex_unlock(&g.mu); free(buf); return 0; }
    size_t eoff = NVK_PROG_WARM_HDR_FIELDS;   // 整份校验已走过一遍，这里按同样的步长取
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = buf + eoff; eoff += NVK_PROG_WARM_ENTRY;
        struct slot s;
        memset(&s, 0, sizeof s);
        memcpy(s.rec.identity, e, 32);
        s.rec.stage_mask = get_u32(e + 32);
        memcpy(s.rec.keys, e + REC_KEYS, sizeof s.rec.keys);
        s.rec.c1_ok = e[REC_C1_OK];
        s.rec.lp_ok = e[REC_LP_OK];   // 2 = 按含「存储缓冲不对齐」的规则判可用；旧清单里的 1 当不可用
        s.rec.lp_ssbo_window = e[REC_LP_SSBO_WINDOW];   // 旧 v3 的保留字节为 0。
        for (int st = 0; st < NVK_PROG_REC_STAGES; st++) {
            if (!(s.rec.c1_ok & (1u << st))) continue;
            s.rec.c1_len[st] = get_u32(e + REC_C1_LEN + 4 * st); s.rec.c1[st] = buf + eoff; eoff += pad4(s.rec.c1_len[st]);
        }
        s.rec.uses = get_u32(e + REC_USES);
        s.last_use_rank = get_u64(e + REC_LAST_USE);
        if (!rec_well_formed(&s.rec)) { filtered++; continue; }
        const uint8_t c1_had = s.rec.c1_ok;
        rec_intern_c1(&s.rec);   // 指针换成本模块的副本（buf 马上释放）
        if (s.rec.c1_ok != c1_had) { filtered++; continue; }   // 内存不足拷不下：这条不收，不发布缺 c1 的程序
        if (usable == keep_cap) { filtered++; continue; }   // 本局上限比文件小：更冷的丢掉
        if (usable < keep_cap) disk[usable] = s;
        usable++;
    }
    if (usable) qsort(disk, usable, sizeof *disk, slot_cmp);
    // 事务提交：当前局记录优先，磁盘按热点填空位。重合身份保留当前元数据，
    // uses 取较大值，不把可能已保存过的同一段历史再相加。
    uint32_t cap = g.n + usable;
    if (cap > limit) cap = limit;
    if (cap < g.n) cap = g.n;
    struct slot *merged = cap ? (struct slot *)malloc((size_t)cap * sizeof *merged) : NULL;
    struct nvk_prog_rec *plan = usable ? (struct nvk_prog_rec *)malloc((size_t)usable * sizeof *plan) : NULL;
    struct slot **refs = cap ? (struct slot **)malloc((size_t)cap * sizeof *refs) : NULL;
    if ((cap && (!merged || !refs)) || (usable && !plan)) {
        free(merged); free(plan); free(disk); free(refs);
        pthread_mutex_unlock(&g.mu); free(buf); return 0;
    }
    uint32_t n = g.n, plan_n = 0, loaded = 0;
    if (n) memcpy(merged, g.v, (size_t)n * sizeof *merged);
    int cs = nvn_plat_flag("nvk_compute_warm", 1);
    for (uint32_t i = 0; i < usable; i++) {
        uint32_t at;
        // writer 的磁盘条目身份唯一；只需与 load 前的本局记录查重，
        // 不再扫描刚合入的磁盘项，空本局的常见启动路径保持线性。
        if (!find_locked(disk[i].rec.identity, &at)) {
            if (n >= limit) { filtered++; continue; }
            at = n;
            merged[n++] = disk[i];
        } else if (merged[at].rec.uses < disk[i].rec.uses) {
            merged[at].rec.uses = disk[i].rec.uses;
        }
        // 冻结集仅来自本次接纳的磁盘条目，不把本局新 note 送去额外编译。
        if (cs || merged[at].rec.stage_mask != 32u) plan[plan_n++] = merged[at].rec;
        loaded++;
    }
    // 计算程序排最前（稳定，其余保持热点顺序）：计算程序后记、uses 小，原样排在几千条图形之后；它的管线是最贵的那种
    //   （单条 7–8 秒），管线预热要等程序发布才建得了，程序这一层也得先走到它（nvn_vk_pipe_warm.c 同理）。
    uint32_t plan_cs = 0;
    if (cs) for (uint32_t i = 0; i < plan_n; i++) if (plan[i].stage_mask == 32u) {
        struct nvk_prog_rec r = plan[i];
        memmove(plan + plan_cs + 1, plan + plan_cs, (size_t)(i - plan_cs) * sizeof *plan);
        plan[plan_cs++] = r;
    }
    // Loaded history and pre-load live notes are distinct domains. Normalize
    // each in order, placing live notes after disk without affecting the plan.
    uint64_t max_rank = n > g.n ? rebase_ranks(merged + g.n, n - g.n, refs, 0) : 0;
    max_rank = rebase_ranks(merged, g.n, refs, max_rank);
    free(refs);
    free(disk);
    free(g.v); g.v = merged; g.n = n; g.cap = cap;
    ix_rebuild_locked();
    free(g.by_stages);
    g.by_stages = plan_n ? malloc((size_t)plan_n * sizeof *g.by_stages) : NULL;
    if (g.by_stages) {
        for (uint32_t i = 0; i < plan_n; i++) {
            unsigned slots = plan[i].stage_mask == 32u ? 1u : plan[i].stage_mask;
            g.by_stages[i] = (struct stage_index){stage_sum(plan[i].keys, slots), i};
        }
        qsort(g.by_stages, plan_n, sizeof *g.by_stages, stage_index_cmp);
    }
    free(g.plan); g.plan = plan; g.plan_n = g.pending = plan_n; g.plan_i = 0;
    g.limit = limit; g.max_rank = max_rank;
    g.st.loaded = loaded;
    g.st.rejected = filtered;
    if (from_seed) { g.seed_state = 1; snprintf(g.seed_dir, sizeof g.seed_dir, "%s", seed_dir); }
    // recorded / dirty / 构建与命中统计属于本局，不因读取成功或失败清零。
    pthread_mutex_unlock(&g.mu);
    free(buf);
    {
        char m[224];
        snprintf(m, sizeof m, "程序清单%s：可用 %u 条（上限 %u，过滤 %u 条），热点优先；计算程序 %u 条排最前", from_seed ? "（随包种子，本机还没有清单）" : "",
                 (unsigned)loaded, (unsigned)limit, (unsigned)filtered, (unsigned)plan_cs);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "warm", m);
    }
    return (int)loaded;
}

// 只走开局冻结的快照：与 note / 淘汰 / 落盘排序完全解耦（快照不可变，所以这里不需要持锁读内容，
// 只用锁保护游标）。返回 1 = 取到；0 = 本局快照取完。
int nvk_prog_warm_take(struct nvk_prog_rec *out) {
    if (!out) return 0;
    pthread_mutex_lock(&g.mu);
    while (g.plan_i < g.plan_n && !g.plan[g.plan_i].stage_mask) g.plan_i++;
    int have = g.plan_i < g.plan_n;
    if (have) { *out = g.plan[g.plan_i++]; g.pending--; }
    pthread_mutex_unlock(&g.mu);
    return have;
}

int nvk_prog_warm_take_registered(const uint8_t (*keys)[8], int n, struct nvk_prog_rec *out) {
    if (!keys || !out || n < 1 || n > NVK_PROG_REC_STAGES) return 0;
    for (int j = 0; j < n; j++) if (!memcmp(keys[j], (uint8_t[8]){0}, 8)) return 0;
    uint64_t sum = stage_sum(keys, (1u << n) - 1u);
    pthread_mutex_lock(&g.mu);
    uint32_t lo = 0, hi = g.by_stages && g.pending ? g.plan_n : 0;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (g.by_stages[mid].sum < sum) lo = mid + 1;
        else hi = mid;
    }
    for (; g.by_stages && g.pending && lo < g.plan_n && g.by_stages[lo].sum == sum; lo++) {
        uint32_t at = g.by_stages[lo].at;
        if (at < g.plan_i) continue;
        struct nvk_prog_rec *r = &g.plan[at];
        unsigned slots = r->stage_mask == 32u ? 1u : r->stage_mask;
        if (__builtin_popcount(slots) != n) continue;
        unsigned matched = 0;
        for (int st = 0; st < NVK_PROG_REC_STAGES; st++) {
            if (!(slots & (1u << st))) continue;
            for (int j = 0; j < n; j++) {
                if (!(matched & (1u << j)) && !memcmp(r->keys[st], keys[j], 8)) {
                    matched |= 1u << j;
                    break;
                }
            }
        }
        if (matched != (1u << n) - 1) continue;
        *out = *r;
        // Historical v4 stores no RT output or sampled numeric types for a
        // fragment stage. Only a full-identity cache result can prebuild it.
        if (out->stage_mask & 2u) out->lp_ok = 0;
        r->stage_mask = 0; // leave other recipes in their original priority order
        g.pending--;
        pthread_mutex_unlock(&g.mu);
        return 1;
    }
    pthread_mutex_unlock(&g.mu);
    return 0;
}

int nvk_prog_warm_pending(void) {
    pthread_mutex_lock(&g.mu);
    uint32_t pending = g.pending;
    pthread_mutex_unlock(&g.mu);
    return (int)pending;
}

int nvk_prog_warm_seed_dir(char *out, size_t n) {
    pthread_mutex_lock(&g.mu);
    int s = g.seed_state;
    if (out && n) { if (s == 1) snprintf(out, n, "%s", g.seed_dir); else out[0] = 0; }
    pthread_mutex_unlock(&g.mu);
    return s;
}

int nvk_prog_warm_contains(const uint8_t identity[32]) {
    if (!identity) return 0;
    pthread_mutex_lock(&g.mu);
    int found = find_locked(identity, NULL);
    pthread_mutex_unlock(&g.mu);
    return found;
}

// ---------------- 记 ----------------
int nvk_prog_warm_touch(const uint8_t identity[32]) {
    uint32_t at = 0;
    pthread_mutex_lock(&g.mu);
    const int have = g.n && g.max_rank != UINT64_MAX && find_locked(identity, &at);
    if (have) {
        struct slot *s = &g.v[at];
        if (s->rec.uses != 0xFFFFFFFFu) s->rec.uses++;
        s->last_use_rank = ++g.max_rank;
        g.st.recorded++;
        g.dirty = 1;
    }
    pthread_mutex_unlock(&g.mu);
    return have;
}
void nvk_prog_warm_note(const struct nvk_prog_rec *rec_in) {
    if (!rec_in || !rec_well_formed(rec_in)) return;
    struct nvk_prog_rec copy = *rec_in; const struct nvk_prog_rec *rec = &copy;
    rec_intern_c1(&copy);   // 调用方的 c1 只在本次调用期间有效：换成本模块的只读副本（锁外做，拷贝不占清单锁）
    pthread_mutex_lock(&g.mu);
    if (!g.cap && ensure_cap_locked(64)) { pthread_mutex_unlock(&g.mu); return; }
    if (!g.limit) g.limit = warm_limit();
    if (g.max_rank == UINT64_MAX) {
        struct slot **refs = g.n ? (struct slot **)malloc((size_t)g.n * sizeof *refs) : NULL;
        if (g.n && !refs) { pthread_mutex_unlock(&g.mu); return; }
        g.max_rank = rebase_ranks(g.v, g.n, refs, 0);
        free(refs);
    }
    uint64_t rank = ++g.max_rank;
    uint32_t at = 0;
    if (find_locked(rec->identity, &at)) {
        struct slot *s = &g.v[at];
        if (s->rec.uses != 0xFFFFFFFFu) s->rec.uses++;
        s->last_use_rank = rank;
        s->rec.stage_mask = rec->stage_mask; s->rec.lp_ok = rec->lp_ok;   // 同身份即同状态：旧清单读来的 0 在这里刷新
        s->rec.lp_ssbo_window = rec->lp_ssbo_window;
        memcpy(s->rec.keys, rec->keys, sizeof s->rec.keys);
        // c1 只在这次快照确实带回来时才覆盖（真实 resolve 有视图；清单加载来的记录没有新视图）。
        for (int st = 0; st < NVK_PROG_REC_STAGES; st++)
            if (rec->c1_ok & (1u << st)) {
                s->rec.c1[st] = rec->c1[st]; s->rec.c1_len[st] = rec->c1_len[st];
                s->rec.c1_ok |= (uint8_t)(1u << st);
            }
        g.st.recorded++;
        g.dirty = 1;
        pthread_mutex_unlock(&g.mu);
        return;
    }
    uint32_t limit = g.limit;
    if (limit < 1) limit = 1;
    if (g.n >= limit) {
        // 满了淘汰最冷的一条（uses 最低；同 uses 最久没用），不拒绝新条目：热点优先。
        //   计算程序保底不淘汰（每局几十条，它的管线单条要建 7–8 秒；图形程序流转快，满表时别让它们把计算项挤掉），
        //   全表都是计算程序时（实际碰不到）照旧挑最冷的。
        uint32_t cold = UINT32_MAX;
        for (int pass = 0; pass < 2 && cold == UINT32_MAX; pass++)
            for (uint32_t i = 0; i < g.n; i++) {
                if (!pass && g.v[i].rec.stage_mask == 32u) continue;
                if (cold == UINT32_MAX || g.v[i].rec.uses < g.v[cold].rec.uses ||
                    (g.v[i].rec.uses == g.v[cold].rec.uses && g.v[i].last_use_rank < g.v[cold].last_use_rank))
                    cold = i;
            }
        ix_del_locked(cold);
        g.v[cold] = (struct slot){ .rec = *rec, .last_use_rank = rank };
        ix_add_locked(cold);
        g.v[cold].rec.uses = rec->uses ? rec->uses : 1;
        g.st.recorded++;
        g.dirty = 1;
        pthread_mutex_unlock(&g.mu);
        return;
    }
    if (ensure_cap_locked(g.n + 1)) { pthread_mutex_unlock(&g.mu); return; }
    g.v[g.n] = (struct slot){ .rec = *rec, .last_use_rank = rank };
    if (!g.v[g.n].rec.uses) g.v[g.n].rec.uses = 1;
    g.n++;
    ix_add_locked(g.n - 1);
    g.st.recorded++;
    g.dirty = 1;
    pthread_mutex_unlock(&g.mu);
}

void nvk_prog_warm_stat_build(int rc) {
    pthread_mutex_lock(&g.mu);
    if (rc == 0) g.st.built++;
    else if (rc == 1) g.st.retried++;
    else g.st.failed++;
    pthread_mutex_unlock(&g.mu);
}
void nvk_prog_warm_stat_draw_hit(void) { pthread_mutex_lock(&g.mu); g.st.draw_hits++; pthread_mutex_unlock(&g.mu); }
void nvk_prog_warm_stat_draw_miss(void) { pthread_mutex_lock(&g.mu); g.st.draw_miss++; pthread_mutex_unlock(&g.mu); }

void nvk_prog_warm_stats(struct nvk_prog_warm_stats *out) {
    if (!out) return;
    pthread_mutex_lock(&g.mu);
    *out = g.st;
    out->pending = g.pending;
    pthread_mutex_unlock(&g.mu);
}

void nvk_prog_warm_reset(void) {
    pthread_mutex_lock(&g.mu);
    reset_locked();
    pthread_mutex_unlock(&g.mu);
}

// ---------------- 写 ----------------
static void put_u8(uint8_t **p, uint8_t v) { (*p)[0] = v; *p += 1; }
static void put_u32(uint8_t **p, uint32_t v) {
    (*p)[0] = (uint8_t)v; (*p)[1] = (uint8_t)(v >> 8); (*p)[2] = (uint8_t)(v >> 16); (*p)[3] = (uint8_t)(v >> 24);
    *p += 4;
}
static void put_u64(uint8_t **p, uint64_t v) {
    for (int i = 0; i < 8; i++) (*p)[i] = (uint8_t)(v >> (8 * i));
    *p += 8;
}
// 临时文件 → 文件 fsync → rename → 目录 fsync（两次 fsync，最多）。失败返回 -1，目标文件保持旧内容。
static int write_atomic(const char *dir, const char *path, const uint8_t *buf, size_t len) {
    char tmp[NVK_PROG_WARM_MAX_PATH + 32];
    if (snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, (long)getpid()) >= (int)sizeof tmp) return -1;
    {   // 目录由自己建（同 nvn_vk_pipe_warm.c pw_write_atomic：程序全从出包预编库取时没有现场编替它建目录）
        char d[NVK_PROG_WARM_MAX_PATH + 32]; snprintf(d, sizeof d, "%s", dir);
        if (mkdir(d, 0700) != 0 && errno == ENOENT) { char *up = strrchr(d, '/'); if (up && up != d) { *up = 0; (void)mkdir(d, 0700); *up = '/'; } (void)mkdir(d, 0700); }
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); return -1; }
        if (n == 0) { close(fd); unlink(tmp); errno = EIO; return -1; }
        off += (size_t)n;
    }
    if (fsync(fd)) { close(fd); unlink(tmp); return -1; }
    if (close(fd)) { unlink(tmp); return -1; }
    if (rename(tmp, path)) { unlink(tmp); return -1; }
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return -1;              // 目标已可见：如实报失败，不回滚（同 program_cache 的约定）
    int rc = fsync(dfd);
    close(dfd);
    return rc ? -1 : 0;
}

void nvk_prog_warm_save(void) {
    pthread_mutex_lock(&g_save_mu);
    uint8_t *buf = NULL;
    size_t len = 0;
    char dir[NVK_PROG_WARM_MAX_PATH] = "", path[NVK_PROG_WARM_MAX_PATH] = "";
    {
        pthread_mutex_lock(&g.mu);
        if (!g.have_facts) {   // note 可能早于 load（提交线程先记一笔）：落盘时再取一次会话事实
            uint8_t ps[32], cs[32];
            int32_t abi = 0;
            if (!fetch_facts(ps, cs, &abi)) {
                memcpy(g.profile_sha, ps, 32); memcpy(g.closure_sha, cs, 32); g.direct_abi = abi; g.have_facts = 1;
            }
        }
        if (!g.have_facts || !g.dirty || !g.n) { pthread_mutex_unlock(&g.mu); pthread_mutex_unlock(&g_save_mu); return; }
        const char *d = nvn_plat_dir(NVN_PLAT_DIR_CACHE);
        if (!d || !d[0] || snprintf(dir, sizeof dir, "%s", d) >= (int)sizeof dir ||
            warm_path(path, sizeof path, dir, g.closure_sha)) {
            pthread_mutex_unlock(&g.mu);
            pthread_mutex_unlock(&g_save_mu);
            return;
        }
        len = (size_t)NVK_PROG_WARM_HDR_FIELDS + NVK_PROG_WARM_SUM;
        for (uint32_t i = 0; i < g.n; i++) {
            len += NVK_PROG_WARM_ENTRY;
            for (int st = 0; st < NVK_PROG_REC_STAGES; st++) if (g.v[i].rec.c1_ok & (1u << st)) len += pad4(g.v[i].rec.c1_len[st]);
        }
        buf = (uint8_t *)malloc(len);
        if (!buf) { pthread_mutex_unlock(&g.mu); pthread_mutex_unlock(&g_save_mu); nvn_plat_log(NVN_PLAT_LOG_RED, "warm", "【红】程序清单落盘：内存不足，本局不写"); return; }
        // 落盘顺序 = 下局预热带顺序：uses 降序、同 uses 最近用过的先。排的是下标表（副本），不改 g.v。
        uint32_t *idx = (uint32_t *)malloc((size_t)g.n * sizeof *idx);
        if (!idx) {
            free(buf);
            pthread_mutex_unlock(&g.mu);
            pthread_mutex_unlock(&g_save_mu);
            nvn_plat_log(NVN_PLAT_LOG_RED, "warm", "【红】程序清单落盘：排序下标分配失败（保留旧文件，下次再写）");
            return;
        }
        for (uint32_t i = 0; i < g.n; i++) idx[i] = i;
        g_cmp_base = g.v;
        qsort(idx, g.n, sizeof *idx, slot_cmp_idx);
        g_cmp_base = NULL;
        uint8_t *p = buf;
        put_u32(&p, NVK_PROG_WARM_MAGIC);
        put_u32(&p, NVK_PROG_WARM_VERSION);
        put_u32(&p, NVK_PROG_WARM_ENTRY);
        put_u32(&p, g.n);
        memcpy(p, g.profile_sha, 32); p += 32;
        put_u32(&p, (uint32_t)g.direct_abi);
        memcpy(p, g.closure_sha, 8); p += 8;
        for (uint32_t i = 0; i < g.n; i++) {
            const struct slot *s = &g.v[idx[i]];
            memcpy(p, s->rec.identity, 32); p += 32;
            put_u32(&p, s->rec.stage_mask);
            memcpy(p, s->rec.keys, sizeof s->rec.keys); p += sizeof s->rec.keys;
            put_u8(&p, s->rec.c1_ok); put_u8(&p, s->rec.lp_ok); put_u8(&p, s->rec.lp_ssbo_window); put_u8(&p, 0);
            for (int st = 0; st < NVK_PROG_REC_STAGES; st++) put_u32(&p, (s->rec.c1_ok & (1u << st)) ? s->rec.c1_len[st] : 0);
            put_u32(&p, s->rec.uses);
            put_u64(&p, s->last_use_rank);
            for (int st = 0; st < NVK_PROG_REC_STAGES; st++) {
                if (!(s->rec.c1_ok & (1u << st))) continue;
                const uint32_t cl = s->rec.c1_len[st];
                memcpy(p, s->rec.c1[st], cl); memset(p + cl, 0, pad4(cl) - cl); p += pad4(cl);
            }
        }
        free(idx);
        put_u64(&p, fnv1a64(buf, len - NVK_PROG_WARM_SUM));
        g.dirty = 0;   // 先清：写盘期间新的 note 会重新置 1，下一轮再写
        pthread_mutex_unlock(&g.mu);
    }
    int rc = write_atomic(dir, path, buf, len);
    free(buf);
    if (!rc) warm_prune(dir, path);
    pthread_mutex_unlock(&g_save_mu);
    if (rc) {
        pthread_mutex_lock(&g.mu);
        g.dirty = 1;   // 失败：下一轮定期落盘要重试
        pthread_mutex_unlock(&g.mu);
        nvn_plat_log(NVN_PLAT_LOG_RED, "warm", "【红】程序清单落盘失败（保留旧文件，下次再写）");
    }
}
