#include "rp_res.h"
// 弱链接[replay]：nvn_gpu_pool_update
// 弱链接[replay]：nvn_gpu_pool_texture_at
#include <stddef.h>
#include "rp_exec.h"
#include "rp_state.h"
#include "nvn_unimpl.h"
#include "nvn_plat.h"
#include "nvn_hmap.h"
#include "nvn_dirty.h"
#include "nvn_fmt_info.h"
#include "nvn_deswizzle.h"
#include "rp_rscale.h"
#include "rp_auto_window.h"
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 活对象共用同一份池内字节。新纳入的 CPU 来源要求宿主建图用途和默认通道映射也相同。
typedef struct { uintptr_t pool; int64_t off; nvn_texdesc d; uint32_t swz; } live_key;

// 一份后端贴图存储。可被多个贴图对象（序号）共用。
struct tex_limbo { struct tex_limbo *next; nvn_gpu_tex g; };
struct rp_tex {
    nvn_gpu_tex g;
    struct tex_limbo *lnode;   // 放 g 时进待放链用的节点：和 g 同时备好，放出路径不再分配（见 tex_handle_release）
    struct tex_limbo *lspare;  // 换存储（BC1 / 内部分辨率）前先备的下一个节点：换完给新句柄用
    live_key live;             // 创建时的用途和通道映射；仅有活对象引用时进索引
    uint8_t live_indexed;
    int users;                 // 指向它的序号个数
    uint8_t cpu;               // 内容来自游戏内存（按脏页重传）
    uint8_t gpu_written;       // 内容以 GPU 为准
    uint8_t gw_ok; uint64_t gw_hash;   // 转为 GPU 写过的那一刻，游戏内存里这段的哈希（gw_ok = 记下了）：推断的 CPU 写来时比对，字节没变才保留 GPU（mark_cpu）
    uint32_t wepoch, wev; uint64_t fw_draw, lw_draw;   // 帧录写序（rp_res_frec_epoch）：本轮第几张被 GPU 写的存储、首写 / 末写时本轮已画几笔
    uint8_t frec;              // 帧回放载回的存储（rp_res_frec_tex_put）：本帧别的对象该与它共用而另建了一份时记账（rp_res_frec_share_miss）
    tex_t src; uint8_t has_src;   // 最近一个登记到这份存储的贴图对象的副本（帧录：按它读回、回放按它写回游戏内存）。存副本不存指针：
                               //   贴图对象会先于存储释放、地址被别的对象复用（11-30 play15：按指针读到 25x1203777424 这类垃圾描述）
    uint8_t uploaded;
    uint8_t ever_uploaded;   // WriteTexels 会使 uploaded 失效，下一次传输仍属于重传
    uint8_t need_init;         // 刚建的存储，初始内容还没定（init_content）
    uint8_t zero_pending;      // 初始内容该是全零、还没填：等第一个通道用清零载入做掉（rp_view_for_attach / rp_tex_take_zero）
    uint8_t in_alias;
    uint8_t afbc_rt;
    uint8_t has_storage;
    uint16_t storage_swz;
    uint32_t afbc_usage;
    uint8_t prefer_plain;      // 转入拷贝用途后保留原解码存储，避免同一图在两种存储之间反复复制
    uint8_t check_dirty;       // 上次核对内容时判过脏、但没能传（没有段 / 上传失败）：下一次必须重查
    uint8_t rs, rs_logged, rs_fails;   // 内部分辨率（rp_rscale.inc）：状态 RS_*、覆盖面报告打过候选行、退回原尺寸失败次数
    uint8_t log_ok;            // 在所属池的脏页追加日志上有游标（log_span / log_id / log_cur）：核对只读游标之后的事件、与本贴图范围求交
    uint8_t unarmed;           // 最近一次上传时有页加保护没落地（被并发的解保护挡住、此刻仍可写）：之后的写可能不缺页、不进日志也不推代号，这次上传不算同步
    uint8_t gl_defer;          // 上传因按需落回连续推迟的次数（满 GLAND_DEFER_MAX 这次不等；传成了清零）
    uint8_t gl;                // 按需落回的项（gland_*）：0 = 没记，GL_CAND = GPU 写过、未落回（GPU 再写直接返回），其余 = 暂存过 / 落过
    uint8_t sparse;            // 虚拟池里的压缩贴图（sparse_cpu_tex）：内容按页表读；没有跟踪区间（span 恒空），按映射代号 + 背后物理页的写代号判脏
    int nreg;                  // 登记表（g_treg）里视图建在这份存储上的项数：存储放掉时据此决定要不要扫登记表（见 tex_free）
    int nvf;                   // 按目标取视图的表（g_vf）里指着这份存储的项数：存储放掉时据此决定要不要扫那张表（见 vf_drop_of）
    struct tex_byte_cache *byte_cache;
    uint64_t byte_upload_sub, byte_upload_epoch;
    uint64_t bc1_upload_sub;  // 记录整图上传的提交号，前置段失败时下次重录
    uint64_t uid;              // 创建序号（只增、不回收）：按存储取视图的表（g_vf）用它认存储——存储释放后新分配可能落在同一地址，不能拿指针当身份
    uint64_t seen;             // 共用表里的：最近一次被查到 / 新建时的提交号 + 1（alias_take_over 用）
    uint64_t wrote;            // 最近一次被 GPU 写时的提交号 + 1（0 = 没写过）
    uint64_t stamp;            // 最近一次上传取的脏页代号
    uint64_t up_sub;           // 最近一次上传所在的提交序号
    uint64_t check_epoch;      // 上次核对内容时的全局写代号（nvn_dirty_now）：等于当前值 = 那之后没有任何被跟踪的页被写过
    uint64_t check_seg;        // 上次核对所在的段号：换段（新一次提交）必重核一次
    uint64_t check_map;        // 上次核对时的映射代际（换底 / 重新登记后句柄与保护状态都要重验）
    uint64_t vgen;             // 虚拟池贴图：最近一次上传前取的映射代号（nvn_sparse_gen）；之后落到本贴图页上的映射请求，页的代号都大于它
    uint64_t check_vgen;       // 虚拟池贴图：上次核对时的映射代号（纪元快路的键之一：只映射、没写任何页时写代号不动）
    uint64_t lseq;             // 虚拟池贴图：映射日志序号（nvn_sparse_log_seq）；之后日志里没有和本贴图重叠的请求，就只查 runs 背后的写代号
    uint64_t *ph; uint32_t nph;   // 块线性 CPU 贴图：每个宿主页里这张贴图字节的散列（重传时记，upload_bl_dirty 只传字节真变了的页；NULL = 没记）
    uint64_t (*runs)[2]; int nruns;   // 虚拟池贴图：背后连续物理页的段（物理地址、字节数）；0 = 还没缓存，-1 = 段太多不缓存
    const void *span;          // 跟踪区间句柄（nvn_dirty_span）：NULL = 这段内存没被写跟踪，只能每次保守查
    const void *log_span; uint64_t log_id, log_cur; uint64_t rd_ser;   // rd_ser：读数（nvk_draw_same 比对档）：上次读这张贴图日志时的日志序号   // 脏页日志游标（tex_log_arm 起；log_ok 为 0 时不用）
    const uint8_t *mem; uint64_t size;
    uint32_t rs_w, rs_h;       // 内部分辨率：已缩时后端存储的实际宽高（游戏看到的仍是 d.width / d.height）
    nvn_gpu_tex_desc gd;       // 建图描述（只在内部分辨率开着时记）：换存储按它照建
    uint8_t *diag_prev; uint64_t diag_bytes, diag_version;   // 仅诊断开关开启时保存整份原始字节
    uint64_t *sers; uint32_t nsers, csers; uint8_t sers_lost;   // 指过这份存储的序号（序号表的反查，接管撤序号用；可能有过时项，用时按序号表核对）；sers_lost：记账分配失败过，接管退回整表扫
};
// 内部分辨率的存储状态（rp_rscale.inc）：未定 / 已缩 / 不缩（拉黑）/ 报告模式下判成会缩
enum { RS_NONE = 0, RS_SCALED = 1, RS_BLACK = 2, RS_WOULD = 3 };
static int g_rs_live;   // 现在 RS_SCALED / RS_WOULD 的存储份数（rp_rs_live）
static void rs_cpu_back_locked(const tex_t *t, struct rp_tex *x);   // rp_rscale.inc
static void rs_present_check(const tex_t *t);
static void rs_pool_note(int base, uint32_t n);
static void rs_reset_locked(void);
// 同存储共用表的键：内存池 + 偏移 + 描述（去掉只表示用途、不影响存储布局的标志）
typedef struct { uint64_t pool; int64_t off; nvn_texdesc d; } alias_key;
enum { ALIAS_USE_FLAGS = NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_ADAPTIVE_ZCULL | NVN_TEXTURE_FLAGS_DEPTH16_PREFER_FAST_CLEAR | NVN_TEXTURE_FLAGS_ZCULL_SUPPORT_STENCIL };
enum { SWZ_IDENTITY = 2 | 3 << 3 | 4 << 6 | 5 << 9 };   // tex_builder_t.swz 打包法下的 R G B A：等于没设
static void alias_key_of(alias_key *k, const tex_t *t) { memset(k, 0, sizeof *k); k->pool = (uint64_t)(uintptr_t)t->pool; k->off = t->off; k->d = t->d; k->d.flags &= ~(int)ALIAS_USE_FLAGS; }

// Reserve the retirement node when creating a registered view, not when it is
// invalidated: pinning an already borrowed handle must never require allocation.
struct registered_view { nvn_gpu_view view; struct registered_view *next; };
typedef struct { tex_t t; view_t v; uint8_t ok, has_v; nvn_gpu_view view; struct registered_view *owned; struct rp_tex *of; uint64_t gen; } treg_t;
typedef struct { samp_par p; uint8_t ok; nvn_gpu_samp s, sn; } sreg_t;   // sn：同参数的最近点采样器（#1072，配不能线性过滤的格式时用），用到才建
static nvn_gpu_samp g_query_sampler;

static pthread_mutex_t g_rmu = PTHREAD_MUTEX_INITIALIZER;
static treg_t *g_treg; static int g_ntreg;
// 登记表的无锁读（开关 nvk_treg_lockfree，缺省 0；rp_tex_snap_by_id）：写方（游戏线程登记 / 注销、扩容、收局）照旧持 g_rmu，
//   改快照字段（t / v / ok / has_v）与换表前后各把 g_treg_seq 加一（奇数 = 正在写）；快照字段与表指针、表长一律原子地写。
//   读方不拿锁：读序号 → 逐字原子地拷快照 → 再读序号，两次相等且是偶数才算数，否则持锁重读。扩容换下的旧表不放，留到收局（g_treg_old），
//   读方拿着旧表地址时读到的仍是那块内存，只会因序号变了而作废，不会读到已释放的内存。
static uint64_t g_treg_seq;
static treg_t **g_treg_old; static int g_ntreg_old, g_ctreg_old;
static void treg_w_begin(void) { __atomic_store_n(&g_treg_seq, g_treg_seq + 1, __ATOMIC_RELAXED); __atomic_thread_fence(__ATOMIC_RELEASE); }   // 持 g_rmu
static void treg_w_end(void) { __atomic_store_n(&g_treg_seq, g_treg_seq + 1, __ATOMIC_RELEASE); }
enum { TREG_SNAP_WORDS = (int)((offsetof(treg_t, v) + sizeof(view_t)) / 4) };
_Static_assert(offsetof(treg_t, t) == 0 && offsetof(treg_t, v) == sizeof(tex_t) && (offsetof(treg_t, v) + sizeof(view_t)) % 4 == 0, "treg_t 快照字段要从头连续、按 4 字节对齐");
static void treg_put(treg_t *r, const tex_t *t, const view_t *v) {   // 持 g_rmu、在 treg_w_begin / end 之间：快照字段逐字原子地写
    treg_t tmp; memcpy(&tmp.t, t, sizeof *t); if (v) tmp.v = *v; else memset(&tmp.v, 0, sizeof tmp.v);
    const uint32_t *src = (const uint32_t *)(const void *)&tmp; uint32_t *dst = (uint32_t *)(void *)r;
    for (int i = 0; i < TREG_SNAP_WORDS; i++) __atomic_store_n(&dst[i], src[i], __ATOMIC_RELAXED);
    __atomic_store_n(&r->has_v, (uint8_t)(v != NULL), __ATOMIC_RELAXED); __atomic_store_n(&r->ok, (uint8_t)1, __ATOMIC_RELAXED);
}
static uint64_t g_treg_gen;   // 登记表里「编译事实看得到的内容」每变一次加一（登记 / 注销 / 清空）；rp_tex_reg_gen 给着色器来源的快路径判缓存用
enum { POOL_EVENT_COUNT = 1024 };
static struct pool_event { uint64_t gen; int kind, base, count; } g_pool_events[POOL_EVENT_COUNT];
static int g_pool_delta_on = -1;   // g_rmu
static _Atomic uint64_t g_pool_backing_gen = 1;   // 已有图像换底或上传失败，下一次取表重新解析
static void pool_image_wake_locked(nvn_gpu_tex tex);
static void pool_change_locked(uint64_t gen, int kind, int base, int count) {
    if (g_pool_delta_on == 1) g_pool_events[gen % POOL_EVENT_COUNT] = (struct pool_event){gen, kind, base, count};
}
uint64_t rp_tex_reg_gen(void) { return __atomic_load_n(&g_treg_gen, __ATOMIC_ACQUIRE); }
// 登记真变了的处数（贴图号换了内容 / 注销了在用的号 / 采样器号换了参数；原样重登记不算）。帧录量「帧开头到第 1 次提交之间登记变了多少」用（持 g_rmu 改）
static uint64_t g_reg_changes;
uint64_t rp_res_reg_changes(void) { pthread_mutex_lock(&g_rmu); const uint64_t n = g_reg_changes; pthread_mutex_unlock(&g_rmu); return n; }
static sreg_t *g_sreg; static int g_nsreg;
static uint32_t g_pin_depth;   // 一律原子读写：nvk_pin_lockfree 开着时进出窗口不拿 g_rmu
static int g_pin_pend;   // 所有待放项数：持 g_rmu 挂、持 g_rmu 清，无锁出窗口时只读它决定要不要拿锁
#define PIN_DEPTH() __atomic_load_n(&g_pin_depth, __ATOMIC_SEQ_CST)
static uint64_t g_sample_content;  // 持 g_rmu，独立于影响着色器身份的登记纪元。
static struct registered_view *g_pinned_registered_views;
struct pinned_samp { nvn_gpu_samp samp; struct pinned_samp *next; };
static struct pinned_samp *g_pinned_samps;
struct pinned_pool_table { nvn_gpu_pool_table table; pthread_t owner; struct pinned_pool_table *next; };
static struct pinned_pool_table *g_pinned_pool_tables;
static int g_npin_pool_tables;   // 持 g_rmu；全局深度归零时仍可能有归属线程未收尾
static int g_tpool_n;
static nvn_hmap g_by_serial = {.klen = 8};                  // 序号 → struct rp_tex *
static nvn_hmap g_alias = {.klen = sizeof(alias_key)};      // 键 → struct rp_tex *
static nvn_hmap g_live = {.klen = sizeof(live_key)};
static nvn_hmap g_cpu_ser = {.klen = 8};                    // 记成 CPU 写过的序号（可能早于首次使用）：值 1 = 推断（刷新范围 / 脏页），2 = 游戏显式 WriteTexels
// 持 g_rmu。满表后新图直接用原有宽用途，避免环形淘汰导致同一批图重复搬运。
enum { AFBC_RT_KEYS = 64 };
static struct { alias_key key; uint32_t usage; } g_afbc_keys[AFBC_RT_KEYS];
static unsigned g_afbc_key_count;
static _Atomic uint64_t g_afbc_created, g_afbc_storage, g_afbc_format, g_afbc_premarked;
static _Thread_local uint64_t g_afbc_generation;
// 弱链接[replay]：nvn_gpu_cmd_record_ok
#pragma weak nvn_gpu_cmd_record_ok
// 弱链接[replay]：nvn_gpu_tex_copy_storage
#pragma weak nvn_gpu_tex_copy_storage
// 弱链接[replay]：nvn_gpu_tex_view_format_upgrade
#pragma weak nvn_gpu_tex_view_format_upgrade
// 弱链接[replay]：rp_pass_flush
#pragma weak rp_pass_flush

static int afbc_rt_supported(void) {
    return nvn_gpu_tex_copy_storage && nvn_gpu_tex_view_format_upgrade && rp_pass_flush;
}

// 诊断（nvk_hitch_log）：贴图创建（nvn_be_tex_init）到首次使用（tex_resolve 新建状态）的帧差。
// 固定表 + 线性探测；只在开关打开时登记，关态一次缓存判断。满了丢新项，不影响生产路径。
enum { TEX_REG_N = 8192, TEX_REG_PROBE = 16 };
static struct { uint64_t serial, frame; uint8_t used; } g_tex_reg[TEX_REG_N];
static pthread_mutex_t g_tex_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_tex_gap_hist[256], g_tex_gap_n;
static unsigned tex_reg_slot(uint64_t serial) { uint64_t h = serial * 11400714819323198485ull; return (unsigned)(h >> 51) & (TEX_REG_N - 1); }
void rp_tex_registered(uint64_t serial, uint64_t frame) {
    if (!serial || !rp_fr_perf_on()) return;
    pthread_mutex_lock(&g_tex_reg_mu);
    unsigned s = tex_reg_slot(serial);
    for (unsigned k = 0; k < TEX_REG_PROBE; k++) {
        unsigned i = (s + k) & (TEX_REG_N - 1);
        if (!g_tex_reg[i].used || g_tex_reg[i].serial == serial) { g_tex_reg[i].used = 1; g_tex_reg[i].serial = serial; g_tex_reg[i].frame = frame; break; }
    }
    pthread_mutex_unlock(&g_tex_reg_mu);
}
void rp_tex_first_use(uint64_t serial, uint64_t frame) {
    if (!serial || !rp_fr_perf_on()) return;
    pthread_mutex_lock(&g_tex_reg_mu);
    unsigned s = tex_reg_slot(serial);
    for (unsigned k = 0; k < TEX_REG_PROBE; k++) {
        unsigned i = (s + k) & (TEX_REG_N - 1);
        if (!g_tex_reg[i].used) break;
        if (g_tex_reg[i].serial != serial) continue;
        uint64_t gap = frame >= g_tex_reg[i].frame ? frame - g_tex_reg[i].frame : 0;
        if (gap > 255) gap = 255;
        g_tex_gap_hist[gap]++; g_tex_gap_n++;
        g_tex_reg[i].used = 0;
        break;
    }
    pthread_mutex_unlock(&g_tex_reg_mu);
}
int rp_tex_gap_take(uint64_t *n, uint64_t *p50, uint64_t *p90) {
    if (n) *n = 0; if (p50) *p50 = 0; if (p90) *p90 = 0;
    pthread_mutex_lock(&g_tex_reg_mu);
    uint64_t h[256], tot = g_tex_gap_n;
    memcpy(h, g_tex_gap_hist, sizeof h);
    memset(g_tex_gap_hist, 0, sizeof g_tex_gap_hist); g_tex_gap_n = 0;
    pthread_mutex_unlock(&g_tex_reg_mu);
    if (!tot) return 0;
    uint64_t a = 0, n50 = (tot + 1) / 2, n90 = (tot * 9 + 9) / 10, v50 = 0, v90 = 0;
    for (unsigned i = 0; i < 256; i++) {
        if (!h[i]) continue;
        a += h[i];
        if (!v50 && a >= n50) v50 = i;
        if (!v90 && a >= n90) v90 = i;
    }
    if (n) *n = tot; if (p50) *p50 = v50; if (p90) *p90 = v90;
    return 1;
}

uint64_t rp_tex_afbc_generation(void) { return g_afbc_generation; }
int rp_tex_afbc_take(uint64_t counts[4]) {
    if (!afbc_rt_supported()) return 0;
    counts[0] = atomic_exchange_explicit(&g_afbc_created, 0, memory_order_relaxed);
    counts[1] = atomic_exchange_explicit(&g_afbc_storage, 0, memory_order_relaxed);
    counts[2] = atomic_exchange_explicit(&g_afbc_format, 0, memory_order_relaxed);
    counts[3] = atomic_exchange_explicit(&g_afbc_premarked, 0, memory_order_relaxed);
    return 1;
}

static uint32_t afbc_key_usage(const alias_key *key, uint32_t add) {
    if (!key->pool) return 0;
    for (unsigned i = 0; i < g_afbc_key_count; i++) {
        if (memcmp(&g_afbc_keys[i].key, key, sizeof *key)) continue;
        g_afbc_keys[i].usage |= add;
        return g_afbc_keys[i].usage;
    }
    if (add && g_afbc_key_count < AFBC_RT_KEYS) {
        g_afbc_keys[g_afbc_key_count].key = *key;
        g_afbc_keys[g_afbc_key_count++].usage = add;
    }
    return 0;
}

static nvn_hmap g_pool_gpu = {.klen = 8};                   // GPU 写过的内存池
static uint64_t g_memo_gen;   // 取视图备忘（nvk_view_memo）的额外作废代号：放存储、贴图转为 CPU 内容、池容量变（持 g_rmu 加）
// 取视图备忘的窄作废（开关 nvk_view_reuse，见 rp_view_by_id_decl）：全表代号每帧被动七十多次（登记 / 序号 / 放存储），一动全表作废；
//   这里按「号 / 序号 / 存储」三类分格记代号（撞格只会多作废、不会少作废），一条备忘只认自己依赖的三格加一个全表格。写都在 g_rmu 下，读不拿锁。
enum { REV_N = 4096 };
static uint32_t g_rev_id[REV_N], g_rev_ser[REV_N], g_rev_uid[REV_N], g_rev_all, g_rev_any;   // rev_any：任一格变过就加一（取的过程中有没有变）
static void rev_bump(uint32_t *t, uint64_t k) { __atomic_fetch_add(&t[k & (REV_N - 1)], 1, __ATOMIC_SEQ_CST); __atomic_fetch_add(&g_rev_any, 1, __ATOMIC_SEQ_CST); }
static void rev_id(int id) { if (id >= 0) rev_bump(g_rev_id, (uint32_t)id); }
static void rev_ser(uint64_t serial) { rev_bump(g_rev_ser, serial); }
static void rev_uid(uint64_t uid) { rev_bump(g_rev_uid, uid); }
static void rev_all(void) { __atomic_fetch_add(&g_rev_all, 1, __ATOMIC_SEQ_CST); __atomic_fetch_add(&g_rev_any, 1, __ATOMIC_SEQ_CST); }
static _Thread_local int g_res_volatile;   // 最近一次 rp_tex_resolve 的存储每次取用都可能要做事（CPU 内容 / 待清零 / 内部分辨率）：不进备忘
static _Thread_local int g_res_cpu;   // 最近一次取视图经过了纪元快路成立的 CPU 内容存储：备忘项要带写代号
static _Thread_local int g_vm_slot = -1;   // 最近一次 rp_view_for 交出的视图在 g_vf 里的格号（-1 = 不是表里的）；备忘命中时照样标「本轮已交出」
static uint64_t g_ser_gen = 1;                              // 任何「序号 → 存储」映射变了就 +1：各贴图号缓存的视图据此重验
static inline void ser_gen_bump(void) { __atomic_add_fetch(&g_ser_gen, 1, __ATOMIC_RELEASE); }
uint64_t rp_tex_ser_gen(void) { return __atomic_load_n(&g_ser_gen, __ATOMIC_ACQUIRE); }
static uint32_t g_zero_pend_n;                              // 全表当前带 zero_pending 的存储数（持 g_rmu 改，无锁快判）
static inline void zero_pend_set(struct rp_tex *x, uint8_t v) {
    if (x->zero_pending == v) return;
    x->zero_pending = v;
    if (v) __atomic_add_fetch(&g_zero_pend_n, 1, __ATOMIC_RELEASE);
    else __atomic_sub_fetch(&g_zero_pend_n, 1, __ATOMIC_RELEASE);
}
static uint64_t g_bc1_upload_sub;                         // 最近一次完整 BC1 快照所录制的提交序号
static uint64_t g_tex_uid;                                  // rp_tex 创建序号（只增、会话重置也不清）
static _Thread_local uint64_t g_tl_uploads, g_tl_up_serial, g_tl_up_prevser; static _Thread_local int g_tl_up_how;   // 本线程上传次数 / 最近一次的贴图序号与方式（1 整张 / 2 只传脏行，+4 走日志，+8 加保护没落地）
static int g_built; static uint64_t g_uploads, g_alias_taken, g_alias_dead;   // g_alias_taken：被新贴图占了存储而出表的共用存储数；g_alias_dead：其中还有对象指着的

// ---------- GPU 写进「CPU 可见」贴图的内容按需落回游戏内存（块线性） ----------
// 真机上贴图就是游戏内存里的字节：GPU 渲染进一张贴图，渲染结果就在那段内存里，之后任何描述（同址异起点、异描述的对象，或游戏 CPU）
//   读这段内存都拿得到。回放的 GPU 写只在宿主存储里，游戏内存那段一直是旧字节。
//   实例：流式地形法线图块载入时由 GPU 渲染，之后游戏用起点不同的新描述读同一段内存，回放从游戏内存（全 0）上传 → 草叶高宽乘 0、整片消失。
// 做法（读的时候才搬）：按 CPU 内容传过（游戏把它当 CPU 可见贴图用）、又被 GPU 写过的块线性贴图记一项（g_gst），只记「GPU 写过、未落回」
//   和转为 GPU 写过那一刻游戏内存这段按 4 KB 一块的哈希；之后它每帧再被 GPU 写也不拷贝、不哈希（存储上的标记 x->gl 一查就返回）。
//   任何贴图要从游戏内存上传（upload_all）之前，查与它那段重叠的项：
//     还没暂存的 → 记「要暂存」，这次上传推迟（-2，同在途缓冲写）；提交末尾（这次提交里的 GPU 写都录完之后）把各级拷进暂存缓冲；
//     暂存在途的 → 推迟；暂存做完的 → 按块线性排布写回，只写哈希没变的块（变了 = CPU 在 GPU 写之后改过那块，它的字节更新，不覆盖），
//       写前经宿主写前通知（解保护、记脏），之后这一项算落过；后写的先落，被后写的项盖着的块归它。
//   游戏显式写（WriteTexels 等，mark_cpu 的 inferred = 0）了与某项重叠的内存 → 被这次写盖到的块记「已作废」，落回跳过（真机上游戏显式写前已等过 GPU，
//     GPU 写在前、CPU 写在后，CPU 的字节赢；只比哈希挡不住写回与 GPU 写前相同的字节，例如清零）；一项全部块都作废就整项移除。推断写不作废（只说明页可能变了）。
//   GPU 又写了落过 / 暂存过的存储 → 回到「未落回」，缓冲留着下次暂存复用。存储先被放掉、还没暂存的：接过它的宿主贴图，下次提交末尾补暂存再放。
//   同步等 GPU 做不到（录制中不能另开提交，见 rp_read_texels.inc rt_gpu 的 rp_in_submit），所以读的那张推迟到暂存做完（一般一两帧）。
//   单张 ≤ 1 MB、一次提交暂存合计 ≤ 16 MB、最多记 GLAND_N 项（满了先丢落过的、再丢最旧的）。
static int guest_hash(const tex_t *t, uint64_t *out);
static int tex_window(const tex_t *t, uint64_t *lo, uint64_t *hi);
enum { GLAND_N = 1024, GLAND_MAX = 1 << 20, GLAND_BUDGET = 16 << 20, GLAND_LV = 16, GLAND_PG = 4096, GLAND_DEFER_MAX = 8 };
enum { GL_NONE = 0, GL_CAND, GL_STAGING, GL_READY, GL_LANDED };   // 项的状态；x->gl 镜像：GL_CAND 且没有作废块时 GPU 再写直接返回
struct gland_st {   // 持 g_rmu 读写
    uint64_t uid, seq, wsub;   // 存储身份；暂存序号（在途回调按它认）；最近一次 GPU 写的提交号 + 1（后写的先落）
    struct rp_tex *x;          // 不持引用：存储放掉时清空（tex_free → gland_forget）
    nvn_gpu_tex own;           // 存储放掉时还没暂存：接过来的宿主贴图，补暂存后放
    tex_t t; nvn_gpu_buf buf; uint64_t bytes; uint32_t nlv; uint64_t off[GLAND_LV], pitch[GLAND_LV];
    uint8_t st, want, again;   // 状态；want = 有人要读，提交末尾暂存；again = 暂存在途 / 做完未落时又被 GPU 写（照落这份，落完回到未落回）
    uint8_t asap;              // 有读者没等就先传了：暂存做完在完成回调里当场落（不然没有下一次上传来触发落回，读的那张一直是旧字节）
    uint64_t want_frame;       // 第一次有人要读（推迟上传）时的帧号：落回时算推迟了几帧
    uint64_t eager_next;       // 主动落回（nvk_gland_eager）：这一帧之前不再主动暂存这一项（每项限频）
    uint32_t npg; uint64_t *pg;   // 转为 GPU 写过（或上次落回）那一刻游戏内存这段按 4 KB 一块的哈希
    uint64_t *inv; uint32_t ninv;   // 按 4 KB 一块的「已作废」位图（与 pg 同一次分配）及作废块数：GPU 写之后被游戏显式写盖到的块，落回跳过；GPU 再写清零
};
static struct gland_st g_gst[GLAND_N];
static unsigned g_ngst; static uint64_t g_gst_seq;
static uint64_t g_gland_defer_hist[4];   // 落回时读的那张推迟了几帧：0 / 1 / 2 / ≥3（没推迟过的不计）
static uint64_t g_gland_takeover, g_gland_staged, g_gland_reuse, g_gland_done, g_gland_pg_land, g_gland_pg_kept, g_gland_wait;   // 读数：暂存次数、复用缓冲、落回次数、落 / 没落（CPU 改过）的块、推迟的上传
static uint64_t g_gland_pg_inv;   // 落回时因显式写作废跳过的块（和「CPU 改过留下」分开记）
// 弱链接[replay]：dm_guest_write_prepare
void dm_guest_write_prepare(void *addr, size_t len);
#pragma weak dm_guest_write_prepare
static int gland_on(void) { return nvn_plat_flag("nvk_tex_gpu_land", NVK_TEX_GPU_LAND_DEFAULT) != 0; }   // 只在新记一项时读，不缓存
// 主动落回（开关 nvk_gland_eager，缺省开）：真机上 GPU 渲染进贴图，结果就在游戏内存里，游戏 CPU 随时能直接读（不经任何上传）。
//   原来只在「有描述要从这段内存上传」时才暂存、落回，游戏 CPU 直接读这段时什么都不触发，读到的是 GPU 写之前的旧字节（多为 0）：
//   载入时由 GPU 渲染的草法线 / 高度图块，游戏之后在 CPU 侧读它们决定往哪儿铺草，读到 0 就不铺（同 Ryujinx 层 10-23「GPU 写过的
//   缓冲 / 贴图读时回写」那一类，直连不经过那套登记）。改成：记着的项（GPU 写过、未落回）提交末尾主动暂存，完成回调里当场落回，
//   每项最多每 GLAND_EAGER_FRAMES 帧主动一次（每帧都被 GPU 重写的项不至于每帧拷一遍）；读者要的照旧随叫随到。
enum { GLAND_EAGER_FRAMES = 30 };
static int gland_eager_on(void) { return nvn_plat_flag("nvk_gland_eager", 1) != 0; }   // 每次提交末尾读一次（平台开关读取自带缓存）
static uint64_t g_gland_eager;   // 主动暂存次数
static uint64_t gland_hash(const uint8_t *p, uint64_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    for (; n >= 8; p += 8, n -= 8) { uint64_t w; memcpy(&w, p, 8); h = (h ^ w) * 0xFF51AFD7ED558CCDull; h ^= h >> 32; }
    for (; n; p++, n--) { h = (h ^ *p) * 0xC4CEB9FE1A85EC53ull; h ^= h >> 29; }
    return h;
}
static void gland_pages(struct gland_st *s) {   // 游戏内存这段（整张都在池里，见 gland_note）每 4 KB 一块的哈希，就地重算
    for (uint32_t i = 0; i < s->npg; i++) { const uint64_t o = (uint64_t)i * GLAND_PG; s->pg[i] = gland_hash(s->t.mem + o, s->t.L.size - o < GLAND_PG ? s->t.L.size - o : GLAND_PG); }
}
static void gland_set(struct gland_st *s, uint8_t st) { s->st = st; if (s->x) s->x->gl = st == GL_CAND && !s->ninv ? GL_CAND : GL_STAGING; }   // 有作废块：GPU 再写要进 gland_note 清位图
static void gland_drop(unsigned i) {   // 持 g_rmu：丢第 i 项（暂存在途时 buf 归回调放，回调按序号认出已丢）
    struct gland_st *s = &g_gst[i];
    if (s->st != GL_STAGING && s->buf) nvn_gpu_buf_release(s->buf, NULL, NULL);
    if (s->own) nvn_gpu_tex_release(s->own);
    if (s->x) s->x->gl = GL_NONE;
    free(s->pg);
    g_gst[i] = g_gst[--g_ngst];
}
static struct gland_st *gland_of(const struct rp_tex *x) {   // 持 g_rmu
    for (unsigned i = 0; i < g_ngst; i++) if (g_gst[i].x == x) return &g_gst[i];
    return NULL;
}
static void gland_forget(struct rp_tex *x) {   // 持 g_rmu：存储要放了。还没暂存的接过宿主贴图、记「要暂存」（内容仍是这段内存的 GPU 字节）
    if (!x->gl) return;
    struct gland_st *s = gland_of(x);
    if (!s) return;
    s->x = NULL; x->gl = GL_NONE;
    if (s->st == GL_CAND && x->g) { s->own = x->g; x->g = NULL; s->want = 1; g_gland_takeover++; }
    else if (s->st == GL_CAND) gland_drop((unsigned)(s - g_gst));   // 没有宿主贴图可接：内容没了，这一项当场丢
}
static void gland_drop_pool(const void *pool) {   // 持 g_rmu：池 Finalize，那段内存不再属于游戏，项一并丢
    for (unsigned i = 0; i < g_ngst;) { if ((const void *)g_gst[i].t.pool == pool) gland_drop(i); else i++; }
}
static void gland_note(const tex_t *t, struct rp_tex *x, int fresh) {   // 持 g_rmu 调；x 被 GPU 写了。fresh = 刚转为 GPU 写过
    if (x->gl == GL_CAND && !fresh) return;   // 平时：已记着「GPU 写过、未落回」，什么都不做
    struct gland_st *s = x->gl ? gland_of(x) : NULL;
    if (s) {   // 暂存过 / 落过的又被 GPU 写：内容变了
        s->t = *t; s->wsub = rp_sub_serial() + 1;
        gland_pages(s);   // GPU 这次写在此刻游戏内存之后：按此刻的字节记（之后的 CPU 改动才算 CPU 的）；每轮落回一次，不是每帧
        memset(s->inv, 0, (size_t)(s->npg + 63) / 64 * sizeof *s->inv); s->ninv = 0;   // GPU 写在之前的显式写之后：存储里是新内容（显式写过的已按游戏内存重传），作废不再适用（在途 / 做完未落的那份也不再挡，取舍同下一行）
        if (s->st == GL_STAGING || s->st == GL_READY) { s->again = 1; return; }   // 在途 / 做完未落的照常落（旧内容总比 0 好，不让读的那张一直等），落完再回到未落回
        s->want = 0; gland_set(s, GL_CAND); return;   // 落过的：回到「未落回」（缓冲留着复用）
    }
    if (!x->ever_uploaded || !gland_on() || !t->mem || !t->pool || t->off < 0 || t->has_layout || t->d.samples > 1 ||
        t->d.target != NVN_TEXTURE_TARGET_2D || t->L.layers > 1 || !t->L.size || t->L.size > GLAND_MAX || (t->d.levels ? t->d.levels : 1) > GLAND_LV ||
        (t->pool->flags & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) ||
        (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE)) ||
        (uint64_t)t->off > (uint64_t)t->pool->size || t->L.size > (uint64_t)t->pool->size - (uint64_t)t->off) return;
    nvn_fmt_info fi; int bw = 0, bh = 0;
    if (!nvn_fmt_info_of((uint32_t)t->d.format, &fi) || nvn_fmt_bpb(t->d.format, &bw, &bh) <= 0 || bw != 1 || bh != 1 || fi.depth || fi.stencil || fi.expand ||
        !(nvn_gpu_format_caps((uint32_t)t->d.format) & NVN_GPU_FMT_READBACK)) return;
    if (g_ngst == GLAND_N) {   // 满了：先丢落过的里最旧的，没有就丢最旧的
        unsigned old = GLAND_N;
        for (unsigned i = 0; i < g_ngst; i++) if (g_gst[i].st == GL_LANDED && (old == GLAND_N || g_gst[i].wsub < g_gst[old].wsub)) old = i;
        if (old == GLAND_N) { old = 0; for (unsigned i = 1; i < g_ngst; i++) if (g_gst[i].wsub < g_gst[old].wsub) old = i; }
        gland_drop(old);
    }
    s = &g_gst[g_ngst];
    memset(s, 0, sizeof *s);
    s->npg = (uint32_t)((t->L.size + GLAND_PG - 1) / GLAND_PG);
    const size_t ninvw = (size_t)(s->npg + 63) / 64;
    if (!(s->pg = malloc(((size_t)s->npg + ninvw) * sizeof *s->pg))) return;
    s->inv = s->pg + s->npg; memset(s->inv, 0, ninvw * sizeof *s->inv);
    g_ngst++;
    s->uid = x->uid; s->x = x; s->t = *t; s->wsub = rp_sub_serial() + 1; s->nlv = t->d.levels ? t->d.levels : 1;
    int pb = 1, ph = 1; const int bpb = nvn_fmt_bpb(t->d.format, &pb, &ph);
    for (uint32_t lv = 0; lv < s->nlv; lv++) {
        const uint32_t w = t->d.width >> lv ? t->d.width >> lv : 1, hh = t->d.height >> lv ? t->d.height >> lv : 1;
        s->off[lv] = s->bytes; s->pitch[lv] = (uint64_t)w * (uint32_t)bpb; s->bytes = (s->bytes + s->pitch[lv] * hh + 15) & ~(uint64_t)15;   // 每级起点 16 字节对齐：后端拷贝要偏移 4 字节对齐且是每像素字节数的倍数（紧排时 260×260 RG8 第 3 级落在 177450，整次提交失败）
    }
    gland_pages(s);
    gland_set(s, GL_CAND);
}
static void gland_land(struct gland_st *s);
struct gland_job { uint64_t uid, seq; nvn_gpu_buf buf; };
// 持 g_rmu：落回改了 [mem, mem + size) 的游戏内存。整池数组快照（rp_pool_table，增量模式）命中时不逐槽解析，读这段的 CPU 贴图不会自己核对脏页：
//   同 mark_cpu 按实际图像唤醒覆盖它们的槽，下次取表走原有上传流程（落回前已经 dm_guest_write_prepare 记脏，核对会判脏重传）
static void gland_wake(const struct gland_st *s) {
    g_sample_content++;
    if (g_pool_delta_on != 1) return;
    const uintptr_t a = (uintptr_t)s->t.mem, e = a + s->t.L.size;
    for (uint32_t i = 0; i < g_by_serial.cap; i++) {
        const struct rp_tex *y = nvn_hm_val_at(&g_by_serial, i);
        if (y && y->cpu && y->g && y->mem && (uintptr_t)y->mem < e && (uintptr_t)y->mem + y->size > a) pool_image_wake_locked(y->g);
    }
}
static void gland_ready(void *arg, int ok) {   // 完成线程：暂存拷贝所在的提交做完了
    struct gland_job *j = arg; nvn_gpu_buf free_buf = j->buf;
    pthread_mutex_lock(&g_rmu);
    for (unsigned i = 0; i < g_ngst; i++) {
        if (g_gst[i].uid != j->uid || g_gst[i].seq != j->seq || g_gst[i].st != GL_STAGING) continue;
        if (ok) { gland_set(&g_gst[i], GL_READY); free_buf = NULL; if (g_gst[i].asap) { g_gst[i].asap = 0; gland_land(&g_gst[i]); } }   // buf 归本项；没等的读者：当场落，落回记脏，它下次照常重传
        else { g_gst[i].buf = NULL; g_gst[i].want = 1; gland_set(&g_gst[i], GL_CAND); }   // 拷贝没做成：下次提交末尾再暂存（放掉的存储已没了宿主贴图则丢）
        if (!ok && !g_gst[i].x && !g_gst[i].own) {   // 放掉的存储暂存没做成：内容没了，具名记一笔
            char b_[160]; snprintf(b_, sizeof b_, "【黄】GPU 写贴图暂存没做成、存储已放掉：序号 %llu 的 GPU 内容落不回游戏内存", (unsigned long long)g_gst[i].t.serial);
            nvn_plat_log(NVN_PLAT_LOG_WARN, "tex", b_); gland_drop(i); }
        break;
    }
    pthread_mutex_unlock(&g_rmu);
    if (free_buf) nvn_gpu_buf_release(free_buf, NULL, NULL);   // 已作废 / 已丢 / 没做成
    free(j);
}
uint64_t rp_tex_gland_count(void) { return g_gland_done; }
uint64_t rp_tex_gland_staged(void) { return g_gland_staged; }
uint64_t rp_tex_gland_eager(void) { return g_gland_eager; }
uint64_t rp_tex_gland_reuse(void) { return g_gland_reuse; }
uint64_t rp_tex_gland_takeover(void) { return g_gland_takeover; }
uint64_t rp_tex_gland_inv(void) { return g_gland_pg_inv; }
// 持 g_rmu：游戏显式写了 t 那段内存（mark_cpu 的 inferred = 0：打包数据初始化、WriteTexels、视频解码导出，都是真写了字节）。
//   与这段重叠、还有待落回内容的项（未落回 / 暂存在途 / 做完未落），把这次写盖到的 4 KB 块记「已作废」：落回跳过，留游戏写的字节。
//   块只要和这次写有重叠就整块作废（同「CPU 改过」按块留 CPU 字节的粒度）。一项全部块都作废：没有要落的了，整项移除（在途暂存的缓冲由回调按序号认出已丢、自己放）
static void gland_explicit(const tex_t *t) {
    if (!g_ngst || !t->mem) return;
    uint64_t lo = 0, hi = 0; tex_window(t, &lo, &hi);
    const uintptr_t a = (uintptr_t)t->mem + lo, e = (uintptr_t)t->mem + hi;
    for (unsigned i = 0; i < g_ngst;) {
        struct gland_st *s = &g_gst[i];
        const uintptr_t sa = (uintptr_t)s->t.mem, se = sa + s->t.L.size;
        if (s->st == GL_LANDED || se <= a || sa >= e) { i++; continue; }   // 落过的没有待落回内容
        const uint32_t b0 = (uint32_t)((a > sa ? a - sa : 0) / GLAND_PG), b1 = (uint32_t)(((e < se ? e : se) - sa + GLAND_PG - 1) / GLAND_PG);
        for (uint32_t k = b0; k < b1; k++)
            if (!(s->inv[k >> 6] & 1ull << (k & 63))) { s->inv[k >> 6] |= 1ull << (k & 63); s->ninv++; }
        if (s->ninv == s->npg) { gland_drop(i); continue; }
        gland_set(s, s->st); i++;   // 镜像随作废块更新
    }
}
static int gland_newer(const struct gland_st *s, uintptr_t a, uintptr_t e) {   // 持 g_rmu：[a, e) 有比 s 后被 GPU 写的另一项盖着（落没落都归它）
    for (unsigned i = 0; i < g_ngst; i++) {
        const struct gland_st *o = &g_gst[i];
        if (o == s || o->wsub < s->wsub || (o->wsub == s->wsub && o->uid < s->uid)) continue;
        const uintptr_t oa = (uintptr_t)o->t.mem, oe = oa + o->t.L.size;
        if (oa < e && oe > a) return 1;
    }
    return 0;
}
static void gland_land(struct gland_st *s) {   // 持 g_rmu：把做完的暂存按块线性排布写回游戏内存，只写 CPU 没改过的块
    const uint8_t *src = s->buf ? nvn_gpu_buf_cpu(s->buf) : NULL;
    uint8_t *img = src ? malloc((size_t)s->t.L.size) : NULL;
    gland_set(s, s->again ? GL_CAND : GL_LANDED); s->again = 0;   // 暂存后又被 GPU 写过：这份落完，存储里还有更新的，回到未落回
    if (!img) return;
    struct timespec t0_, t1_; clock_gettime(CLOCK_MONOTONIC, &t0_);
    memcpy(img, s->t.mem, (size_t)s->t.L.size);   // 先拿游戏内存现有字节打底：排布不覆盖的空隙保持原样
    for (uint32_t lv = 0; lv < s->nlv; lv++) nvn_swizzle(&s->t.d, lv, 0, src + s->off[lv], (size_t)s->pitch[lv], img);
    uint32_t wrote = 0, kept = 0, newer = 0, invd = 0;
    const uint64_t dfr = s->want_frame ? rp_frame() + 1 - s->want_frame : 0; const int dfk = s->want_frame ? 1 : 0;
    if (dfk) g_gland_defer_hist[dfr < 3 ? dfr : 3]++;
    s->want_frame = 0;
    for (uint32_t i = 0; i < s->npg; i++) {
        const uint64_t o = (uint64_t)i * GLAND_PG, n = s->t.L.size - o < GLAND_PG ? s->t.L.size - o : GLAND_PG;
        if (s->inv[i >> 6] & 1ull << (i & 63)) { invd++; continue; }   // GPU 写之后游戏显式写过这块（gland_explicit）：它的字节更新
        if (gland_newer(s, (uintptr_t)s->t.mem + o, (uintptr_t)s->t.mem + o + n)) { newer++; continue; }   // 这块后来又被别的存储 GPU 写过：归它
        if (gland_hash(s->t.mem + o, n) != s->pg[i]) { kept++; continue; }   // CPU 在 GPU 写之后改过这块：它的字节更新
        if (!memcmp(s->t.mem + o, img + o, (size_t)n)) continue;
        if (dm_guest_write_prepare) dm_guest_write_prepare(s->t.mem + o, (size_t)n);   // 解保护、记脏：读这段内存的其他描述据此重传
        memcpy(s->t.mem + o, img + o, (size_t)n); wrote++;
    }
    free(img);
    gland_pages(s);   // 这些字节现在是 GPU 的：再被 GPU 写、又有人读时，按此刻比 CPU 改没改
    clock_gettime(CLOCK_MONOTONIC, &t1_);
    g_gland_pg_land += wrote; g_gland_pg_kept += kept; g_gland_pg_inv += invd;
    if (wrote) gland_wake(s);   // 这段游戏内存变了：同 mark_cpu，整池缓存里读这段的 CPU 贴图下次取表重新核对、重传
    if (s->x && s->x->gpu_written) s->x->gw_ok = (uint8_t)guest_hash(&s->t, &s->x->gw_hash);   // 之后的推断写按新字节比（mark_cpu）
    const uint64_t k_ = ++g_gland_done;
    if (k_ <= 64 || !(k_ & (k_ - 1))) {   // 前 64 次逐条，之后 2 的幂次：落回时刻（帧号）与耗时，和帧时对得上
        char b_[480]; snprintf(b_, sizeof b_, "GPU 写贴图按需落回游戏内存 第 %llu 次：帧 %llu 序号 %llu %ux%u 级 %u 格式 %#x，写 %u 块、CPU 改过留 %u 块、显式写作废 %u 块、后写的盖着 %u 块，交织 %.2f 毫秒，读的推迟了 %lld 帧（暂存累计 %llu 次、推迟上传累计 %llu 次；推迟帧数分布 0/1/2/≥3 = %llu/%llu/%llu/%llu）",
            (unsigned long long)k_, (unsigned long long)rp_frame(), (unsigned long long)s->t.serial, s->t.d.width, s->t.d.height, s->nlv, (unsigned)s->t.d.format,
            wrote, kept, invd, newer, (double)((t1_.tv_sec - t0_.tv_sec) * 1000000000ll + (t1_.tv_nsec - t0_.tv_nsec)) / 1e6,
            dfk ? (long long)dfr : -1LL, (unsigned long long)g_gland_staged, (unsigned long long)g_gland_wait,
            (unsigned long long)g_gland_defer_hist[0], (unsigned long long)g_gland_defer_hist[1], (unsigned long long)g_gland_defer_hist[2], (unsigned long long)g_gland_defer_hist[3]);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "tex", b_); }
}
// may_wait：这张连续推迟还没到上限：没暂存好的项让它等（-2，一份也不落）。到了上限不等：做完的照落、没暂存 / 在途的记「做完就落」
//   （完成回调里当场落回、记脏，它下次照常重传），照游戏内存现有字节传。写入者每帧重写也不会一直等：在途 / 做完未落时又被写不作废，每轮都落一份
//   重叠项就是读的这份存储（游戏同址重新登记、显式写过它）：一律等——先传就用游戏内存的旧字节盖掉了存储里的 GPU 内容，之后暂存拷到的也是旧的
static int gland_pull(const tex_t *t, const struct rp_tex *x, int may_wait) {   // 持 g_rmu；t 要从游戏内存上传：先落与它那段重叠的项，按后写先落
    if (!g_ngst || !t->mem) return 0;
    uint64_t lo = 0, hi = 0; tex_window(t, &lo, &hi);
    const uintptr_t a = (uintptr_t)t->mem + lo, e = (uintptr_t)t->mem + hi;
    unsigned idx[GLAND_N], n = 0; int wait = 0;
    for (unsigned i = 0; i < g_ngst; i++) {
        struct gland_st *s = &g_gst[i];
        const uintptr_t sa = (uintptr_t)s->t.mem, se = sa + s->t.L.size;
        if (se <= a || sa >= e || s->st == GL_LANDED) continue;
        const int w_ = may_wait || s->x == x;
        if (s->st == GL_CAND) { if (!s->want && !s->want_frame && w_) s->want_frame = rp_frame() + 1; s->want = 1; wait |= w_; if (!w_) s->asap = 1; }   // 提交末尾暂存（这次提交里的 GPU 写都录完之后）
        else if (s->st == GL_STAGING) { wait |= w_; if (!w_) s->asap = 1; }
        else idx[n++] = i;
    }
    if (wait) { g_gland_wait++; return -2; }
    for (unsigned k = 0; k < n; k++) {   // 后写的先落：先落的改了游戏内存，更早那份在这些块上归后写的（同真机：后写的赢）
        unsigned best = k; for (unsigned m = k + 1; m < n; m++) if (g_gst[idx[m]].wsub > g_gst[idx[best]].wsub) best = m;
        const unsigned tmp_ = idx[k]; idx[k] = idx[best]; idx[best] = tmp_;
        gland_land(&g_gst[idx[k]]);
    }
    return 0;
}
// 同步落回（tex_resolve：从没传过的存储被推迟时调）。推迟会让首用这张贴图的通道 / 绘制在落回之前整个丢掉（真机：首用即颜色附件的
//   立方体开通道失败 6 次、紧接着整笔不画）；真机上 GPU 写完游戏内存里就是那些字节，读的人不用等。与 t 重叠、还没落回的项，
//   GPU 写都在之前的提交里时（本次提交里的写在本段，前置段先于本段执行，拷不到它），把暂存拷贝录进前置段、先交，放锁等它做完，
//   再加锁标成做完；返回 1 = 调用方从头重取（gland_pull 落回、再按游戏内存上传）。做不到（有本次提交里的写、存储没了、建缓冲失败、
//   交 / 等失败）返回 0，照旧推迟。持 g_rmu 进出；中间放锁：栅栏算做完要等前面各段的完成回调跑完，它们也拿 g_rmu。
static uint64_t g_gland_sync, g_gland_sync_fail;   // 读数：同步落回成功 / 做不到（照旧推迟）的次数
// 宿主用例的替身钩子（弱符号，生产里没有实现）：同步落回等围栏时放开了 g_rmu。用例在这里让「别的线程」改登记 / 销毁贴图，
//   验证放锁之后的调用方会重核它在锁内拷出的东西（rp_view_by_id 重核登记）。
void rp_test_rmu_dropped(void) __attribute__((weak));
static int gland_sync(const tex_t *t) {
    if (!g_ngst || !t->mem) return 0;
    uint64_t lo = 0, hi = 0; tex_window(t, &lo, &hi);
    const uintptr_t a = (uintptr_t)t->mem + lo, e = (uintptr_t)t->mem + hi;
    const uint64_t cur = rp_sub_serial();
    unsigned idx[GLAND_N], n = 0, any = 0;
    for (unsigned i = 0; i < g_ngst; i++) {
        struct gland_st *s = &g_gst[i];
        const uintptr_t sa = (uintptr_t)s->t.mem, se = sa + s->t.L.size;
        if (se <= a || sa >= e || s->st == GL_LANDED || s->st == GL_READY) continue;
        if (s->wsub > cur) { g_gland_sync_fail++; return 0; }   // 本次提交里写的
        any = 1;
        if (s->st == GL_CAND) { if (!(s->x ? s->x->g : s->own)) { g_gland_sync_fail++; return 0; } idx[n++] = i; }   // GL_STAGING：拷贝在之前的提交里，等完就做完
    }
    if (!any) return 0;
    nvn_gpu_cmd pc = rp_pre_cmd();
    if (!pc) { g_gland_sync_fail++; return 0; }
    for (unsigned k = 0; k < n; k++) {   // 先把缓冲都备好：录了一半再失败会留下没有回调认领的「暂存中」项
        struct gland_st *s = &g_gst[idx[k]]; nvn_gpu_err err = {0};
        if (s->buf) g_gland_reuse++;
        else if (!nvn_gpu_ok(nvn_gpu_buf_create(s->bytes, NVN_GPU_MEM_SHARED, NULL, &s->buf, &err)) || !s->buf) { s->buf = NULL; g_gland_sync_fail++; return 0; }
    }
    uint64_t uid[GLAND_N], seq[GLAND_N]; unsigned m = 0;
    for (unsigned i = 0; i < g_ngst; i++) {   // 等完要认领的：这次录的和之前在途的
        struct gland_st *s = &g_gst[i];
        const uintptr_t sa = (uintptr_t)s->t.mem, se = sa + s->t.L.size;
        if (se <= a || sa >= e || (s->st != GL_CAND && s->st != GL_STAGING)) continue;
        if (s->st == GL_CAND) {
            nvn_gpu_tex g = s->x ? s->x->g : s->own;
            for (uint32_t lv = 0; lv < s->nlv; lv++) {
                const uint32_t w = s->t.d.width >> lv ? s->t.d.width >> lv : 1, hh = s->t.d.height >> lv ? s->t.d.height >> lv : 1;
                NVNcopyRegion r = {0, 0, 0, (int32_t)w, (int32_t)hh, 1};
                nvn_gpu_copy_tex_buf(pc, g, lv, 0, &r, s->buf, s->off[lv], s->pitch[lv], s->pitch[lv] * hh);
            }
            s->seq = ++g_gst_seq; s->want = 0; gland_set(s, GL_STAGING);   // 接管的宿主贴图（own）等做完再放：做不到要退回「未落回」，提交末尾还得从它拷
            uid[m] = s->uid; seq[m++] = s->seq;
        }
    }
    const uint64_t f = rp_pre_flush();
    int ok = 0; struct timespec w0_, w1_; clock_gettime(CLOCK_MONOTONIC, &w0_);
    if (f) {
        pthread_mutex_unlock(&g_rmu);
        if (rp_test_rmu_dropped) rp_test_rmu_dropped();
        ok = nvn_gpu_ok(nvn_gpu_fence_wait(f, 2000000000ull, NULL));
        pthread_mutex_lock(&g_rmu);
    }
    clock_gettime(CLOCK_MONOTONIC, &w1_);
    {   // 每次同步落回的等待时长（前 64 次逐条，之后 2 的幂次）：走动中触发多少、每次加多长帧，靠这行量
        const double ms_ = (double)((w1_.tv_sec - w0_.tv_sec) * 1000000000ll + (w1_.tv_nsec - w0_.tv_nsec)) / 1e6;
        const uint64_t k_ = g_gland_sync + g_gland_sync_fail + 1;
        if (k_ <= 64 || !(k_ & (k_ - 1))) {
            char b_[260]; snprintf(b_, sizeof b_, "GPU 写贴图同步落回 第 %llu 次：帧 %llu 读的序号 %llu，录暂存 %u 项，等 %.2f 毫秒，%s（累计成功 %llu、做不到 %llu）",
                (unsigned long long)k_, (unsigned long long)rp_frame(), (unsigned long long)t->serial, m, ms_, ok ? "做完" : f ? "等超时 / 失败，照旧推迟" : "前置段交不出去，照旧推迟",
                (unsigned long long)(g_gland_sync + (ok ? 1 : 0)), (unsigned long long)(g_gland_sync_fail + (ok ? 0 : 1)));
            nvn_plat_log(ok ? NVN_PLAT_LOG_INFO : NVN_PLAT_LOG_WARN, "tex", b_); }
    }
    for (unsigned k = 0; k < m; k++) for (unsigned i = 0; i < g_ngst; i++) {   // 放锁期间项可能被挪动 / 丢掉：按身份和暂存序号认
        struct gland_st *s = &g_gst[i];
        if (s->uid != uid[k] || s->seq != seq[k] || s->st != GL_STAGING) continue;
        if (ok) { gland_set(s, GL_READY); g_gland_staged++; if (s->own) { nvn_gpu_tex_release(s->own); s->own = NULL; } }
        else { s->want = 1; gland_set(s, GL_CAND); }   // 交了没等到：退回，提交末尾照常暂存（缓冲留着复用）
        break;
    }
    if (ok) g_gland_sync++; else g_gland_sync_fail++;
    return ok;
}
uint64_t rp_tex_gland_sync(uint64_t *fail) { if (fail) *fail = g_gland_sync_fail; return g_gland_sync; }
void rp_tex_gland_flush(nvn_gpu_cmd c) {   // 提交末尾（rp_exec.c sub_commit_body，在 rp_tex_flush_linear_writes 之后）：有人要读的项（及主动落回到期的项）各级拷进暂存缓冲（这次提交里的 GPU 写都录在前面）
    if (!c) return;
    pthread_mutex_lock(&g_rmu);
    uint64_t budget = 0; const int eager_on = g_ngst && gland_eager_on(); const uint64_t frame = rp_frame();
    for (unsigned i = 0; i < g_ngst;) {
        struct gland_st *s = &g_gst[i];
        nvn_gpu_tex g = s->x ? s->x->g : s->own;
        const int eager = eager_on && !s->want && s->st == GL_CAND && frame >= s->eager_next;
        if ((!s->want && !eager) || s->st != GL_CAND) { i++; continue; }
        if (!g) { gland_drop(i); continue; }
        if (budget + s->bytes > GLAND_BUDGET) break;   // 剩下的下次提交末尾再暂存（读的那张照旧推迟）
        struct gland_job *j = calloc(1, sizeof *j);
        nvn_gpu_err err = {0};
        if (s->buf) g_gland_reuse++;   // 上一份暂存的缓冲（同存储同大小）接着用
        if (!j || (!s->buf && (!nvn_gpu_ok(nvn_gpu_buf_create(s->bytes, NVN_GPU_MEM_SHARED, NULL, &s->buf, &err)) || !s->buf))) { free(j); s->buf = NULL; i++; continue; }
        for (uint32_t lv = 0; lv < s->nlv; lv++) {
            const uint32_t w = s->t.d.width >> lv ? s->t.d.width >> lv : 1, hh = s->t.d.height >> lv ? s->t.d.height >> lv : 1;
            NVNcopyRegion r = {0, 0, 0, (int32_t)w, (int32_t)hh, 1};
            nvn_gpu_copy_tex_buf(c, g, lv, 0, &r, s->buf, s->off[lv], s->pitch[lv], s->pitch[lv] * hh);
        }
        j->uid = s->uid; j->seq = s->seq = ++g_gst_seq; j->buf = s->buf;
        if (!rp_sub_defer(gland_ready, j)) { free(j); i++; continue; }   // 没有在录的提交：缓冲留在项上，下次再录
        if (eager) { s->asap = 1; s->eager_next = frame + GLAND_EAGER_FRAMES; g_gland_eager++; }   // 没人等：做完在完成回调里当场落
        s->want = 0; gland_set(s, GL_STAGING); budget += s->bytes;
        if (s->own) { nvn_gpu_tex_release(s->own); s->own = NULL; }   // 放掉的存储：拷贝录完就放（后端等用完）
        const uint64_t k_ = ++g_gland_staged;
        if (k_ <= 16 || !(k_ & (k_ - 1))) {   // 暂存次数（只在有人要读时）：前 16 次逐条，之后 2 的幂次
            char b_[260]; snprintf(b_, sizeof b_, "GPU 写贴图暂存 第 %llu 次：帧 %llu 序号 %llu %ux%u 级 %u，%llu 字节；记着 %u 项；复用缓冲累计 %llu 次；其中主动 %llu 次",
                (unsigned long long)k_, (unsigned long long)rp_frame(), (unsigned long long)s->t.serial, s->t.d.width, s->t.d.height, s->nlv,
                (unsigned long long)s->bytes, g_ngst, (unsigned long long)g_gland_reuse, (unsigned long long)g_gland_eager);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "tex", b_); }
        i++;
    }
    pthread_mutex_unlock(&g_rmu);
}

// 呈现线程每帧读取；不让记录长帧的线程等资源上传锁。
static _Atomic uint64_t g_first_uploads, g_reuploads;
void nvn_be_pkg_stats(uint64_t *uploads, uint64_t *reuploads) {
    if (uploads) *uploads = atomic_load_explicit(&g_first_uploads, memory_order_relaxed);
    if (reuploads) *reuploads = atomic_load_explicit(&g_reuploads, memory_order_relaxed);
}
// 长帧行「上传 MB / 毫秒」：贴图内容交给后端的字节（进程累计）与提交线程花在贴图上传上的墙钟（读取清零）
static _Atomic uint64_t g_up_bytes, g_up_ns;
uint64_t nvn_be_upload_bytes(void) { return atomic_load_explicit(&g_up_bytes, memory_order_relaxed); }
uint64_t nvn_be_upload_ns_take(void) { return atomic_exchange_explicit(&g_up_ns, 0, memory_order_relaxed); }
static void up_bytes_add(size_t n) { atomic_fetch_add_explicit(&g_up_bytes, n, memory_order_relaxed); }
static void up_ns_add(uint64_t ns) { atomic_fetch_add_explicit(&g_up_ns, ns, memory_order_relaxed); }
static void note_tex_upload(struct rp_tex *x) {
    atomic_fetch_add_explicit(x->ever_uploaded ? &g_reuploads : &g_first_uploads, 1, memory_order_relaxed);
    x->ever_uploaded = 1;
}

static void tex_bytes_drop(struct rp_tex *x);
static int tex_window(const tex_t *t, uint64_t *lo, uint64_t *hi);
const uint8_t *rp_tex_src(const tex_t *t, uint8_t **part);

// 诊断只比较完整、被写跟踪保护的快照；未知不能计作相同。原始布局含 padding，变化不等同于可见像素变化。
enum { TEXDIAG_ONE_MAX = 8 * 1024 * 1024, TEXDIAG_TOTAL_MAX = 64 * 1024 * 1024 };
static int g_texdiag_on = -1;
static uint64_t g_texdiag_live;
static uint64_t g_texdiag_events, g_texdiag_first, g_texdiag_same, g_texdiag_changed, g_texdiag_initial, g_texdiag_unknown;
typedef struct { uint8_t *copy; const void *span; uint64_t stamp, map, bytes, wlo, whi; const char *unknown; } texdiag_sample;
static void texdiag_drop(struct rp_tex *x) {
    if (x->diag_prev) { g_texdiag_live -= x->diag_bytes; free(x->diag_prev); }
    x->diag_prev = NULL; x->diag_bytes = 0;
}
static int texdiag_armed(const void *span, const uint8_t *mem, uint64_t bytes) {
    size_t page = nvn_dirty_page_size(); uintptr_t p = (uintptr_t)mem, end;
    if (!span || !page || !bytes || bytes > UINTPTR_MAX - p) return 0;
    end = p + (uintptr_t)bytes;
    while (p < end) {
        if (!nvn_dirty_page_armed(span, (const void *)p)) return 0;
        uintptr_t step = page - p % page; if (step >= end - p) break; p += step;
    }
    return 1;
}
static int texdiag_stable(const texdiag_sample *s, const tex_t *t) {
    return s->span && !nvn_dirty_tracking_unreliable() && s->map == nvn_dirty_mapping_generation() &&
           !nvn_dirty_since(t->mem + s->wlo, (size_t)(s->whi - s->wlo), s->stamp) && texdiag_armed(s->span, t->mem + s->wlo, s->whi - s->wlo);
}
static texdiag_sample texdiag_begin(const tex_t *t) {
    texdiag_sample s = {0}; s.bytes = t->L.size; tex_window(t, &s.wlo, &s.whi);   // 跟踪与挂起查询只罩池内窗口（同上传）
    if (rp_buf_gpu_pending((uint64_t)(uintptr_t)(t->mem + s.wlo), s.whi - s.wlo)) { s.unknown = "unknown_gpu_pending"; return s; }
    if (!s.bytes || s.bytes > TEXDIAG_ONE_MAX || s.bytes > TEXDIAG_TOTAL_MAX - g_texdiag_live) { s.unknown = "unknown_limit"; return s; }
    s.map = nvn_dirty_mapping_generation(); nvn_dirty_protect(t->mem + s.wlo, (size_t)(s.whi - s.wlo));
    s.stamp = nvn_dirty_now(); s.span = nvn_dirty_span(t->mem + s.wlo, (size_t)(s.whi - s.wlo));
    if (!s.span || nvn_dirty_tracking_unreliable()) { s.unknown = "unknown_untracked"; return s; }   // 空窗口（wlo==whi，全在池外）同样算未跟踪：没有可保护的页，不谎称内容稳定——上传侧此时拿的是全 0 源，两口径是故意不同
    if (!texdiag_stable(&s, t)) { s.unknown = "unknown_race"; return s; }
    uint8_t *part = NULL; const uint8_t *src = rp_tex_src(t, &part);   // 快照按上传的同一份源：池内实读、池外为 0
    if (!src) { s.unknown = "unknown_alloc"; return s; }
    s.copy = part ? part : malloc((size_t)s.bytes);
    if (!s.copy) { free(part); s.unknown = "unknown_alloc"; return s; }
    if (!part) memcpy(s.copy, src, (size_t)s.bytes);
    g_texdiag_live += s.bytes;
    return s;
}
static void texdiag_end(texdiag_sample *s, const tex_t *t, struct rp_tex *x, int first, const char *trigger, int success) {
    const char *state = s->unknown;
    if (!success) state = "unknown_upload";
    else if (!state && rp_buf_gpu_pending((uint64_t)(uintptr_t)(t->mem + s->wlo), s->whi - s->wlo)) state = "unknown_gpu_pending";
    else if (!state && !texdiag_stable(s, t)) state = "unknown_race";
    if (!state) {
        if (!x->diag_prev) { state = "initial"; x->diag_version++; }
        else if (x->diag_bytes == s->bytes && !memcmp(x->diag_prev, s->copy, (size_t)s->bytes)) state = "same";
        else { state = "changed"; x->diag_version++; }
        texdiag_drop(x); x->diag_prev = s->copy; x->diag_bytes = s->bytes; s->copy = NULL;
    } else texdiag_drop(x);
    if (s->copy) { g_texdiag_live -= s->bytes; free(s->copy); }
    g_texdiag_events++; g_texdiag_first += !!first;
    if (!strcmp(state, "same")) g_texdiag_same++; else if (!strcmp(state, "changed")) g_texdiag_changed++;
    else if (!strcmp(state, "initial")) g_texdiag_initial++; else g_texdiag_unknown++;
    char line[256]; snprintf(line, sizeof line, "seq=%llu resource=%llu kind=%s state=%s trigger=%s version=%llu raw_bytes=%llu",
        (unsigned long long)g_texdiag_events, (unsigned long long)x->uid, first ? "first" : "repeat", state, trigger,
        (unsigned long long)x->diag_version, (unsigned long long)s->bytes);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "tex-reupload", line);
}

// 声明类型的零贴图与默认视图：会话内共用，不参与视图环淘汰。
static struct { nvn_gpu_tex tex; nvn_gpu_view view; } g_zero[NVN_TEXTURE_TARGET_BUFFER + 1][4];
static int g_zero_cube_logged;
// 声明与实际目标不符的组合（声明目标、实际目标、宽×高×深）：每种首次打一行，最多记 16 种（#1810）；持 g_rmu；换局清零。
static struct { int want, have; uint32_t w, h, d; } g_mm_seen[16]; static int g_mm_n;
static _Thread_local struct { int stage, slot; uint8_t key[8]; } g_decl_at = {-1, -1, {0}};
void rp_decl_where(int stage, int slot, const uint8_t key[8]) {
    g_decl_at.stage = stage; g_decl_at.slot = slot;
    if (key) memcpy(g_decl_at.key, key, 8); else memset(g_decl_at.key, 0, 8);
}
static int mismatch_pair_new(int want, int have, const tex_t *t) {
    int fresh = 0;
    pthread_mutex_lock(&g_rmu);
    int found = 0;
    for (int i = 0; i < g_mm_n && !found; i++)
        found = g_mm_seen[i].want == want && g_mm_seen[i].have == have && g_mm_seen[i].w == t->d.width && g_mm_seen[i].h == t->d.height && g_mm_seen[i].d == t->d.depth;
    if (!found && g_mm_n < 16) {
        g_mm_seen[g_mm_n].want = want; g_mm_seen[g_mm_n].have = have;
        g_mm_seen[g_mm_n].w = t->d.width; g_mm_seen[g_mm_n].h = t->d.height; g_mm_seen[g_mm_n].d = t->d.depth;
        g_mm_n++; fresh = 1;
    }
    pthread_mutex_unlock(&g_rmu);
    return fresh;
}

// 显存账的持有者普查（后端 backend_vulkan.c ma_holders_report_locked）：每个后端视图记下是核心哪个调用点建的。
// 后端在 nvn_gpu_view_create 里回调 nvn_be_view_tag 取当前线程的标记（弱符号，没链进来的后端不受影响）。
enum { VTAG_OTHER = 0, VTAG_TREG, VTAG_VF, VTAG_VF_ATT, VTAG_PIN_TMP, VTAG_PRESENT, VTAG_ZERO };
// 第 3 位（VTAG_POOL_BUILD）= 建于整池数组快照建表期间（rp_pool_table 逐项取视图时）：那时建出的存储 / 视图会被池快照整张拿着。
enum { VTAG_POOL_BUILD = 8 };
static _Thread_local int g_vtag, g_in_pool_build;
static uint64_t g_pool_tex_made;   // 建池快照逐项取视图时新建的存储份数（含给已 Finalize 的旧序号重建的；持 g_rmu 加）
int nvn_be_view_tag(void) { return g_vtag; }
static nvn_gpu_rc view_make(int tag, nvn_gpu_tex g, const view_t *v, nvn_gpu_view *out, nvn_gpu_err *err) {
    g_vtag = tag | (g_in_pool_build ? VTAG_POOL_BUILD : 0); nvn_gpu_rc r = nvn_gpu_view_create(g, v, out, err); g_vtag = VTAG_OTHER; return r;
}

// ---------- 登记 ----------
static void treg_drop_view(treg_t *r) {
    if (r->owned) {
        __atomic_fetch_add(&g_memo_gen, 1, __ATOMIC_RELEASE);   // 备忘里可能记着这个视图
        rev_id((int)(r - g_treg));
        if (PIN_DEPTH()) { r->owned->next = g_pinned_registered_views; g_pinned_registered_views = r->owned; __atomic_add_fetch(&g_pin_pend, 1, __ATOMIC_SEQ_CST); }
        else { nvn_gpu_view_release(r->owned->view); free(r->owned); }
        r->owned = NULL;
    }
    if (r->view && r->of && r->of->nreg > 0) r->of->nreg--;
    r->view = NULL; r->of = NULL;
}
void nvn_be_set_tex_pool_n(int n) {
    pthread_mutex_lock(&g_rmu);
    if (g_tpool_n != n) {
        const int old = g_tpool_n;
        g_tpool_n = n; g_sample_content++;
        if (g_pool_delta_on == 1) {
            const uint64_t gen = __atomic_add_fetch(&g_treg_gen, 1, __ATOMIC_RELEASE);
            // 池分配只改变新旧上界之间的槽。零容量时空槽语义未知，保留整表核对。
            if (old > 0 && n > 0) {
                const int first = old < n ? old : n;
                pool_change_locked(gen, NVN_GPU_POOL_IMAGE, first, (old < n ? n : old) - first);
            } else pool_change_locked(gen, 0, 0, 0);
        }
    }
    __atomic_fetch_add(&g_memo_gen, 1, __ATOMIC_RELEASE); rev_all();   // 取视图备忘：池容量变（鸿蒙 nvk_view_memo 的作废点，照鸿蒙原样每次都作废）
    pthread_mutex_unlock(&g_rmu);
}
void nvn_be_reg_tex(int id, const tex_t *t, const view_t *v) {
    if (id < 0 || id >= (1 << 20) || !t) return;
    pthread_mutex_lock(&g_rmu);
    if (id >= g_ntreg) { int n = id + 1024;
#ifdef S2A_TEST_TREG_SCRUB
        // 宿主单测：扩容一定换地址，旧表写满 0xA5 后留到下一次扩容才放（读旧表读到标记值而不是崩溃），让「还拿着旧表地址」可确定地测出来
        extern int s2a_test_treg_grows; static treg_t *retired;
        treg_t *nr = malloc((size_t)n * sizeof *nr); if (!nr) { pthread_mutex_unlock(&g_rmu); return; }
        if (g_ntreg) memcpy(nr, g_treg, (size_t)g_ntreg * sizeof *nr);
        if (g_treg) memset(g_treg, 0xA5, (size_t)g_ntreg * sizeof *nr);
        free(retired); retired = g_treg; s2a_test_treg_grows++;
#else
        // 不用 realloc：无锁读可能正拿着旧表地址（nvk_treg_lockfree），旧表留到收局再放
        treg_t *nr = malloc((size_t)n * sizeof *nr); if (!nr) { pthread_mutex_unlock(&g_rmu); return; }
        if (g_ntreg) memcpy(nr, g_treg, (size_t)g_ntreg * sizeof *nr);
        if (g_treg) { if (g_ntreg_old == g_ctreg_old) { int c = g_ctreg_old ? 2 * g_ctreg_old : 8; treg_t **o = realloc(g_treg_old, (size_t)c * sizeof *o); if (!o) { free(nr); pthread_mutex_unlock(&g_rmu); return; } g_treg_old = o; g_ctreg_old = c; }
                      g_treg_old[g_ntreg_old++] = g_treg; }
#endif
        memset(nr + g_ntreg, 0, (size_t)(n - g_ntreg) * sizeof *nr);
        treg_w_begin(); __atomic_store_n(&g_treg, nr, __ATOMIC_RELAXED); __atomic_store_n(&g_ntreg, n, __ATOMIC_RELAXED); treg_w_end(); }
    treg_t *r = &g_treg[id];
    int same = r->ok && r->t.serial == t->serial && r->has_v == (v != NULL) && (!v || !memcmp(&r->v, v, sizeof *v));
    if (!same) treg_drop_view(r);
    if (!same || memcmp(&r->t, t, sizeof *t)) { rev_id(id); g_reg_changes++; }   // 原样重登记：取到的视图不变，不作废   // 负对照锚点：frec-regchg
    treg_w_begin(); treg_put(r, t, v); treg_w_end();   // 只存快照：不建图、不建视图
    pool_change_locked(__atomic_add_fetch(&g_treg_gen, 1, __ATOMIC_RELEASE), NVN_GPU_POOL_IMAGE, id, 1);
    pthread_mutex_unlock(&g_rmu);
}
void nvn_be_unreg_tex_range(int base, int n) {
    pthread_mutex_lock(&g_rmu);
    treg_w_begin();
    for (int i = base < 0 ? 0 : base; i < base + n && i < g_ntreg; i++) { g_reg_changes += g_treg[i].ok; treg_drop_view(&g_treg[i]); __atomic_store_n(&g_treg[i].ok, (uint8_t)0, __ATOMIC_RELAXED); rev_id(i); }
    treg_w_end();
    pool_change_locked(__atomic_add_fetch(&g_treg_gen, 1, __ATOMIC_RELEASE), NVN_GPU_POOL_IMAGE, base, n);
    pthread_mutex_unlock(&g_rmu);
}
void nvn_be_reg_samp(int id, const samp_par *p) {
    if (id < 0 || id >= (1 << 20) || !p) return;
    pthread_mutex_lock(&g_rmu);
    if (id >= g_nsreg) { int n = id + 256; sreg_t *nr = realloc(g_sreg, (size_t)n * sizeof *nr); if (!nr) { pthread_mutex_unlock(&g_rmu); return; }
        memset(nr + g_nsreg, 0, (size_t)(n - g_nsreg) * sizeof *nr); g_sreg = nr; g_nsreg = n; }
    sreg_t *r = &g_sreg[id];
    if (!r->ok || memcmp(&r->p, p, sizeof *p)) g_reg_changes++;
    nvn_gpu_samp *old_s[2] = {&r->s, &r->sn};
    for (int k = 0; k < 2; k++) if (*old_s[k]) {
        if (PIN_DEPTH()) {
            struct pinned_samp *pin = malloc(sizeof *pin);
            if (!pin) { nvn_unimpl("gpu", "sampler_pin_allocation", p); pthread_mutex_unlock(&g_rmu); return; }
            pin->samp = *old_s[k]; pin->next = g_pinned_samps; g_pinned_samps = pin; __atomic_add_fetch(&g_pin_pend, 1, __ATOMIC_SEQ_CST);
        } else nvn_gpu_samp_release(*old_s[k]);
        *old_s[k] = NULL;
    }
    r->p = *p; r->ok = 1;
    pool_change_locked(__atomic_add_fetch(&g_treg_gen, 1, __ATOMIC_RELEASE), NVN_GPU_POOL_SAMPLER, id, 1);
    pthread_mutex_unlock(&g_rmu);
}

// 开关 nvk_tex_epoch（缺省开）：贴图内容检查按全局写代号只做一次。照后端的每 256 次重读形态（nvn_plat_flag 在正式包里只返回缺省值）。
static int tex_epoch_on(void) {
    static int v = -1; static unsigned k;
    if (v < 0 || !(++k & 255)) v = nvn_plat_flag("nvk_tex_epoch", 1) != 0;
    return v;
}

// 游戏内存里这张贴图那段（只取池里的部分）的哈希，按 8 字节一步。回放的 GPU 写不落回游戏内存，这段字节只有 CPU 改得了：
//   转为 GPU 写过时记一次，推断的 CPU 写来时再算一次，相等 = CPU 没碰过这段。CPU 不可访问 / 虚拟池、没有地址的返回 0（没记）。
static int guest_hash(const tex_t *t, uint64_t *out) {
    if (!t->mem || !t->pool || (t->pool->flags & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL))) return 0;
    uint64_t lo, hi; tex_window(t, &lo, &hi);
    const uint8_t *p = t->mem + lo; uint64_t n = hi > lo ? hi - lo : 0, h = 0x9E3779B97F4A7C15ull ^ n;
    for (; n >= 8; p += 8, n -= 8) { uint64_t w; memcpy(&w, p, 8); h = (h ^ w) * 0xFF51AFD7ED558CCDull; h ^= h >> 32; }
    for (; n; p++, n--) { h = (h ^ *p) * 0xC4CEB9FE1A85EC53ull; h ^= h >> 29; }
    *out = h; return 1;
}
// 推断的 CPU 写（刷新范围盖到 / 脏页，hle_nvn.c ft_*）只说明客体页可能有变动，不说明这张贴图的内容来自 CPU：
//   这段地址上已有 GPU 写过的存储（本序号的、同址同描述的、同址只差用途标志的），且游戏内存里这段字节自转为 GPU 写过以来没变
//   （guest_hash 与 gw_hash 相等，或这段 CPU 本来访问不到），归属和内容都留给 GPU，不记「CPU 写过」、不改存储；字节真变了照算 CPU。
//   两端同一判据（苹果端 nvn_mtl.m 按 512 字节块的写账 gpw_stale）。
//   游戏重新登记一张 GPU 算出的图（新对象、新序号，同址同尺寸同格式）时，旧做法把新序号记成 CPU 写过，首用就另建一份从游戏内存（全 0）上传，
//   GPU 的内容丢了（草的法线图整张读成 0，叶高叶宽乘到 0，草整片消失）。游戏显式 WriteTexels（inferred = 0）照旧改归 CPU。
// 存储 g 的内容仍以 GPU 为准：GPU 写过，且游戏内存里 t 这段字节自转为 GPU 写过以来没变（或 CPU 本来访问不到），且这个序号没被显式 WriteTexels 写过
//   （只是推断记下的不算：游戏登记新对象后先刷新这段、GPU 再拷进内容的流式贴图，登记时那一笔推断早于 GPU 写）。持 g_rmu 调
static int gpu_content_kept(const struct rp_tex *g, const tex_t *t) {
    uint64_t h = 0;
    return g && g->gpu_written && (uintptr_t)nvn_hm_get(&g_cpu_ser, &t->serial) != 2 && (!g->gw_ok || !guest_hash(t, &h) || h == g->gw_hash);
}

// ---------- 线性小渲染目标回写游戏内存（nvk_linear_wb，缺省开） ----------
// 只带 LINEAR_RENDER_TARGET（不带 LINEAR）的小颜色目标：真机上 GPU 画进去的结果就在游戏内存里，游戏随后用 CPU 读它
//   （01007EF00011E000 / 0100F2C0115B6000 一类引擎的地形高度、草、水格）。回放的 GPU 写只在宿主图里，游戏读到旧字节：没有草叶、小腿陷进地面。
// 做法：GPU 写这类目标时登记一项（持存储引用）；提交末尾（这次提交的 GPU 写都录完，rp_exec.c sub_commit_body）把它拷进池镜像，
//   并按 rp_post_gpu_write(_rows) 登记成 GPU 写，由缓冲落地机制（rp_buf 落地）在提交做完后写回游戏内存——只写每行有效字节，不写行间填充。
// 有界：单图 ≤ LINEAR_WB_MAX、表里 ≤ LINEAR_WB_N 张 / 合计 ≤ LINEAR_WB_BUDGET。同段存储后来的 GPU 写 / 游戏 CPU 写取代之前的项。
// 和块线性贴图的按需落回（gland_*）是两条独立的路：gland 只收块线性，这里只收线性目标。
// 这一提交做不了（没有段 / 池镜像解析不了 / 镜像不可映射 / 写前通知失败）不悄悄丢：留到下一次提交再试，
//   最多 LINEAR_WB_TRIES 次提交；偏移不对齐（换次提交也不会变）和试满仍不成的报红。各原因计数。
enum { LINEAR_WB_N = 64, LINEAR_WB_MAX = 1 << 20, LINEAR_WB_BUDGET = 16 << 20, LINEAR_WB_TRIES = 8 };
struct linear_wb { struct rp_tex *x; const void *pool; uint64_t addr, size, row, bytes; uint32_t w, h, tries; };
static struct linear_wb g_linear_wb[LINEAR_WB_N];
static unsigned g_nlinear_wb;
// 提交时正在处理的项（取出了表、还没放回）：这期间别的线程的取消（游戏 CPU 写 / 更新的 GPU 写重叠）、池删、会话清照样作用到它们，
//   标 dead，做不了的就不放回（不拿旧的 GPU 内容盖掉更新的字节）。持 g_rmu 读写 dead / 个数。
static struct linear_wb g_lwb_fl[LINEAR_WB_N]; static uint8_t g_lwb_dead[LINEAR_WB_N]; static unsigned g_nlwb_fl;
enum { LWB_NOCMD = 1, LWB_RESOLVE, LWB_ALIGN, LWB_NOMAP, LWB_NOTE, LWB_FULL, LWB_SUPERSEDED, LWB_GAVE_UP, LWB_WHY_N };
static uint64_t g_lwb_cnt[LWB_WHY_N];   // 0 = 录成；其余按原因（持 g_rmu 加）
uint64_t rp_tex_linear_wb_count(int why) { pthread_mutex_lock(&g_rmu); uint64_t v = why >= 0 && why < LWB_WHY_N ? g_lwb_cnt[why] : 0; pthread_mutex_unlock(&g_rmu); return v; }
static void tex_unref(struct rp_tex *x);
static void linear_wb_remove(unsigned i) {   // 持 g_rmu
    tex_unref(g_linear_wb[i].x);
    memmove(g_linear_wb + i, g_linear_wb + i + 1, (--g_nlinear_wb - i) * sizeof *g_linear_wb);
}
static void linear_wb_cancel(const tex_t *t) {   // 持 g_rmu：与 t 的存储重叠的项作废（表里的删、提交中的标 dead）
    uint64_t addr = (uint64_t)(uintptr_t)t->mem;
    for (unsigned i = 0; i < g_nlwb_fl; i++) {
        const struct linear_wb *q = &g_lwb_fl[i];
        if (q->pool == t->pool && (addr <= q->addr ? q->addr - addr < t->L.size : addr - q->addr < q->size)) g_lwb_dead[i] = 1;
    }
    for (unsigned i = 0; i < g_nlinear_wb;) {
        struct linear_wb *q = &g_linear_wb[i];
        if (q->pool == t->pool && (addr <= q->addr ? q->addr - addr < t->L.size : addr - q->addr < q->size)) linear_wb_remove(i);
        else i++;
    }
}
static int linear_wb_on(void) { return nvn_plat_flag("nvk_linear_wb", 1) != 0; }   // 缺省开（各平台同一缺省）；平台开关读取自带缓存
static void linear_wb_note(const tex_t *t, struct rp_tex *x) {   // 持 g_rmu：GPU 写了 t
    uint64_t addr = (uint64_t)(uintptr_t)t->mem;
    // 同段存储后来的写取代之前的项，即使这次写的对象本身不收
    linear_wb_cancel(t);
    if (!x || !linear_wb_on() || !t->pool || !t->mem || t->off < 0 ||
        !(t->d.flags & NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET) ||
        (t->d.flags & (NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR)) || t->has_layout ||
        t->d.target != NVN_TEXTURE_TARGET_2D || t->d.levels > 1 || t->L.layers > 1 || t->d.samples > 1 ||
        !t->d.width || !t->d.height || !t->L.size || t->L.size > LINEAR_WB_MAX ||
        (t->pool->flags & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) ||
        (uint64_t)t->off > (uint64_t)t->pool->size || t->L.size > (uint64_t)t->pool->size - (uint64_t)t->off ||
        addr > UINT64_MAX - t->L.size || addr != (uint64_t)(uintptr_t)t->pool->mem + (uint64_t)t->off) return;
    nvn_fmt_info fi; int bw = 0, bh = 0, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!nvn_fmt_info_of((uint32_t)t->d.format, &fi) || bpb <= 0 || bw != 1 || bh != 1 || fi.depth || fi.stencil || fi.expand) return;
    // 后端 nvn_gpu_copy_tex_buf 对「拷出来不是 NVN 逐字节内容」的格式（展开 / 替换存储）置粘滞错误、整段失败（同 ReadTexels 的
    //   NVN_GPU_FMT_READBACK 判断）：这类格式不登记回写，免得一张小线性目标把整次提交带进失败终态。
    if (!(nvn_gpu_format_caps((uint32_t)t->d.format) & NVN_GPU_FMT_READBACK)) return;
    uint64_t bytes = (uint64_t)t->d.width * (uint32_t)bpb, row = t->L.size / t->d.height;
    if (t->L.size % t->d.height || row < bytes || row % (uint32_t)bpb || g_nlinear_wb == LINEAR_WB_N) return;
    uint64_t total = t->L.size;
    for (unsigned i = 0; i < g_nlinear_wb; i++) total += g_linear_wb[i].size;
    if (total > LINEAR_WB_BUDGET) return;
    x->users++;
    g_linear_wb[g_nlinear_wb++] = (struct linear_wb){x, t->pool, addr, t->L.size, row, bytes, t->d.width, t->d.height, 0};
}
static void lwb_say(const struct linear_wb *q, int why) {   // 持 g_rmu 调：计数；前 16 次和之后 2 的幂次打一行，报红的每次都打
    static const char *const name[LWB_WHY_N] = {"录成", "没有段", "池镜像解析不了", "偏移不对齐", "镜像不可映射", "写前通知失败", "表满放不回", "期间被更新的写取代", "试满仍不成"};
    const uint64_t k = ++g_lwb_cnt[why]; const int red = why == LWB_ALIGN || why == LWB_GAVE_UP || why == LWB_FULL;
    if (!red && k > 16 && (k & (k - 1))) return;
    char b[240]; snprintf(b, sizeof b, "%s线性回写%s：%s 第 %llu 次，地址 %#llx %ux%u 行距 %llu，已试 %u 次提交",
        red ? "【红】" : "", red ? "放弃" : why == LWB_SUPERSEDED ? "不再试" : "这次没录、下次提交再试", name[why], (unsigned long long)k,
        (unsigned long long)q->addr, q->w, q->h, (unsigned long long)q->row, q->tries + 1);
    nvn_plat_log(red ? NVN_PLAT_LOG_RED : NVN_PLAT_LOG_INFO, "tex", b);
}
// 弱链接[replay]：rp_lrw_note（rp_exec.c；只链 rp_res.c 的宿主夹具不链它）
#pragma weak rp_lrw_note
void rp_tex_flush_linear_writes(nvn_gpu_cmd c) {   // 提交末尾（rp_exec.c sub_commit_body，g_sub 还在）：表里的项拷进池镜像、登记 GPU 写
    struct linear_wb *const pending = g_lwb_fl; unsigned n, nretry = 0; uint8_t retry[LINEAR_WB_N];
    pthread_mutex_lock(&g_rmu);
    n = g_nlinear_wb; memcpy(pending, g_linear_wb, n * sizeof *pending); memset(g_lwb_dead, 0, n); g_nlwb_fl = n; g_nlinear_wb = 0;
    pthread_mutex_unlock(&g_rmu);
    for (unsigned i = 0; i < n; i++) {
        struct linear_wb *q = &pending[i]; nvn_gpu_buf b = NULL; uint64_t off = 0; int why = 0; retry[i] = 0;
        if (!c) why = LWB_NOCMD;
        else if (!rp_buf_resolve(c, q->addr, q->size, &b, &off)) why = LWB_RESOLVE;
        else if ((off & 3) || off % (q->bytes / q->w)) why = LWB_ALIGN;
        else if (!nvn_gpu_buf_cpu(b)) why = LWB_NOMAP;
        else if (!(q->bytes == q->row ? rp_post_gpu_write(q->addr, q->size) :
                   rp_post_gpu_write_rows(q->addr, q->bytes, q->row, q->size, q->h, 1))) why = LWB_NOTE;
        if (!why) {   // 登记在前、拷贝在后（同 rp_copy_t2b.c）：都在这次提交里，落地在提交做完之后
            if (rp_lrw_note) rp_lrw_note(q->addr, q->size);   // 回写读时等（nvk_lwb_readwait，缺省关直接返回）；只链 rp_res.c 的夹具里没有 rp_exec.c
            NVNcopyRegion r = {0, 0, 0, (int32_t)q->w, (int32_t)q->h, 1};
            nvn_gpu_copy_tex_buf(c, q->x->g, 0, 0, &r, b, off, q->row, q->size);
        }
        pthread_mutex_lock(&g_rmu);
        if (!why) g_lwb_cnt[0]++;
        else {
            lwb_say(q, why);
            if (why != LWB_ALIGN) {
                if (q->tries + 1 >= LINEAR_WB_TRIES) lwb_say(q, LWB_GAVE_UP);
                else { q->tries++; retry[i] = 1; nretry++; pthread_mutex_unlock(&g_rmu); continue; }   // 引用留给放回的项
            }
        }
        tex_unref(q->x); pthread_mutex_unlock(&g_rmu);
    }
    // 放回（排在这期间新登记的项前面，保持先后）；期间被取消的（dead）不放回
    pthread_mutex_lock(&g_rmu);
    if (nretry) {
        struct linear_wb keep[LINEAR_WB_N]; unsigned nk = 0;
        for (unsigned i = 0; i < n; i++) if (retry[i]) {
            struct linear_wb *q = &pending[i];
            if (g_lwb_dead[i]) lwb_say(q, LWB_SUPERSEDED);
            else if (nk + g_nlinear_wb == LINEAR_WB_N) lwb_say(q, LWB_FULL);
            else { keep[nk++] = *q; continue; }
            tex_unref(q->x);
        }
        memmove(g_linear_wb + nk, g_linear_wb, g_nlinear_wb * sizeof *g_linear_wb); memcpy(g_linear_wb, keep, nk * sizeof *keep); g_nlinear_wb += nk;
    }
    g_nlwb_fl = 0;
    pthread_mutex_unlock(&g_rmu);
}

// ---------- 内容归属 ----------
void nvn_be_pool_gpu_written(const void *pool) { uint64_t k = (uint64_t)(uintptr_t)pool; pthread_mutex_lock(&g_rmu); nvn_hm_put(&g_pool_gpu, &k, (void *)1); pthread_mutex_unlock(&g_rmu); }
static unsigned builder_swizzle(const tex_t *t) {
    return t->set_swz ? t->swz : SWZ_IDENTITY;
}

static int live_key_of(live_key *key, const tex_t *t) {
    memset(key, 0, sizeof *key);
    if (!t->pool || !t->mem || !t->L.size || t->has_layout || t->d.samples > 1 ||
        t->d.target == NVN_TEXTURE_TARGET_BUFFER ||
        (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE)) ||
        (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) return 0;
    nvn_fmt_info info;
    if (!nvn_fmt_info_of((uint32_t)t->d.format, &info) || info.bw > 1 || info.bh > 1) return 0;
    key->pool = (uintptr_t)t->pool;
    key->off = t->off;
    key->d = t->d;
    key->swz = builder_swizzle(t);
    return 1;
}
static struct rp_tex *live_storage(const tex_t *t) {
    live_key key;
    return g_live.n && live_key_of(&key, t) ? nvn_hm_get(&g_live, &key) : NULL;
}
// 推断的 CPU 写只说明客体页可能有变动：这段地址上 GPU 写过、字节没变的存储（gpu_content_kept）归属和内容都留给 GPU，见上。
static void mark_cpu(const tex_t *t, int inferred) {
    if (!t || !t->serial) return;
    pthread_mutex_lock(&g_rmu);
    struct rp_tex *x = nvn_hm_get(&g_by_serial, &t->serial);
    if (!inferred) gland_explicit(t);   // 显式写：GPU 写之后的 CPU 写赢，作废它盖到的待落回内容
    if (inferred) {
        struct rp_tex *g = x ? x : live_storage(t);
        if (!g && t->pool) { alias_key k; alias_key_of(&k, t); g = nvn_hm_get(&g_alias, &k); }
        if (gpu_content_kept(g, t)) { pthread_mutex_unlock(&g_rmu); return; }
    }
    if (!inferred || !nvn_hm_get(&g_cpu_ser, &t->serial)) nvn_hm_put(&g_cpu_ser, &t->serial, (void *)(uintptr_t)(inferred ? 1 : 2));   // 显式的不被之后的推断降级
    g_sample_content++;
    __atomic_fetch_add(&g_memo_gen, 1, __ATOMIC_RELEASE); rev_ser(t->serial); if (x) rev_uid(x->uid);
    if (!x) { x = live_storage(t); if (x) rev_uid(x->uid); }
    if (x) {
        // 整池缓存命中会跳过逐视图解析，按实际图像唤醒覆盖它的槽，下次取表走原有上传流程。
        if (g_pool_delta_on == 1) pool_image_wake_locked(x->g);
        zero_pend_set(x, 0); tex_bytes_drop(x); x->cpu = 1; x->gpu_written = 0;
        x->uploaded = 0; x->check_epoch = 0; x->check_seg = 0; x->check_dirty = 1;
    }
    linear_wb_cancel(t);   // 线性目标回写：游戏 CPU 写了这段，之前登记的 GPU 内容不再写回（不拿旧的 GPU 内容盖掉 CPU 写的字节）
    pthread_mutex_unlock(&g_rmu);
}
void nvn_be_tex_cpu_written(const tex_t *t) { mark_cpu(t, 0); }
void nvn_be_tex_cpu_inferred(const tex_t *t) { mark_cpu(t, 1); }
// 调试取证：这个序号的存储现在的归属（位 0 当 CPU 贴图、位 1 传过、位 2 GPU 写过、位 3 有存储），没建过 = 0
int rp_tex_debug_state(uint64_t serial) {
    pthread_mutex_lock(&g_rmu);
    struct rp_tex *x = nvn_hm_get(&g_by_serial, &serial); int r = x ? 8 | (x->cpu ? 1 : 0) | (x->uploaded ? 2 : 0) | (x->gpu_written ? 4 : 0) : 0;
    pthread_mutex_unlock(&g_rmu);
    return r;
}
int nvn_be_tex_gpu_owned(uint64_t serial) {
    pthread_mutex_lock(&g_rmu);
    struct rp_tex *x = nvn_hm_get(&g_by_serial, &serial); int r = x && x->gpu_written;
    pthread_mutex_unlock(&g_rmu);
    return r;
}
// 只读查询：这个序号被前端标过「CPU 写过」（nvn_be_tex_cpu_written 记下的）；同步读回（rp_entry.c）判内容在不在游戏内存里用，同 nvn_mtl.m 的 tex_cpu_written
int rp_tex_cpu_written(uint64_t serial) {
    pthread_mutex_lock(&g_rmu);
    int r = nvn_hm_get(&g_cpu_ser, &serial) != NULL;
    pthread_mutex_unlock(&g_rmu);
    return r;
}
// iOS 按页记 GPU 写的时刻（gpw_*，nvn_mtl.m:3560 一带）；这里先按整张贴图判，页级账随读回路径一起接
int nvn_be_tex_gpu_owned_since(uint64_t serial, uint64_t stamp) { (void)stamp; return nvn_be_tex_gpu_owned(serial); }
// 帧录写序（录制那一帧 / 回放每遍各开一轮）：每份存储本轮第一次被 GPU 写时记「第几张」和「已画几笔」，之后每次写更新末写笔数。
//   录制帧末与回放同一点按序号对照内容，按录制的写序找第一张分叉的（rp_frec.inc play_end_cmp）。不开轮时（平常游戏）只多一次判断
void rp_draw_stats(uint64_t *draws, uint64_t *skips);
static uint32_t g_wepoch, g_wev; static uint8_t g_wepoch_on; static uint64_t g_wdraw0;
static void frec_wstamp(struct rp_tex *x) {
    if (!x || !g_wepoch_on) return;
    uint64_t nd = 0; rp_draw_stats(&nd, NULL); nd -= g_wdraw0;
    if (x->wepoch != g_wepoch) { x->wepoch = g_wepoch; x->wev = ++g_wev; x->fw_draw = nd; }   // 负对照锚点：frec-wstamp
    x->lw_draw = nd;
}
void rp_res_frec_epoch(int on) {
    pthread_mutex_lock(&g_rmu);
    g_wepoch_on = (uint8_t)(on != 0); if (on) { if (!++g_wepoch) g_wepoch = 1; g_wev = 0; rp_draw_stats(&g_wdraw0, NULL); }
    pthread_mutex_unlock(&g_rmu);
}
// 按录制的贴图对象找回放里同一份存储：先按序号；录制记的是最后登记到存储的对象，回放这一帧可能只用了同存储的别的对象，再按活索引 / 同址共享表找。
//   rd 回填回放里指着这份存储的对象（读回用它：按它的序号取得到这份存储）。不建存储
int rp_res_frec_wstamp(const tex_t *t, uint32_t *wev, uint64_t *fw_draw, uint64_t *lw_draw, tex_t *rd) {
    pthread_mutex_lock(&g_rmu);
    const struct rp_tex *x = nvn_hm_get(&g_by_serial, &t->serial);
    if (!x) { live_key lk; if (g_live.n && live_key_of(&lk, t)) x = nvn_hm_get(&g_live, &lk); }
    if (!x && t->pool) { alias_key k; alias_key_of(&k, t); x = nvn_hm_get(&g_alias, &k); }
    const int r = x && x->has_src && g_wepoch && x->wepoch == g_wepoch && x->gpu_written;
    if (r) { *wev = x->wev; *fw_draw = x->fw_draw; *lw_draw = x->lw_draw; if (rd) *rd = x->src; }
    pthread_mutex_unlock(&g_rmu);
    return r;
}
static void mark_gpu_written_locked(const tex_t *t, int lwb_on) {
    struct rp_tex *x = nvn_hm_get(&g_by_serial, &t->serial);
    frec_wstamp(x);
    if (x) {
        if (!x->gpu_written) x->gw_ok = (uint8_t)guest_hash(t, &x->gw_hash);   // 转为 GPU 写过：记下游戏内存这段此刻的字节（mark_cpu 比对）
        gland_note(t, x, !x->gpu_written);   // 按需落回：记「GPU 写过、未落回」（已记着就直接返回，见 gland_*）
        if (!x->gpu_written && g_pool_delta_on == 1) pool_image_wake_locked(x->g);
        tex_bytes_drop(x); x->gpu_written = 1; x->cpu = 0; x->wrote = rp_sub_serial() + 1;
    }
    if (lwb_on) linear_wb_note(t, x);   // 线性小渲染目标：提交末尾回写游戏内存（见 linear_wb_*）
}
void rp_tex_mark_gpu_written(const tex_t *t) {
    if (!t || !t->serial) return;
    pthread_mutex_lock(&g_rmu);
    mark_gpu_written_locked(t, g_nlinear_wb || linear_wb_on());
    pthread_mutex_unlock(&g_rmu);
}
void rp_tex_mark_gpu_written_multi(const tex_t *const *ts, int n) {   // 一次持锁标记通道里的全部附件（S2Harmony）
    if (!ts || n <= 0) return;
    pthread_mutex_lock(&g_rmu);
    const int lwb_on = g_nlinear_wb || linear_wb_on();
    for (int i = 0; i < n; i++) if (ts[i] && ts[i]->serial) mark_gpu_written_locked(ts[i], lwb_on);
    pthread_mutex_unlock(&g_rmu);
}

static int fmt_compressed(int f) { nvn_fmt_info i; return nvn_fmt_info_of((uint32_t)f, &i) && (i.bw > 1 || i.bh > 1); }
static int fmt_depth(int f) { nvn_fmt_info i; return nvn_fmt_info_of((uint32_t)f, &i) && (i.depth || i.stencil); }
static uint64_t res_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
// 有没有非零字节。按 8 字节一比：新建的渲染目标每张都要扫一遍自己的存储（常是几兆全 0），逐字节扫在真机上是每帧毫秒级。
static int mem_any(const uint8_t *p, uint64_t n) {
    uint64_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, p + i, 8); if (v) return 1; }
    for (; i < n; i++) if (p[i]) return 1;
    return 0;
}

// ---------- 贴图存储里宿主能读的那段 ----------
// 存储 [mem, mem + L.size) 落在它的内存池 [pool->mem, pool->mem + pool->size) 里的那段，*lo / *hi 是相对 t->mem 的偏移；返回 1 = 整段在池里（没有池的照旧当整段可读）。
//   池是游戏交给 GPU 的内存，一定映射着；池外的字节不保证。真机：多款 Unity 游戏（丝之歌等）窗口那张 1920x1080 贴图的存储偏移是 -1，
//   第一个字节落在池前一页、那页游戏没映射，宿主照原样读就崩（安卓 SIGSEGV SEGV_ACCERR，反交织读的第一个字节）。
//   偏移是有符号的：原先「off + size > pool->size」按无符号算，-1 回绕成小数，这张贴图被当成了整段在池里。
static int tex_window(const tex_t *t, uint64_t *lo, uint64_t *hi) {
    const uint64_t n = t->L.size;
    if (!t->pool) { *lo = 0; *hi = n; return 1; }
    const uint64_t before = t->off < 0 ? (uint64_t)0 - (uint64_t)t->off : 0;   // 池前的字节数
    const uint64_t at = t->off < 0 ? 0 : (uint64_t)t->off;                      // 存储在池里的起点（池内偏移）
    const uint64_t room = at < t->pool->size ? t->pool->size - at : 0;          // 从这个起点到池尾
    *lo = before < n ? before : n;
    *hi = room < n - *lo ? *lo + room : n;
    return *lo == 0 && *hi == n;
}
// 宿主整段读贴图存储的入口（上传、同步读 ReadTexels）：整段在池里 → t->mem 本身；否则一份副本，池内字节照拷、池外按 0
//   （参照实现：GPU 读没映射的页得 0；苹果端 nvn_mtl.m tex_src 同口径），*part 交调用方 free。NULL = 副本分配失败。
const uint8_t *rp_tex_src(const tex_t *t, uint8_t **part) {
    uint64_t lo, hi; *part = NULL;
    if (tex_window(t, &lo, &hi)) return t->mem;
    if (!(*part = calloc(1, t->L.size ? (size_t)t->L.size : 1))) return NULL;
    if (hi > lo) memcpy(*part + lo, t->mem + lo, (size_t)(hi - lo));
    static _Atomic int said;
    if (atomic_fetch_add(&said, 1) < 4) {
        char m[320];
        snprintf(m, sizeof m, "texture ser=%llu %ux%u format %#x: storage = pool %p + offset %lld (%#llx bytes) runs outside its memory pool (%#llx bytes); "
                 "the %llu bytes outside are read as 0, the %llu inside as stored",
                 (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, t->pool ? (const void *)t->pool->mem : NULL, (long long)t->off,
                 (unsigned long long)t->L.size, t->pool ? (unsigned long long)t->pool->size : 0ull, (unsigned long long)(t->L.size - (hi - lo)), (unsigned long long)(hi - lo));
        nvn_plat_log(NVN_PLAT_LOG_WARN, "tex", m);
    }
    return *part;
}

// LINEAR 贴图（CPU 写入的字体 / UI 图集；iOS 同名语义见 nvn_mtl.m tex_linear @3756 / tex_linear_needs_upload @3777）。
// 返回 0 = 不是线性族；1 = 第一批准入（走 CPU 内容路径）；-1 = 线性族但第一批不收（*why 是未接名，调用方记账）。
// 准入只看排布 / 可访问性 / 真实来源，不看“现在有没有非零字节”——字体引擎可以建图之后才填字形。
// for_upload = 1：upload_all 真要传这张图。LINEAR_RENDER_TARGET 也按线性排布逐行拷——同苹果端 nvn_mtl.m 上传口径
//   （LINEAR / LINEAR_RENDER_TARGET 一概「线性排布只有 CPU 逐行拷」）。线性渲染目标只会经「WriteTexels 写过」（cpu_content 首句）走到这里：
//   游戏明确用 CPU 写了它。原先在这里拒掉、报红，内容一次都传不上去（11-21 一款 2D-HD 游戏带存档加载后每帧约 2 张、整屏黑）。
//   for_upload = 0（cpu_content 判「要不要当 CPU 贴图持续跟踪」、upload_linear_dirty 判「能不能按脏行传」）：nvk_linear_upload 关时只有 LINEAR_RENDER_TARGET 的内容归 GPU。
// 只有 LINEAR_RENDER_TARGET（nvk_linear_upload，缺省开）：苹果端 tex_linear 把它直接建在池内存上，游戏先用 CPU 填、再当贴图采样的用法
//   （01007EF00011E000 的 256² R16 地形高度图块，flags=0x40）在那边天然可见；这里是私有图像，要显式上传初始内容，否则图块全零、地形成平面。
//   初始上传与持续跟踪两种口径都收，只收行距说得清、存储就是池里这一段的颜色格式；被当目标写过之后归 GPU（rp_tex_mark_gpu_written）。=0 回到「内容归 GPU、不传」。
static int linear_rt_upload_on(void) { return nvn_plat_flag("nvk_linear_upload", 1) != 0; }
static int linear_rt_only(const tex_t *t) { return (t->d.flags & NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET) && !(t->d.flags & NVN_TEXTURE_FLAGS_LINEAR); }
// NVDEC 的 NV12 输出面：只有 LINEAR_RENDER_TARGET（Y 面 R8、UV 面 RG8），单级 2D，常驻 CPU 不可访问的显存池。
//   解码器由宿主写这段存储，内容一直在游戏内存里；不按「线性渲染目标默认归 GPU」拒收（01004B10157F2000：
//   过场每帧两张面全被拒收，显卡采到全零 NV12，YUV 全零即整屏绿）。
static int linear_video_plane(const tex_t *t) {
    return (t->d.flags & NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET) &&
           (t->d.format == NVN_FORMAT_R8 || t->d.format == NVN_FORMAT_RG8) &&
           t->d.target == NVN_TEXTURE_TARGET_2D && t->d.levels <= 1 &&
           t->L.layers <= 1 && t->d.samples <= 1;
}
static int linear_class(const tex_t *t, const char **why, int initial) {
    *why = NULL;
    if (!(t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE))) return 0;
    const int rt_upload = linear_rt_only(t) && linear_rt_upload_on();
    if (rt_upload) {
        // SPARSE 只说驻留、不改排布，照线性逐行拷（同下面 initial 分支与苹果端 lin 口径）；真在虚拟池 / CPU 不可访问池里的由下面
        //   「linear_pool_not_cpu_accessible」拦下
    } else if (initial) {
        // 真要传：排布只看 LINEAR / LINEAR_RENDER_TARGET（同苹果端 nvn_mtl.m 的 lin）。SPARSE 只说驻留方式、不改排布：
        //   只带 SPARSE 的是普通块线性贴图，不进线性族；带 SPARSE 的线性贴图照线性逐行拷。真在虚拟池里的由下面「池不可 CPU 访问」拦下，
        //   虚拟池里的压缩贴图走 x->sparse 那条（upload_all 不进这里）。原先这里一律当「线性加稀疏」拒：11-21 同一款带存档局一局 442 万次、整屏黑
        if (!(t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) {
            // 只带 SPARSE、又在虚拟池 / CPU 不可访问的池里（虚拟池里的非压缩贴图，x->sparse 不收）：内容不在 CPU 读得到的地方，照旧不传、不读
            if (t->pool && (t->pool->flags & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL))) { *why = "linear_sparse_unsupported"; return -1; }
            return 0;
        }
    } else {
        if (!(t->d.flags & NVN_TEXTURE_FLAGS_LINEAR)) { *why = "linear_render_target_unsupported"; return -1; }   // 只有 LINEAR_RENDER_TARGET：内容通常归 GPU
        if (t->d.flags & NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET) { *why = "linear_render_target_and_linear_unsupported"; return -1; }
        if (t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) { *why = "linear_sparse_unsupported"; return -1; }
    }
    if (!t->mem || !t->pool) { *why = "linear_no_cpu_memory"; return -1; }
    if (t->has_layout) { *why = "linear_packaged_unsupported"; return -1; }
    if (t->d.target != NVN_TEXTURE_TARGET_2D) { *why = "linear_target_not_2d"; return -1; }
    if (t->d.levels > 1) { *why = "linear_mips_unsupported"; return -1; }   // 公共布局只给单级的行距
    if (t->L.layers > 1) { *why = "linear_layers_unsupported"; return -1; }
    if (t->d.samples > 1) { *why = "linear_multisample_unsupported"; return -1; }
    { int bw = 1, bh = 1; if (!nvn_fmt_bpb(t->d.format, &bw, &bh) || bw != 1 || bh != 1) { *why = "linear_compressed_format_unsupported"; return -1; } }
    // 客体 CPU 不可访问的池：线性贴图的内容由前端拷入 / 驱动写进同一段存储，宿主侧仍按线性族收；
    //   虚拟池是映射出来的保留页，宿主也读不到，照旧拒。
    if ((t->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) && !(t->d.flags & NVN_TEXTURE_FLAGS_LINEAR) &&
        !linear_video_plane(t)) { *why = "linear_pool_not_cpu_accessible"; return -1; }
    if (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) { *why = "linear_pool_not_cpu_accessible"; return -1; }
    if (!t->d.width || !t->d.height) { *why = "linear_empty_shape"; return -1; }
    { uint64_t lo, hi; if (!tex_window(t, &lo, &hi)) { *why = "linear_range_outside_pool"; return -1; } }
    if (rt_upload) {   // 只收行距说得清的颜色格式，且存储就是池里这一段
        nvn_fmt_info fi; int bw = 0, bh = 0, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
        if (!nvn_fmt_info_of((uint32_t)t->d.format, &fi) || bpb <= 0 || fi.depth || fi.stencil || fi.expand ||
            !t->L.size || t->L.size % t->d.height || t->L.size / t->d.height < (uint64_t)t->d.width * (uint32_t)bpb ||
            t->mem != (uint8_t *)t->pool->mem + t->off) { *why = "linear_render_target_layout_unsupported"; return -1; }
    }
    return 1;
}

// ---------- 虚拟池（稀疏池）里的压缩贴图：内容在映射到那里的物理页里，按页表读 ----------
// 一类 3D 游戏把整块显存做成一个虚拟池，贴图建在虚拟池的地址段里；游戏用 CPU 把内容写进物理池的页，再用 MapVirtual 映射到贴图的地址上（没有 GPU 拷贝写它们）。
// 虚拟池在宿主上占一段预留的、不可访问的地址，映射请求把物理页别名进去；NVN 按 4 KB 映射、宿主按自己的页（16 KB）别名，起点不按宿主页对齐的请求
// （这类游戏的 ASTC 6x6 贴图，mip 尾从贴图头 0x81000 处起）或超出预留范围的请求别名不上：那些页直接读是不可访问的预留页，只能按前端的页表读（hle_nvn.c nvn_sparse_*）。
// 苹果端 nvn_mtl.m tex_mtl_ 的「稀疏池里被采样的贴图」一条、pkg_upload_ / pkg_sparse_clean 是同一口径，本节与它对齐。
// 改前：cpu_content / init_from_storage 对虚拟池一律早退，zero_fill 又不填压缩格式，这类贴图在后端是从没写过的存储：
//   ASTC 全零块解出错误色（洋红）、BC 全零块解出黑；游戏之后再映射 / 再写，也没有任何重传。
//   带随包布局（has_layout）、标志只有 SPARSE 的更糟：cpu_content 先判随包布局、当普通 CPU 内容，upload_all 的 linear_class 再把 SPARSE 标志当线性族拒掉
//   （tex linear_render_target_unsupported，真机一局 154131 次、约每帧 15 张），一次都没传过。所以 cpu_content 里本节的判断要先于随包布局。
// 只收压缩格式：压缩格式不能当渲染目标，不会和每帧重建、走共用表（g_alias）的渲染目标混；未压缩的虚拟池贴图照旧（里面有渲染目标，改分类要另看读数）。
// 前端的页表读取是弱链接：宿主单测不链前端时地址为空，一律当「不是虚拟池」走原路（没有就是没有，不返回成功兜底）。
// 弱链接登记（tools/weak_link_decl.py，场合 replay）：
// 弱链接[replay]：nvn_sparse_pool
// 弱链接[replay]：nvn_sparse_gen
// 弱链接[replay]：nvn_sparse_copy
// 弱链接[replay]：nvn_sparse_since
// 弱链接[replay]：nvn_sparse_protect
// 弱链接[replay]：nvn_sparse_log_seq
// 弱链接[replay]：nvn_sparse_log_hit
// 弱链接[replay]：nvn_sparse_runs
int nvn_sparse_pool(const void *pool) __attribute__((weak));          // 这个池是不是虚拟池
uint64_t nvn_sparse_gen(void) __attribute__((weak));                  // 全局映射代号（每个映射请求加一）
uint64_t nvn_sparse_copy(const void *pool, void *dst, uint64_t a, uint64_t n) __attribute__((weak));   // 按页表读 [a, a+n)，没映射的页按 0；返回没映射的字节数
int nvn_sparse_since(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp) __attribute__((weak));   // gen 之后映射变过、或背后物理页在 stamp 之后被写过 → 1
void nvn_sparse_protect(const void *pool, uint64_t a, uint64_t n) __attribute__((weak));               // 把背后的物理页加写保护（写跟踪）
uint64_t nvn_sparse_log_seq(const void *pool) __attribute__((weak));  // 本池映射日志的当前序号
int nvn_sparse_log_hit(const void *pool, uint64_t *seq, uint64_t a, uint64_t n) __attribute__((weak));   // 序号以来有没有和 [a, a+n) 重叠的映射请求（1 = 有 / 说不清）
int nvn_sparse_runs(const void *pool, uint64_t a, uint64_t n, uint64_t (*out)[2], int max) __attribute__((weak));   // [a, a+n) 背后连续物理页的段；多于 max → -1
enum { SPARSE_TEX_MAX = 256 << 20, SPARSE_CHUNK = 1 << 20, SPARSE_RUNS_MAX = 16384 };
// 开关 nvk_sparse_tex（缺省开）：关了照旧（虚拟池里的压缩贴图没有内容来源）。创建贴图时读一次；调试 / A/B 用，正式包恒缺省
static int sparse_tex_on(void) {
    static int v = -1; static unsigned k;
    if (v < 0 || !(++k & 255)) v = nvn_plat_flag("nvk_sparse_tex", 1) != 0;
    return v;
}
// 这张贴图是不是「虚拟池里内容来自物理页的压缩贴图」：渲染目标 / 图像 / 线性 / 缓冲 / 深度 / 多重采样的不是（同 iOS 的排除项）
static int sparse_cpu_tex(const tex_t *t) {
    if (!nvn_sparse_pool || !nvn_sparse_copy || !t->mem || !t->pool || !(t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) return 0;
    if (t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_BUFFER || fmt_depth(t->d.format) || !fmt_compressed(t->d.format)) return 0;
    if (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_IMAGE |
                      NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_VIDEO_DECODE)) return 0;
    if (!t->L.size || !sparse_tex_on() || !nvn_sparse_pool(t->pool)) return 0;
    if (t->L.size > SPARSE_TEX_MAX) { nvn_unimpl("limit", "tex_sparse_pool_too_large", t); return 0; }   // 整张读成一份副本放不下：照旧没有内容来源，报红
    return 1;
}
// 整段存储的副本：按页表读，没映射的页按 0；分块读，不在前端的页表锁里一口气拷几十兆。*miss = 没映射的字节数。NULL = 副本分配失败
static uint8_t *sparse_read(const tex_t *t, uint64_t *miss) {
    const uint64_t n = t->L.size, a = (uint64_t)(uintptr_t)t->mem; uint64_t m = 0;
    uint8_t *buf = malloc(n ? (size_t)n : 1);
    if (!buf) return NULL;
    for (uint64_t p = 0; p < n; p += SPARSE_CHUNK) { const uint64_t k = n - p < SPARSE_CHUNK ? n - p : SPARSE_CHUNK; m += nvn_sparse_copy(t->pool, buf + p, a + p, k); }
    if (miss) *miss = m;
    return buf;
}
// 上传以来干不干净（nvn_mtl.m pkg_sparse_clean 同口径）：映射变过（页的映射代号大于 vgen）或背后的物理页被写过（代号大于 stamp）→ 脏。
//   原先每次都逐页走整段页表；这里上次走出「干净」时记下映射日志序号和背后的物理段，之后日志里没有和本贴图重叠的映射请求，就只查这些物理段写没写过。
//   有重叠请求 / 日志转过一圈 / 段太多 → 整段走。不干净时清掉缓存：重传之后第一次检查整段走、按新的 vgen / stamp 重建。持 g_rmu 调。
static int sparse_clean(struct rp_tex *x, const tex_t *t) {
    const uint64_t a = (uint64_t)(uintptr_t)t->mem, n = t->L.size;
    if (x->nruns > 0) {
        if (!nvn_sparse_log_hit(t->pool, &x->lseq, a, n)) {   // 日志里没有和本贴图重叠的映射请求：只查背后那几段物理页写没写过
            for (int i = 0; i < x->nruns; i++) if (nvn_dirty_since((const void *)(uintptr_t)x->runs[i][0], (size_t)x->runs[i][1], x->stamp)) { x->nruns = 0; return 0; }
            return 1;
        }
        x->nruns = 0;   // 有重叠请求：整段走一遍，干净的话按新的序号重建缓存
    }
    rp_perf_add(RP_PERF_TEX_CHECK_PAGES, (n + 0xFFF) >> 12);
    const uint64_t sq = nvn_sparse_log_seq(t->pool);   // 先取序号再走：走的期间来的映射请求序号 ≥ sq，下次按重叠算
    if (nvn_sparse_since(t->pool, a, n, x->vgen, x->stamp)) { x->nruns = 0; return 0; }
    if (!x->nruns) {   // 干净：记下背后的物理段，之后走快路
        static uint64_t (*buf)[2];
        if (!buf && !(buf = malloc(SPARSE_RUNS_MAX * sizeof *buf))) return 1;
        const int k = nvn_sparse_runs(t->pool, a, n, buf, SPARSE_RUNS_MAX);
        if (k > 0) { uint64_t (*r)[2] = realloc(x->runs, (size_t)k * sizeof *r); if (r) { memcpy(r, buf, (size_t)k * sizeof *r); x->runs = r; x->nruns = k; x->lseq = sq; } }
        else if (k < 0) x->nruns = -1;   // 段太多：不缓存，每次整段走
    }
    return 1;
}

// 首次使用时判「存储里是 CPU 写的数据」（nvn_mtl.m tex_cpu_content @3900）。持 g_rmu 调。
static int cpu_content(const tex_t *t, int *sparse) {
    *sparse = 0;
    if (!t->mem || !t->pool || t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return 0;
    // 只有 LINEAR_RENDER_TARGET 的线性目标：初始内容按 CPU 的传；同池里别的贴图被 GPU 写过不能把它的初始数据判没。
    // 它自己被当渲染目标写了之后归 GPU（rp_tex_mark_gpu_written），不再重传。
    if ((t->d.flags & NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET) && !(t->d.flags & NVN_TEXTURE_FLAGS_LINEAR) && linear_rt_upload_on()) {
        const char *why = NULL; int lc = linear_class(t, &why, 0);
        if (lc > 0) return 1;
        if (why) nvn_unimpl("tex", why, t);
        return 0;
    }
    if (nvn_hm_get(&g_cpu_ser, &t->serial)) return 1;   // WriteTexels 写过（字节写在游戏看得到的地址上，照旧直接读）
    if (sparse_cpu_tex(t)) { *sparse = 1; return 1; }   // 虚拟池里的压缩贴图：内容在映射到那里的物理页里（上传时按页表读，见上）；随包布局的也走这里，所以先于下一行
    if (t->has_layout) return 1;   // 随包贴图
    // 只有 LINEAR_RENDER_TARGET 的线性目标（nvk_linear_upload）：初始内容按 CPU 的传；同池里别的贴图被 GPU 写过不能把它的初始数据判没。
    //   它自己被当渲染目标写了之后归 GPU（rp_tex_mark_gpu_written），不再重传。WriteTexels 写过 / 随包的照上面走。
    if (linear_rt_only(t) && linear_rt_upload_on()) {
        const char *why = NULL; int lc = linear_class(t, &why, 0);
        if (lc > 0) return 1;
        if (why) nvn_unimpl("tex", why, t);
        return 0;
    }
    uint64_t pk = (uint64_t)(uintptr_t)t->pool;
    int unc = !fmt_compressed(t->d.format) && t->d.target != NVN_TEXTURE_TARGET_3D;
    if (unc && (fmt_depth(t->d.format) || (t->d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_VIDEO_DECODE)) || nvn_hm_get(&g_pool_gpu, &pk))) return 0;
    if (t->pool->flags & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) return 0;
    { const char *why = NULL; int lc = linear_class(t, &why, 0);
        if (lc > 0) return 1;                 // 线性准入：初始全零也进入持续观察（首用之后 CPU 再写也会被脏页跟踪接住）
        if (lc < 0) {
            if (!strcmp(why, "linear_render_target_unsupported")) return 0;   // 只有 LINEAR_RENDER_TARGET：内容归 GPU（可能由 copy_b2t 写入），不按 CPU 内容传、不报红
            nvn_unimpl("tex", why, t); return 0; } }   // 线性族里第一批不收的：准确报红，不猜内容
    if ((t->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE) || ((t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) && !fmt_compressed(t->d.format))) return 0;
    uint64_t lo, hi; tex_window(t, &lo, &hi);   // 只扫池里那段：池外按 0（rp_tex_src）
    return mem_any(t->mem + lo, hi - lo);
}

// ---------- 上传：块线性存储 → 逐级逐层线性 → 后端 ----------
// track：1 = CPU 贴图（先保护、记代号，之后脏了重传）；0 = 一次性的初始内容，不跟踪写
// 脏页追加日志游标（开关 nvk_buf_dirtylog，安卓缺省开、同 rp_buf）：在加保护、取代号之前起（先起游标、后读代号），
// 之后这张贴图的页再变可写必然在游标之后留一条事件。只在上传时读开关；开关关 / 起不了日志时 log_ok = 0，核对照旧整张逐页比。
static void tex_log_arm(struct rp_tex *x, const tex_t *t) {
    x->log_ok = 0;
    if (!nvn_plat_flag("nvk_buf_dirtylog", 1)) return;
    uint64_t wlo, whi; tex_window(t, &wlo, &whi);   // 与 upload_all 的保护 / 跟踪句柄同一段：只有池里那段
    const void *sp = nvn_dirty_span(t->mem + wlo, whi - wlo);
    if (sp && nvn_dirty_log_open(sp, &x->log_id, &x->log_cur)) { x->log_span = sp; x->log_ok = 1; }
}
// 加保护是否落地：贴图覆盖的每一页此刻都只读（nvn_dirty_page_armed）。被并发的解保护挡住的页（对方先记了事件、后推代号），
//   之后的写不缺页：既不进游标之后的日志，代号也可能不晚于这次取的代号——日志路、逐页路都看不见。同 rp_buf 的「页重新只读才清旧位」。
//   没有跟踪句柄（不被写跟踪）不查：那种贴图每次都按逐页比保守判脏。
static int tex_pages_armed(const struct rp_tex *x, const tex_t *t) {
    uint64_t wlo, whi; tex_window(t, &wlo, &whi);   // 池外的页不被保护、也不归它（存储偏移 -1 时第一页在池前、没映射）
    if (!x->span || whi <= wlo) return 1;
    const size_t pg = nvn_dirty_page_size();
    const uintptr_t a = (uintptr_t)t->mem + wlo, e = (uintptr_t)t->mem + whi;
    for (uintptr_t q = a; q < e; q = (q & ~(uintptr_t)(pg - 1)) + pg) if (!nvn_dirty_page_armed(x->span, (const void *)q)) return 0;
    return 1;
}
#include "rp_tex_bytes.inc"

struct tex_log_q { uintptr_t a, b; uint64_t ev; int hit; struct tex_byte_runs *runs; };
static void tex_log_event(void *u, uintptr_t a, uintptr_t b) {
    struct tex_log_q *q = u;
    q->ev++;
    if (a >= q->b || b <= q->a) return;
    q->hit = 1;
    if (q->runs) tex_bytes_add(q->runs, a > q->a ? a : q->a, b < q->b ? b : q->b);
}
// 内容自上次上传后是否被写过：有日志游标先读日志（按事件数付钱）；日志不可用 / 环绕 / 换底 / 句柄变了 → 计一次退回，
//   重起游标后照旧整张逐页比代号（逐页比的结论对新游标同样成立：取游标之后的写都会进日志）。返回 1 = 脏。
static uint64_t vt_lser(int *settled);   // 定义在取视图跟踪那一节
static int tex_content_dirty(struct rp_tex *x, const tex_t *t) {
    uint64_t wlo, whi; tex_window(t, &wlo, &whi);   // 只看池里那段：池外字节恒按 0（rp_tex_src），不会被写
    const uintptr_t a = (uintptr_t)t->mem + wlo; const uint64_t n = whi - wlo;
    if (x->log_ok) {
        struct tex_byte_runs runs;
        struct tex_log_q q = { .a = a, .b = a + n };
        if (x->byte_cache && !g_tex_auto.cooldown && !wlo && whi == t->L.size) {
            runs.n = 0;
            runs.overflow = 0;
            q.runs = &runs;
        }
        { int st_; g_tl_up_prevser = x->rd_ser; x->rd_ser = vt_lser(&st_); }
        if (x->log_span == x->span && nvn_dirty_log_read(x->log_span, x->log_id, &x->log_cur, tex_log_event, &q)) {
            rp_perf_add(RP_PERF_TEX_LOG_N, 1); rp_perf_add(RP_PERF_TEX_LOG_EV, q.ev);
            return q.hit && (!q.runs || !tex_bytes_unchanged(x, t, &runs));
        }
        rp_perf_add(RP_PERF_TEX_LOG_FALLBACK, 1);
        tex_log_arm(x, t);
    }
    const size_t pg = nvn_dirty_page_size();
    rp_perf_add(RP_PERF_TEX_CHECK_PAGES, n ? ((a + n - 1) / pg - a / pg + 1) : 0);   // nvn_dirty_since 要逐页比的页数（上限）
    return nvn_dirty_since((const void *)a, n, x->stamp);
}

static void vf_drop_of(const struct rp_tex *x);   // 按目标取视图的表里指着这份存储的项（定义在那张表后面）
// 弱链接[replay]：nvn_gpu_tex_bc1_snapshot
// 弱链接[replay]：nvn_gpu_tex_bc1_unwrap
int nvn_gpu_tex_bc1_snapshot(nvn_gpu_cmd, nvn_gpu_tex, const void *, uint64_t, uint64_t, nvn_gpu_tex *) __attribute__((weak));
int nvn_gpu_tex_bc1_unwrap(nvn_gpu_cmd, nvn_gpu_tex, nvn_gpu_tex *) __attribute__((weak));

// 只换物理资源，保留逻辑串号和别名。旧视图走原有 pin 与后端在途引用保活。
// 后端贴图句柄的放出（持 g_rmu）。rp_tex_resolve 的调用方（拷贝、上传、读回、清除、影子附件）拿到句柄、放了锁，到后端 cmd_ref 登记它之间
// 没有任何锁护着；游戏的别的线程这时销毁贴图 / 池，没有引用的后端贴图当场拆掉，回放线程随后用的就是拆掉的句柄。与 rp_buf.c 的回放窗口同一条规矩：
// 窗口开着、放出来自别的线程 → 进待放链，窗口收尾一并放（后端按引用计数退役）；窗口外或同线程照旧当场放。
// 核心这边的表项、视图照常撤：只有后端句柄晚放。窗口只记「开了没有」，漏了配对的 end 下一次完整的 begin / end 自愈。
// 待放链的节点按句柄预备：句柄建好、发布之前就备好节点（建不出节点就当建失败），换存储先备下一个；放出路径只挂链、不分配。
// 按需落回接走的句柄（gland_forget：x->g 置空、由落回项持有）不经这里，由落回在录完拷贝后放（后端等用完）。
// 开窗口的线程按线程记（最多 HOLD_N 条：回放线程一份，窗口外录命令的 ReadTexels 一份）：异步回放下两份窗口可能同时开着，
//   只记一个「开了没有」会被后开的覆盖、先关的那边把另一边的窗口一起关掉。放出来自不在窗口里的线程、或另有别的线程开着窗口 → 进待放链。
//   每条线程只记开 / 关（不计数）：同线程漏了 end，下一次完整的 begin / end 自愈；rp_res_reset 清空。
enum { HOLD_N = 4 };
static pthread_t g_hold_tid[HOLD_N]; static uint8_t g_hold_on[HOLD_N]; static int g_hold_over;   // g_hold_over：表满时开的窗口数（当作别的线程开着）
static struct tex_limbo *g_limbo;
static int hold_other(void) {   // 持 g_rmu：有别的线程开着窗口
    if (g_hold_over) return 1;
    for (int i = 0; i < HOLD_N; i++) if (g_hold_on[i] && !pthread_equal(g_hold_tid[i], pthread_self())) return 1;
    return 0;
}
static void tex_handle_release(struct rp_tex *x) {
    nvn_gpu_tex g = x->g;
    x->g = NULL;
    if (!g) return;
    if (x->lnode && hold_other()) {
        struct tex_limbo *n = x->lnode; x->lnode = NULL;
        n->g = g; n->next = g_limbo; g_limbo = n;
        return;
    }
    nvn_gpu_tex_release(g);
}
static int tex_spare_node(struct rp_tex *x) {
    if (!x->lspare) x->lspare = calloc(1, sizeof *x->lspare);
    return x->lspare != NULL;
}
// 旧句柄放掉（或进待放链）之后挂新句柄：节点用换之前备好的那个
static void tex_adopt_handle(struct rp_tex *x, nvn_gpu_tex next) {
    if (!x->lnode) { x->lnode = x->lspare; x->lspare = NULL; }
    x->g = next;
}
static void tex_nodes_free(struct rp_tex *x) { free(x->lnode); free(x->lspare); x->lnode = x->lspare = NULL; }
static void tex_limbo_drain(struct tex_limbo *n) {
    while (n) { struct tex_limbo *nx = n->next; nvn_gpu_tex_release(n->g); free(n); n = nx; }
}
void rp_tex_hold_begin(void) {
    pthread_mutex_lock(&g_rmu);
    int slot = -1;
    for (int i = 0; i < HOLD_N && slot < 0; i++) if (g_hold_on[i] && pthread_equal(g_hold_tid[i], pthread_self())) slot = i;
    for (int i = 0; i < HOLD_N && slot < 0; i++) if (!g_hold_on[i]) slot = i;
    if (slot >= 0) { g_hold_tid[slot] = pthread_self(); g_hold_on[slot] = 1; } else g_hold_over++;
    pthread_mutex_unlock(&g_rmu);
}
void rp_tex_hold_end(void) {
    pthread_mutex_lock(&g_rmu);
    int found = 0, open = 0;
    for (int i = 0; i < HOLD_N; i++) {
        if (g_hold_on[i] && pthread_equal(g_hold_tid[i], pthread_self())) { g_hold_on[i] = 0; found = 1; }
        open |= g_hold_on[i];
    }
    if (!found && g_hold_over) g_hold_over--;
    struct tex_limbo *take = NULL;
    if (!open && !g_hold_over) { take = g_limbo; g_limbo = NULL; }   // 别的窗口还开着：待放的留到最后一个窗口关
    pthread_mutex_unlock(&g_rmu);
    tex_limbo_drain(take);
}

static void tex_replace_storage(struct rp_tex *x, nvn_gpu_tex next) {
    tex_bytes_drop(x);
    vf_drop_of(x);
    for (int r = 0; r < g_ntreg && x->nreg > 0; r++)
        if (g_treg[r].of == x) treg_drop_view(&g_treg[r]);
    rev_uid(x->uid);
    tex_handle_release(x);
    tex_adopt_handle(x, next);
    x->uid = ++g_tex_uid;
    rev_uid(x->uid);
    ser_gen_bump();
    g_pool_backing_gen++;
    pool_change_locked(__atomic_add_fetch(&g_treg_gen, 1, __ATOMIC_RELEASE), 0, 0, 0);
    rp_dirty_all();
}

static int tex_require_plain(struct rp_tex *x, nvn_gpu_cmd c) {
    if (!nvn_gpu_tex_bc1_unwrap) return 1;
    if (!tex_spare_node(x)) return 0;   // 换存储要先备好新句柄的节点
    nvn_gpu_tex next = NULL;
    int result = nvn_gpu_tex_bc1_unwrap(c, x->g, &next);
    if (result > 0) tex_replace_storage(x, next);
    return result >= 0;
}

static int bc1_replay_format(int format) {
    return format == NVN_FORMAT_RGBA_DXT1 || format == NVN_FORMAT_RGBA_DXT1_SRGB;
}

// 提交失败时录入的快照可能没有执行，下次使用从客体重新上传。
void rp_res_xfer_aborted(uint64_t sub) {
    if (g_bc1_upload_sub != sub && g_tex_bytes_upload_sub != sub) return;
    pthread_mutex_lock(&g_rmu);
    g_sample_content++;
    atomic_fetch_add_explicit(&g_pool_backing_gen, 1, memory_order_relaxed);
    for (size_t i = 0; i < g_by_serial.cap; i++) {
        struct rp_tex *x = nvn_hm_val_at(&g_by_serial, i);
        if (!x || (x->bc1_upload_sub != sub && x->byte_upload_sub != sub) || x->gpu_written) continue;
        x->bc1_upload_sub = 0;
        x->byte_upload_sub = 0;
        tex_bytes_drop(x);
        // 丢掉的那次上传已推进页代号（x->stamp）、重记逐页散列，脏行 / 脏页快路会判「没再写过」而不传：清 uploaded 走整张重传
        if (x->cpu) { x->check_dirty = 1; x->uploaded = 0; }
        else x->need_init = 1;
        rev_uid(x->uid);
    }
    pthread_mutex_unlock(&g_rmu);
}

// 块线性 CPU 贴图的逐页散列（同苹果端 nvn_mtl.m NvPkg ph：一页被写过不等于内容变了——游戏常把整片原样重写一遍，
//   0100F2C0115B6000 走动中一张 5120x5120 的 BC 贴图每次被写大半张，原先每次整张重传约 17.8 MB）。
//   只在重传时记（首传不算，载入时几百张贴图不多付散列）；散列在加保护、取代号之后、读内容之前算：之后的写下次照样查得到，
//   最坏是多传一次，不会漏传。页按这张贴图的字节截（首尾页里别的数据不进散列）。
static int bl_static_ok(const tex_t *t) {   // upload_bl_dirty 与记散列共用的排布条件（与是否传过 / 跟踪无关的那部分）
    if (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE)) return 0;
    if (t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_3D || t->d.target == NVN_TEXTURE_TARGET_BUFFER || t->d.target == NVN_TEXTURE_TARGET_1D ||
        t->d.target == NVN_TEXTURE_TARGET_1D_ARRAY || t->d.target == NVN_TEXTURE_TARGET_2D_MULTISAMPLE || t->d.target == NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY) return 0;
    int bw = 1, bh = 1; const int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    return bpb > 0 && !(64 % bpb) && !bc1_replay_format(t->d.format);
}
static uint64_t bl_page_hash(const uint8_t *s, size_t n) {
    uint64_t h = 1469598103934665603ull; size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, s + i, 8); h = (h ^ w) * 1099511628211ull; }
    for (; i < n; i++) h = (h ^ s[i]) * 1099511628211ull;
    return h;
}
static void bl_page_span(const tex_t *t, size_t k, const uint8_t **lo, size_t *n) {   // 第 k 个宿主页里属于这张贴图的字节
    const uintptr_t P = nvn_dirty_page_size(), a = (uintptr_t)t->mem, first = a & ~(P - 1), e = a + t->L.size;
    uintptr_t s = first + k * P, f = s + P; if (s < a) s = a; if (f > e) f = e;
    *lo = (const uint8_t *)s; *n = f > s ? (size_t)(f - s) : 0;
}
static size_t bl_npages(const tex_t *t) {
    const uintptr_t P = nvn_dirty_page_size(), a = (uintptr_t)t->mem;
    return t->L.size && P ? (size_t)((((a + t->L.size - 1) & ~(P - 1)) - (a & ~(P - 1))) / P + 1) : 0;
}
static void bl_ph_drop(struct rp_tex *x) { free(x->ph); x->ph = NULL; x->nph = 0; }
static void bl_ph_all(const tex_t *t, struct rp_tex *x) {   // 整张重传前（已加保护、取代号）记全部页
    const size_t np = bl_npages(t);
    if (!np || np > UINT32_MAX) { bl_ph_drop(x); return; }
    if (x->nph != np) { bl_ph_drop(x); x->ph = malloc(np * sizeof *x->ph); if (!x->ph) return; x->nph = (uint32_t)np; }
    for (size_t k = 0; k < np; k++) { const uint8_t *lo; size_t n; bl_page_span(t, k, &lo, &n); x->ph[k] = bl_page_hash(lo, n); }
}
static int upload_all(const tex_t *t, struct rp_tex *x, nvn_gpu_cmd c, int track) {
    tex_bytes_drop(x);
    rp_perf_add(RP_PERF_TEX_UP_N, 1); rp_perf_add(RP_PERF_TEX_UP_KB, t->L.size / 1024);
    { const char *why = NULL; int lc = x->sparse ? 0 : linear_class(t, &why, 1);   // 真要传：线性渲染目标也按线性逐行拷（见 linear_class）   // 线性：走下面 nvn_deswizzle 的逐行拷贝（源行距由公共布局解释）；虚拟池里的 SPARSE 标志不是线性族
        if (lc < 0) { nvn_unimpl("tex", why, t); return -1; }
        uint64_t lo, hi;
        if (lc > 0 && (!t->pool || !tex_window(t, &lo, &hi))) { nvn_unimpl("tex", "linear_range_outside_pool", t); return -1; } }
    int bw = 1, bh = 1; int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb) { nvn_unimpl("fmt", "upload_unknown_format", t); return -1; }
    uint64_t wlo, whi; tex_window(t, &wlo, &whi);   // 在途写检查 / 写跟踪 / 客体源同一段：只罩池里那段
    nvn_gpu_caps cp; nvn_gpu_caps_get(&cp);
    const int gpu = (cp.caps & NVN_GPU_CAP_GPU_DESWIZZLE) &&
        !(t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE)) &&
        t->d.samples <= 1 && t->d.target != NVN_TEXTURE_TARGET_BUFFER;
    const int candidate = (cp.caps & NVN_GPU_CAP_BC1_SNAPSHOT) && nvn_gpu_tex_bc1_snapshot && !x->prefer_plain && !x->sparse &&
        bc1_replay_format(t->d.format) && rp_fold_1d_target(t->d.target) == t->d.target;
    // 这段池还有尚未落地的 GPU 写，CPU 地址的内容是旧的。当前契约只能接 CPU 快照，拒绝上传并留待重试。
    // 先于取源与武装：-2 每次重试都不付池外副本的拷贝、也不动日志游标与保护。
    if ((gpu || candidate) && rp_buf_gpu_pending((uint64_t)(uintptr_t)(t->mem + wlo), whi - wlo)) {
        nvn_unimpl("tex", "gpu_deswizzle_pending_pool_write", t); return -2;
    }
    // GPU 写过、还只在宿主存储里的内容先落回这段游戏内存（gland_*）：暂存还没做完就推迟，同上面的在途缓冲写
    if (!x->sparse && gland_pull(t, x, x->gl_defer < GLAND_DEFER_MAX) == -2) {
        if (++x->gl_defer == GLAND_DEFER_MAX) { char b_[200]; snprintf(b_, sizeof b_, "【黄】按需落回：序号 %llu 连续推迟满 %d 次，这次不等、照游戏内存现有字节传，暂存做完当场落", (unsigned long long)t->serial, (int)GLAND_DEFER_MAX); nvn_plat_log(NVN_PLAT_LOG_WARN, "tex", b_); }
        nvn_unimpl("tex", "gpu_land_pending", t); return -2; }
    x->gl_defer = 0;
    // 非线性的布局伸出池子（真机：存储偏移 -1；宿主用例：128x64x64 三维贴图 2 MiB 放在 1 MiB 的池里）：从 rp_tex_src 的副本反交织，池外按 0，不越界读
    uint8_t *part = NULL; const uint8_t *src = NULL;
    uint64_t st = 0, vg = 0, miss = 0; int armed = 1;
    if (x->sparse) {   // 虚拟池贴图：先取映射代号、给背后的物理页加保护、取写代号，再按页表读：取代号之后的映射 / 写下次查得到
        vg = nvn_sparse_gen();
        if (track) { nvn_sparse_protect(t->pool, (uint64_t)(uintptr_t)t->mem, t->L.size); st = nvn_dirty_now(); }
        x->span = NULL; x->log_ok = 0;   // 页表上的物理页不在这张贴图自己的跟踪区间里：核对走 sparse_clean
        if (!(part = sparse_read(t, &miss))) { nvn_unimpl("limit", "tex_sparse_copy_alloc", t); return -1; }
        src = part;
    } else {
        src = rp_tex_src(t, &part);
        if (!src) { nvn_unimpl("limit", "tex_outside_pool_copy_alloc", t); return -1; }
        if (track) { tex_log_arm(x, t); nvn_dirty_protect(t->mem + wlo, whi - wlo); st = nvn_dirty_now(); x->span = nvn_dirty_span(t->mem + wlo, whi - wlo); armed = tex_pages_armed(x, t); }   // 先保护、取代号、再读：取代号之后的写下次查得到
        if (track && x->ever_uploaded && !part && !wlo && whi == t->L.size && bl_static_ok(t)) bl_ph_all(t, x); else bl_ph_drop(x);   // 重传：记逐页散列（见 bl_ph_all）
    }
    struct tex_byte_cache *byte_cache = NULL;
    if (track && !x->sparse && bw > 1 && bh > 1 && !wlo && whi == t->L.size &&
        t->L.size && t->L.size <= TEX_BYTES_ONE_MAX && armed && x->log_ok) {
        if (g_tex_bytes_on < 0) g_tex_bytes_on = nvn_plat_flag("nvk_tex_byte_equal", 2);
        if (g_tex_bytes_on == 1 || (g_tex_bytes_on == 2 && rp_auto_probe(&g_tex_auto))) {
            byte_cache = tex_bytes_capture(x, t, st);
            // Charge every capture attempt, including cold textures that are never read again.
            if (g_tex_bytes_on == 2) rp_auto_observe(&g_tex_auto, 0, t->L.size, 0);
        }
        if (byte_cache) src = byte_cache->bytes;
    }
    uint32_t levels = t->d.levels ? t->d.levels : 1, layers = t->L.layers ? t->L.layers : 1;
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    const int one_d = t->d.target == NVN_TEXTURE_TARGET_1D || t->d.target == NVN_TEXTURE_TARGET_1D_ARRAY;   // 一维每层一行；一维数组的 height 是层数，不是行数（#1810）
    uint8_t *tmp = NULL; size_t cap = 0; int rc = 0;
    if (candidate) {
        nvn_gpu_tex next = NULL;
        if (!tex_spare_node(x)) { rc = -2; goto done; }
        int encoded = nvn_gpu_tex_bc1_snapshot(c, x->g, src, t->L.size, t->serial, &next);
        if (encoded < 0) { rc = -2; goto done; }
        if (next) tex_replace_storage(x, next);
        if (encoded > 0) {
            g_bc1_upload_sub = x->bc1_upload_sub = rp_sub_serial();
            goto done;
        }
        // 快照无法完整准备时，普通上传前确保仍使用原解码格式。
        if (!tex_require_plain(x, c)) { rc = -2; goto done; }
    }
    if (gpu) {
        // 客体存储按窗口源交后端（伸出池时 src 是副本：池内照拷、池外按 0），后端照布局全长读不越界；
        // 每级、每层分别建 GPU 解排命令。线性与稀疏仍走已有路径。
        // 后端校验 / 暂存失败不粘滞命令缓冲、报 rc：具名记一笔，本张照原样走下面 CPU 上传；x->uploaded 只在 rc==0 时设。
        nvn_gpu_rc grc = { .code = NVN_GPU_OK };
        for (uint32_t l = 0; l < levels && nvn_gpu_ok(grc); l++) for (uint32_t y = 0; y < layers && nvn_gpu_ok(grc); y++)
            grc = nvn_gpu_tex_upload_blocklinear(c, x->g, l, y, &t->L, src, t->L.size);   // 每次只拷 (l, y) 那一段子资源
        if (nvn_gpu_ok(grc)) { up_bytes_add(t->L.size); goto done; }   // 各级各层合起来 = 整张一次 L.size（逐级逐层记整张会乘上级数 × 层数）
        nvn_unimpl("tex", "gpu_deswizzle_backend_fail", t);
    }
    for (uint32_t l = 0; l < levels && !rc; l++) {
        uint32_t w = t->d.width >> l, h = one_d ? 1 : t->d.height >> l, dp = is3d ? t->d.depth >> l : 1;
        if (!w) w = 1;
        if (!h) h = 1;
        if (!dp) dp = 1;
        size_t pitch = (size_t)((w + (uint32_t)bw - 1) / (uint32_t)bw) * (size_t)bpb, rows = (h + (uint32_t)bh - 1) / (uint32_t)bh, img = pitch * rows * dp;
        if (img > cap) { uint8_t *n = realloc(tmp, img); if (!n) { rc = -1; break; } tmp = n; cap = img; }
        for (uint32_t y = 0; y < layers; y++) {
            const uint64_t dz0 = rp_fr_perf_on() ? res_now() : 0;
            if (nvn_deswizzle(&t->d, l, y, src, tmp, pitch)) { nvn_unimpl("tex", "deswizzle_failed", t); rc = -1; break; }
            if (dz0) rp_perf_add(RP_PERF_TEX_DESW_NS, res_now() - dz0);
            NVNcopyRegion r = {0, 0, 0, (int)w, (int)h, (int)dp};
            nvn_gpu_tex_upload(c, x->g, l, y, &r, tmp, pitch, img); up_bytes_add(img);
        }
    }
done:
    if (rc) bl_ph_drop(x);   // 没传成：散列不代表 GPU 上的内容
    free(tmp); free(part);
    if (byte_cache) {
        if (rc) tex_bytes_free(byte_cache);
        else {
            x->byte_cache = byte_cache;
            tex_bytes_promote(byte_cache);
            g_tex_bytes_upload_sub = x->byte_upload_sub = rp_sub_serial();
            x->byte_upload_epoch = byte_cache->failure_epoch;
        }
    }
    if (!rc) note_tex_upload(x);
    if (!rc && track) { x->stamp = st; x->uploaded = 1; x->unarmed = !armed; if (!armed) rp_perf_add(RP_PERF_TEX_UNARMED, 1); g_uploads++; g_tl_uploads++; g_tl_up_serial = t->serial; g_tl_up_how = 1 | (x->log_ok ? 4 : 0) | (x->unarmed ? 8 : 0); }   // 加保护没落地：下一次必重传（rp_tex_resolve）
    if (x->sparse && !rc) {
        x->vgen = vg; x->nruns = 0;   // 重传之后第一次检查整段走，按新的 vgen / stamp 重建物理段缓存
        static _Atomic int said;
        if (atomic_fetch_add(&said, 1) < 6) {
            char m[320];
            snprintf(m, sizeof m, "texture ser=%llu %ux%u format %#x levels %u in a virtual pool: its %llu bytes are read through the page table (what the game mapped there; %llu bytes have no page and read as 0), as the Apple side does",
                     (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, t->d.levels, (unsigned long long)t->L.size, (unsigned long long)miss);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "tex", m);
        }
    }
    return rc;
}

// 线性单级二维 CPU 贴图只重传被写过的行。真机：一款游戏每帧用 CPU 改一张 4096x8192 线性 R8 贴图的一小块，
//   按「有一页脏就整张重传」每帧传 32 MB、取贴图视图持锁约 25 ms（帧时间一半）。线性排布里一页对应连续若干行，
//   按脏页位图（nvn_dirty_written_pages）把连续的脏页换成行区间逐段上传。
//   顺序同 upload_all：先重新保护、取新代号，再按旧代号取位图、读内容——取位图之后的写，下次照样查得到。
//   返回 0 = 已按行传完；-1 = 不适用（没传过 / 不是线性单级二维 / 不被跟踪 / 脏行过半），调用方整张传；1 = 失败。
static int upload_linear_dirty(const tex_t *t, struct rp_tex *x, nvn_gpu_cmd c) {
    const char *why = NULL;
    // 上次取源时仍有可写页，稍后的写可能没推进页代号。整张重传后才能再用脏行位图。
    if (x->unarmed) return -1;
    if (!x->uploaded || !x->span || t->d.levels > 1 || t->L.layers > 1 || t->d.target != NVN_TEXTURE_TARGET_2D || linear_class(t, &why, 0) <= 0) return -1;
    int bw = 1, bh = 1; int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (bpb <= 0 || bw != 1 || bh != 1) return -1;
    const uint32_t w = t->d.width, rows = t->d.height;
    const size_t row_bytes = (size_t)w * (size_t)bpb, len = t->L.size;
    if (!rows || !len) return -1;
    const uint64_t sp = len / rows;   // 源行距：同 nvn_deswizzle 的 move_linear（L.size / 行数）
    const size_t P = nvn_dirty_page_size();
    if (sp < row_bytes || !P) return -1;
    const uintptr_t a = (uintptr_t)t->mem, first = a & ~(uintptr_t)(P - 1);
    const size_t npg = (size_t)(((a + len - 1) & ~(uintptr_t)(P - 1)) - first) / P + 1;
    uint64_t *bits = calloc((npg + 63) / 64, sizeof *bits);
    if (!bits) return -1;
    tex_log_arm(x, t);   // 同 upload_all：先起游标再加保护；游标之前的写由下面按旧代号取的位图接住
    nvn_dirty_protect(t->mem, len);
    const uint64_t st = nvn_dirty_now();
    const int armed = tex_pages_armed(x, t);   // 读内容之前查：之后才重新只读的页不能证明中间那次写已读到
    long n = nvn_dirty_written_pages(x->span, t->mem, len, x->stamp, bits, npg);
    if (n < 0 || (size_t)n != npg) { free(bits); return -1; }
    // 脏页 → 行区间（合并相邻）；脏行过半就整张传，省得逐段的固定开销反而更贵
    uint32_t nrun = 0, dirty_rows = 0; uint32_t (*run)[2] = NULL; size_t cap = 0;
    for (size_t k = 0; k < npg; ) {
        if (!(bits[k >> 6] >> (k & 63) & 1)) { k++; continue; }
        size_t k1 = k; while (k1 + 1 < npg && (bits[(k1 + 1) >> 6] >> ((k1 + 1) & 63) & 1)) k1++;
        uintptr_t lo = first + k * P, hi = first + (k1 + 1) * P;
        if (lo < a) lo = a;
        if (hi > a + len) hi = a + len;
        uint32_t r0 = (uint32_t)((lo - a) / sp), r1 = (uint32_t)(((hi - a) + sp - 1) / sp);
        if (r1 > rows) r1 = rows;
        if (nrun && run[nrun - 1][1] >= r0) { if (r1 > run[nrun - 1][1]) { dirty_rows += r1 - run[nrun - 1][1]; run[nrun - 1][1] = r1; } }
        else if (r1 > r0) {
            if (nrun == cap) { size_t nc = cap ? cap * 2 : 16; void *nr = realloc(run, nc * sizeof *run); if (!nr) { free(run); free(bits); return 1; } run = nr; cap = nc; }
            run[nrun][0] = r0; run[nrun][1] = r1; nrun++; dirty_rows += r1 - r0;
        }
        k = k1 + 1;
    }
    free(bits);
    if ((uint64_t)dirty_rows * 2 > rows) { free(run); return -1; }
    uint8_t *tmp = NULL; size_t tcap = 0; int rc = 0;
    for (uint32_t i = 0; i < nrun; i++) {
        const uint32_t r0 = run[i][0], nr = run[i][1] - r0;
        const size_t img = row_bytes * nr;
        if (img > tcap) { uint8_t *nt = realloc(tmp, img); if (!nt) { rc = 1; break; } tmp = nt; tcap = img; }
        for (uint32_t y = 0; y < nr; y++) memcpy(tmp + (size_t)y * row_bytes, (const uint8_t *)t->mem + (uint64_t)(r0 + y) * sp, row_bytes);
        NVNcopyRegion r = {0, (int)r0, 0, (int)w, (int)nr, 1};
        nvn_gpu_tex_upload(c, x->g, 0, 0, &r, tmp, row_bytes, img); up_bytes_add(img);
        rp_perf_add(RP_PERF_TEX_UP_ROWS, nr);
    }
    free(tmp); free(run);
    if (rc) return 1;
    if (nrun) note_tex_upload(x);   // 脏页核对后实际没有上传任何行时，只刷新同步代号
    rp_perf_add(RP_PERF_TEX_UP_PART, 1);
    x->stamp = st; x->unarmed = !armed; if (!armed) rp_perf_add(RP_PERF_TEX_UNARMED, 1); g_uploads++; g_tl_uploads++; g_tl_up_serial = t->serial; g_tl_up_how = 2 | (x->log_ok ? 4 : 0) | (x->unarmed ? 8 : 0);
    return 0;
}

// 块线性 CPU 贴图只重传被写过的页装的那些纹素矩形。真机（王国之泪走动，f2c-texslow1）：一张 5120x5120、7 级的 BC 贴图游戏边走边往里写几页，
//   原先每次整张解排、上传约 35 MB，提交线程一次 13–41 毫秒、走动中 85 次，占走动段取贴图慢的 75%（GPU 还要整张再做一遍 BC 解码）。
// 换算同苹果端 nvn_mtl.m tex_bytes_rects：一层里各级依次排；一级是若干块行，一块 = 1 个 GOB 宽（64 字节 × 8 行格式块）× 2^tileH 个 GOB 高，
//   块行内逐个 GOB 列排。所以一个块行里的一段字节 = 一串 GOB 列 = 一个纹素矩形（整块行高）。三维 / 深分块 / 多重采样：整级。
typedef struct { uint32_t level, layer, x, y, w, h; } bl_rect;
typedef struct { bl_rect *r; uint32_t n, cap; int oom; } bl_rects;
static void bl_rect_add(bl_rects *L, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (L->n) {   // 相邻页落在同一块行的接着的 GOB 列：并成一个
        bl_rect *p = &L->r[L->n - 1];
        if (p->level == level && p->layer == layer && p->y == y && p->h == h && x >= p->x && x <= p->x + p->w) { if (x + w > p->x + p->w) p->w = x + w - p->x; return; }
    }
    if (L->n == L->cap) { uint32_t nc = L->cap ? L->cap * 2 : 32; bl_rect *nr = realloc(L->r, nc * sizeof *nr); if (!nr) { L->oom = 1; return; } L->r = nr; L->cap = nc; }
    L->r[L->n++] = (bl_rect){level, layer, x, y, w, h};
}
// 存储字节 [lo, hi) 碰到的纹素矩形（级、层、x、y、w、h，纹素）。返回 0 = 换算不了（整级的情况，调用方整张传）
static int bl_bytes_rects(const tex_t *t, uint64_t lo, uint64_t hi, bl_rects *L) {
    int bw = 1, bh = 1; const int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (bpb <= 0 || 64 % bpb) return 0;
    const unsigned layers = t->L.layers ? t->L.layers : 1, nl = t->d.levels ? t->d.levels : 1;
    const uint64_t ls = t->L.layer_size ? t->L.layer_size : t->L.size;
    for (unsigned y = 0; y < layers; y++) for (unsigned l = 0; l < nl; l++) {
        const uint64_t a = (uint64_t)y * ls + nvn_tex_level_offset(&t->d, l), e = l + 1 < nl ? (uint64_t)y * ls + nvn_tex_level_offset(&t->d, l + 1) : (uint64_t)(y + 1) * ls;
        if (hi <= a || lo >= e) continue;
        uint32_t w = t->d.width >> l, h = t->d.height >> l; if (!w) w = 1; if (!h) h = 1;
        unsigned th = 0, td = 0; nvn_tex_level_tiles(&t->d, l, &th, &td); const uint32_t gobs = nvn_tex_level_gobs(&t->d, l);
        if (td || !gobs) return 0;
        const uint64_t blk = 512ull << th, row = (uint64_t)gobs * blk, b0 = (lo > a ? lo : a) - a, b1 = (hi < e ? hi : e) - a;
        const uint32_t cw = (uint32_t)(64 / bpb) * (uint32_t)bw, rh = (8u << th) * (uint32_t)bh;   // 一个 GOB 列 / 一个块行跨的纹素
        for (uint64_t r = b0 / row; r * row < b1; r++) {
            const uint64_t r0 = r * row, c0 = ((b0 > r0 ? b0 : r0) - r0) / blk, c1 = ((b1 < r0 + row ? b1 : r0 + row) - r0 + blk - 1) / blk;
            const uint32_t x = (uint32_t)(c0 * cw), yy = (uint32_t)(r * rh);
            if (x < w && yy < h) { uint32_t rw = (uint32_t)((c1 - c0) * cw); if (rw > w - x) rw = w - x; bl_rect_add(L, l, y, x, yy, rw, rh < h - yy ? rh : h - yy); }
        }
    }
    return !L->oom;
}
static int gland_overlaps(const tex_t *t) {   // 持 g_rmu：这张贴图那段有还没落回游戏内存的 GPU 写（gland_pull 会等的项）
    const uintptr_t a = (uintptr_t)t->mem, e = a + t->L.size;
    for (unsigned i = 0; i < g_ngst; i++) { const struct gland_st *s = &g_gst[i]; const uintptr_t sa = (uintptr_t)s->t.mem, se = sa + s->t.L.size;
        if (se > a && sa < e && s->st != GL_LANDED) return 1; }
    return 0;
}
// 返回 0 = 已按矩形传完；-1 = 不适用（没传过 / 不被跟踪 / 线性 / 三维、多重采样、深分块 / BC1 快照 / 内部分辨率 / 伸出池子 / 有待落回的 GPU 写 / 脏页过半），调用方整张传；1 = 失败
static int upload_bl_dirty(const tex_t *t, struct rp_tex *x, nvn_gpu_cmd c) {
    if (!x->uploaded || !x->span || x->sparse || x->rs || !t->mem || !bl_static_ok(t)) return -1;
    uint64_t wlo, whi; tex_window(t, &wlo, &whi);
    if (wlo || whi != t->L.size || gland_overlaps(t)) return -1;
    int bw = 1, bh = 1; const int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    const size_t len = t->L.size, P = nvn_dirty_page_size();
    if (!len || !P) return -1;
    const uintptr_t a = (uintptr_t)t->mem, first = a & ~(uintptr_t)(P - 1);
    const size_t npg = bl_npages(t);
    uint64_t *bits = calloc((npg + 63) / 64, sizeof *bits);
    if (!bits) return -1;
    tex_log_arm(x, t);   // 同 upload_all / upload_linear_dirty：先起游标再加保护、取代号，再按旧代号取位图、读内容
    nvn_dirty_protect(t->mem, len);
    const uint64_t st = nvn_dirty_now();
    const int armed = tex_pages_armed(x, t);
    const long n = nvn_dirty_written_pages(x->span, t->mem, len, x->stamp, bits, npg);
    if (n < 0 || (size_t)n != npg) { free(bits); return -1; }
    // 记过逐页散列（重传过）：被写的页里字节没变的不传（同苹果端 ph），散列随之更新为现在的内容
    if (x->ph && x->nph == npg)
        for (size_t k = 0; k < npg; k++) if (bits[k >> 6] >> (k & 63) & 1) {
            const uint8_t *lo; size_t m; bl_page_span(t, k, &lo, &m);
            const uint64_t h = bl_page_hash(lo, m);
            if (h == x->ph[k]) bits[k >> 6] &= ~(1ull << (k & 63)); else x->ph[k] = h;
        }
    bl_rects L = {0}; uint64_t dirty = 0; int ok = 1;
    for (size_t k = 0; k < npg && ok; ) {
        if (!(bits[k >> 6] >> (k & 63) & 1)) { k++; continue; }
        size_t k1 = k; while (k1 + 1 < npg && (bits[(k1 + 1) >> 6] >> ((k1 + 1) & 63) & 1)) k1++;
        uintptr_t lo = first + k * P, hi = first + (k1 + 1) * P;
        if (lo < a) lo = a;
        if (hi > a + len) hi = a + len;
        dirty += hi - lo;
        ok = bl_bytes_rects(t, lo - a, hi - a, &L);
        k = k1 + 1;
    }
    free(bits);
    if (!ok || dirty * 2 > len) { free(L.r); return -1; }   // 变的过半：整张传省得逐块的固定开销（upload_all 会重记散列）
    tex_bytes_drop(x);   // 整张的字节缓存跟不上局部更新：同 upload_all 先丢
    uint8_t *tmp = NULL; size_t tcap = 0; int rc = 0;
    for (uint32_t i = 0; i < L.n && !rc; i++) {
        const bl_rect *r = &L.r[i];
        const uint32_t xb = r->x / (uint32_t)bw, yb = r->y / (uint32_t)bh, wb = (r->w + (uint32_t)bw - 1) / (uint32_t)bw, hb = (r->h + (uint32_t)bh - 1) / (uint32_t)bh;
        const size_t pitch = (size_t)wb * (size_t)bpb, img = pitch * hb;
        if (img > tcap) { uint8_t *nt = realloc(tmp, img); if (!nt) { rc = 1; break; } tmp = nt; tcap = img; }
        if (nvn_deswizzle_rect(&t->d, r->level, r->layer, t->mem, xb * (uint32_t)bpb, yb, (uint32_t)pitch, hb, tmp, pitch)) { nvn_unimpl("tex", "deswizzle_rect_failed", t); rc = 1; break; }
        NVNcopyRegion cr = {(int)r->x, (int)r->y, 0, (int)r->w, (int)r->h, 1};
        nvn_gpu_tex_upload(c, x->g, r->level, r->layer, &cr, tmp, pitch, img); up_bytes_add(img);
    }
    const uint32_t nrect = L.n;
    free(tmp); free(L.r);
    if (rc) { bl_ph_drop(x); return 1; }   // 没传完：散列已按新内容更新，丢掉，下次整张传、重记
    if (nrect) { note_tex_upload(x); rp_perf_add(RP_PERF_TEX_BL_PART, 1); rp_perf_add(RP_PERF_TEX_BL_KB, dirty / 1024); }
    else rp_perf_add(RP_PERF_TEX_BL_SAME, 1);   // 被写的页字节全没变：不传，只刷新同步代号
    x->stamp = st; x->unarmed = !armed; if (!armed) rp_perf_add(RP_PERF_TEX_UNARMED, 1); g_uploads++; g_tl_uploads++; g_tl_up_serial = t->serial; g_tl_up_how = 2 | (x->log_ok ? 4 : 0) | (x->unarmed ? 8 : 0);
    return 0;
}

// ---------- 新建存储的初始内容（nvn_mtl.m tex_init_fill @3670、tex_zero_fill @3345 / @4297） ----------
// Switch 上贴图就是内存池里那段内存：建贴图之前池里放着什么，贴图一开始就是什么。游戏把文件读进 CPU 不能访问的池再在上面建贴图，
// 之后不会再有任何通知——不在建图时取一次，这类贴图永远是空的。取不了 / 不该取的，新图清零（宿主的新图内容没有定义）。
// 与 iOS 的差：没有按页的 GPU 写账（gpw_stale：别的贴图的 GPU 写盖过、客体内存里已经过时的那些字节不取），这里整段照取；
// 判全 0 时不跳过游戏没碰过的页（iOS mem_any_touched 靠 mincore；安卓上换出的页同样报不在内存，不能当 0）。
static int fmt_nonfinite(const tex_t *t) {   // 浮点格式的存储里有 Inf / NaN（iOS fill_nonfinite）；只看池里那段（池外按 0，不是 Inf / NaN）
    const uint8_t *p = t->mem; uint64_t lo, hi; tex_window(t, &lo, &hi);
    switch (t->d.format) {
    case NVN_FORMAT_R11G11B10F: for (uint64_t i = (lo + 3) / 4; i < hi / 4; i++) { uint32_t v; memcpy(&v, p + i * 4, 4); if (((v >> 6) & 31) == 31 || ((v >> 17) & 31) == 31 || ((v >> 27) & 31) == 31) return 1; } return 0;
    case NVN_FORMAT_R16F: case NVN_FORMAT_RG16F: case NVN_FORMAT_RGBA16F: for (uint64_t i = (lo + 1) / 2; i < hi / 2; i++) { uint16_t v; memcpy(&v, p + i * 2, 2); if (((v >> 10) & 31) == 31) return 1; } return 0;
    case NVN_FORMAT_R32F: case NVN_FORMAT_RG32F: case NVN_FORMAT_RGBA32F: for (uint64_t i = (lo + 3) / 4; i < hi / 4; i++) { uint32_t v; memcpy(&v, p + i * 4, 4); if (((v >> 23) & 255) == 255) return 1; } return 0;
    default: return 0;
    }
}
static int init_from_storage(const tex_t *t) {
    if (!t->mem || !t->pool || (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || t->has_layout) return 0;
    if (t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_BUFFER || fmt_depth(t->d.format)) return 0;
    int no_cpu = (t->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) != 0;
    if (no_cpu && (t->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE)) return 0;   // CPU 不能访问的池里带压缩提示的贴图：那段内存对 CPU 可能没有意义
    if (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE)) return 0;   // 线性 / 稀疏的上传还没接（upload_all 记账）
    { uint64_t lo, hi; tex_window(t, &lo, &hi); if (!mem_any(t->mem + lo, hi - lo)) return 0; }   // 只扫池里那段：池外按 0（rp_tex_src）
    if (no_cpu && fmt_nonfinite(t)) return 0;   // 游戏写不了这种池：里面的 Inf / NaN 是别人留下的，不是数据
    return 1;
}
static uint64_t g_new_sizes[64]; static int g_new_nsizes;   // 诊断读数：这一窗口里新建贴图的宽高（只在提交线程记，呈现线程取时可能少看一条，不要紧）
static void new_size_note(uint32_t w, uint32_t h) { uint64_t k = (uint64_t)w << 32 | h; for (int i = 0; i < g_new_nsizes; i++) if (g_new_sizes[i] == k) return; if (g_new_nsizes < 64) g_new_sizes[g_new_nsizes++] = k; }
int rp_res_new_sizes_take(void) { int n = g_new_nsizes; g_new_nsizes = 0; return n; }
static _Thread_local int g_attach_intent;   // 正在给颜色附件取视图（rp_view_for_attach）
// 填零能不能交给第一个通道的清零载入：zero_fill 会填的格式里，只有一级一层的二维图（一个附件视图盖住整张图）
static int zero_deferrable(const tex_t *t) {
    int bw = 1, bh = 1; int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb || bw != 1 || bh != 1 || fmt_depth(t->d.format) || t->d.samples > 1) return 0;
    return t->d.target == NVN_TEXTURE_TARGET_2D && t->d.levels <= 1 && t->L.layers <= 1;
}
static void zero_fill(const tex_t *t, struct rp_tex *x, nvn_gpu_cmd c) {
    int bw = 1, bh = 1; int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb || bw != 1 || bh != 1 || fmt_depth(t->d.format) || t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return;   // 压缩 / 深度模板 / 多重采样的不清（同 iOS）
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    const int one_d = t->d.target == NVN_TEXTURE_TARGET_1D || t->d.target == NVN_TEXTURE_TARGET_1D_ARRAY;   // 一维每层一行；一维数组的 height 是层数（#1810）
    uint32_t w0 = t->d.width ? (uint32_t)t->d.width : 1, h0 = one_d ? 1 : t->d.height ? (uint32_t)t->d.height : 1, d0 = is3d && t->d.depth ? (uint32_t)t->d.depth : 1;
    if (x->rs == RS_SCALED) { w0 = x->rs_w; h0 = x->rs_h; }   // 内部分辨率：按存储的实际尺寸清
    size_t need = (size_t)w0 * (size_t)bpb * h0 * d0;   // 第 0 级一层最大
    if (need > (64u << 20)) return;
    uint8_t *z = calloc(1, need); if (!z) return;
    uint32_t levels = t->d.levels ? t->d.levels : 1, layers = t->L.layers ? t->L.layers : 1;
    for (uint32_t l = 0; l < levels; l++) {
        uint32_t w = w0 >> l, h = h0 >> l, dp = d0 >> l;
        if (!w) w = 1;
        if (!h) h = 1;
        if (!dp) dp = 1;
        size_t pitch = (size_t)w * (size_t)bpb;
        NVNcopyRegion r = {0, 0, 0, (int)w, (int)h, (int)dp};
        for (uint32_t y = 0; y < layers; y++) nvn_gpu_tex_upload(c, x->g, l, y, &r, z, pitch, pitch * h * dp);
    }
    free(z);
}

uint32_t rp_storage_srgb_alias(uint32_t f) {
    nvn_gpu_caps cp; nvn_gpu_caps_get(&cp);   // 不缓存：单测换替身后端能力时要跟着变；只在建图和派发图像槽时走，代价一次结构体拷贝
    if (!(cp.caps & NVN_GPU_CAP_STORAGE_SRGB_ALIAS) || (nvn_gpu_format_caps(f) & NVN_GPU_FMT_STORAGE)) return 0;
    uint32_t a = f == NVN_FORMAT_RGBA8_SRGB ? NVN_FORMAT_RGBA8 : f == NVN_FORMAT_RGBX8_SRGB ? NVN_FORMAT_RGBX8
               : f == NVN_FORMAT_BGRA8_SRGB ? NVN_FORMAT_BGRA8 : f == NVN_FORMAT_BGRX8_SRGB ? NVN_FORMAT_BGRX8 : 0;
    return a && (nvn_gpu_format_caps(a) & NVN_GPU_FMT_STORAGE) ? a : 0;
}

static uint32_t usage_of(const tex_t *t, int cpu) {
    uint32_t caps = nvn_gpu_format_caps((uint32_t)t->d.format), u = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_VIEW_FMT;
    // Vulkan 的用途事后补不了，Metal 那边是用到时再升级（tex_upgrade）：能当附件的格式一律带上附件用途
    if ((caps & (NVN_GPU_FMT_RENDER | NVN_GPU_FMT_DEPTH)) && !fmt_compressed(t->d.format)) u |= NVN_GPU_TEX_RENDER;
    // 带图像标志的 sRGB 贴图：本身不能当存储，但后端能按同位宽 UNORM 视图写（rp_storage_srgb_alias），建图时就得带存储用途（事后补不了）
    if ((t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) && ((caps & NVN_GPU_FMT_STORAGE) || rp_storage_srgb_alias((uint32_t)t->d.format))) u |= NVN_GPU_TEX_STORAGE;
    if (cpu) u |= NVN_GPU_TEX_CPU_UPLOAD;
    return u;
}

// 放掉一份存储（持 g_rmu）。三条放存储的路（tex_unref / alias_take_over / 池销毁）都走这里：建在它上面的核心视图先放——
//   按目标取视图的表（g_vf）和贴图号登记表（g_treg）两处。登记表这一处原先只有 alias_take_over 放：另两条路放了存储，
//   登记表里那一项的视图还在，后端贴图被视图引用着拆不掉（只记 released），游戏不重登记那个号就一直占着显存；
//   而且 r->of 成了野指针，下一份存储若分在同一地址，rp_view_by_id 的「序号换了存储」判断（r->of != x）认不出，旧视图接着用。
static void live_remove(struct rp_tex *x) {
    if (x->live_indexed) {
        nvn_hm_del(&g_live, &x->live);
        x->live_indexed = 0;
    }
}
// 序号反查（x->sers）：只在持 g_rmu 时动。满了先剔掉已不指向 x 的过时项，再不够才扩
static void sers_add(struct rp_tex *x, uint64_t serial) {
    if (x->nsers == x->csers) {
        uint32_t k = 0;
        for (uint32_t i = 0; i < x->nsers; i++) if (nvn_hm_get(&g_by_serial, &x->sers[i]) == x) x->sers[k++] = x->sers[i];
        x->nsers = k;
    }
    if (x->nsers == x->csers) {
        uint32_t nc = x->csers ? x->csers * 2 : 4; uint64_t *ns = realloc(x->sers, (size_t)nc * sizeof *ns);
        if (!ns) { x->sers_lost = 1; return; }
        x->sers = ns; x->csers = nc;
    }
    x->sers[x->nsers++] = serial;
}
static void sers_remove(struct rp_tex *x, uint64_t serial) {
    for (uint32_t i = 0; i < x->nsers; i++) if (x->sers[i] == serial) { x->sers[i] = x->sers[--x->nsers]; return; }
}
static void tex_free(struct rp_tex *x) {
    g_pool_backing_gen++;
    zero_pend_set(x, 0);
    if (x->rs == RS_SCALED || x->rs == RS_WOULD) __atomic_fetch_add(&g_rs_live, -1, __ATOMIC_RELAXED);   // 内部分辨率的现存计数跟着存储走
    __atomic_fetch_add(&g_memo_gen, 1, __ATOMIC_RELEASE); rev_uid(x->uid);
    live_remove(x);
    vf_drop_of(x);   // 视图表按存储认视图：存储放掉之前，它名下的视图一并放（序号销毁时不再放，见 g_vf 一节）
    for (int r = 0; r < g_ntreg && x->nreg > 0; r++) if (g_treg[r].of == x) treg_drop_view(&g_treg[r]);
    gland_forget(x);
    tex_handle_release(x); tex_nodes_free(x);   // gland_forget 接走了 x->g 就是空
    g_built--; tex_bytes_drop(x); texdiag_drop(x); free(x->runs); free(x->ph); free(x->sers); free(x);
}
static void tex_unref(struct rp_tex *x) {
    if (--x->users > 0) return;
    live_remove(x);
    if (x->in_alias) return;   // 共用表里的存储由表持有：池销毁时才放（nvn_be_alias_drop_pool）
    tex_free(x);
}

// 新的共用存储占了同一段池内存时，放掉被它盖住的旧条目。照 iOS nvn_mtl.m 的 alias_take_over，两条规则：
//   ① 没有贴图对象指着（users == 0）：同池、存储区间重叠、描述不同、闲置满 ALIAS_IDLE 次提交 → 放。在 NVN 上那段内存现在归新贴图，
//      旧的那张只是没人再能叫到的一份拷贝。闲置窗口保住「每帧 Finalize 再按同描述重建」的瞬态目标（靠同描述再查到同一份）。
//   ② 还有对象指着：它自己最近 ALIAS_IDLE 次提交里没被 GPU 写过，并且在它最后一次被用 / 被写之后，另一张与它存储重叠的贴图被 GPU 写了
//      → 也放（Switch 上几张贴图建在同一段内存就共用那些字节，别的贴图写过去，它的内容就没了）。对象下次再用时按新存储重建，
//      初始内容照新建存储的规矩取。
// 不搬的后果（真机，一款带动态分辨率的 3D 游戏）：十来个渲染目标在同一批偏移上每帧换一个宽高（1617x910、1604x902、1607x904…），
// 每个宽高是一个并存的贴图对象、表里一个新条目，只进不出——标题画面一分钟后端贴图 297 → 2299 张、显存 8.7 GB，手机内存吃光、游戏被杀。
// iOS 的同类事故：一款游戏的阴影图几乎每帧换尺寸，同一偏移 429 张深度贴图。持 g_rmu。
enum { ALIAS_IDLE = 16 };
static int alias_overwritten(const alias_key *a, uint64_t size, uint64_t since) {   // 重叠区间在 since 之后是否有 GPU 写
    const int64_t lo = a->off, hi = a->off + (int64_t)size;
    for (uint32_t i = 0; i < g_alias.cap; i++) {
        const struct rp_tex *y = nvn_hm_val_at(&g_alias, i);
        if (!y || y->wrote <= since) continue;
        alias_key k; memcpy(&k, nvn_hm_key_at_c(&g_alias, i), sizeof k);
        if (k.pool != a->pool || k.off >= hi || k.off + (int64_t)y->size <= lo) continue;
        return 1;
    }
    return 0;
}
// 普通线性采样图可以和渲染目标住在同一个池里。共用表继续按存储找图，
// 只给尚无 GPU 写入的区间启用客体行上传及后续脏页跟踪。
static int mixed_pool_linear_source(const tex_t *t, const alias_key *k) {
    if (!(t->d.flags & NVN_TEXTURE_FLAGS_LINEAR) ||
        (t->d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_VIDEO_DECODE)) ||
        fmt_depth(t->d.format)) return 0;
    const char *why;
    return linear_class(t, &why, 0) > 0 && !alias_overwritten(k, t->L.size, 0);
}
// 接管：同一池里和新存储重叠、闲置够了（或还有对象指着但已被别的写覆盖）的旧存储出表、放掉。
// 先整表扫一遍挑出要放的（挑的判据只看各自的状态，不受同批别的出表影响），再一遍扫序号表把指着它们的序号一并撤掉，最后逐个出表、放存储。
// 原先每放一个就从共用表头重扫、每个还有对象指着的再各扫一遍序号表（指着它的序号每撤一个又从头扫），重叠的多时是平方级：
//   平板 / PC 实测一次整张清贴图前的接管 19 条、409 毫秒，PC 上最长一次 88 秒（清贴图分步计时 nvk_clear_tm）。
uint64_t g_alias_scan_slots;   // 宿主单测：接管扫过的格数（共用表 + 序号表；不含判「已被盖」的 alias_overwritten）
struct alias_victim { alias_key k; struct rp_tex *x; };
static int cmp_uptr(const void *a, const void *b) { uintptr_t x = *(const uintptr_t *)a, y = *(const uintptr_t *)b; return (x > y) - (x < y); }
static void alias_take_over(const alias_key *nk, uint64_t nsize) {
    if (!nsize) return;
    const int64_t lo = nk->off, hi = nk->off + (int64_t)nsize;
    const uint64_t now = rp_sub_serial() + 1;
    struct alias_victim stack_v[16], *v = stack_v; uint32_t nv = 0, capv = 16, busy = 0; int keep_busy = 0;
    g_alias_scan_slots += g_alias.cap;
    for (uint32_t i = 0; i < g_alias.cap; i++) {
        struct rp_tex *x = nvn_hm_val_at(&g_alias, i);
        if (!x) continue;
        alias_key k; memcpy(&k, nvn_hm_key_at_c(&g_alias, i), sizeof k);
        if (k.pool != nk->pool || !memcmp(&k, nk, sizeof k) || k.off >= hi || k.off + (int64_t)x->size <= lo) continue;
        if (x->seen && now - x->seen < ALIAS_IDLE) continue;
        if (x->users > 0) {   // ②
            const uint64_t last = x->seen > x->wrote ? x->seen : x->wrote;
            if ((x->wrote && now - x->wrote < ALIAS_IDLE) || !alias_overwritten(&k, x->size, last)) continue;
        }
        if (nv == capv) {   // 很少超过 16 条：超了才上堆
            struct alias_victim *nvp = malloc((size_t)capv * 2 * sizeof *nvp);
            if (!nvp) break;   // 分配失败：这次少放几条，下次接管再放
            memcpy(nvp, v, (size_t)nv * sizeof *nvp); if (v != stack_v) free(v); v = nvp; capv *= 2;
        }
        v[nv].k = k; v[nv].x = x; nv++; busy += x->users > 0;
    }
    if (busy) {   // 指着这些存储的序号都出表：对象下次用到时重建。先收键再删（删除会挪动别的格）
        // 按各存储自己记的序号（x->sers）收，只看这几份存储名下的序号，不扫整张序号表（序号表只增不缩，长局里上百万格）；
        // 有一份记账丢过（sers_lost）才退回整表扫一遍：要放的按地址排好、二分查
        uint32_t nk_ = 0, capk = 0; uint64_t *keys = NULL; int lost = 0;
        for (uint32_t a = 0; a < nv; a++) if (v[a].x->users > 0 && v[a].x->sers_lost) lost = 1;
        uintptr_t stack_b[16], *bx = NULL; uint32_t nb = 0;
        if (lost) {
            bx = busy <= 16 ? stack_b : malloc((size_t)busy * sizeof *bx);
            if (!bx) keep_busy = 1;
            for (uint32_t a = 0; bx && a < nv; a++) if (v[a].x->users > 0) bx[nb++] = (uintptr_t)v[a].x;
            if (bx) qsort(bx, nb, sizeof *bx, cmp_uptr);
        }
#define TAKE_KEY(kp) do { if (nk_ == capk) { uint32_t nc = capk ? capk * 2 : 64; uint64_t *nkp = realloc(keys, (size_t)nc * sizeof *nkp); if (!nkp) { keep_busy = 1; break; } keys = nkp; capk = nc; } memcpy(&keys[nk_++], (kp), sizeof *keys); } while (0)
        if (bx) {
            g_alias_scan_slots += g_by_serial.cap;
            for (uint32_t q = 0; q < g_by_serial.cap && !keep_busy; q++) {
                struct rp_tex *y = nvn_hm_val_at(&g_by_serial, q);
                if (!y || !y->users) continue;
                const uintptr_t yk = (uintptr_t)y;
                if (!bsearch(&yk, bx, nb, sizeof *bx, cmp_uptr)) continue;
                TAKE_KEY(nvn_hm_key_at(&g_by_serial, q));
            }
        } else if (!lost) {
            for (uint32_t a = 0; a < nv && !keep_busy; a++) {
                struct rp_tex *x = v[a].x;
                if (x->users <= 0) continue;
                g_alias_scan_slots += x->nsers;
                for (uint32_t i = 0; i < x->nsers && !keep_busy; i++) if (nvn_hm_get(&g_by_serial, &x->sers[i]) == x) TAKE_KEY(&x->sers[i]);
            }
        }
#undef TAKE_KEY
        // 收键分配失败：还有对象指着的这批这次不放（序号表不动），只放闲置的，下次接管再来
        if (!keep_busy) {
            for (uint32_t a = 0; a < nk_; a++) { if (nvn_hm_del(&g_by_serial, &keys[a])) { nvn_hm_del(&g_cpu_ser, &keys[a]); rev_ser(keys[a]); } }   // 同一序号在名单里重复出现时只撤一次
            for (uint32_t a = 0; a < nv; a++) if (v[a].x->users > 0) { v[a].x->users = 0; v[a].x->nsers = 0; g_alias_dead++; }
        }
        free(keys); if (bx && bx != stack_b) free(bx);
    }
    for (uint32_t a = 0; a < nv; a++) {
        if (v[a].x->users > 0) continue;   // 只有 keep_busy 时会剩下
        nvn_hm_del(&g_alias, &v[a].k);
        tex_free(v[a].x); ser_gen_bump(); g_alias_taken++;
    }
    if (v != stack_v) free(v);
}

// 弱链接[replay]：rp_tex_clear_active
// 弱链接[replay]：rp_pass_tex_clear_before_tex
#pragma weak rp_tex_clear_active
#pragma weak rp_pass_tex_clear_before_tex
// 弱链接[replay]：rp_pass_tex_clear_xfer
#pragma weak rp_pass_tex_clear_xfer
// 待折的整图清除（rp_pass，安卓 0f590ee1a / f5aca0651）：解析存储前按实际取用兑现。会进通道代码，只能在不持 g_rmu 时调——
//   鸿蒙把解析改成调用方持锁（tex_resolve_locked），这一步挪到各持锁解析入口拿锁之前（tex_resolve / view_for / rp_view_by_id）
static int tex_clear_pending(nvn_gpu_cmd c) { return c && rp_pass_tex_clear_before_tex && &rp_tex_clear_active && rp_tex_clear_active; }
static void tex_clear_before(const tex_t *t, nvn_gpu_cmd c) { if (tex_clear_pending(c)) rp_pass_tex_clear_before_tex(c, t); }
static nvn_gpu_cmd tex_upload_cmd(const tex_t *t, struct rp_tex *x) {
    if (rp_pass_tex_clear_xfer && rp_pass_tex_clear_xfer(NULL,
            &(struct rp_tex_clear_access){.tex = t, .image = x->g}))
        x->up_sub = rp_sub_serial();
    return rp_xfer_cmd(&x->up_sub);
}

static nvn_gpu_tex_desc tex_desc(const tex_t *t, int cpu) {
    nvn_gpu_tex_desc d = {.d = t->d, .usage = usage_of(t, cpu),
                         .swz = t->set_swz && t->swz != SWZ_IDENTITY ? t->swz : 0};
    rp_fold_1d_desc(&d.d);
    return d;
}

static int afbc_candidate(const tex_t *t) {
    // 按原始目标选择二维表面；1D 在宿主折成高为 1 的 2D，仍须保留它的原始建图用途。
    switch (t->d.target) {
    case NVN_TEXTURE_TARGET_2D:
    case NVN_TEXTURE_TARGET_2D_ARRAY:
    case NVN_TEXTURE_TARGET_CUBEMAP:
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY:
        break;
    default:
        return 0;
    }
    return t->d.samples <= 1 && !(t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) &&
           (!t->pool || !(t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) &&
           !fmt_depth(t->d.format) && !fmt_compressed(t->d.format) &&
           (nvn_gpu_format_caps(t->d.format) & NVN_GPU_FMT_RENDER);
}

// 能在首次当存储图像绑定时换底补上存储用途的贴图（rp_tex_ensure_storage）：没带图像标志（NVN_TEXTURE_FLAGS_IMAGE）的贴图建图时不带存储用途，
//   Switch 硬件写图像不看这个标志（游戏照样把它当图像写），苹果在首次图像绑定前 tex_upgrade 补可写用途（nvn_mtl.m img_wr_note）。这里同口径：
//   换一份带存储用途的存储、GPU 拷过已有内容。纹素缓冲 / 多重采样 / 稀疏 / 深度 / 压缩格式不换（存储用途做不到）。
//   虚拟池里的贴图照换：换底是 GPU 端拷存储，不经 CPU（真机：虚拟池里的 sRGB 渲染目标按 RGBA8 视图当图像写，排除虚拟池时整笔跳过、每帧约 1 次）。
//   贴图本身的格式不必能当存储：游戏常经改格式的视图写（BGRA8 贴图按 RGBA8 视图写，Adreno 740 的 BGRA8 不能当存储）。后端有 EXTENDED_USAGE
//   （NVN_GPU_CAP_STORAGE_SRGB_ALIAS，Vulkan 1.1 核心）时建图带存储用途、按各视图的格式判能不能写；视图格式能不能存储由 image_resolve 先判过
static int storage_any_format(void) {
    nvn_gpu_caps cp; nvn_gpu_caps_get(&cp);   // 不缓存：单测换替身后端能力时要跟着变（同 rp_storage_srgb_alias）
    return !!(cp.caps & NVN_GPU_CAP_STORAGE_SRGB_ALIAS);
}
static int storage_upgrade_candidate(const tex_t *t) {
    switch (t->d.target) {
    case NVN_TEXTURE_TARGET_1D: case NVN_TEXTURE_TARGET_1D_ARRAY: case NVN_TEXTURE_TARGET_2D: case NVN_TEXTURE_TARGET_2D_ARRAY:
    case NVN_TEXTURE_TARGET_3D: case NVN_TEXTURE_TARGET_CUBEMAP: case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY:
        break;
    default:
        return 0;
    }
    return t->d.samples <= 1 && !(t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) &&
           !fmt_depth(t->d.format) && !fmt_compressed(t->d.format) &&
           ((nvn_gpu_format_caps(t->d.format) & NVN_GPU_FMT_STORAGE) || storage_any_format());
}

static nvn_gpu_tex create_dense(const tex_t *t, nvn_gpu_tex_desc d) {
    nvn_gpu_tex g = NULL;
    nvn_gpu_err err = {0};
    const uint64_t before = res_now();
    const nvn_gpu_rc result = nvn_gpu_tex_create(&d, &g, &err);
    rp_perf_add(RP_PERF_RES_MAKE, res_now() - before);
    if (!nvn_gpu_ok(result)) {
        char name[48];
        snprintf(name, sizeof name, "tex_create_fmt_%#x_target_%d", (unsigned)t->d.format, t->d.target);
        if (nvn_unimpl("gpu", name, t) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err.why);
        return NULL;
    }
    return g;
}

// 拿 g_rmu（采样帧里记等锁的时间）。
static void res_lock(void) {
    // 分时抽样（#1103）：原先每次解析都取 3 次时钟（世界稳态每帧至少 2148 次），现在只在采样帧里计时（见 rp_exec.h 的 rp_tm）。
    if (!rp_tm()) { pthread_mutex_lock(&g_rmu); return; }
    const uint64_t r0_ = res_now();
    pthread_mutex_lock(&g_rmu);
    rp_perf_add(RP_PERF_RES_LOCK, res_now() - r0_);
}
static _Thread_local int g_gland_in_sync;   // 同步落回后从头重取的那一次：再推迟就照旧返回空，不再同步（防来回）
// 从没传过的存储被推迟（-2）：同步落回做成了就从头重取一次（仍持 g_rmu，gland_sync 本来就在锁里做）；做不到照旧返回空（调用方具名跳过）
static struct rp_tex *tex_resolve_locked(const tex_t *t, nvn_gpu_cmd c, int plain);
static _Thread_local int g_res_frec_gpu;
// 帧回放核对：同址共享表里有帧回放载回的存储（同录制时内容只在 GPU 上的那份），本帧却另建了一份（多半内容空白）——录制时它们共用一张图，
//   回放没共用就是画面错的来处。记次数，前 8 次逐条打出对象、格式、尺寸与没共用的原因（持 g_rmu 调）
static uint64_t g_frec_share_miss;
static void frec_share_miss(const tex_t *t, const struct rp_tex *r, int cpu, int share) {
    if (g_frec_share_miss++ >= 8) return;
    char b[300]; snprintf(b, sizeof b, "【红】帧回放：序号 %llu（格式 %#x %ux%ux%u 标志 %#x）与载回的序号 %llu 同址同描述，却另建了一份存储：首用判成 CPU 贴图 %d、可共用 %d、载回那份归 GPU %d",
                          (unsigned long long)t->serial, (unsigned)t->d.format, t->d.width, t->d.height, t->d.depth, (unsigned)t->d.flags, (unsigned long long)r->src.serial, cpu, share, r->gpu_written);
    nvn_plat_log(NVN_PLAT_LOG_RED, "frec", b);
}
uint64_t rp_res_frec_share_miss(void) { pthread_mutex_lock(&g_rmu); const uint64_t n = g_frec_share_miss; pthread_mutex_unlock(&g_rmu); return n; }   // 帧回放载回录下的 GPU 内容（rp_res_frec_tex_put）：新建的存储按「内容归 GPU」建，不按游戏内存猜成 CPU 贴图
static struct rp_tex *deferred_first_use(const tex_t *t, nvn_gpu_cmd c, int plain) {
    if (!g_gland_in_sync && gland_sync(t)) {
        g_gland_in_sync = 1; struct rp_tex *x = tex_resolve_locked(t, c, plain); g_gland_in_sync = 0;
        return x;
    }
    return NULL;
}


// 解析存储。调用方持 g_rmu，本函数从头到尾不放锁：返回的 x 到调用方放锁为止都在表里、没被放掉。
// 要在存储上建视图的调用方必须在同一次持锁里把视图建完再放锁——放了锁再按序号重查一次，中间别的线程 Finalize 这张贴图
// （rp_res_tex_gone）就查不到了：取不到视图，开通道失败，这一笔绘制被整笔跳过（#205）。NULL = 没有可用的存储（已记账）。
static struct rp_tex *tex_resolve_locked(const tex_t *t, nvn_gpu_cmd c, int plain) {
    if (!t || !t->serial) return NULL;
    const int tm_ = rp_tm();
    const uint64_t r1_ = tm_ ? res_now() : 0;
    struct rp_tex *x = nvn_hm_get(&g_by_serial, &t->serial);
    if (!x) {
        rp_perf_add(RP_PERF_RES_NEW, 1); new_size_note(t->d.width, t->d.height);
        int track_linear = 0;
        int sp = 0, cpu = g_res_frec_gpu ? 0 : cpu_content(t, &sp);
        // 线性目标（nvk_linear_upload）：既被 CPU 填、又被当目标写，同存储同描述的对象照旧共用一张后端图
        const char *lin_why = NULL;
        const int share = !cpu || (linear_rt_only(t) && linear_rt_upload_on() && linear_class(t, &lin_why, 0) > 0);
        alias_key k; alias_key_of(&k, t);
        live_key lk;
        int live = live_key_of(&lk, t);
        if (live) x = nvn_hm_get(&g_live, &lk);
        struct rp_tex *retained = t->pool ? nvn_hm_get(&g_alias, &k) : NULL;
        // 首用按内容猜成 CPU 贴图（cpu_content 的内容启发：游戏内存有非零字节、推断记下的 CPU 写等），但同址布局相容（共享表键）的存储 GPU 写过、
        //   游戏内存这段自转为 GPU 写过以来字节没变、这个序号也没被显式 WriteTexels 写过：内容是 GPU 的，接过那一份（同 mark_cpu 的判据）。
        //   游戏先 Finalize 旧对象（同址同描述的活索引随之撤掉，存储留在共享表）、再在同址建新对象时就走这里：旧做法另建一份、
        //   从游戏内存上传，GPU 算出的图丢了（草的法线图整张读成 0）
        struct rp_tex *const retained0 = retained;   // 帧回放核对用：过滤之前的同址共享表命中
        if (retained && !share && !gpu_content_kept(retained, t)) retained = NULL;
        if (!x) x = retained;   // 同存储同描述的另一个对象已经建过：共用
        if (!x && retained0 && retained0->frec) frec_share_miss(t, retained0, cpu, share);
        if (!x) {
            track_linear = !cpu && mixed_pool_linear_source(t, &k);
            nvn_gpu_tex_desc d = tex_desc(t, cpu || track_linear);   // tex_desc 里折一维：后端没有一维目标，一维 → 高 1 的二维，一维数组 → 二维数组（#1810）
            uint8_t afbc = 0; uint32_t learned = 0;
            if (!sp && afbc_rt_supported() && afbc_candidate(t)) {
                learned = afbc_key_usage(&k, 0);
                if (learned || g_afbc_key_count < AFBC_RT_KEYS) {
                    afbc = 1;
                    // 存储用途可能让可变格式颜色图禁用压缩。G925 的 3 张全高清颜色图去掉该位后，
                    // 查询从 DISABLED 变为 DEFAULT；G710 的 55 张候选中有 44 张始终未绑存储图像。
                    // 首次 IMAGE 绑定前再换底，保留此前各子资源上的写入。
                    d.usage &= ~NVN_GPU_TEX_STORAGE;
                    d.usage |= learned;
                    if (learned & NVN_GPU_TEX_STORAGE) d.usage |= NVN_GPU_TEX_RT_ANY_FORMAT;
                    if (!(learned & (NVN_GPU_TEX_STORAGE | NVN_GPU_TEX_RT_ANY_FORMAT)))
                        d.usage |= NVN_GPU_TEX_RT_FORMAT_LIST;
                }
            }
            nvn_gpu_tex g = create_dense(t, d);   // 建不出来已在 create_dense 里记账（首次带后端原因）
            if (!g) return NULL;
            x = calloc(1, sizeof *x);
            struct tex_limbo *ln = x ? calloc(1, sizeof *ln) : NULL;
            if (!ln) { free(x); nvn_gpu_tex_release(g); nvn_unimpl("oom", "texture_state_allocation", t); return NULL; }   // 句柄还没发布：当场放
            x->lnode = ln; x->g = g;
            x->afbc_rt = afbc; x->afbc_usage = d.usage; x->storage_swz = d.swz; x->has_storage = !!(d.usage & NVN_GPU_TEX_STORAGE);
            if (x->afbc_rt) {
                if (x->has_storage) atomic_fetch_add_explicit(&g_afbc_premarked, 1, memory_order_relaxed);
                else atomic_fetch_add_explicit(&g_afbc_created, 1, memory_order_relaxed);
            }
            x->cpu = (uint8_t)cpu; x->sparse = (uint8_t)sp; x->mem = t->mem; x->size = t->L.size; x->need_init = 1; x->uid = ++g_tex_uid; g_built++;
            rp_tex_first_use(t->serial, rp_frame());   // 诊断（nvk_hitch_log）：建贴图 → 首次使用的帧差
            if (rp_rs_on()) x->gd = d;   // 内部分辨率：换存储时照这份描述建
            if (g_in_pool_build) g_pool_tex_made++;
            if (live) memcpy(&x->live, &lk, sizeof lk);
        }
        if (share && t->pool && !retained) {
            alias_take_over(&k, t->L.size);
            nvn_hm_put(&g_alias, &k, x);
            x->in_alias = 1;
        }
        if (live && !x->live_indexed && !memcmp(&lk, &x->live, sizeof lk)) {
            nvn_hm_put(&g_live, &lk, x);
            x->live_indexed = 1;
        }
        if (x->in_alias) x->seen = rp_sub_serial() + 1;
        x->users++;
        if (track_linear) x->cpu = 1;
        nvn_hm_put(&g_by_serial, &t->serial, x); sers_add(x, t->serial); ser_gen_bump(); rev_ser(t->serial); x->src = *t; x->has_src = 1;
    }
    if (plain && c && bc1_replay_format(t->d.format) && nvn_gpu_tex_bc1_unwrap) {
        x->prefer_plain = 1;
        if (!tex_require_plain(x, c)) return NULL;
    }
    if (x->need_init && c) {   // 刚建的存储：CPU 贴图走下面的上传；其余的取一次存储里现有的内容，取不了的清零
        x->need_init = 0;
        if (!x->cpu && !x->gpu_written) {
            const uint64_t up_sub0 = x->up_sub;   // 推迟时什么也没录：还原，免得重取时被当成「本次提交已同步过」录进主段
            nvn_gpu_cmd xc = tex_upload_cmd(t, x);
            if (xc) {   // 三段分别计时：扫存储定来源 / 整张上传 / 整张填零
                uint64_t i0_ = res_now(); int from = init_from_storage(t); uint64_t i1_ = res_now(); rp_perf_add(RP_PERF_RES_SCAN, i1_ - i0_);
                int zero = !from;
                if (from) { zero = upload_all(t, x, xc, 0); uint64_t i2_ = res_now(); rp_perf_add(RP_PERF_RES_UP, i2_ - i1_); up_ns_add(i2_ - i1_); rp_perf_add(RP_PERF_RES_UPN, 1); i1_ = i2_;
                    if (zero == -2) { x->need_init = 1; x->up_sub = up_sub0; return deferred_first_use(t, c, plain); } }
                if (zero && g_attach_intent && zero_deferrable(t)) { zero_pend_set(x, 1); rp_perf_add(RP_PERF_RES_ZDEFER, 1); }
                else if (zero) { zero_fill(t, x, xc); rp_perf_add(RP_PERF_RES_ZERO, res_now() - i1_); rp_perf_add(RP_PERF_RES_ZERON, 1); }
            }
        }
    }
    if (x->zero_pending && !g_attach_intent && c) {   // 待清零没被通道取走（开通道失败），现在有别的用途要它：照旧填零
        nvn_gpu_cmd xc = tex_upload_cmd(t, x);
        if (xc) { zero_pend_set(x, 0); if (!x->gpu_written) { zero_fill(t, x, xc); rp_perf_add(RP_PERF_RES_ZERON, 1); } }
    }
    if (x->rs == RS_SCALED && x->cpu) {   // 内部分辨率：游戏用 CPU 写了缩放存储的内容（WriteTexels 等）。下面要按原尺寸整张重传：先换回原尺寸存储，内容不用带
        rs_cpu_back_locked(t, x);
    }
    if (x->cpu && !x->gpu_written && c && t->mem) {
        // 池镜像有在途的缓冲写时，客体字节还没回写。下一次使用再取，避免上传旧值。
        if (x->in_alias && (t->d.flags & NVN_TEXTURE_FLAGS_LINEAR) &&
            rp_buf_gpu_pending((uintptr_t)t->mem, t->L.size)) {
            x->check_dirty = 1;
            nvn_unimpl("tex", "linear_pending_pool_write", t);
            return NULL;
        }
        if (x->byte_upload_sub && x->byte_upload_epoch != tex_bytes_failure_epoch()) {
            // 淘汰了字节缓存也要重试这份可能未录成的内容。
            x->byte_upload_sub = 0;
            tex_bytes_drop(x);
            x->check_dirty = 1;
            x->uploaded = 0;   // 同 rp_res_xfer_aborted：这次上传的页代号与散列不作数，整张重传
        }
        // 内容核对按「全局写代号」只做一次（同 rp_buf.c 的页核对快路）：代号没动 = 上次核对之后游戏没写过任何被跟踪的页。
        // 段号进键：换段（新一次提交）必重核一次——「一次提交里游戏不能改 GPU 正在读的贴图」只对一次提交成立。
        // 映射代际进键：换底 / 重新登记后旧句柄与保护状态都不作数（同 rp_buf 的 seen_map）。
        // 虚拟池贴图（x->sparse）没有自己的跟踪区间；映射代号也进键：只映射、没写任何页时写代号不动，但贴图的内容已经变了。
        const uint64_t now0 = nvn_dirty_now(), map0 = nvn_dirty_mapping_generation(), seg0 = rp_seg_serial(), vg0 = x->sparse ? nvn_sparse_gen() : 0;
        if (tex_epoch_on() && x->uploaded && (x->span || x->sparse) && !x->check_dirty && x->check_epoch == now0 && x->check_seg == seg0 && x->check_map == map0
            && x->check_vgen == vg0 && !nvn_dirty_tracking_unreliable()) {
            rp_perf_add(RP_PERF_TEX_EPOCH, 1);
        } else {
            if (x->uploaded && (x->span || x->sparse) && !x->check_dirty) rp_perf_add(RP_PERF_TEX_EPOCH_MISS, 1);   // 具备纪元快路条件但未命中
            if (!x->sparse) {
                uint64_t wlo, whi; tex_window(t, &wlo, &whi);   // 同 upload_all：只跟踪池里那段
                x->span = nvn_dirty_span(t->mem + wlo, whi - wlo);   // 换底 / 重新登记后重取句柄（NULL = 不再被跟踪，照旧每次都查）
            }
            if (!x->uploaded || x->check_dirty || (x->sparse ? !sparse_clean(x, t) : tex_content_dirty(x, t))) {
                const uint64_t up_sub0 = x->up_sub;   // 推迟时什么也没录：还原（同上）
                nvn_gpu_cmd xc = tex_upload_cmd(t, x);   // 上传是传输：录进前置段（本次提交里第二次上传才回主段）
                if (g_texdiag_on < 0) g_texdiag_on = nvn_plat_flag("nvk_tex_reupload_diag", 0) != 0;
                const int diag = xc && g_texdiag_on, first = !x->uploaded;
                const char *trigger = NULL; texdiag_sample sample = {0};
                if (diag) { trigger = first ? "first" : x->check_dirty ? "retry" : !x->span ? "untracked" : nvn_dirty_tracking_unreliable() ? "unreliable" : "dirty"; sample = texdiag_begin(t); }
                const uint64_t u0_ = xc ? res_now() : 0;
                int pr = xc ? upload_linear_dirty(t, x, xc) : 1;   // 线性单级二维：只传脏行（不适用返回 -1 再整张传）
                if (xc && pr < 0) pr = upload_bl_dirty(t, x, xc);   // 块线性：只传脏页装的纹素矩形（不适用返回 -1 再整张传）
                int ur = xc && pr < 0 ? upload_all(t, x, xc, 1) : 0;
                if (xc) up_ns_add(res_now() - u0_);
                int success = xc && (pr == 0 || (pr < 0 && ur == 0));
                if (diag) texdiag_end(&sample, t, x, first, trigger, success);   // 先收尾：回收快照、记事件（-2 延迟也按 unknown_upload 记）
                // 推迟（GPU 写还没落回游戏内存 / 池里有在途的缓冲写，-2 在动存储之前返回）：这次不传，下次取用必重查重传（check_dirty）。
                //   存储里已有内容（传过）就用它画这一笔：读的是写入者自己那份时它就是 GPU 的最新内容，别的情形是上一版内容、晚一帧换新；
                //   返回空会让调用方按 texture_slot_unresolved 整笔不画（普查：一款 3D 游戏开场推迟 24 次、每次缺一整笔）。
                //   从没传过的存储内容未定义：同步落回（deferred_first_use → gland_sync）后从头重取；做不到照旧返回空、具名跳笔
                if (ur == -2) { x->check_dirty = 1; x->up_sub = up_sub0; if (!x->uploaded && !x->ever_uploaded) return deferred_first_use(t, c, plain); }
                if (success) { x->check_epoch = now0; x->check_seg = seg0; x->check_map = map0; x->check_vgen = vg0; x->check_dirty = x->unarmed; }   // 加保护没落地：不算同步，下一次必重查重传
                else x->check_dirty = 1;
            } else { x->check_epoch = now0; x->check_seg = seg0; x->check_map = map0; x->check_vgen = vg0; x->check_dirty = 0; }
        }
    }
    // CPU 内容的存储：上面的纪元快路成立（核对过、没脏、仍被跟踪）时，在同一个（写代号、映射代号、段号）里再取一定还是走快路——按这三个记进备忘
    if (x->zero_pending || x->need_init || x->rs) g_res_volatile = 1;
    else if (x->cpu && !x->gpu_written) {
        // 共用的线性存储每次都要问池镜像有没有在途的缓冲写；字节上传可能要重试的也每次都要问：这两种不看写代号，备忘的键挡不住
        if (!c || !t->mem || !tex_epoch_on() || !x->uploaded || !x->span || x->check_dirty || nvn_dirty_tracking_unreliable() ||
            (x->in_alias && (t->d.flags & NVN_TEXTURE_FLAGS_LINEAR)) || x->byte_upload_sub) g_res_volatile = 1;
        else g_res_cpu = 1;
    }
    if (tm_) rp_perf_add(RP_PERF_RES_INIT, res_now() - r1_);   // 持锁做的全部事（查表 / 新建 / 初始化 / 上传）
    return x;
}
// 宿主用例的替身钩子（弱符号，生产里没有实现）：存储刚解析完、视图还没建。用例在里面让别的线程销毁这张贴图，
// 验证那个线程进不来（解析和建视图之间没放锁）。
void rp_test_tex_resolved(uint64_t serial) __attribute__((weak));
static void tex_resolved_hook(const tex_t *t) { if (rp_test_tex_resolved) rp_test_tex_resolved(t->serial); }
// 只要后端贴图句柄的调用方。放锁之后句柄靠回放窗口保活（见 tex_handle_release）；要建视图的别用这个。
static nvn_gpu_tex tex_resolve(const tex_t *t, nvn_gpu_cmd c, int plain) {
    if (!t || !t->serial) return NULL;
    tex_clear_before(t, c);
    res_lock();
    struct rp_tex *x = tex_resolve_locked(t, c, plain);
    nvn_gpu_tex g = x ? x->g : NULL;
    pthread_mutex_unlock(&g_rmu);
    return g;
}

nvn_gpu_tex rp_tex_resolve(const tex_t *t, nvn_gpu_cmd c) { return tex_resolve(t, c, 0); }
nvn_gpu_tex rp_tex_resolve_plain(const tex_t *t, nvn_gpu_cmd c) { return tex_resolve(t, c, 1); }

// 只在请求的真实用途首次出现时走换底。在主段中拷贝，才能读到本段已经录制的附件写。
static const char *g_replace_why;   // afbc_replace 上一次返回 0 的原因（持 g_rmu 写读），rp_tex_ensure_storage 失败时打出来
static int afbc_replace(const tex_t *t, struct rp_tex *x, nvn_gpu_cmd c, uint32_t add) {
    g_replace_why = NULL;
    if (nvn_gpu_cmd_record_ok && !nvn_gpu_cmd_record_ok(c)) { g_replace_why = "命令流不可录"; return 0; }
    if (!tex_spare_node(x)) { g_replace_why = "备不出句柄节点"; return 0; }   // 换存储要先备好新句柄的节点（tex_replace_storage → tex_adopt_handle）
    nvn_gpu_tex_desc d = tex_desc(t, x->cpu);
    d.usage = (x->afbc_usage | add | NVN_GPU_TEX_RT_ANY_FORMAT) & ~NVN_GPU_TEX_RT_FORMAT_LIST;
    d.swz = x->storage_swz;
    nvn_gpu_tex next = create_dense(t, d);
    if (!next) { g_replace_why = "建新存储失败"; return 0; }
    const int valid = x->uploaded || x->gpu_written || (!x->cpu && !x->need_init && !x->zero_pending);
    if (valid) {
        // 挂起的 ClearTex 仍持有旧图视图；拷贝前兑现重叠清除，避免换底后才写进旧图。
        if (rp_pass_tex_clear_xfer)
            rp_pass_tex_clear_xfer(c, &(struct rp_tex_clear_access){.tex = t, .image = x->g});
        if (!nvn_gpu_tex_copy_storage(c, x->g, next)) {
            nvn_gpu_tex_release(next);
            g_replace_why = "拷旧内容失败";
            return 0;
        }
    }
    tex_replace_storage(x, next);
    x->up_sub = rp_sub_serial(); // 下一次重传也要留在主段，不能越过这次换底拷贝。
    x->afbc_usage = d.usage;
    x->has_storage = !!(d.usage & NVN_GPU_TEX_STORAGE);
    alias_key key;
    alias_key_of(&key, t);
    g_afbc_generation++;
    if (x->afbc_rt) {   // 没带图像标志的普通贴图（storage_upgrade_candidate）也走这里换底：不记进 AFBC 的学习表与计数
        afbc_key_usage(&key, add);
        atomic_fetch_add_explicit(add == NVN_GPU_TEX_STORAGE ? &g_afbc_storage : &g_afbc_format, 1,
                                  memory_order_relaxed);
    }
    return 1;
}

// 存储图像绑定前：贴图的存储还没带存储用途就换底补上（AFBC 颜色图首次 IMAGE 绑定、没带图像标志的贴图，见 storage_upgrade_candidate）。
//   返回 0 = 写不了（换不了底、或后端没有换底能力），调用方按具名原因跳过这笔，不拿没有存储用途的图建存储视图
// 换不了底的原因前 4 次按红行打出（贴图的目标 / 格式 / 采样 / 标志 / 池是否虚拟 / 格式能否存储 / AFBC），调用方只记具名计数分不出是哪条
static void storage_fail_log(const tex_t *t, const char *why) {
    static int said;
    if (said >= 4) return;
    said++;
    char b[256];
    snprintf(b, sizeof b, "存储图像换底失败（%s）：贴图 %llu 目标 %d 格式 %#x %ux%ux%u 采样 %u 标志 %#x 虚拟池 %d 格式可存储 %d 任意格式存储 %d",
             why, (unsigned long long)t->serial, t->d.target, (unsigned)t->d.format, t->d.width, t->d.height, t->d.depth, t->d.samples,
             (unsigned)t->d.flags, t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL),
             !!(nvn_gpu_format_caps(t->d.format) & NVN_GPU_FMT_STORAGE), storage_any_format());
    nvn_plat_log(NVN_PLAT_LOG_RED, "draw", b);
}
int rp_tex_ensure_storage(const tex_t *t, nvn_gpu_cmd c) {
    const int noflag = !(t->d.flags & NVN_TEXTURE_FLAGS_IMAGE);
    if (!c) return !noflag;
    if (!afbc_rt_supported()) {   // 没有换底能力：带图像标志的建图时就有存储用途；没带的写不了
        if (noflag) storage_fail_log(t, "后端没有换底能力");
        return !noflag;
    }
    pthread_mutex_lock(&g_rmu);
    struct rp_tex *x = nvn_hm_get(&g_by_serial, &t->serial);
    if (!x) {
        pthread_mutex_unlock(&g_rmu);
        if (!afbc_candidate(t) && !noflag) return 1;
        if (!tex_resolve(t, NULL, 0)) { storage_fail_log(t, "贴图解析失败"); return 0; }
        pthread_mutex_lock(&g_rmu);
        x = nvn_hm_get(&g_by_serial, &t->serial);
    }
    const int upgrade = x && !x->has_storage && (x->afbc_rt || storage_upgrade_candidate(t));
    const int stuck = x && !x->has_storage && !upgrade && noflag;
    pthread_mutex_unlock(&g_rmu);
    if (stuck) { storage_fail_log(t, "不是换底候选"); return 0; }
    if (!upgrade) return 1;
    // Flush may materialize a parked clear against this exact texture. Recheck after it.
    rp_pass_flush(c);
    pthread_mutex_lock(&g_rmu);
    x = nvn_hm_get(&g_by_serial, &t->serial);
    const int cand = x && (x->afbc_rt || storage_upgrade_candidate(t));
    const int ok = x && (x->has_storage || (cand && afbc_replace(t, x, c, NVN_GPU_TEX_STORAGE)));
    const char *why = ok ? NULL : !x ? "存储已放掉" : !cand ? "不是换底候选" : g_replace_why ? g_replace_why : "换底失败";
    pthread_mutex_unlock(&g_rmu);
    if (why) storage_fail_log(t, why);
    return ok;
}

// 附件取视图发生在 pass_begin_colors 收掉旧通道之后。这里不能再兑现挂起的遍，
// 否则会重入通道构造。通用取视图则先落地旧图上的清除与写入。
static int afbc_view_ready(const tex_t *t, const view_t *v, nvn_gpu_cmd c, int attachment, int pass_closed) {
    if (!v || !v->set_format || v->format == t->d.format || !afbc_rt_supported()) return 1;
    pthread_mutex_lock(&g_rmu);
    struct rp_tex *x = nvn_hm_get(&g_by_serial, &t->serial);
    int need = x && x->afbc_rt ? nvn_gpu_tex_view_format_upgrade(x->g, v->format, attachment) : 0;
    if (need > 0 && c && !pass_closed) {
        pthread_mutex_unlock(&g_rmu);
        rp_pass_flush(c);
        pthread_mutex_lock(&g_rmu);
        x = nvn_hm_get(&g_by_serial, &t->serial);
        need = x && x->afbc_rt ? nvn_gpu_tex_view_format_upgrade(x->g, v->format, attachment) : 0;
    }
    const int ok = !need || (need > 0 && c && afbc_replace(t, x, c, NVN_GPU_TEX_RT_ANY_FORMAT));
    pthread_mutex_unlock(&g_rmu);
    if (!ok) nvn_unimpl("tex", need < 0 ? "afbc_view_format_incompatible" : "afbc_view_format_upgrade", t);
    return ok;
}

int rp_tex_ensure_view_format(const tex_t *t, const view_t *v, nvn_gpu_cmd c, int pass_closed) {
    if (!v || !v->set_format || v->format == t->d.format || !afbc_rt_supported() || !afbc_candidate(t)) return 1;
    return tex_resolve(t, pass_closed ? NULL : c, 0) && afbc_view_ready(t, v, c, 1, pass_closed);
}

// ---------- 按（贴图对象，视图记录）取视图：渲染目标、拷贝端点这些不经贴图号的使用点 ----------
// 表是 128 组 x 8 路：按（键，视图记录）散列到一组，只在这一组的 8 格里找和换。
// 原先是 64 格的环、逐格比：一帧一百多个通道的附件加拷贝端点远超 64 种，环不停轮转，真机一款 3D 游戏每帧新建 228 个后端视图
// （对象读数），后端按视图记的帧缓冲也跟着每帧重建。
// 键（缺省按存储，开关 nvk_vf_key=0 退回按序号）：视图只由（后端贴图，视图记录）决定，与序号无关。游戏每帧把瞬态渲染目标 Finalize 再按同描述重建，
// 每次都是新序号，但共用表（g_alias）查到的是同一份存储；按序号认视图，这些目标的视图每帧作废重建，按视图记的帧缓冲也跟着每帧重建（真机每帧约 28 个新序号、
// 新建视图约 32 个、新建帧缓冲约 38 个）。按存储认：同一份存储换了序号，视图与帧缓冲照用；存储放掉时（tex_unref / alias_take_over / 池销毁）它名下的项一并放。
// 存储用创建序号（uid，只增不回收）认，不用指针：存储释放后新分配可能落在同一地址。
// 容量 1024 组（12-06）：128 组时安卓真机一款游戏长帧段每帧新建视图 820–1206 个、没见过的序号只有 84–94 个——同时在用的（存储，视图记录）
//   远超 1024 格，组内 8 路来回换出、每帧重建视图（帧缓冲跟着重建）。表不扩容搬家：格号被备忘 / 逐笔沿用记着、读者不持锁立记号（g_vf_seen），
//   搬格会让记号落到别的格。存储放掉 / 序号销毁时的整表扫描靠计数短路（rp_tex.nvf / g_vf_nk0），表大了不变慢。
//   实际组数 g_vf_sets 只在复位（表已清空）时读调试开关 nvk_vf_sets：单测设 128 复现「整表钉满走临时视图」的场景，运行中不变。
enum { VF_WAYS = 8, VF_SETS_MAX = 1024, VF_N = VF_SETS_MAX * VF_WAYS };
static uint32_t g_vf_sets = VF_SETS_MAX;
static uint32_t vf_base(uint64_t key, const view_t *v) {
    uint64_t h = key * 0x9E3779B97F4A7C15ull;
    if (v) { const uint8_t *p = (const uint8_t *)v; for (size_t i = 0; i < sizeof *v; i++) h = (h ^ p[i]) * 0x100000001B3ull; }
    return (uint32_t)((h >> 20) % g_vf_sets) * VF_WAYS;
}
static int vf_key_storage(void) { static int on = -1; static unsigned k; if (on < 0 || !(++k & 255)) on = nvn_plat_flag("nvk_vf_key", 1) != 0; return on; }   // 调试开关，缺省 1 = 按存储；0 = 按序号（A/B 与负对照）
// kmode：这一项是按哪种键记的（开关中途改了也不会把两种键的项混着认）；key：按存储时是 of_uid，按序号时是 serial
static struct { uint64_t serial, key, of_uid; view_t v; uint8_t has_v, kmode; nvn_gpu_view view; struct registered_view *owned; struct rp_tex *of; } g_vf[VF_N];
static int g_vf_next;
static int g_vf_nk0;                   // 按序号记的项（kmode 0，调试开关 nvk_vf_key=0）数：序号销毁时据此决定要不要扫整表
static uint32_t g_vf_seen[VF_N];       // 本轮取用记号：等于 g_pin_token 的项已交给调用方，轮转不能放
static uint32_t g_pin_token;
// 窗口内取用数超过环容量时的溢出视图（生产上界：8 颜色 + 深度 + 影子 ≤ 12；这里只是防御）。
// 不进环、由窗口结束时统一放：后端在 pass_begin 里已 cmd_ref，窗口之后不再需要核心持有。
static struct { nvn_gpu_view view; pthread_t tid; } g_pin_tmp[4096];   // tid：建这个临时视图的线程（诊断：被别的线程的窗口收尾放掉时报红）
static int g_npin_tmp;
// 进出取视图窗口不拿锁（开关 nvk_pin_lockfree，缺省 0，每 256 次重读、局内可切）：深度原子加减；深度降到 0 且待放链里确实挂着东西时才拿锁去放。
//   提前放不会发生：放视图的一方（treg_drop_view / vf_drop，持 g_rmu）先推作废代号、再读深度，取视图的一方先加深度、再立记号核代号，
//   四步都是顺序一致，两边至少有一边看得到对方（同原来的备忘协议）。漏放不会发生：挂待放的一方持锁挂、同时加 g_pin_pend；
//   出窗口的一方减到 0 之后再读 g_pin_pend，赶上就放，没赶上（挂的一方读深度早于这次减）就留到下一个窗口结束放（rp_view_pin_pending 可核）。
static int g_pin_lf = -1; static unsigned g_pin_lfk;
static int pin_lf_on(void) { if (g_pin_lf < 0 || !(++g_pin_lfk & 255)) g_pin_lf = nvn_plat_flag("nvk_pin_lockfree", 0) != 0; return g_pin_lf; }
// 诊断（12-06 停帧：钉住临时视图在 pass_begin 登记引用之前被窗口收尾放掉）：每个线程记自己开着几层窗口。
//   线程没开窗口却收窗口 = 多收了一次（会把别人开着的窗口提前收到 0、放掉人家还要用的视图）；临时视图被别的线程的收尾放掉 = 跨线程收尾。
//   两种都报红（首 8 次与 2 的幂次），带收尾方调用点（相对 rp_view_pin_end 的偏移，按导出符号换算）与全局深度。
static __thread int t_pin, t_ntmp;   // 本线程开着几层窗口、本线程建的临时视图还挂着几个
static __thread int t_pool_retired;   // 本线程有池快照待归还
void rp_view_pin_end(void);
static void pin_red(const char *what, unsigned long k, const void *ra, const char *more) {
    if (k > 8 && (k & (k - 1))) return;
    char b[320]; snprintf(b, sizeof b, "【红】钉住窗口：%s（第 %lu 次；收尾方 rp_view_pin_end%+lld；全局深度 %u%s）", what, k,
                          (long long)((intptr_t)ra - (intptr_t)(void *)&rp_view_pin_end), (unsigned)PIN_DEPTH(), more ? more : "");
    nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", b);
}
static void pin_note_end(const void *ra) {   // 收窗口入口（改深度之前）
    if (t_pin > 0) { t_pin--; return; }
    static unsigned long n; pin_red("本线程没开窗口却收窗口（多收一次）", __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED), ra, NULL);
}
// 钉住临时视图归建它的线程：那个线程自己的窗口收到 0 层时放（t_pin），不看全局深度。全局深度是所有线程共用的一个数，
//   任何一条路径多收一次、或别的线程先收尾，都会在本线程窗口还开着、pass_begin 还没登记引用时把它放掉。
//   放出路径只放本线程的项，别的线程的项原样留在表里（压紧）。持 g_rmu。
static void pin_drain_own_tmp_locked(void) {
    const pthread_t me = pthread_self(); int w = 0, rel = 0;
    for (int i = 0; i < g_npin_tmp; i++) {
        if (g_pin_tmp[i].view && pthread_equal(g_pin_tmp[i].tid, me)) { nvn_gpu_view_release(g_pin_tmp[i].view); rel++; }
        else if (g_pin_tmp[i].view) g_pin_tmp[w++] = g_pin_tmp[i];
    }
    g_npin_tmp = w; t_ntmp = 0;
    if (rel) __atomic_sub_fetch(&g_pin_pend, rel, __ATOMIC_SEQ_CST);
}
// 池快照由取用它的提交窗口归还。全局深度被别的线程误减到 0 也不放别人的表。
// 持 g_rmu；owner 为空仅用于会话停止，提交已退出，此时清空全链。
static void pool_retired_drain_locked(const pthread_t *owner) {
    struct pinned_pool_table **link = &g_pinned_pool_tables;
    int released = 0;
    while (*link) {
        struct pinned_pool_table *pin = *link;
        if (owner && !pthread_equal(pin->owner, *owner)) {
            link = &pin->next;
            continue;
        }
        *link = pin->next;
        nvn_gpu_pool_release(pin->table);
        free(pin);
        released++;
    }
    g_npin_pool_tables -= released;
    if (released) __atomic_sub_fetch(&g_pin_pend, released, __ATOMIC_SEQ_CST);
    t_pool_retired = 0;
}
static void pin_own_end(void) {   // 收窗口出口（不持 g_rmu）：本线程最外层窗口结束时归还本线程借用
    if (t_pin || (!t_ntmp && !t_pool_retired)) return;
    pthread_mutex_lock(&g_rmu);
    if (t_ntmp) pin_drain_own_tmp_locked();
    if (t_pool_retired) {
        const pthread_t owner = pthread_self();
        pool_retired_drain_locked(&owner);
    }
    pthread_mutex_unlock(&g_rmu);
}
static void pin_drain_locked(const void *ra) {   // 持 g_rmu、深度为 0：把待放链放空（别的线程的临时视图留给它自己收尾时放）
    pin_drain_own_tmp_locked();
    if (g_npin_tmp) {   // 全局深度到 0 时别的线程还挂着临时视图：它的窗口还开着，说明有人多收了一次（诊断）
        static unsigned long n; char m[64]; snprintf(m, sizeof m, "；别的线程还挂着 %d 个", g_npin_tmp);
        pin_red("全局深度到 0 时别的线程还挂着临时视图（留给它自己收尾时放）", __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED), ra, m);
    }
    while (g_pinned_registered_views) {
        struct registered_view *pin = g_pinned_registered_views;
        g_pinned_registered_views = pin->next;
        nvn_gpu_view_release(pin->view); free(pin);
    }
    while (g_pinned_samps) {
        struct pinned_samp *pin = g_pinned_samps; g_pinned_samps = pin->next;
        nvn_gpu_samp_release(pin->samp); free(pin);
    }
    __atomic_store_n(&g_pin_pend, g_npin_tmp + g_npin_pool_tables, __ATOMIC_SEQ_CST);
}
static void view_pin_begin_locked(void) {   // 持 g_rmu（rp_sample_pin_begin：进窗口与取核对戳在同一次持锁里）
    t_pin++;
    if (__atomic_fetch_add(&g_pin_depth, 1, __ATOMIC_SEQ_CST) == 0) __atomic_fetch_add(&g_pin_token, 1, __ATOMIC_SEQ_CST);
}
static void view_pin_end_locked(const void *ra) {   // 持 g_rmu
    uint32_t d = PIN_DEPTH();
    if (d > 0 && __atomic_sub_fetch(&g_pin_depth, 1, __ATOMIC_SEQ_CST) == 0) {
        __atomic_fetch_add(&g_pin_token, 1, __ATOMIC_SEQ_CST);
        pin_drain_locked(ra);
    }
}
void rp_view_pin_begin(void) {
    if (pin_lf_on()) {
        t_pin++;
        if (__atomic_fetch_add(&g_pin_depth, 1, __ATOMIC_SEQ_CST) == 0) __atomic_fetch_add(&g_pin_token, 1, __ATOMIC_SEQ_CST);
        // 之后取视图时核作废代号的读（备忘命中的 acquire / 沿用的 rev_*）要看得到「放视图的一方在读到深度为 0 之前推过的代号」：
        //   原来进窗口持锁、靠锁保证；不拿锁时靠这道栅栏（C11：顺序一致的修改先于栅栏，栅栏之后的读一定看得到它）
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return;
    }
    pthread_mutex_lock(&g_rmu); view_pin_begin_locked(); pthread_mutex_unlock(&g_rmu);
}
static void census_maybe(void);
void rp_view_pin_end(void) {
    const void *ra = __builtin_return_address(0);
    census_maybe();
    pin_note_end(ra);
    if (pin_lf_on()) {
        uint32_t d = PIN_DEPTH();
        do { if (!d) goto own; } while (!__atomic_compare_exchange_n(&g_pin_depth, &d, d - 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
        if (d != 1) goto own;
        __atomic_fetch_add(&g_pin_token, 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&g_pin_pend, __ATOMIC_SEQ_CST)) goto own;
        pthread_mutex_lock(&g_rmu);
        if (!PIN_DEPTH()) pin_drain_locked(ra);   // 别的窗口又开了：留给它结束时放
        pthread_mutex_unlock(&g_rmu);
    own:
        pin_own_end();
        return;
    }
    pthread_mutex_lock(&g_rmu);
    view_pin_end_locked(ra);
    pthread_mutex_unlock(&g_rmu);
    pin_own_end();
}

// 核对和 pin 在同一把锁下：登记覆写、销毁或换存储要么已经反映在代际里，
// 要么晚于本笔取用点，旧句柄由已有 pin 机制留到本笔编码完成。
static struct rp_sample_stamp sample_stamp_locked(void) {
    return (struct rp_sample_stamp){
        .registry = rp_tex_reg_gen(), .storage = g_ser_gen, .content = g_sample_content,
        .dirty = nvn_dirty_now(), .mapping = nvn_dirty_mapping_generation(), .segment = rp_seg_serial(),
        .failed_upload = tex_bytes_failure_epoch(),
        .blocked = (&rp_tex_clear_active && rp_tex_clear_active) || nvn_dirty_tracking_unreliable()
    };
}
void rp_sample_pin_begin(struct rp_sample_stamp *stamp) {
    pthread_mutex_lock(&g_rmu);
    view_pin_begin_locked();
    *stamp = sample_stamp_locked();
    pthread_mutex_unlock(&g_rmu);
}
int rp_sample_pin_end(const struct rp_sample_stamp *stamp, struct rp_sample_slot *const *slots, size_t count) {
    const void *ra = __builtin_return_address(0);
    pin_note_end(ra);
    pthread_mutex_lock(&g_rmu);
    const struct rp_sample_stamp now = sample_stamp_locked();
    const int valid = PIN_DEPTH() && !now.blocked && !memcmp(stamp, &now, sizeof now);
    if (valid) for (size_t i = 0; i < count; i++) {
        struct rp_sample_slot *slot = slots[i];
        const int tid = slot->tex_id, sid = slot->samp_id;
        if (tid < 0 || tid >= g_ntreg || (g_tpool_n && tid >= g_tpool_n) || sid < 0 || sid >= g_nsreg) continue;
        const treg_t *r = &g_treg[tid];
        const struct rp_tex *x = r->of;
        // 只借登记视图和原采样器。临时视图、零替身、格式回退及它们的诊断都走原取用路径。
        if (!r->ok || r->view != slot->view || !x || r->gen != now.storage ||
            !g_sreg[sid].ok || g_sreg[sid].s != slot->sampler) continue;
        if (x->need_init || x->zero_pending || x->sparse || x->afbc_rt ||
            (r->t.d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE))) continue;
        if (x->cpu && (!x->uploaded || !x->span || x->check_dirty ||
                       x->check_epoch != now.dirty || x->check_map != now.mapping || x->check_seg != now.segment)) continue;
        slot->cpu = x->cpu && !x->gpu_written;   // 同 tex_resolve_locked 记备忘的 g_res_cpu 口径
        slot->serial = r->t.serial;
    }
    view_pin_end_locked(ra);
    pthread_mutex_unlock(&g_rmu);
    pin_own_end();
    return valid;
}
int rp_view_pin_pending(void) {   // 按实际待放项计数，供用例独立核对释放是否漏掉
    pthread_mutex_lock(&g_rmu);
    int n = g_npin_tmp;
    for (struct registered_view *p = g_pinned_registered_views; p; p = p->next) n++;
    for (struct pinned_samp *p = g_pinned_samps; p; p = p->next) n++;
    for (struct pinned_pool_table *p = g_pinned_pool_tables; p; p = p->next) n++;
    pthread_mutex_unlock(&g_rmu);
    return n;
}
static void vf_drop(int i) {   // Hold g_rmu; invalidation must preserve handed-out views too.
    if (g_vf[i].view) {
        if (g_vf[i].of && g_vf[i].of->nvf > 0) g_vf[i].of->nvf--;   // 项活着时存储一定还在（存储放掉之前先放它名下的项）
        if (!g_vf[i].kmode && g_vf_nk0 > 0) g_vf_nk0--;
        // 先作废备忘、再看本轮记号（两步都是顺序一致）：备忘命中那边先立记号、再核作废代号（见 rp_view_by_id_decl），
        // 两边至少有一边看得到对方——要么这里看见记号、挂到窗口结束再放，要么那边看见作废、重取。
        __atomic_fetch_add(&g_memo_gen, 1, __ATOMIC_SEQ_CST); rev_uid(g_vf[i].of_uid);
        if (PIN_DEPTH() && __atomic_load_n(&g_vf_seen[i], __ATOMIC_SEQ_CST) == __atomic_load_n(&g_pin_token, __ATOMIC_SEQ_CST)) {
            g_vf[i].owned->next = g_pinned_registered_views;
            g_pinned_registered_views = g_vf[i].owned; __atomic_add_fetch(&g_pin_pend, 1, __ATOMIC_SEQ_CST);
        } else { nvn_gpu_view_release(g_vf[i].view); free(g_vf[i].owned); }
    }
    memset(&g_vf[i], 0, sizeof g_vf[i]);
}
static void vf_drop_of(const struct rp_tex *x) { for (int i = 0; i < VF_N && x->nvf > 0; i++) if (g_vf[i].view && g_vf[i].of_uid == x->uid) vf_drop(i); }   // 持 g_rmu；按存储的 uid 认，两种键的项都放
static void vf_drop_serial(uint64_t serial) {   // 持 g_rmu。serial = 0：全放。否则只放按序号记的项——按存储记的项跟着存储走，序号销毁不放（存储还在共用表里，下一个同描述的新序号接着用）
    if (serial && !g_vf_nk0) return;   // 没有按序号记的项：没有要放的
    for (int i = 0; i < VF_N; i++) if (g_vf[i].view && (!serial || (!g_vf[i].kmode && g_vf[i].serial == serial))) vf_drop(i);
}
nvn_gpu_view rp_view_for_attach(const tex_t *t, const view_t *v, nvn_gpu_cmd c) { g_attach_intent = 1; nvn_gpu_view o = rp_view_for(t, v, c); g_attach_intent = 0; return o; }
int rp_tex_state(const tex_t *t) {
    if (!t || !t->serial) return 0;
    pthread_mutex_lock(&g_rmu); int r = nvn_hm_get(&g_by_serial, &t->serial) ? 2 : 1; pthread_mutex_unlock(&g_rmu);
    return r;
}
int rp_tex_take_zero(const tex_t *t) {
    if (!t || !t->serial) return 0;
    if (!__atomic_load_n(&g_zero_pend_n, __ATOMIC_ACQUIRE)) return 0;
    pthread_mutex_lock(&g_rmu);
    struct rp_tex *x = nvn_hm_get(&g_by_serial, &t->serial);
    int r = x && x->zero_pending;
    if (r) zero_pend_set(x, 0);
    pthread_mutex_unlock(&g_rmu);
    return r;
}
// 共用底图保留首次建图的默认映射。别名自己的 builder 与它不同时，
// 在这个对象的视图上覆盖，显式视图映射始终优先。
static const view_t *object_view_swizzle(const tex_t *t, const struct rp_tex *x,
                                         const view_t *v, view_t *out) {
    const unsigned sw = builder_swizzle(t);
    if ((v && v->set_swizzle) || sw == (x->storage_swz ? x->storage_swz : SWZ_IDENTITY))
        return v;
    *out = v ? *v : (view_t){0};
    out->set_swizzle = 1;
    for (unsigned ch = 0; ch < 4; ++ch) out->swz[ch] = (sw >> (3 * ch)) & 7;
    return out;
}

static nvn_gpu_view view_for(const tex_t *t, const view_t *v, nvn_gpu_cmd c, int plain) {
    if (!t || !t->serial) return NULL;
    // AFBC（安卓 Mali，fd1bfc95c）：视图格式与存储格式不同、要换底时放锁做（可能兑现挂起的通道）——先解析一次建出存储、核视图格式，
    //   再进下面「解析和建视图同一次持锁」（#205）。其余情形只在拿锁前兑现待折清除（tex_clear_before）
    if (v && v->set_format && v->format != t->d.format && afbc_rt_supported()) {
        if (!tex_resolve(t, c, plain) || !afbc_view_ready(t, v, c, g_attach_intent, g_attach_intent)) return NULL;
    } else tex_clear_before(t, c);
    res_lock();
    struct rp_tex *x = tex_resolve_locked(t, c, plain);   // 和下面建视图在同一次持锁里
    if (!x || !x->g) { pthread_mutex_unlock(&g_rmu); return NULL; }
    tex_resolved_hook(t);
    nvn_gpu_view out = NULL; int slot = -1, hit = -1;
    const uint8_t km = (uint8_t)vf_key_storage();
    const uint64_t key = km ? x->uid : t->serial;
    view_t mapped;
    v = object_view_swizzle(t, x, v, &mapped);
    const uint32_t base = vf_base(key, v);
    for (int i = (int)base; i < (int)base + VF_WAYS; i++) if (g_vf[i].view && g_vf[i].kmode == km && g_vf[i].key == key && g_vf[i].has_v == (v != NULL) && (!v || !memcmp(&g_vf[i].v, v, sizeof *v))) {
        hit = i;
        if (g_vf[i].of_uid == x->uid) out = g_vf[i].view; else slot = i;   // 按序号记的项：序号换了存储，这一项作废重建（按存储记的项键里就是 uid，必同）
        break; }
    if (hit >= 0 && PIN_DEPTH() > 0) __atomic_store_n(&g_vf_seen[hit], g_pin_token, __ATOMIC_RELAXED);   // 本轮已交给调用方：轮转不许放
    g_vm_slot = out ? hit : -1;
    if (!out) {
        // 没找到同项：挑一个本轮没钉住的槽（钉住 = 已交给调用方、还没交给后端）
        int ring = 1;
        if (slot < 0) {
            uint32_t start = (uint32_t)g_vf_next++; int pick = -1;
            for (uint32_t k = 0; k < VF_WAYS && pick < 0; k++) if (!g_vf[base + k].view) pick = (int)(base + k);   // 先用空格
            for (uint32_t k = 0; k < VF_WAYS && pick < 0; k++) { uint32_t i = base + (start + k) % VF_WAYS; if (PIN_DEPTH() <= 0 || __atomic_load_n(&g_vf_seen[i], __ATOMIC_RELAXED) != __atomic_load_n(&g_pin_token, __ATOMIC_SEQ_CST)) pick = (int)i; }
            if (pick >= 0) slot = pick;
            else ring = 0;   // 这一组 8 格都在本轮钉住：走溢出表，不动表
        }
        nvn_gpu_err err = {0};
        if (!ring) {
            // 溢出 / 组表临时视图只活到窗口结束（组表：建完即放），不在任何表里、放时不动备忘代号：取视图备忘和整笔沿用（draw_same）都不许记它，
            //   否则下一个窗口命中拿回的是已放掉的视图（真机帧回放：句柄表对账逐槽一侧指到别的贴图 / 没有存储，每遍 74 次）
            g_res_volatile = 1;   // 负对照锚点：view-memo-tmp（nvn_replay.mk 撤掉这一行后 --view-memo-tmp 必须红）
            nvn_gpu_view tv = NULL;
            if (nvn_gpu_ok(view_make(VTAG_PIN_TMP, x->g, v, &tv, &err)) && g_npin_tmp < (int)(sizeof g_pin_tmp / sizeof g_pin_tmp[0])) { g_pin_tmp[g_npin_tmp].tid = pthread_self(); g_pin_tmp[g_npin_tmp++].view = tv; t_ntmp++; __atomic_add_fetch(&g_pin_pend, 1, __ATOMIC_SEQ_CST); out = tv; }
            else { if (tv) nvn_gpu_view_release(tv); if (nvn_unimpl("gpu", "view_pin_overflow", t) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err.why); }
        } else {
        vf_drop(slot);
        struct registered_view *owned = calloc(1, sizeof *owned);
        if (!owned) {
            nvn_unimpl("gpu", "attachment_view_allocation", t);
            pthread_mutex_unlock(&g_rmu); return NULL;
        }
        rp_perf_add(RP_PERF_RES_VIEWMAKE, 1);
        if (nvn_gpu_ok(view_make(g_attach_intent ? VTAG_VF_ATT : VTAG_VF, x->g, v, &g_vf[slot].view, &err))) { owned->view = g_vf[slot].view; g_vf[slot].owned = owned; g_vf[slot].serial = t->serial; g_vf[slot].key = key; g_vf[slot].kmode = km; g_vf[slot].has_v = v != NULL; if (v) g_vf[slot].v = *v; g_vf[slot].of = x; g_vf[slot].of_uid = x->uid; x->nvf++; if (!km) g_vf_nk0++; out = g_vf[slot].view; if (g_pin_depth > 0) __atomic_store_n(&g_vf_seen[slot], __atomic_load_n(&g_pin_token, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST); g_vm_slot = slot; }
        else { free(owned); g_vf[slot].view = NULL; if (nvn_unimpl("gpu", "view_create", t) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err.why); }
        }
    }
    pthread_mutex_unlock(&g_rmu);
    return out;
}

nvn_gpu_view rp_view_for(const tex_t *t, const view_t *v, nvn_gpu_cmd c) { return view_for(t, v, c, 0); }
nvn_gpu_view rp_view_for_plain(const tex_t *t, const view_t *v, nvn_gpu_cmd c) { return view_for(t, v, c, 1); }

nvn_gpu_view rp_present_view(const tex_t *t) {
    if (rp_rs_on()) rs_present_check(t);
    if (!t || !t->serial) return NULL;
    res_lock();
    struct rp_tex *x = tex_resolve_locked(t, NULL, 0);   // 和下面建视图在同一次持锁里
    if (!x || !x->g) { pthread_mutex_unlock(&g_rmu); return NULL; }
    tex_resolved_hook(t);
    nvn_gpu_view v = NULL; nvn_gpu_err err = {0};
    view_t mapped;
    const int made = nvn_gpu_ok(view_make(VTAG_PRESENT, x->g, object_view_swizzle(t, x, NULL, &mapped), &v, &err));   // 视图建成后由视图的引用保住后端贴图
    pthread_mutex_unlock(&g_rmu);
    if (!made) {
        if (nvn_unimpl("gpu", "view_create", t) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err.why);
        return NULL;
    }
    return v;
}

// 贴图对象 Finalize（rp_entry.c nvn_be_tex_release 调）：序号不再指向这份存储
void rp_res_tex_gone(uint64_t serial) {
    pthread_mutex_lock(&g_rmu);
    vf_drop_serial(serial);
    struct rp_tex *x = nvn_hm_del(&g_by_serial, &serial);
    nvn_hm_del(&g_cpu_ser, &serial);
    if (x) { sers_remove(x, serial); tex_unref(x); ser_gen_bump(); g_pool_backing_gen++; }
    rev_ser(serial);
    pthread_mutex_unlock(&g_rmu);
}

// 内存池 Finalize：建在这个池上的共用存储全部出表（nvn_mtl.m nvn_be_alias_drop_pool @2408）
void nvn_be_alias_drop_pool(const void *pool) {
    uint64_t pk = (uint64_t)(uintptr_t)pool;
    pthread_mutex_lock(&g_rmu);
    for (unsigned i = 0; i < g_nlwb_fl; i++) if (g_lwb_fl[i].pool == pool) g_lwb_dead[i] = 1;   // 线性目标回写：提交中的标 dead、表里的删
    for (unsigned i = 0; i < g_nlinear_wb;) { if (g_linear_wb[i].pool == pool) linear_wb_remove(i); else i++; }
    gland_drop_pool(pool);   // 池 Finalize：这段内存不再属于游戏，按需落回的项一并丢（下面放存储时不再接管）
    nvn_hm_del(&g_pool_gpu, &pk);
    for (unsigned i = 0; i < g_afbc_key_count;) {
        if (g_afbc_keys[i].key.pool == pk) g_afbc_keys[i] = g_afbc_keys[--g_afbc_key_count];
        else i++;
    }
    for (uint32_t i = 0; i < g_live.cap;) {
        struct rp_tex *x = nvn_hm_val_at(&g_live, i);
        if (x && x->live.pool == pk) live_remove(x);
        else i++;
    }
    for (int again = 1; again;) { again = 0;
        for (uint32_t i = 0; i < g_alias.cap; i++) { if (!nvn_hm_val_at(&g_alias, i)) continue;
            alias_key k; memcpy(&k, nvn_hm_key_at_c(&g_alias, i), sizeof k); if (k.pool != pk) continue;
            struct rp_tex *x = nvn_hm_del(&g_alias, &k); x->in_alias = 0;
            if (x->users <= 0) tex_free(x);
            again = 1; break; } }   // 删除会挪表项：从头再扫
    ser_gen_bump(); rev_all();
    g_pool_backing_gen++;
    pthread_mutex_unlock(&g_rmu);
}

// 深度模板贴图按深度还是模板采样：视图自己设了模式取视图的，否则取建贴图时设的（TextureBuilderSetDepthStencilMode）。
// 与 iOS 层同一规则（nvn_mtl.m tex_by_id：want_st = 视图设了 ? 视图 == STENCIL : 贴图.stencil）。
static int sample_stencil_mode(const tex_t *t, const view_t *v, int has_v) {
    return has_v && v->set_dsmode ? v->dsmode == NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL : t->stencil;
}
// 交给后端建采样视图的记录。后端只认视图记录里的深度模板模式（取哪个面），不认贴图对象上的标志：建贴图时设了模板模式、视图没设时，
// 在这里把模板模式补进视图记录。同一块存储上的两个贴图对象（深度模式、模板模式）在同存储共用表里是同一份后端存储，区别只在视图。
static const view_t *sample_view_rec(const tex_t *t, const view_t *v, int has_v, view_t *tmp) {
    if (!t->stencil || (has_v && v->set_dsmode)) return has_v ? v : NULL;
    if (has_v) *tmp = *v; else memset(tmp, 0, sizeof *tmp);
    tmp->set_dsmode = 1; tmp->dsmode = NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL;
    return tmp;
}

// 解析存储时登记被改：同步落回（gland_sync）等围栏要放开 g_rmu。登记改动在异步回放下按提交顺序由回放线程应用（hle_nvn.c，#313 登记入队），
//   回放中途不该再有人改登记；万一改了（漏了入队的登记路径、别的线程），放锁前拷出的快照已经不是这个号现在的登记，
//   拿它建的视图记进登记会让之后一直画错贴图（#314 之前这里核序号、核不上静默返回空）。核不上就整笔具名跳过、不重取，
//   前 8 次打出号和两个序号：这类竞态在日志里一眼能认出来，不静默。
nvn_gpu_view rp_view_by_id(int id, nvn_gpu_cmd c, tex_t *t_out) {
    if (t_out) memset(t_out, 0, sizeof *t_out);
    if (c && &rp_tex_clear_active && rp_tex_clear_active) {   // 有待折清图时：锁里取一份贴图描述、放锁后先兑现重叠的（同 tex_clear_before）
        tex_t pk = {0};
        pthread_mutex_lock(&g_rmu);
        if (id >= 0 && id < g_ntreg && g_treg[id].ok) pk = g_treg[id].t;
        pthread_mutex_unlock(&g_rmu);
        if (pk.serial) tex_clear_before(&pk, c);
    }
    pthread_mutex_lock(&g_rmu);
    if (id < 0 || id >= g_ntreg || !g_treg[id].ok || (g_tpool_n && id >= g_tpool_n)) { pthread_mutex_unlock(&g_rmu); return NULL; }
    tex_t t = g_treg[id].t; view_t v = g_treg[id].v; int has_v = g_treg[id].has_v;
    if (t_out) *t_out = t;   // 锁内拷给调用方：登记表会被客体线程扩容换地址，不能把表内地址交出去
    {   // 待折清除兑现 / AFBC 换底（安卓）都会进通道代码、要放锁做：做完再拿锁，号在这期间被改登记就按取不到返回（同原先放锁再查的口径）
        const int afbc_fmt = has_v && v.set_format && v.format != t.d.format && afbc_rt_supported();
        if (afbc_fmt || tex_clear_pending(c)) {
            pthread_mutex_unlock(&g_rmu);
            if (afbc_fmt) { if (!rp_tex_resolve(&t, c) || !afbc_view_ready(&t, &v, c, 0, 0)) return NULL; }
            else tex_clear_before(&t, c);
            pthread_mutex_lock(&g_rmu);
            if (id >= g_ntreg || !g_treg[id].ok || g_treg[id].t.serial != t.serial) { pthread_mutex_unlock(&g_rmu); return NULL; }
        }
    }
    struct rp_tex *x = tex_resolve_locked(&t, c, 0);   // 每次都过一遍：CPU 内容脏了要在这一段里重传。和下面建视图在同一次持锁里（#205）；同步落回会在里面放锁
    if (!x || !x->g) { pthread_mutex_unlock(&g_rmu); return NULL; }
    {
        const treg_t *r = id < g_ntreg ? &g_treg[id] : NULL;   // 重新取表地址：放锁期间表可能扩容换了地址
        if (!r || !r->ok || r->t.serial != t.serial || r->has_v != has_v || (has_v && memcmp(&r->v, &v, sizeof v))) {
            const uint64_t now = r && r->ok ? r->t.serial : 0;
            if (nvn_unimpl("gpu", "treg_changed_during_resolve", NULL) <= 8) {
                char b[256]; snprintf(b, sizeof b, "号 %d 的登记在解析存储期间被改（解析的序号 %llu，现在登记的序号 %llu%s）：这一笔按 treg_changed_during_resolve 跳过",
                                      id, (unsigned long long)t.serial, (unsigned long long)now, r && r->ok ? "" : "，已注销");
                nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", b);
            }
            pthread_mutex_unlock(&g_rmu); return NULL;
        }
    }
    tex_resolved_hook(&t);
    nvn_gpu_view out = NULL;
    {
        treg_t *r = &g_treg[id];
        if (r->view && (r->gen != g_ser_gen) && r->of != x) treg_drop_view(r);   // 序号换了存储：旧视图作废
        if (!r->view) {
            nvn_gpu_err err = {0};
            struct registered_view *owned = calloc(1, sizeof *owned);
            view_t sv, mapped;
            const view_t *desc = sample_view_rec(&t, &v, has_v, &sv);
            desc = object_view_swizzle(&t, x, desc, &mapped);
            if (!owned) nvn_unimpl("gpu", "registered_view_allocation", r);
            else if (nvn_gpu_ok(view_make(VTAG_TREG, x->g, desc, &owned->view, &err))) {
                r->owned = owned; r->view = owned->view; r->of = x; x->nreg++;
            } else {
                free(owned);
                // 登记视图建不出来：取视图为空，调用方按 texture_slot_unresolved 整笔跳。前 8 次带后端原因与贴图 / 登记视图参数（同 rp_view_for 两处），定根因用
                if (nvn_unimpl("gpu", "view_create", r) <= 8) {
                    char b[640];   // 640：gcc -Wformat-truncation 按最长参数算会超 400
                    snprintf(b, sizeof b, "登记视图建不出来：号 %d 序号 %llu 格式 %#x 目标 %d %ux%ux%u 级 %u 采样 %u；登记视图 %s（目标 %s%u 格式 %s%#x 级 %u+%u 层 %u+%u%s）；后端：%s",
                             id, (unsigned long long)t.serial, (unsigned)t.d.format, (int)t.d.target, t.d.width, t.d.height, t.d.depth, (unsigned)t.d.levels, (unsigned)t.d.samples,
                             has_v ? "有" : "无", v.set_target ? "" : "未设/", (unsigned)v.target, v.set_format ? "" : "未设/", (unsigned)v.format,
                             (unsigned)v.base_level, (unsigned)v.nlevels, (unsigned)v.min_layer, (unsigned)v.nlayers, v.set_dsmode ? " 深度模板模式" : "", err.why);
                    nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", b);
                }
            }
        }
        r->gen = g_ser_gen; out = r->view;
    }
    pthread_mutex_unlock(&g_rmu);
    return out;
}

// 后端建图内容未定义，首次取用在前置传输段逐层上传零。
static nvn_gpu_view decl_zero(uint8_t dtt, uint8_t dcls, nvn_gpu_cmd c) {
    // 换零贴图都是记账的不符路径（类型不符 / 立方体层数等）：不进取视图备忘，每次取用照记次数、照带诊断位置
    g_res_volatile = 1;
    if (!dtt || dtt > NVN_TEXTURE_TARGET_BUFFER + 1 || dcls > 3) return NULL;
    int want = rp_fold_1d_target(dtt - 1);   // 声明一维也是按二维采样：零贴图建二维 / 二维数组（#1810）
    if (g_zero[want][dcls].view) return g_zero[want][dcls].view;
    if (!c) return NULL;
    uint64_t sub = 0;
    nvn_gpu_cmd xc = rp_xfer_cmd(&sub);
    if (!xc) return NULL;
    nvn_gpu_tex_desc d = {0};
    static const int formats[4] = {NVN_FORMAT_RGBA8, NVN_FORMAT_R32UI, NVN_FORMAT_R32I, NVN_FORMAT_DEPTH32F};
    d.d.target = want; d.d.format = formats[dcls];
    d.d.width = d.d.height = d.d.levels = 1;
    d.d.depth = want == NVN_TEXTURE_TARGET_CUBEMAP || want == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY ? 6 : 1;
    d.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD;
    nvn_gpu_tex tex = NULL; nvn_gpu_view view = NULL; nvn_gpu_err err = {0};
    if (!nvn_gpu_ok(nvn_gpu_tex_create(&d, &tex, &err))) {
        if (nvn_unimpl("tex", "decl_zero_create", NULL) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "tex", err.why);
        return NULL;
    }
    const uint32_t zero = 0;
    NVNcopyRegion r = {0, 0, 0, 1, 1, 1};
    for (uint32_t layer = 0; layer < d.d.depth; layer++) nvn_gpu_tex_upload(xc, tex, 0, layer, &r, &zero, 4, 4);
    // 视图带显式目标：6 层的立方体数组存储默认会被后端按面数配成立方体，声明是立方体数组时类型就又对不上了
    view_t zv; memset(&zv, 0, sizeof zv);
    zv.set_target = 1; zv.target = (uint8_t)want; zv.set_layers = 1; zv.nlayers = (uint16_t)d.d.depth;
    if (!nvn_gpu_ok(view_make(VTAG_ZERO, tex, &zv, &view, &err))) {
        nvn_gpu_tex_release(tex);
        if (nvn_unimpl("tex", "decl_zero_view", NULL) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "tex", err.why);
        return NULL;
    }
    g_zero[want][dcls].tex = tex; g_zero[want][dcls].view = view;
    return view;
}

static nvn_gpu_view view_by_id_decl(int id, uint8_t dtt, uint8_t dcls, int elem, nvn_gpu_cmd c, tex_t *t_out);
// 出库程序的绑定核对（rp_res.h rp_decl_probe_begin）。只在提交线程读写
static int g_decl_probe, g_decl_unbridged;
void rp_decl_probe_begin(void) { g_decl_probe = 1; g_decl_unbridged = 0; }
int rp_decl_probe_end(void) { const int r = g_decl_unbridged; g_decl_probe = g_decl_unbridged = 0; return r; }
// 返回采样视图的标量类，深度面可用于普通浮点采样或深度比较。
static int sampled_view_class(const tex_t *t, const view_t *v, int has_v, int *depth) {
    nvn_fmt_info fi;
    uint32_t fmt = has_v && v->set_format ? v->format : (uint32_t)t->d.format;
    if (!nvn_fmt_info_of(fmt, &fi)) return -1;
    int stencil = fi.stencil && (!fi.depth || sample_stencil_mode(t, v, has_v));
    *depth = fi.depth && !stencil;
    return stencil || fi.kind == NVN_FMT_UINT ? 1 : fi.kind == NVN_FMT_SINT ? 2 : 0;
}
static _Atomic uint64_t g_empty_slot_zero;   // 空槽绑零贴图的次数（#1147；信息计数，不是未接）
uint64_t rp_empty_slot_zero_count(void) { return atomic_load(&g_empty_slot_zero); }
#ifdef S2A_TEST_TREG_SCRUB
void rp_test_scalar_lookup(int sampler);
#endif
// 取视图备忘（开关 nvk_view_memo，鸿蒙缺省开、其余缺省关）：回放线程每帧按贴图号取视图两千多次，大多是同一批号。
// 下面几件事都没变时，同一个（号、声明目标、声明数值类型）取到的视图一定还是上次那个，而且还活着：
//   登记表代号（登记 / 注销）、序号→存储代号、备忘代号（放存储 / 转 CPU 内容 / 池容量）、钉住轮次（交出去的视图本轮不放）。
// 只记不用每次做事的存储：CPU 内容（每次要核对脏页）、待清零、刚建待初始化、内部分辨率的都不记；钉住窗口外不记不用；要快照（t_out）的调用不走。
// 缺省值：鸿蒙 1，其余平台 0。依据（docs/harmony/渲染优化结论.md）：Pura X 一款大型 3D 游戏静止场景，同一个包只切这一项、交替各 3 局（插电）：
//   帧率 25.0 / 25.2 / 25.1 → 26.8 / 26.7 / 27.1，取视图 7.5 → 3.5 ms、回放 38.5 → 36.2 ms，画面无新增差异；其余平台没有同口径读数，不跟着改。设 0 回到原行为。
static int view_memo_on(void) { static int v = -1; static unsigned k; if (v < 0 || !(++k & 1023)) v = nvn_plat_flag("nvk_view_memo", NVK_VIEW_MEMO_DEFAULT) != 0; return v; }
enum { VM_N = 1024 };
struct vm_ent { int id; int slot; uint8_t dtt, dcls, ok, cpu, probed, nar, ru; uint64_t stamp, dnow, dmap, seg; nvn_gpu_view view; uint64_t serial, uid; uint32_t rid, rser, ruid, rall; };   // probed：在出库绑定核对（g_decl_probe）里取到的，目标与数值类型都核过
static _Thread_local struct vm_ent g_vm[VM_N];
static _Thread_local uint64_t g_vm_stamp, g_vm_key[4];
static _Atomic uint64_t g_vm_hit, g_vm_miss, g_vm_why[4], g_vm_nopin, g_vm_way2;   // g_vm_way2：两路时命中落在第二格的次数
// 命中路上的三个计数（取视图命中、窄作废命中、落在第二格）：回放主线程（rp_hot_own，开关 nvk_hot_cheap）记在只有它写的那份里，
//   不做原子加（鸿蒙剖析：这三个原子加约占回放线程 1.9%）；读数时两份相加。别的线程照旧原子加。
int rp_hot_own(void);
static uint64_t g_vm_hit_own, g_vr_hit_own, g_vm_way2_own;
#define VM_CNT(g, own) do { if (own_) __atomic_store_n(&(own), __atomic_load_n(&(own), __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED); \
                            else atomic_fetch_add_explicit(&(g), 1, memory_order_relaxed); } while (0)
// 两路（开关 nvk_view_memo_ways，缺省 1 = 直接映射；2 = 两路组相联）：一个键可落在相邻两格（h 与 h^1），先认键相同的那格；
//   没命中时先占键相同（过期）的格，再占空格，都没有就换掉两格里最近没用过的（ru = 0）。只改「放在哪一格、换掉谁」，命中的判据一字不改。
//   真机 f2c-cpu20：取视图未中原因里「格被占」每帧约 550 次（直接映射两个号撞同一格、来回互踢）。每 1024 次重读，可局内切。
static int view_memo_ways(void) { static int v = -1; static unsigned k; if (v < 0 || !(++k & 1023)) v = nvn_plat_flag("nvk_view_memo_ways", 1) == 2 ? 2 : 1; return v; }
void rp_view_memo_way2(uint64_t *n) { *n = atomic_load(&g_vm_way2) + __atomic_load_n(&g_vm_way2_own, __ATOMIC_RELAXED); }
void rp_view_memo_why(uint64_t w[5]) { for (int i = 0; i < 4; i++) w[i] = atomic_load(&g_vm_why[i]); w[4] = atomic_load(&g_vm_nopin); }
void rp_view_memo_stats(uint64_t *hit, uint64_t *miss) { *hit = atomic_load(&g_vm_hit) + __atomic_load_n(&g_vm_hit_own, __ATOMIC_RELAXED); *miss = atomic_load(&g_vm_miss); }
// 窄作废（开关 nvk_view_reuse，缺省 0；1 = 按自己依赖的那几格判有效，2 = 照 1 命中再按原路取一遍逐次比对，不一致打红并用原路的）。每 1024 次重读，可局内切换。
//   有效的条件：登记项（号）、序号→存储、存储本身（视图、可取用状态）三格都没动，且没有全表事件。等价判据：命中返回的视图 == 此刻按原路取到的视图（2 就是量它）。
//   会错的条件：某个会改「取到哪个视图」的事件没有撞动对应的格——见 rev_* 的各调用处（与 g_memo_gen / g_ser_gen / g_treg_gen 的每一处一一对应）。
static int view_reuse_mode(void) { static int v = -1; static unsigned k; if (v < 0 || !(++k & 1023)) v = nvn_plat_flag("nvk_view_reuse", 0); return v; }
static _Atomic uint64_t g_vr_hit, g_vr_chk, g_vr_bad;
void rp_view_reuse_stats(uint64_t w[3]) { w[0] = atomic_load(&g_vr_hit) + __atomic_load_n(&g_vr_hit_own, __ATOMIC_RELAXED); w[1] = atomic_load(&g_vr_chk); w[2] = atomic_load(&g_vr_bad); }
static int vr_fresh(const struct vm_ent *e) {
    return e->nar && e->rall == __atomic_load_n(&g_rev_all, __ATOMIC_ACQUIRE) && e->rid == __atomic_load_n(&g_rev_id[(uint32_t)e->id & (REV_N - 1)], __ATOMIC_ACQUIRE) &&
           e->rser == __atomic_load_n(&g_rev_ser[e->serial & (REV_N - 1)], __ATOMIC_ACQUIRE) && e->ruid == __atomic_load_n(&g_rev_uid[e->uid & (REV_N - 1)], __ATOMIC_ACQUIRE);
}
static int vr_live(const struct vm_ent *e) { return e->ruid == __atomic_load_n(&g_rev_uid[e->uid & (REV_N - 1)], __ATOMIC_SEQ_CST); }
static uint64_t vm_stamp_now(void) {
    if (!__atomic_load_n(&g_pin_depth, __ATOMIC_ACQUIRE)) return 0;
    const uint64_t k[4] = {__atomic_load_n(&g_treg_gen, __ATOMIC_ACQUIRE), __atomic_load_n(&g_ser_gen, __ATOMIC_ACQUIRE),
                           __atomic_load_n(&g_memo_gen, __ATOMIC_ACQUIRE), 0};
    if (memcmp(k, g_vm_key, sizeof k)) { for (int i = 0; i < 4; i++) if (k[i] != g_vm_key[i]) atomic_fetch_add_explicit(&g_vm_why[i], 1, memory_order_relaxed);
        memcpy(g_vm_key, k, sizeof k); g_vm_stamp++; }
    return g_vm_stamp + 1;   // 0 留给「不可用」
}
static nvn_gpu_view view_by_id_decl_raw(int id, uint8_t dtt, uint8_t dcls, int elem, nvn_gpu_cmd c, tex_t *t_out);
// 一笔里取视图 / 采样器能不能整段沿用上一笔（nvk_draw_same）：跟踪窗口里只要有一次取法不归备忘管，就不沿用；归备忘管的，沿用的前提就是备忘的前提
//   （登记 / 序号 / 备忘三个代号没变；CPU 内容的还要写代号、映射代号、段没变），并且照备忘命中那样把表里的视图标成本轮已交出
// 弱链接[replay]：nvn_dirty_log_serial
uint64_t nvn_dirty_log_serial(int *settled) __attribute__((weak));
static uint64_t vt_lser(int *settled) { *settled = 1; return nvn_dirty_log_serial ? nvn_dirty_log_serial(settled) : 0; }   // 缺页时先追加日志、后推代际：只比写代号会在空窗里说「没变」
static _Thread_local struct { int on, bad, cpu, n, lbusy; int slot[64]; uint64_t dnow, dmap, seg, lser; } g_vt;
void rp_view_track_begin(void) { g_vt.on = 1; g_vt.bad = g_vt.cpu = g_vt.n = 0; { int st; g_vt.lser = vt_lser(&st); g_vt.lbusy = !st; } g_vt.dnow = nvn_dirty_now(); g_vt.dmap = nvn_dirty_mapping_generation(); g_vt.seg = rp_seg_serial(); }
static void vt_view(int slot, int cpu) { if (!g_vt.on) return; g_vt.cpu |= cpu; if (slot < 0) return; if (g_vt.n == 64) { g_vt.bad = 1; return; } g_vt.slot[g_vt.n++] = slot; }
static void vt_bad(void) { if (g_vt.on) g_vt.bad = 1; }
void rp_view_track_note(int cpu) { vt_view(-1, cpu); }   // 登记视图（不在 g_vf 表里，同备忘命中登记视图时的 slot = -1）
int rp_view_track_end(struct rp_view_track *out) {   // 返回 1 = 这一段可以给下一笔沿用
    g_vt.on = 0; out->ok = 0; if (g_vt.bad) return 0;
    out->stamp = vm_stamp_now(); if (!out->stamp || rp_rs_on() || (g_vt.cpu && g_vt.lbusy)) return 0;   // CPU 内容：取之前有日志事件写到一半，这一轮的核对不作数
    out->cpu = g_vt.cpu; out->lser = g_vt.lser; out->dnow = g_vt.dnow; out->dmap = g_vt.dmap; out->seg = g_vt.seg; out->n = g_vt.n; memcpy(out->slot, g_vt.slot, (size_t)g_vt.n * sizeof out->slot[0]); out->ok = 1;
    return 1;
}
int rp_view_track_reuse(const struct rp_view_track *t) {   // 钉住窗口里调。返回 1 = 上一笔的那些视图此刻还是它们、已标成本轮交出
    if (!t->ok || rp_rs_on() || vm_stamp_now() != t->stamp) return 0;
    int st_; if (t->cpu && (t->lser != vt_lser(&st_) || t->dnow != nvn_dirty_now() || t->dmap != nvn_dirty_mapping_generation() || t->seg != rp_seg_serial() || nvn_dirty_tracking_unreliable())) return 0;
    const uint64_t tok = __atomic_load_n(&g_pin_token, __ATOMIC_RELAXED);
    for (int i = 0; i < t->n; i++) __atomic_store_n(&g_vf_seen[t->slot[i]], (uint32_t)tok, __ATOMIC_SEQ_CST);
    return __atomic_load_n(&g_memo_gen, __ATOMIC_SEQ_CST) == g_vm_key[2];   // 先立记号、再核作废代号（同备忘命中）
}
nvn_gpu_view rp_view_by_id_decl(int id, uint8_t dtt, uint8_t dcls, int elem, nvn_gpu_cmd c, tex_t *t_out) {
#ifdef S2A_TEST_TREG_SCRUB
    rp_test_scalar_lookup(0);
#endif
    if (elem || t_out || !c || id < 0 || !view_memo_on() || rp_rs_on()) { vt_bad(); return view_by_id_decl_raw(id, dtt, dcls, elem, c, t_out); }
    const int nr = view_reuse_mode();
    const uint64_t st = nr && __atomic_load_n(&g_pin_depth, __ATOMIC_ACQUIRE) ? 1 : vm_stamp_now();
    if (!st) { vt_bad(); atomic_fetch_add_explicit(&g_vm_nopin, 1, memory_order_relaxed); return view_by_id_decl_raw(id, dtt, dcls, elem, c, t_out); }
    const uint32_t vh = ((uint32_t)id * 2654435761u ^ (uint32_t)dtt << 3 ^ dcls) % VM_N; const int ways = view_memo_ways();
    struct vm_ent *e = &g_vm[vh], *e2 = ways == 2 ? &g_vm[vh ^ 1u] : NULL;
#define VM_KEY(x) ((x)->ok && (x)->id == id && (x)->dtt == dtt && (x)->dcls == dcls)
    if (e2 && !VM_KEY(e) && VM_KEY(e2)) { struct vm_ent *t = e; e = e2; e2 = t; }   // 键在第二格：拿它来核，另一格作伙伴
    // 出库绑定核对中（g_decl_probe）只认核对时记下的项：没核对过的项可能是声明桥接不了的零贴图、或数值类型不符的视图，
    //   拿来就跳过了核对，出库版不会换现编版。核对时取到视图 = 桥接得了且数值类型相符，非核对时同一组键取到的也是它。
    if (e->ok && e->id == id && e->dtt == dtt && e->dcls == dcls && (nr ? vr_fresh(e) : e->stamp == st) && (!g_decl_probe || e->probed) &&
        (!e->cpu || (e->dnow == nvn_dirty_now() && e->dmap == nvn_dirty_mapping_generation() && e->seg == rp_seg_serial() && !nvn_dirty_tracking_unreliable()))) {
        // 命中：视图还活着（放任何视图都会让备忘作废）。表里的视图照 rp_view_for 标本轮已交出，免得这一笔后面取别的视图时轮转把它放了。
        //   代号核过之后别的线程可能刚好放掉这一格：先立记号、再核一次作废代号（顺序一致，与 vf_drop 的次序相反）。
        //   代号没变 = 这之前没放过任何视图、这一格还是它；之后再放的一定看得到记号，会挂到窗口结束。变了就按没命中重取。
        //   记号值：本线程正钉着，这期间 g_pin_token 不变（只在深度 0 与 1 之间翻）。
        int live = 1;
        if (e->slot >= 0) {
            __atomic_store_n(&g_vf_seen[e->slot], __atomic_load_n(&g_pin_token, __ATOMIC_RELAXED), __ATOMIC_SEQ_CST);
            live = nr ? vr_live(e) : __atomic_load_n(&g_memo_gen, __ATOMIC_SEQ_CST) == g_vm_key[2];
        }
        if (live && nr == 2) {
            atomic_fetch_add_explicit(&g_vr_chk, 1, memory_order_relaxed);
            vt_bad();   // 比对档按原路取：这一笔不给短路判定记视图（同不走备忘）
            nvn_gpu_view raw = view_by_id_decl_raw(id, dtt, dcls, elem, c, t_out);
            if (raw != e->view && atomic_fetch_add(&g_vr_bad, 1) < 8) {
                char b[200]; snprintf(b, sizeof b, "【红】取视图沿用：号 %d 声明 %u/%u 沿用的视图与按原路取到的不同（序号 %llu 存储 %llu）", id, (unsigned)dtt, (unsigned)dcls, (unsigned long long)e->serial, (unsigned long long)e->uid);
                nvn_plat_log(NVN_PLAT_LOG_RED, "tex", b);
            }
            return raw;
        }
        if (live) { vt_view(e->slot, e->cpu); const int own_ = rp_hot_own(); VM_CNT(g_vm_hit, g_vm_hit_own); if (nr) VM_CNT(g_vr_hit, g_vr_hit_own);
                    if (e2) { e->ru = 1; e2->ru = 0; if (e != &g_vm[vh]) VM_CNT(g_vm_way2, g_vm_way2_own); }
                    return e->view; }
    }
    if (e2 && !VM_KEY(e)) e = !e->ok ? e : !e2->ok ? e2 : e->ru ? e2 : e;   // 没命中、键也不在：占空格，否则换掉最近没用过的那格
#undef VM_KEY
    atomic_fetch_add_explicit(&g_vm_miss, 1, memory_order_relaxed);
    g_res_volatile = 0; g_res_cpu = 0; g_vm_slot = -1;
    const uint64_t dn = nvn_dirty_now(), dm = nvn_dirty_mapping_generation(), sg = rp_seg_serial();
    const uint32_t any0 = __atomic_load_n(&g_rev_any, __ATOMIC_SEQ_CST); const uint64_t st0 = vm_stamp_now();
    nvn_gpu_view out = view_by_id_decl_raw(id, dtt, dcls, elem, c, t_out);
    // 取的过程中代号动了（新建存储会加序号代号）：这一次的结果按新代号记不可靠，不记
    if (!(out && !g_res_volatile && st0 && vm_stamp_now() == st0)) vt_bad(); else vt_view(g_vm_slot, g_res_cpu);
    if (out && !g_res_volatile && st0 && vm_stamp_now() == st0) { e->nar = 0;
        pthread_mutex_lock(&g_rmu);   // 依赖的三样：号的登记、序号→存储、存储。取之前到现在没有任何一格动过才记窄代号
        if (id < g_ntreg && g_treg[id].ok && __atomic_load_n(&g_rev_any, __ATOMIC_SEQ_CST) == any0) {
            struct rp_tex *x = nvn_hm_get(&g_by_serial, &g_treg[id].t.serial);
            if (x) { e->serial = g_treg[id].t.serial; e->uid = x->uid; e->rall = g_rev_all; e->rid = g_rev_id[(uint32_t)id & (REV_N - 1)]; e->rser = g_rev_ser[e->serial & (REV_N - 1)]; e->ruid = g_rev_uid[e->uid & (REV_N - 1)]; e->nar = 1; }
        }
        pthread_mutex_unlock(&g_rmu);
        if (e2) { struct vm_ent *pa = &g_vm[(uint32_t)(e - g_vm) ^ 1u]; e->ru = 1; pa->ru = 0; }
        e->id = id; e->dtt = dtt; e->dcls = dcls; e->stamp = st0; e->view = out; e->slot = g_vm_slot; e->cpu = (uint8_t)g_res_cpu; e->probed = (uint8_t)(g_decl_probe != 0); e->dnow = dn; e->dmap = dm; e->seg = sg; e->ok = 1;
        // 取之前读的写代号：取的过程中游戏又写了，下次比对不等，自然重取（宁可多取不能少查）
    }
    return out;
}
static nvn_gpu_view view_by_id_decl_raw(int id, uint8_t dtt, uint8_t dcls, int elem, nvn_gpu_cmd c, tex_t *t_out) {
    if (!dtt) return rp_view_by_id(id, c, t_out);
    if (elem) {
        tex_t t; view_t v; int has_v;
        if (rp_tex_snap_by_id(id, &t, &v, &has_v)) {
            int depth = 0;
            int cls = sampled_view_class(&t, &v, has_v, &depth);
            if (cls > 0 && cls != dcls) {
                // 数组各元素共用一个声明的数值类型，这个元素登记的是另一类（整数贴图进了声明成浮点的数组等）：登记的视图不能交给后端。
                //   止血（#1803 第 4 条）：这一个元素绑声明类型的零贴图，整笔照画，不再让调用方按 texture_slot_unresolved 整笔跳过；
                //   仍具名记账（每个不匹配的元素一次），读数里看得见。着色器从这个元素读到的是 0，不是游戏的贴图：按实际元素数值型出变体是另一件事。
                //   零贴图建不出来（没有命令段等）时返回空，调用方照旧跳笔。
                if (t_out) memset(t_out, 0, sizeof *t_out);   // 调用方持有的快照：不是登记的那张，清零
                // 定因读数：每局前 16 次记下这个元素的实际格式与类别、数组声明的目标与类别（0 浮点 1 无符号 / 模板 2 有符号），
                //   按组合出变体之前先知道真实组合是哪些
                static _Atomic unsigned mm_logged;
                if (atomic_fetch_add(&mm_logged, 1) < 16) {
                    char line[200];
                    uint32_t fmt = has_v && v.set_format ? v.format : (uint32_t)t.d.format;
                    snprintf(line, sizeof line, "数组元素数值类型不符：号 %d 元素 %d 格式 0x%x 类别 %d%s 目标 %d %ux%ux%u；声明目标 %u 类别 %u",
                        id, elem, fmt, cls, depth ? "（深度）" : t.stencil || (has_v && v.set_dsmode) ? "（模板模式）" : "", t.d.target,
                        t.d.width, t.d.height, t.d.depth, dtt, dcls);
                    nvn_plat_log(NVN_PLAT_LOG_INFO, "tex", line);
                }
                nvn_unimpl("tex", "sampled_array_numeric_mismatch", NULL);
                return decl_zero(dtt, dcls, c);
            }
        }
    }
    nvn_gpu_view out = view_by_id_decl(id, dtt, dcls, elem, c, t_out);
    if (g_decl_probe && g_decl_unbridged) return NULL;   // 核对中且声明桥接不了：不往下补零贴图，交调用方换现编版
    // 贴图数组里取不到的元素：描述符数组每项都要有效，用声明类型的零贴图顶上（类型与声明一致，不再拿别的元素凑）
    if (!out && elem) out = decl_zero(dtt, dcls, c);
    // 空槽（#1147）：着色器声明了这个组合槽、游戏这一笔没绑贴图（句柄 0 → 取池里 tex_base + 0；0 号是驱动保留区、TexturePoolInitialize 不写），
    //   或池容量内一个从没登记过的号：同 Ryujinx（无效描述符按未绑读 0）与 iOS（空槽读 0），绑声明类型的零贴图、不跳整笔，记一条信息计数。
    //   池容量不知道（没登记池）或号越过池容量、号为负，仍取不到 → 调用方照旧报 texture_slot_unresolved 跳笔
    if (!out && !elem && id >= 0) {
        pthread_mutex_lock(&g_rmu);
        const int empty = g_tpool_n && id < g_tpool_n && (id >= g_ntreg || !g_treg[id].ok);
        pthread_mutex_unlock(&g_rmu);
        if (empty && (out = decl_zero(dtt, dcls, c)) != NULL && atomic_fetch_add(&g_empty_slot_zero, 1) == 0)
            nvn_plat_log(NVN_PLAT_LOG_INFO, "tex", "空贴图槽（句柄 0 或池内未登记的号）：按 Ryujinx / iOS 绑声明类型的零贴图，不跳整笔");
    }
    return out;
}
// 句柄在游戏常量缓冲里（NVN_RB_TEXU）的槽：号没登记（越过池容量 / 负号 / 池里没登记）= Ryujinx TexturePool.GetForBinding 的 null 贴图
//   （(uint)id >= Items.Length 时 texture = null，draw 照常提交），绑声明类型的零贴图、不跳整笔。0xFFFFF 常是游戏的「这一路不用贴图」
//   哨兵，整笔跳掉反而是错画面。不是红行：计数 + 每局首次一行（带贴图号和池容量），号越界在读数里仍看得见。
//   范围只在 TEXU 这一条：已登记却取不到视图的（类型对不上等）照旧由调用方具名跳过；池内没登记的号走上面 rp_view_by_id_decl 既有的空槽路径（#1147）；
//   组合槽 / 贴图数组 / c2 分离表不走这里，号越过池容量仍按 #1147 报红跳笔（口径等这条的真机读数再统一评估）。
static _Atomic uint64_t g_ubo_zero;   // 常量缓冲句柄指向没登记的号、绑了零贴图的次数（信息计数；换局清零）
uint64_t rp_ubo_zero_count(void) { return atomic_load(&g_ubo_zero); }
nvn_gpu_view rp_view_by_ubo_handle_decl(int id, uint8_t dtt, uint8_t dcls, nvn_gpu_cmd c, tex_t *t_out) {
    nvn_gpu_view out = rp_view_by_id_decl(id, dtt, dcls, 0, c, t_out);
    if (out || !dtt || (g_decl_probe && g_decl_unbridged)) return out;
    pthread_mutex_lock(&g_rmu);
    const int unregistered = id < 0 || id >= g_ntreg || !g_treg[id].ok;
    const int cap = g_tpool_n;
    pthread_mutex_unlock(&g_rmu);
    if (!unregistered || !(out = decl_zero(dtt, dcls, c))) return NULL;
    if (atomic_fetch_add(&g_ubo_zero, 1) == 0) {
        char b[200];
        snprintf(b, sizeof b, "常量缓冲句柄指向没登记的贴图号 %d（贴图池容量 %d）：同 Ryujinx，绑声明类型的零贴图，不跳整笔", id, cap);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "tex", b);
    }
    return out;
}
static nvn_gpu_view view_by_id_decl(int id, uint8_t dtt, uint8_t dcls, int elem, nvn_gpu_cmd c, tex_t *t_out) {
    if (t_out) memset(t_out, 0, sizeof *t_out);
    pthread_mutex_lock(&g_rmu);
    if (id < 0 || id >= g_ntreg || !g_treg[id].ok || (g_tpool_n && id >= g_tpool_n)) {
        pthread_mutex_unlock(&g_rmu);
        return NULL;
    }
    tex_t t = g_treg[id].t; view_t v = g_treg[id].v; int has_v = g_treg[id].has_v;
    if (t_out) *t_out = t;
    pthread_mutex_unlock(&g_rmu);
    if (!elem && g_decl_probe) {
        int depth = 0;
        int cls = sampled_view_class(&t, &v, has_v, &depth);
        if (cls >= 0 && (dcls == 3 ? !depth : cls != dcls)) {
            g_decl_unbridged = RP_DECL_NUMERIC_MISMATCH;
            nvn_unimpl("tex", "sampled_single_numeric_mismatch", NULL);
            return NULL;
        }
    }
    const int want = dtt - 1, have = has_v && v.set_target ? v.target : t.d.target;   // NVN 原目标：下面的分支与日志都按原目标（一维折成二维只在 rp_decl_view_target 里比较，#1810）
    int planned = rp_decl_view_target(&t, &v, has_v, dtt);
    if (!planned) return rp_view_by_id(id, c, t_out);
    if (planned < 0) {
        if (g_decl_probe) { g_decl_unbridged = 1; return NULL; }   // 出库程序核对：声明是出包时推的，不绑零贴图、不记未接，交调用方换现编版
        int cube = want == NVN_TEXTURE_TARGET_CUBEMAP || want == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY;
        if (cube && want == have) {
            nvn_unimpl("tex", "cube_view_layers", NULL);
            return decl_zero(dtt, dcls, c);
        }
        uint32_t layers = rp_tex_layer_count(&t);
        if (has_v && v.set_layers) layers = v.nlayers ? v.nlayers : (layers > v.min_layer ? layers - v.min_layer : 1);
        if (cube && (have == NVN_TEXTURE_TARGET_2D || (have == NVN_TEXTURE_TARGET_2D_ARRAY && layers < 6))) {
            if (!g_zero_cube_logged) {
                g_zero_cube_logged = 1;
                nvn_plat_log(NVN_PLAT_LOG_INFO, "tex", "声明为立方体的二维占位贴图绑定零贴图");
            }
            return decl_zero(dtt, dcls, c);
        }
        if (cube && have == NVN_TEXTURE_TARGET_2D_ARRAY && layers >= 6) {
            nvn_unimpl("tex", "cube_view_of_2d_array", NULL);
            return decl_zero(dtt, dcls, c);
        }
        const int new_pair = mismatch_pair_new(want, have, &t);   // 每种组合首次各打一行：修后还剩哪几种一眼看得出
        if (nvn_unimpl("tex", "decl_type_mismatch", NULL) == 1 || new_pair) {
            char m[320], at[96] = "位置不明";
            if (g_decl_at.stage >= 0) {
                static const char *const sn[6] = {"vs", "fs", "gs", "tcs", "tes", "cs"};   // NVN 阶段序
                const uint8_t *k = g_decl_at.key;
                snprintf(at, sizeof at, "%s 贴图槽 %d、着色器键 %02x%02x%02x%02x%02x%02x%02x%02x", g_decl_at.stage < 6 ? sn[g_decl_at.stage] : "?", g_decl_at.slot,
                         k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7]);
            }
            snprintf(m, sizeof m, "贴图类型不符：着色器声明目标 %d，贴图是 %d（%ux%ux%u，贴图号 %d；%s）：按 iOS / Ryujinx 绑声明类型的零贴图", want, have,
                     (unsigned)t.d.width, (unsigned)t.d.height, (unsigned)t.d.depth, id, at);
            nvn_plat_log(NVN_PLAT_LOG_WARN, "tex", m);
        }
        nvn_gpu_view z = decl_zero(dtt, dcls, c);
        return z ? z : rp_view_by_id(id, c, t_out);
    }
    view_t sv;   // 改写目标 / 层数之后 v 一定是一份完整记录
    return rp_view_for(&t, sample_view_rec(&t, &v, 1, &sv), c);
}

// 一组贴图槽的「编译事实」摘要：每槽取绑定贴图的有效格式、有效目标、深度（没登记的槽取「在不在池范围里」）。
// 着色器来源拿它判断「这些槽对编译来说跟上次一样」，一次加锁看完一组，不必逐槽取快照。
uint64_t rp_tex_fact_sig(const uint64_t *handles, int n, int tex_base, int tex_pool_n) {
    uint64_t hsh = 1469598103934665603ull;
    #define SIG_MIX(v) do { hsh ^= (uint64_t)(v); hsh *= 1099511628211ull; } while (0)
    pthread_mutex_lock(&g_rmu);
    for (int i = 0; i < n; i++) {
        long id = handles[i] ? (long)(handles[i] & 0xFFFFF) : (long)tex_base;
        if (id >= 0 && id < g_ntreg && g_treg[id].ok) { const treg_t *r = &g_treg[id];
            SIG_MIX(1); SIG_MIX(r->has_v && r->v.set_format ? r->v.format : r->t.d.format); SIG_MIX(r->has_v && r->v.set_target ? r->v.target : r->t.d.target); SIG_MIX(r->t.d.depth);
        } else { SIG_MIX(2); SIG_MIX(id >= tex_base && (uint64_t)(id - tex_base) < (uint64_t)tex_pool_n); }
    }
    pthread_mutex_unlock(&g_rmu);
    #undef SIG_MIX
    return hsh;
}

// 贴图号 → 登记时的贴图描述快照（着色器编译事实用；不建图）。1 = 有
static int g_treg_lf = -1; static unsigned g_treg_lfk;
uint64_t s2a_treg_lf_hits, s2a_treg_lf_retries;   // 读数 / 用例：无锁读成了几次、序号变了退回持锁几次
#ifdef S2A_TEST_TREG_MIDREAD
// 宿主单测：无锁读拷快照拷到一半时回调一次，用例在这一刻插入写方动作（同号重登记 / 扩容换表），让「写到一半被读」「旧表被放」确定地发生，
//   负对照不靠两线程碰运气撞时机（12-07：门禁机满载时两线程撞不上，负对照 3 次都没变红，先红后绿放行过 4 次）
void (*s2a_test_treg_midread)(int id);
#endif
// 无锁读：1 = 读到（ok 照登记表），0 = 没读成（序号变了或正在写），调用方持锁重读
static int treg_snap_lockfree(int id, tex_t *t, view_t *v, int *has_v, int *ok) {
    const uint64_t s1 = __atomic_load_n(&g_treg_seq, __ATOMIC_ACQUIRE);
    if (s1 & 1) return 0;
    const treg_t *arr = __atomic_load_n(&g_treg, __ATOMIC_RELAXED); const int n = __atomic_load_n(&g_ntreg, __ATOMIC_RELAXED);
    treg_t tmp = {0}; uint8_t rok = 0, rhv = 0;   // 置零只为 gcc -Wmaybe-uninitialized：tmp 只在 rok 时读
    if (arr && id >= 0 && id < n) {
        const uint32_t *src = (const uint32_t *)(const void *)&arr[id]; uint32_t *dst = (uint32_t *)(void *)&tmp;
        for (int i = 0; i < TREG_SNAP_WORDS; i++) {
#ifdef S2A_TEST_TREG_MIDREAD
            if (i == TREG_SNAP_WORDS / 2 && s2a_test_treg_midread) s2a_test_treg_midread(id);
#endif
            dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
        }
        rok = __atomic_load_n(&arr[id].ok, __ATOMIC_RELAXED); rhv = __atomic_load_n(&arr[id].has_v, __ATOMIC_RELAXED);
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&g_treg_seq, __ATOMIC_RELAXED) != s1) return 0;
    *ok = rok != 0;
    if (rok) { if (t) *t = tmp.t; if (v) *v = tmp.v; if (has_v) *has_v = rhv; }
    return 1;
}
#ifdef S2A_TEST_TREG_SCRUB
uint64_t s2a_treg_snap_calls;   // 宿主单测：这个入口被调了多少次（每笔调试历史快照的锁 / 拷贝计数）
#endif
int rp_tex_snap_by_id(int id, tex_t *t, view_t *v, int *has_v) {
    int ok = 0;
#ifdef S2A_TEST_TREG_SCRUB
    s2a_treg_snap_calls++;
#endif
    if (g_treg_lf < 0 || !(++g_treg_lfk & 255)) g_treg_lf = nvn_plat_flag("nvk_treg_lockfree", 0) != 0;   // 每 256 次重读：局内可轮臂
    if (g_treg_lf) {
        if (treg_snap_lockfree(id, t, v, has_v, &ok)) { s2a_treg_lf_hits++; return ok; }
        s2a_treg_lf_retries++;
    }
    pthread_mutex_lock(&g_rmu);
    if (id >= 0 && id < g_ntreg && g_treg[id].ok) { if (t) *t = g_treg[id].t; if (v) *v = g_treg[id].v; if (has_v) *has_v = g_treg[id].has_v; ok = 1; }
    pthread_mutex_unlock(&g_rmu);
    return ok;
}

// 后端建采样器失败的 why 以「sampler_」打头的 ASCII 名字开始时（#976），按这个名字记未接，普查能分出是哪一项；
// 否则记笼统的 samp_create。两种都在首次把后端原文打进红行。
static void samp_red(const nvn_gpu_err *err, const void *site) {
    char name[40]; size_t n = 0;
    if (!strncmp(err->why, "sampler_", 8))
        while (n + 1 < sizeof name && ((err->why[n] >= 'a' && err->why[n] <= 'z') || (err->why[n] >= '0' && err->why[n] <= '9') || err->why[n] == '_')) { name[n] = err->why[n]; n++; }
    name[n] = 0;
    if (nvn_unimpl("gpu", n ? name : "samp_create", site) == 1) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err->why[0] ? err->why : "samp_create（后端没写原因）");
}

static int samp_wrap_no_vk(uint32_t w) { return w == NVN_WRAP_MODE_MIRROR_CLAMP || w == NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER; }

// 两种采样器共享环绕近似与失败报红，不能在最近点变体失败后交回原线性采样器。
static nvn_gpu_samp samp_create(const samp_par *p, const void *site) {
    nvn_gpu_samp out = NULL; nvn_gpu_err err = {0};
    nvn_gpu_rc rc = nvn_gpu_samp_create(p, &out, &err);
    if (rc.code == NVN_GPU_E_UNSUPPORTED && (samp_wrap_no_vk(p->ws) || samp_wrap_no_vk(p->wt) || samp_wrap_no_vk(p->wr))) {
        // #976：Vulkan 不提供这两种环绕，近似成 MIRROR_CLAMP_TO_EDGE 并记账。
        nvn_unimpl("gpu", "samp_wrap_mirror_clamp_approx", site);
        samp_par q = *p;
        if (samp_wrap_no_vk(q.ws)) q.ws = NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE;
        if (samp_wrap_no_vk(q.wt)) q.wt = NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE;
        if (samp_wrap_no_vk(q.wr)) q.wr = NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE;
        memset(&err, 0, sizeof err);
        rc = nvn_gpu_samp_create(&q, &out, &err);
    }
    if (!nvn_gpu_ok(rc)) { out = NULL; samp_red(&err, site); }
    return out;
}

nvn_gpu_samp rp_samp_by_id(int id) {
#ifdef S2A_TEST_TREG_SCRUB
    rp_test_scalar_lookup(1);
#endif
    pthread_mutex_lock(&g_rmu);
    nvn_gpu_samp s = NULL;
    if (id >= 0 && id < g_nsreg && g_sreg[id].ok) {
        if (!g_sreg[id].s) g_sreg[id].s = samp_create(&g_sreg[id].p, &g_sreg[id]);
        s = g_sreg[id].s;
    }
    pthread_mutex_unlock(&g_rmu);
    return s;
}

// #1072：格式能力（FMT_FILTER / FMT_BLEND 等）按格式记住。后端每问一次都要查一遍格式特性，采样器配视图是每笔每个贴图都要判的。
// 高位 1 = 已查过；会话重开（rp_res_reset）清掉。
static uint32_t g_fmt_caps[512];
uint32_t rp_fmt_caps(uint32_t f) {
    if (f >= sizeof g_fmt_caps / sizeof g_fmt_caps[0]) return nvn_gpu_format_caps(f);
    uint32_t c = __atomic_load_n(&g_fmt_caps[f], __ATOMIC_ACQUIRE);
    if (!(c & 0x80000000u)) { c = nvn_gpu_format_caps(f) | 0x80000000u; __atomic_store_n(&g_fmt_caps[f], c, __ATOMIC_RELEASE); }
    return c & 0x7fffffffu;
}
static int samp_linear(const samp_par *p) {
    return p->magf == NVN_MAG_FILTER_LINEAR || p->minf == NVN_MIN_FILTER_LINEAR || p->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_NEAREST ||
           p->minf == NVN_MIN_FILTER_NEAREST_MIPMAP_LINEAR || p->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR || p->aniso > 1.0f;
}
// 采样器配上这张贴图：贴图的有效格式不能线性过滤（G710 的 RGBA16 UNORM、Adreno 830 的 D32S8 等）而采样器要线性过滤 / 级间插值 / 各向异性时，
// 照常绑是未定义行为。改用同参数的最近点采样器（级间也取最近、关各向异性），按格式具名记 tex / filter_unsupported_fmt_0x..。整数格式本来就走最近点，不管。
// 采样器备忘（同取视图备忘一个开关）：同一组（采样器号、贴图号）在登记表没变的这段时间里取到的一定是同一个采样器。
//   只在钉住窗口里用：别的线程这时重登记采样器，旧的会挂到窗口结束才放（nvn_be_reg_samp），交出去的一定活着。
//   只记「照原样交出」的结果；建不出来、要换最近点采样器的不记（后者每次要具名计数）。
enum { SM_N = 256 };
static _Thread_local struct { int sid, tid; uint64_t stamp; nvn_gpu_samp s; } g_sm[SM_N];
static nvn_gpu_samp samp_for_tex_raw(int sid, int tid, int *plain) {
#ifdef S2A_TEST_TREG_SCRUB
    rp_test_scalar_lookup(1);   // 按号取采样器的真取用点（鸿蒙把它并进一次持锁，不再经 rp_samp_by_id）
#endif
    *plain = 0;
    nvn_gpu_samp s = NULL; uint32_t fmt = 0; samp_par p; int have = 0;
    pthread_mutex_lock(&g_rmu);
    if (sid >= 0 && sid < g_nsreg && g_sreg[sid].ok) {
        if (!g_sreg[sid].s) g_sreg[sid].s = samp_create(&g_sreg[sid].p, &g_sreg[sid]);
        s = g_sreg[sid].s;
        if (s) { p = g_sreg[sid].p; have = 1; }
    }
    if (s && tid >= 0 && tid < g_ntreg && g_treg[tid].ok) fmt = (uint32_t)(g_treg[tid].has_v && g_treg[tid].v.set_format ? g_treg[tid].v.format : g_treg[tid].t.d.format);
    pthread_mutex_unlock(&g_rmu);
    if (!s) return s;
    *plain = 1;
    if (!fmt || !have || !samp_linear(&p)) return s;
    nvn_fmt_info fi; if (nvn_fmt_info_of(fmt, &fi) && (fi.kind == NVN_FMT_UINT || fi.kind == NVN_FMT_SINT)) return s;
    if (rp_fmt_caps(fmt) & NVN_GPU_FMT_FILTER) return s;
    *plain = 0;
    { char nm[40]; snprintf(nm, sizeof nm, "filter_unsupported_fmt_0x%x", (unsigned)fmt); nvn_unimpl("tex", nm, NULL); }
    nvn_gpu_samp out = NULL;
    pthread_mutex_lock(&g_rmu);
    if (sid < g_nsreg && g_sreg[sid].ok) {
        sreg_t *r = &g_sreg[sid];
        if (!r->sn) {
            samp_par q = r->p;
            q.magf = NVN_MAG_FILTER_NEAREST; q.minf = NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST; q.aniso = 1.0f;
            r->sn = samp_create(&q, r);
        }
        if (r->sn) out = r->sn;
    }
    pthread_mutex_unlock(&g_rmu);
    return out;
}
static int view_memo_on(void); static uint64_t vm_stamp_now(void);
nvn_gpu_samp rp_samp_for_tex(int sid, int tid) {
    int plain;
    const uint64_t st = view_memo_on() ? vm_stamp_now() : 0;   // 0 = 备忘关，或不在钉住窗口里
    if (!st) { vt_bad(); return samp_for_tex_raw(sid, tid, &plain); }
    const uint32_t k = ((uint32_t)sid * 2654435761u ^ (uint32_t)tid * 40503u) % SM_N;
    if (g_sm[k].s && g_sm[k].stamp == st && g_sm[k].sid == sid && g_sm[k].tid == tid) return g_sm[k].s;
    nvn_gpu_samp s = samp_for_tex_raw(sid, tid, &plain);
    // 取的过程中登记表动了：这一次的结果按新代号记不可靠，不记
    if (!(s && plain && vm_stamp_now() == st)) vt_bad();
    if (s && plain && vm_stamp_now() == st) { g_sm[k].sid = sid; g_sm[k].tid = tid; g_sm[k].stamp = st; g_sm[k].s = s; }
    return s;
}

nvn_gpu_samp rp_sampler_for_query(void) {
    pthread_mutex_lock(&g_rmu);
    if (!g_query_sampler) {
        // 查询不会读取这些值；给后端一个有效的物理对象，不登记为任何 NVN 池槽。
        // 取法对齐 Ryujinx DescriptorSetUpdater 的空 sampler 表示。
        samp_par p = {0}; p.minf = NVN_MIN_FILTER_NEAREST; p.magf = NVN_MAG_FILTER_NEAREST;
        p.ws = p.wt = p.wr = NVN_WRAP_MODE_REPEAT; p.cmp_mode = NVN_COMPARE_MODE_NONE;
        p.cmp_func = NVN_COMPARE_FUNC_ALWAYS; p.aniso = 1.f;
        nvn_gpu_err err = {0};
        if (!nvn_gpu_ok(nvn_gpu_samp_create(&p, &g_query_sampler, &err))) {
            g_query_sampler = NULL;
            if (nvn_unimpl("gpu", "query_sampler_create", NULL) == 1 && err.why[0]) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err.why);
        }
    }
    nvn_gpu_samp result = g_query_sampler;
    pthread_mutex_unlock(&g_rmu); return result;
}

// 类型 3 句柄（常量采样器；c2 分离表 / 游戏常量缓冲两种形态）的采样器登记号没登记 = Ryujinx 的空采样器：上游 SamplerPool.Get 对
//   (uint)id >= Items.Length 给 null、池内没写过的号读出全零描述符（最近点 / Repeat / LOD 0）；null 采样器在 Vulkan 后端
//   （DescriptorSetUpdater 的 _dummySampler）换成最近点 / Repeat 的 dummy 采样器，draw 照常提交。这边两种都绑 rp_sampler_for_query() 那个
//   同样取法的默认采样器、整笔照画，不跳笔（上游画的一笔，这边整笔消失，画面就缺一块）。
//   不是红行：信息计数 + 每局首次一行（带采样器号、登记号、池起点和容量），号越界在读数里仍看得见。
//   范围只在类型 3 句柄：登记了但后端建不出的（samp_create 已记账）、默认采样器也建不出的，仍返回 NULL，由调用方具名跳过；
//   采样器槽 / 分离采样器 / 整池数组不走这里（口径另议）。
static _Atomic uint64_t g_cs_default;   // 类型 3 句柄的采样器号没登记、绑了默认采样器的次数（信息计数；换局清零）
uint64_t rp_const_samp_default_count(void) { return atomic_load(&g_cs_default); }
// 采样器号没登记（号越过登记表 / 槽空，例如句柄高 12 位全 1 的 4095）：同 Ryujinx（SamplerPool.Get 越界给 null →
//   Vulkan DescriptorSetUpdater 绑 _dummySampler：最近点 / Repeat），绑同参数的默认采样器、整笔照画，不跳笔、不拿别的已登记采样器顶替。
//   登记了但后端建不出的、默认采样器也建不出的仍返回 NULL，由调用方具名跳过。组合句柄、分离采样器、贴图数组与类型 3 句柄同一口径。
static _Atomic uint64_t g_samp_default;   // 各口径合计：号没登记、绑了默认采样器的次数（信息计数；换局清零）
uint64_t rp_samp_default_count(void) { return atomic_load(&g_samp_default); }
static nvn_gpu_samp samp_or_default(int sid, int tid, int *defaulted) {
    nvn_gpu_samp s = rp_samp_for_tex(sid, tid);
    *defaulted = 0;
    if (s) return s;
    vt_bad();
    pthread_mutex_lock(&g_rmu);
    const int unregistered = sid < 0 || sid >= g_nsreg || !g_sreg[sid].ok;
    const int nreg = g_nsreg;
    pthread_mutex_unlock(&g_rmu);
    if (!unregistered || !(s = rp_sampler_for_query())) return NULL;
    *defaulted = 1;
    if (atomic_fetch_add(&g_samp_default, 1) == 0) {
        char b[200];
        snprintf(b, sizeof b, "采样器号 %d 没登记（登记表 %d 项）：同 Ryujinx，绑最近点 / Repeat 的默认采样器，不跳整笔", sid, nreg);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "tex", b);
    }
    return s;
}
nvn_gpu_samp rp_samp_or_default(int sid, int tid) { int d; return samp_or_default(sid, tid, &d); }
nvn_gpu_samp rp_samp_for_const_handle(int sid, int tid, int pool_base, int pool_n) {
    int defaulted;
    nvn_gpu_samp s = samp_or_default(sid, tid, &defaulted);
    if (!s || !defaulted) return s;
    if (atomic_fetch_add(&g_cs_default, 1) == 0) {
        char b[240];
        snprintf(b, sizeof b, "类型 3 句柄的采样器号 %d（登记号 %d，采样器池起点 %d、容量 %d）没登记：同 Ryujinx，绑最近点 / Repeat 的默认采样器，不跳整笔",
                 sid - pool_base, sid, pool_base, pool_n);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "tex", b);
    }
    return s;
}

// 整池数组（布局来源 NVN_RB_TEXP / NVN_RB_SAMPP，编译器给追不到槽的句柄的回退）：按池编号建一张不可变的池快照（nvn_backend.h nvn_gpu_pool_*）。
//   键 = (贴图 / 采样器, 池起点, 池长, 声明目标, 数值类)；登记表纪元或序号纪元变了才重建（快照不可原地改，换表 = 新建 + 放旧，
//   已绑的旧表由后端引用到命令段完成）。贴图项一律走 rp_view_by_id_decl：池内没登记的号 / 类型不符给声明类型的零贴图（#1147，同 Ryujinx），
//   取不到（已登记但建不出）记 UNAVAILABLE —— 后端按合同拒绑，这一笔具名跳过，不拿零贴图冒充。采样器项取不到记 EMPTY（表尾 dummy）。
//   线程：[提交]（开通道前，和贴图数组取视图同一处）。
enum { POOL_CACHE_N = 8 };
struct rp_pool_cache;
struct pool_watch {
    struct rp_pool_cache *cache;
    struct pool_watch *prev, *next;
    uint64_t image;
    uint32_t slot;
};
struct rp_pool_cache {
    int used, samp, base;
    uint32_t n;
    uint8_t dtt, dcls;
    uint64_t treg_gen, ser_gen, backing_gen;
    uint64_t wake_seq;
    int wake_pending;
    struct pool_watch *watch;
    uint64_t *wake;
    nvn_gpu_pool_table t;
};
static struct rp_pool_cache g_pcache[POOL_CACHE_N];
static uint32_t g_pcache_next; static uint64_t g_pool_builds, g_pool_items;
static nvn_hmap g_pool_watches = {.klen = 8};   // g_rmu，实际后备图像 → 已进入快照、会被 GPU 动态索引的槽

static void pool_image_wake_locked(nvn_gpu_tex tex) {
    const uint64_t key = (uintptr_t)tex;
    for (struct pool_watch *w = nvn_hm_get(&g_pool_watches, &key); w; w = w->next) {
        w->cache->wake[w->slot / 64] |= UINT64_C(1) << (w->slot % 64);
        w->cache->wake_pending = 1;
        w->cache->wake_seq++;
    }
    // 反索引申请失败的表从未挂槽，收到图像事件时使它下次走整表核对。
    for (int k = 0; k < POOL_CACHE_N; k++) {
        struct rp_pool_cache *p = &g_pcache[k];
        if (p->used && !p->samp && !p->watch) p->backing_gen = 0;
    }
}

static void pool_watch_set_locked(struct rp_pool_cache *p, uint32_t slot, nvn_gpu_tex tex) {
    struct pool_watch *w = &p->watch[slot];
    const uint64_t key = (uintptr_t)tex;
    if (w->image == key) return;
    if (w->image) {
        if (w->prev) w->prev->next = w->next;
        else if (w->next) nvn_hm_put(&g_pool_watches, &w->image, w->next);
        else nvn_hm_del(&g_pool_watches, &w->image);
        if (w->next) w->next->prev = w->prev;
    }
    *w = (struct pool_watch){.cache = p, .slot = slot, .image = key};
    if (key) {
        w->next = nvn_hm_get(&g_pool_watches, &key);
        if (w->next) w->next->prev = w;
        nvn_hm_put(&g_pool_watches, &key, w);
    }
}

static void pool_watch_drop_locked(struct rp_pool_cache *p) {
    if (p->watch) for (uint32_t i = 0; i < p->n; i++) pool_watch_set_locked(p, i, NULL);
    free(p->watch); free(p->wake);
    p->watch = NULL; p->wake = NULL; p->wake_pending = 0;
}

static void pool_watch_init_locked(struct rp_pool_cache *p) {
    if (p->samp || !nvn_gpu_pool_texture_at) return;
    p->watch = calloc(p->n, sizeof *p->watch);
    p->wake = calloc((p->n + 63) / 64, sizeof *p->wake);
    if (!p->watch || !p->wake) { pool_watch_drop_locked(p); return; }
    // 任意下标首次读取必须正确，Vulkan 在绑定前已写好所有可读槽。按实际图像索引 RT 唤醒，
    // 让未变的视图直接沿用，即使旧组还在 GPU 上执行也不原地改它。
    for (uint32_t i = 0; i < p->n; i++) pool_watch_set_locked(p, i, nvn_gpu_pool_texture_at(p->t, i));
}

static nvn_gpu_pool_item pool_resolve_item(const struct rp_pool_cache *p, uint32_t i, nvn_gpu_cmd c) {
    const int id = p->base + (int)i;
    if (p->samp) {
        nvn_gpu_samp s = rp_samp_by_id(id);
        return (nvn_gpu_pool_item){.state = s ? NVN_GPU_POOL_READY : NVN_GPU_POOL_EMPTY, .resource.samp = s};
    }
    nvn_gpu_view v = rp_view_by_id_decl(id, p->dtt, p->dcls, 0, c, NULL);
    return (nvn_gpu_pool_item){.state = v ? NVN_GPU_POOL_READY : NVN_GPU_POOL_UNAVAILABLE, .resource.view = v};
}

// 在锁内截取本表需要的登记事件，锁外按正常接口解析视图。超过日志容量或全局换底时走整表。
static int pool_delta_locked(const struct rp_pool_cache *p, uint64_t tg, uint64_t bg, uint64_t *bits) {
    if ((!p->samp && p->backing_gen != bg) || tg - p->treg_gen > POOL_EVENT_COUNT) return 0;
    const int kind = p->samp ? NVN_GPU_POOL_SAMPLER : NVN_GPU_POOL_IMAGE;
    for (uint64_t g = p->treg_gen; g < tg;) {
        ++g;
        const struct pool_event *e = &g_pool_events[g % POOL_EVENT_COUNT];
        if (e->gen != g || (e->kind == 0 && !p->samp)) return 0;
        if (e->kind != kind) continue;
        const int64_t a = (int64_t)e->base - p->base, b = a + e->count;
        uint32_t start = a < 0 ? 0 : a > p->n ? p->n : (uint32_t)a;
        const uint32_t end = b < 0 ? 0 : b > p->n ? p->n : (uint32_t)b;
        for (; start < end; start++) bits[start / 64] |= UINT64_C(1) << (start % 64);
    }
    return 1;
}

// 同一笔先取全套快照再查依赖、绑表。窗口内撤下的表仍须可用，等绑定或放弃后才交还。
static int pool_defer_release_locked(nvn_gpu_pool_table *retired) {
    if (!*retired || !t_pin) return 1;
    struct pinned_pool_table *pin = malloc(sizeof *pin);
    if (!pin) return 0;
    *pin = (struct pinned_pool_table){.table = *retired, .owner = pthread_self(), .next = g_pinned_pool_tables};
    g_pinned_pool_tables = pin;
    *retired = NULL;
    t_pool_retired = 1;
    g_npin_pool_tables++;
    __atomic_add_fetch(&g_pin_pend, 1, __ATOMIC_SEQ_CST);
    return 1;
}

static nvn_gpu_pool_table pool_update_delta(struct rp_pool_cache *p, uint64_t tg, uint64_t bg, nvn_gpu_cmd c) {
    uint64_t bits[1024] = {0};
    const uint32_t nw = (p->n + 63) / 64;
    pthread_mutex_lock(&g_rmu);
    int ok = pool_delta_locked(p, tg, bg, bits);
    const uint64_t wake_seq = p->wake_seq;
    const uint64_t content = g_sample_content;
    if (p->wake_pending) for (uint32_t i = 0; i < nw; i++) bits[i] |= p->wake[i];
    pthread_mutex_unlock(&g_rmu);
    if (!ok) return NULL;
    uint32_t n = 0;
    for (uint32_t i = 0; i < nw; i++) n += (uint32_t)__builtin_popcountll(bits[i]);
    if (!n) { p->treg_gen = tg; return p->t; }
    nvn_gpu_pool_patch *changes = malloc((size_t)n * sizeof *changes);
    if (!changes) return NULL;
    uint32_t used = 0;
    for (uint32_t i = 0; i < nw; i++) for (uint64_t b = bits[i]; b; b &= b - 1) {
        uint32_t at = i * 64 + (uint32_t)__builtin_ctzll(b);
        changes[used++] = (nvn_gpu_pool_patch){at, pool_resolve_item(p, at, c)};
    }
    pthread_mutex_lock(&g_rmu);
    ok = p->samp || (bg == atomic_load_explicit(&g_pool_backing_gen, memory_order_acquire) && content == g_sample_content);
    pthread_mutex_unlock(&g_rmu);
    nvn_gpu_pool_table next = NULL;
    nvn_gpu_err err = {0};
    nvn_gpu_rc rc = ok ? nvn_gpu_pool_update(p->t, changes, used, &next, &err) : (nvn_gpu_rc){NVN_GPU_E_ORDER};
    if (!nvn_gpu_ok(rc) || !next) { free(changes); return NULL; }
    nvn_gpu_pool_table retired = next != p->t ? p->t : NULL;
    pthread_mutex_lock(&g_rmu);
    if (!pool_defer_release_locked(&retired)) {
        pthread_mutex_unlock(&g_rmu);
        nvn_gpu_pool_release(next);
        free(changes);
        return NULL;
    }
    if (!p->samp) {
        if (p->watch) {
            for (uint32_t i = 0; i < used; i++)
                pool_watch_set_locked(p, changes[i].index, nvn_gpu_pool_texture_at(next, changes[i].index));
            if (p->wake_seq == wake_seq && p->wake_pending) {
                memset(p->wake, 0, nw * sizeof *p->wake);
                p->wake_pending = 0;
            }
        }
        // 此间新图的槽还没挂到反索引，不能假定看到了它的 CPU 写入事件。
        if (content != g_sample_content) p->backing_gen = 0;
    }
    p->t = next;
    p->treg_gen = tg;
    pthread_mutex_unlock(&g_rmu);
    free(changes);
    if (retired) nvn_gpu_pool_release(retired);
    return next;
}

nvn_gpu_pool_table rp_pool_table(nvn_gpu_cmd c, int samp, int base, uint32_t n, uint8_t dtt, uint8_t dcls, const char **why) {
    *why = NULL;
    if (!n || n >= 0xffff) { *why = "pool_length_unsupported"; return NULL; }
    pthread_mutex_lock(&g_rmu);
    if (g_pool_delta_on < 0) g_pool_delta_on = nvn_gpu_pool_update && nvn_plat_flag("nvk_bindless_inc_sync", 1) != 0;
    const int incremental = g_pool_delta_on;
    const uint64_t tg = rp_tex_reg_gen();
    const uint64_t bg = atomic_load_explicit(&g_pool_backing_gen, memory_order_acquire);
    const uint64_t content = g_sample_content;
    uint64_t sg = g_ser_gen;
    int slot = -1;
    for (int k = 0; k < POOL_CACHE_N; k++) {
        if (!g_pcache[k].used || g_pcache[k].samp != samp || g_pcache[k].base != base || g_pcache[k].n != n ||
            (!samp && (g_pcache[k].dtt != dtt || g_pcache[k].dcls != dcls))) continue;
        if (g_pcache[k].treg_gen == tg &&
            (incremental ? samp || (g_pcache[k].backing_gen == bg && !g_pcache[k].wake_pending)
                         : g_pcache[k].ser_gen == sg && (samp || g_pcache[k].backing_gen == bg))) {
            pthread_mutex_unlock(&g_rmu);
            return g_pcache[k].t;
        }
        slot = k; break;   // 同键旧表：增量失败时按原路径重建
    }
    pthread_mutex_unlock(&g_rmu);
    if (incremental && slot >= 0) {
        nvn_gpu_pool_table next = pool_update_delta(&g_pcache[slot], tg, bg, c);
        if (next) return next;
    }
    nvn_gpu_pool_item *items = calloc(n, sizeof *items);
    if (!items) { *why = "pool_table_alloc_failed"; return NULL; }
    nvn_gpu_pool_desc d; memset(&d, 0, sizeof d);
    d.kind = samp ? NVN_GPU_POOL_SAMPLER : NVN_GPU_POOL_IMAGE; d.count = n; d.items = items;
    if (samp) {
        d.dummy.samp = rp_sampler_for_query();
        if (!d.dummy.samp) { free(items); *why = "pool_dummy_sampler_failed"; return NULL; }
        for (uint32_t i = 0; i < n; i++) { nvn_gpu_samp sp = rp_samp_by_id(base + (int)i);
            if (sp) { items[i].state = NVN_GPU_POOL_READY; items[i].resource.samp = sp; } else items[i].state = NVN_GPU_POOL_EMPTY; }
    } else {
        d.dummy.view = decl_zero(dtt, dcls, c);
        if (!d.dummy.view) { free(items); *why = "pool_dummy_texture_failed"; return NULL; }
        uint64_t before;
        g_in_pool_build = 1;
        do {
            before = g_afbc_generation;
            for (uint32_t i = 0; i < n; i++) {
                nvn_gpu_view v = rp_view_by_id_decl(base + (int)i, dtt, dcls, 0, c, NULL);
                items[i].state = v ? NVN_GPU_POOL_READY : NVN_GPU_POOL_UNAVAILABLE;
                items[i].resource.view = v;
            }
        } while (g_afbc_generation != before);
        g_in_pool_build = 0;
        rs_pool_note(base, n);   // 内部分辨率：池里有缩放图就排进待退回队列（下一个安全点换回原尺寸）
    }
    nvn_gpu_pool_table t = NULL; nvn_gpu_err err = {0};
    nvn_gpu_rc rc = nvn_gpu_pool_create(&d, &t, &err);
    free(items);
    if (!nvn_gpu_ok(rc)) {
        *why = rc.code == NVN_GPU_E_UNSUPPORTED ? "pool_table_unsupported" : "pool_table_create_failed";
        if (nvn_unimpl("tex", *why, NULL) == 1 && err.why[0]) nvn_plat_log(NVN_PLAT_LOG_RED, "tex", err.why);
        return NULL;
    }
    // 序号纪元取建完之后的：本次建表自己取视图会建存储、让序号纪元前进（不是别人改了映射）；登记纪元用建表前读的，建表期间有新登记就下一笔再建
    pthread_mutex_lock(&g_rmu); sg = g_ser_gen; pthread_mutex_unlock(&g_rmu);
    g_pool_builds++; g_pool_items += n;
    if (slot < 0) { for (int k = 0; k < POOL_CACHE_N && slot < 0; k++) if (!g_pcache[k].used) slot = k;
                    if (slot < 0) slot = (int)(g_pcache_next++ % POOL_CACHE_N); }
    pthread_mutex_lock(&g_rmu);
    nvn_gpu_pool_table retired = g_pcache[slot].t;
    if (!pool_defer_release_locked(&retired)) {
        pthread_mutex_unlock(&g_rmu);
        nvn_gpu_pool_release(t);
        *why = "pool_table_pin_alloc_failed";
        return NULL;
    }
    pool_watch_drop_locked(&g_pcache[slot]);
    g_pcache[slot].used = 1; g_pcache[slot].samp = samp; g_pcache[slot].base = base; g_pcache[slot].n = n;
    g_pcache[slot].dtt = dtt; g_pcache[slot].dcls = dcls; g_pcache[slot].treg_gen = tg; g_pcache[slot].ser_gen = sg; g_pcache[slot].t = t;
    g_pcache[slot].backing_gen = incremental && !samp && content != g_sample_content ? 0 : bg;
    if (incremental) pool_watch_init_locked(&g_pcache[slot]);
    pthread_mutex_unlock(&g_rmu);
    if (retired) nvn_gpu_pool_release(retired);
    if (!(g_pool_builds & (g_pool_builds - 1))) {   // 到 2 的幂打一行：重建频率与项数（流式加载时若每帧重建，这里看得出）
        char m[160]; snprintf(m, sizeof m, "整池数组快照：第 %llu 次建表，累计 %llu 项（本次 %s 池 %u 项，起点 %d）",
                              (unsigned long long)g_pool_builds, (unsigned long long)g_pool_items, samp ? "采样器" : "贴图", n, base);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "tex", m);
    }
    return t;
}
// 核心侧视图缓存现存量（后端持有者普查打完分组行后请求、下一次 rp_view_pin_end 入口报，grep "memacct holders core"）：登记表 / 视图表 / 窗口钉住 / 池快照缓存各拿着多少，
// 池快照里过期（登记纪元或序号纪元已变、还没被同键重建替掉）的有几张——过期表照旧持着建表时每一项的视图。
void nvn_be_view_census(char *out, size_t n);
static _Atomic int g_census_req;
void nvn_be_view_census_request(void) { atomic_store_explicit(&g_census_req, 1, memory_order_relaxed); }   // 后端（可能在 g_rmu 下被调）：只置位
static void census_maybe(void) {   // 不持 g_rmu 时调（rp_view_pin_end 入口）：后端请过就报一行
    if (!atomic_load_explicit(&g_census_req, memory_order_relaxed) || !atomic_exchange(&g_census_req, 0)) return;
    char line[400]; const int at = snprintf(line, sizeof line, "memacct holders core: ");
    nvn_be_view_census(line + at, sizeof line - (size_t)at);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "mem", line);
}
void nvn_be_view_census(char *out, size_t n) {
    if (!out || !n) return;
    const uint64_t tg = rp_tex_reg_gen();
    pthread_mutex_lock(&g_rmu);
    int treg = 0, vf = 0, pinned = 0, pc = 0, pc_stale = 0; uint64_t pc_items = 0, pc_stale_items = 0;
    for (int i = 0; i < g_ntreg; i++) if (g_treg[i].view) treg++;
    for (int i = 0; i < VF_N; i++) if (g_vf[i].view) vf++;
    for (struct registered_view *p = g_pinned_registered_views; p; p = p->next) pinned++;
    for (int k = 0; k < POOL_CACHE_N; k++) if (g_pcache[k].used && !g_pcache[k].samp) {
        pc++; pc_items += g_pcache[k].n;
        if (g_pcache[k].treg_gen != tg || g_pcache[k].ser_gen != g_ser_gen) { pc_stale++; pc_stale_items += g_pcache[k].n; }
    }
    snprintf(out, n, "treg-views=%d vf-views=%d pinned=%d pin-tmp=%d pin-depth=%u pool-cache=%d/%llu stale=%d/%llu builds=%llu pool-build-storages=%llu"
             " storages=%d by-serial=%u alias=%u alias-taken=%llu alias-dead=%llu",
             treg, vf, pinned, g_npin_tmp, PIN_DEPTH(), pc, (unsigned long long)pc_items, pc_stale, (unsigned long long)pc_stale_items,
             (unsigned long long)g_pool_builds, (unsigned long long)g_pool_tex_made, g_built, g_by_serial.n, g_alias.n,
             (unsigned long long)g_alias_taken, (unsigned long long)g_alias_dead);
    pthread_mutex_unlock(&g_rmu);
}
static void pool_cache_reset(void) {
    pthread_mutex_lock(&g_rmu);
    for (int k = 0; k < POOL_CACHE_N; k++) pool_watch_drop_locked(&g_pcache[k]);
    pool_retired_drain_locked(NULL);
    pthread_mutex_unlock(&g_rmu);
    for (int k = 0; k < POOL_CACHE_N; k++) if (g_pcache[k].used) nvn_gpu_pool_release(g_pcache[k].t);
    memset(g_pcache, 0, sizeof g_pcache);
}

void rp_res_reset(void) {
    pool_cache_reset();   // 池快照先放（引用着零贴图 / 视图 / 采样器）
    pthread_mutex_lock(&g_rmu);
    pthread_mutex_lock(&g_tex_reg_mu); memset(g_tex_reg, 0, sizeof g_tex_reg); memset(g_tex_gap_hist, 0, sizeof g_tex_gap_hist); g_tex_gap_n = 0; pthread_mutex_unlock(&g_tex_reg_mu);
    g_afbc_key_count = 0;
    atomic_store(&g_afbc_created, 0);
    atomic_store(&g_afbc_storage, 0);
    atomic_store(&g_afbc_format, 0);
    atomic_store(&g_afbc_premarked, 0);
    memset(g_lwb_dead, 1, g_nlwb_fl); while (g_nlinear_wb) linear_wb_remove(g_nlinear_wb - 1);   // 线性目标回写的项：会话收尾一并丢
    while (g_ngst) gland_drop(g_ngst - 1);   // 按需落回的项：会话收尾一并丢（在途的回调认不出序号，自己放缓冲）
    for (int i = 0; i < g_ntreg; i++) treg_drop_view(&g_treg[i]);
    vf_drop_serial(0);
    { int s = nvn_plat_flag("nvk_vf_sets", VF_SETS_MAX); g_vf_sets = s < 1 ? 1u : s > VF_SETS_MAX ? (uint32_t)VF_SETS_MAX : (uint32_t)s; }   // 表空了才换组数（格号不跨复位）
    for (int target = 0; target <= NVN_TEXTURE_TARGET_BUFFER; target++) for (int cls = 0; cls < 4; cls++) {
        if (g_zero[target][cls].view) nvn_gpu_view_release(g_zero[target][cls].view);
        if (g_zero[target][cls].tex) nvn_gpu_tex_release(g_zero[target][cls].tex);
    }
    memset(g_zero, 0, sizeof g_zero); g_zero_cube_logged = 0; g_mm_n = 0; atomic_store(&g_cs_default, 0); atomic_store(&g_samp_default, 0); atomic_store(&g_ubo_zero, 0);
    for (int i = 0; i < g_nsreg; i++) { if (g_sreg[i].s) nvn_gpu_samp_release(g_sreg[i].s); if (g_sreg[i].sn) nvn_gpu_samp_release(g_sreg[i].sn); }
    memset(g_fmt_caps, 0, sizeof g_fmt_caps);
    if (g_query_sampler) nvn_gpu_samp_release(g_query_sampler);
    g_query_sampler = NULL;
    treg_w_begin(); free(g_treg); __atomic_store_n(&g_treg, (treg_t *)NULL, __ATOMIC_RELAXED); __atomic_store_n(&g_ntreg, 0, __ATOMIC_RELAXED); treg_w_end();
    for (int i = 0; i < g_ntreg_old; i++) free(g_treg_old[i]);
    free(g_treg_old); g_treg_old = NULL; g_ntreg_old = g_ctreg_old = 0; __atomic_fetch_add(&g_treg_gen, 1, __ATOMIC_RELEASE); rev_all(); free(g_sreg); g_sreg = NULL; g_nsreg = 0; g_tpool_n = 0;
    // 一份存储可能同时挂在序号表（多次）和共用表里：先收集去重再放
    struct rp_tex **all = NULL; int n = 0, cap = 0;
    nvn_hmap *tabs[2] = {&g_by_serial, &g_alias};
    for (int k = 0; k < 2; k++) for (uint32_t i = 0; i < tabs[k]->cap; i++) { struct rp_tex *x = nvn_hm_val_at(tabs[k], i); if (!x) continue;
        int dup = 0; for (int j = 0; j < n; j++) if (all[j] == x) { dup = 1; break; }
        if (dup) continue;
        if (n == cap) { cap = cap ? cap * 2 : 64; all = realloc(all, (size_t)cap * sizeof *all); }
        all[n++] = x; }
    for (int j = 0; j < n; j++) { if (all[j]->g) nvn_gpu_tex_release(all[j]->g); tex_nodes_free(all[j]); tex_bytes_drop(all[j]); texdiag_drop(all[j]); free(all[j]->runs); free(all[j]->sers); free(all[j]); }
    free(all);
    tex_limbo_drain(g_limbo); g_limbo = NULL; memset(g_hold_on, 0, sizeof g_hold_on); g_hold_over = 0;   // 收尾：没配上 end 的窗口一并关，里面延后的后端贴图也放掉
    nvn_hmap *clr[] = {&g_by_serial, &g_alias, &g_cpu_ser, &g_pool_gpu, &g_live};
    for (size_t k = 0; k < sizeof clr / sizeof clr[0]; k++) { uint32_t kl = clr[k]->klen; free(clr[k]->slots); nvn_hm_init(clr[k], kl); }
    if (g_texdiag_on == 1 && g_texdiag_events) {
        char line[256]; snprintf(line, sizeof line, "events=%llu first=%llu repeat=%llu initial=%llu same=%llu changed=%llu unknown=%llu",
            (unsigned long long)g_texdiag_events, (unsigned long long)g_texdiag_first, (unsigned long long)(g_texdiag_events - g_texdiag_first),
            (unsigned long long)g_texdiag_initial, (unsigned long long)g_texdiag_same, (unsigned long long)g_texdiag_changed, (unsigned long long)g_texdiag_unknown);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "tex-reupload-summary", line);
    }
    g_texdiag_events = g_texdiag_first = g_texdiag_same = g_texdiag_changed = g_texdiag_initial = g_texdiag_unknown = 0;
    g_tex_auto = (struct rp_auto_window){0};
    g_built = 0; g_bc1_upload_sub = 0; g_tex_bytes_upload_sub = 0; g_tex_bytes_on = -1; __atomic_store_n(&g_zero_pend_n, 0, __ATOMIC_RELEASE); ser_gen_bump(); rev_all(); g_texdiag_on = -1;
    g_pool_delta_on = -1;
    rs_reset_locked();
    pthread_mutex_unlock(&g_rmu);
}

int rp_res_tex_built(void) { pthread_mutex_lock(&g_rmu); int n = g_built; pthread_mutex_unlock(&g_rmu); return n; }
int rp_res_tex_serials(void) { pthread_mutex_lock(&g_rmu); int n = (int)g_by_serial.n; pthread_mutex_unlock(&g_rmu); return n; }
uint64_t rp_res_thread_uploads(void) { return g_tl_uploads; }
uint64_t rp_res_thread_upload_last(int *how) { if (how) *how = g_tl_up_how; return g_tl_up_serial; }
uint64_t rp_res_thread_upload_prevser(void) { return g_tl_up_prevser; }   // 最近一次核对日志的贴图：它上一次读日志时的序号   // 本线程上传的次数（比对档用）
uint64_t rp_res_uploads(void) { pthread_mutex_lock(&g_rmu); uint64_t n = g_uploads; pthread_mutex_unlock(&g_rmu); return n; }

// 调试：序号 → 后端贴图（没建过 = NULL）。读回落盘用（rp_debug_dump_chain）
nvn_gpu_tex rp_tex_backend_by_serial(uint64_t serial) {
    pthread_mutex_lock(&g_rmu);
    struct rp_tex *x = nvn_hm_get(&g_by_serial, &serial); nvn_gpu_tex g = x ? x->g : NULL;
    pthread_mutex_unlock(&g_rmu);
    return g;
}

int rp_tex_is_read(const tex_t *t, const rp_pass_read *reads, int n) {
    if (!t || !t->serial) return 0;
    pthread_mutex_lock(&g_rmu);
    struct rp_tex *x = nvn_hm_get(&g_by_serial, &t->serial);
    if (!x) x = live_storage(t);
    if (!x && t->pool) {
        alias_key key; alias_key_of(&key, t);
        x = nvn_hm_get(&g_alias, &key);
        int sparse = 0;
        if (x && cpu_content(t, &sparse)) x = NULL;
    }
    // 持锁查询到结束，期间不能由客体线程 Finalize 底图。
    int read = 0;
    if (x) for (int i = 0; i < n && !read; i++)
        read = reads[i].tex == x->g || (reads[i].pool && nvn_gpu_pool_has_texture(reads[i].pool, x->g));
    pthread_mutex_unlock(&g_rmu);
    return read;
}

int rp_tex_storage_aliases(const tex_t *a, const tex_t *b) {
    if (!a || !b || !a->serial || !b->serial || a->serial == b->serial ||
        !a->pool || a->pool != b->pool || a->off != b->off) return 0;
    alias_key ka, kb;
    alias_key_of(&ka, a); alias_key_of(&kb, b);
    if (memcmp(&ka, &kb, sizeof ka)) return 0;
    pthread_mutex_lock(&g_rmu);
    const struct rp_tex *x = nvn_hm_get(&g_by_serial, &a->serial);
    const struct rp_tex *y = nvn_hm_get(&g_by_serial, &b->serial);
    int sparse = 0;
    if (!x) x = live_storage(a);
    if (!y) y = live_storage(b);
    live_key la, lb;
    int exact = live_key_of(&la, a) && live_key_of(&lb, b) && !memcmp(&la, &lb, sizeof la);
    int shared = x && y ? x == y : ((!x && !y && exact) ||
        ((x ? x->in_alias : !cpu_content(a, &sparse)) && (y ? y->in_alias : !cpu_content(b, &sparse))));
    pthread_mutex_unlock(&g_rmu);
    return shared;
}

#include "rp_rscale.inc"

// ---------- 帧录（rp_frec.inc）：登记表存盘 / 恢复 ----------
// 存的是「回放一帧之前必须先有」的登记：贴图 / 图像登记快照（tex_t / view_t 原样，里面的地址指向游戏窗口，回放按原址映射）、
//   采样器登记参数、CPU 写过的贴图序号、GPU 写过的池、贴图池容量。后端对象（存储、视图、采样器句柄）一律不存，回放时按需现建。
//   恢复走与真机同一组登记入口（nvn_be_reg_tex / nvn_be_reg_samp / nvn_be_set_tex_pool_n / nvn_be_pool_gpu_written），CPU 写过的序号直接进表。
static int rf_w(FILE *f, const void *p, size_t n) { return fwrite(p, 1, n, f) == n ? 0 : -1; }
static int rf_r(FILE *f, void *p, size_t n) { return fread(p, 1, n, f) == n ? 0 : -1; }
static int rf_hm_save(FILE *f, const nvn_hmap *m) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < m->cap; i++) if (nvn_hm_val_at(m, i)) n++;
    int e = rf_w(f, &n, 4);
    for (uint32_t i = 0; i < m->cap; i++) if (nvn_hm_val_at(m, i)) e |= rf_w(f, nvn_hm_key_at_c(m, i), 8);
    return e;
}
// 帧录：内容以 GPU 为准的贴图存储各给一个贴图对象（锁里收集、锁外回调：回调会读回贴图，读回自己拿 g_rmu）。返回个数
int rp_res_gpu_tex_each(void (*cb)(void *ctx, const tex_t *t), void *ctx) {
    pthread_mutex_lock(&g_rmu);
    tex_t *ts = calloc(g_by_serial.cap ? g_by_serial.cap : 1, sizeof *ts); const struct rp_tex **xs = calloc(g_by_serial.cap ? g_by_serial.cap : 1, sizeof *xs); uint32_t n = 0;
    for (uint32_t i = 0; ts && xs && i < g_by_serial.cap; i++) {
        const struct rp_tex *x = nvn_hm_val_at(&g_by_serial, i);
        if (!x || !x->gpu_written || !x->has_src) continue;
        int dup = 0; for (uint32_t k = 0; k < n && !dup; k++) dup = xs[k] == x;
        if (!dup) { xs[n] = x; ts[n] = x->src; n++; }   // 锁里拷一份：锁外回调时存储可能被释放
    }
    pthread_mutex_unlock(&g_rmu);
    for (uint32_t k = 0; ts && k < n; k++) cb(ctx, &ts[k]);
    free(ts); free(xs);
    return (int)n;
}
// 帧回放每遍开始前（第 0 遍也调，那时什么都没有）：清掉上一遍留下的「GPU 内容待落回游戏内存」的账——按需落回（gland）与线性目标回写（linear_wb）。
//   不清的话：上一遍 GPU 写过的贴图在这一遍有人从游戏内存上传时先被落回（游戏内存刚按 mem.bin 写回成帧开头的字节，块哈希与记账时相同，判「CPU 没改过」照落），
//   这一遍读到的是上一遍的 GPU 结果。第 0 遍开头没有这些账，各遍开头与第 0 遍一致（12-05 f5461：第 0、1 遍出图一致，第 2 遍 16.77%、第 3 遍 49.91% 越放越偏——
//   第 1 遍推迟上传、提交末尾暂存，第 2 遍落回）。out = {清掉的落回项, 其中已暂存 / 做完待落的, 清掉的线性回写项}
void rp_res_frec_pass_reset(uint32_t out[3]) {
    pthread_mutex_lock(&g_rmu);
    out[0] = g_ngst; out[1] = 0; out[2] = g_nlinear_wb;
    for (unsigned i = 0; i < g_ngst; i++) out[1] += g_gst[i].st == GL_STAGING || g_gst[i].st == GL_READY;
    while (g_ngst) gland_drop(g_ngst - 1);   // 负对照锚点：frec-pass-reset
    while (g_nlinear_wb) linear_wb_remove(g_nlinear_wb - 1);
    pthread_mutex_unlock(&g_rmu);
}
// 帧录帧末：本轮（rp_res_frec_epoch）被 GPU 写过、内容以 GPU 为准的存储各给一个贴图对象与写序（锁里收集、锁外回调）。返回个数
int rp_res_frec_written_each(void (*cb)(void *ctx, const tex_t *t, uint32_t wev, uint64_t fw_draw, uint64_t lw_draw), void *ctx) {
    pthread_mutex_lock(&g_rmu);
    const uint32_t cap = g_by_serial.cap ? g_by_serial.cap : 1;
    struct wr { tex_t t; const struct rp_tex *x; uint32_t wev; uint64_t fw, lw; } *v = calloc(cap, sizeof *v); uint32_t n = 0;
    for (uint32_t i = 0; v && i < g_by_serial.cap; i++) {
        const struct rp_tex *x = nvn_hm_val_at(&g_by_serial, i);
        if (!x || !x->gpu_written || !x->has_src || !g_wepoch || x->wepoch != g_wepoch) continue;
        int dup = 0; for (uint32_t k = 0; k < n && !dup; k++) dup = v[k].x == x;
        if (!dup) { v[n].t = x->src; v[n].x = x; v[n].wev = x->wev; v[n].fw = x->fw_draw; v[n].lw = x->lw_draw; n++; }
    }
    pthread_mutex_unlock(&g_rmu);
    for (uint32_t k = 0; v && k < n; k++) cb(ctx, &v[k].t, v[k].wev, v[k].fw, v[k].lw);
    free(v);
    return (int)n;
}
// 帧录诊断（只读）：内容以 GPU 为准的贴图存储（渲染目标、GPU 写过的图）个数与约略字节数（宽×高×深×层级首级、按块字节）。
//   这些存储的内容只在 GPU 上、不在游戏内存里：帧录逐级逐层读回存 gpu_tex.bin，回放写回；读不回的（多重采样 / 深度等）回放从空白开始
void rp_res_gpu_tex_stats(uint32_t *n, uint64_t *bytes) {
    *n = 0; *bytes = 0;
    pthread_mutex_lock(&g_rmu);
    const struct rp_tex **seen = calloc(g_by_serial.cap ? g_by_serial.cap : 1, sizeof *seen); uint32_t ns = 0;
    for (uint32_t i = 0; seen && i < g_by_serial.cap; i++) {
        const struct rp_tex *x = nvn_hm_val_at(&g_by_serial, i);
        if (!x || !x->gpu_written) continue;
        int dup = 0; for (uint32_t k = 0; k < ns && !dup; k++) dup = seen[k] == x;
        if (dup) continue;
        seen[ns++] = x;
        // 尺寸与格式按后端实际建的图读（live.d 只在有活对象引用时才填，渲染目标多半是空的，原先按它算出来 234 份才 18 MB）
        nvn_gpu_tex_info ti; memset(&ti, 0, sizeof ti); if (x->g) nvn_gpu_tex_info_get(x->g, &ti);
        int bw = 1, bh = 1; const int bpb = nvn_fmt_bpb((int)ti.nvn_format, &bw, &bh);
        const uint64_t w = (ti.w + (uint32_t)bw - 1) / (uint32_t)bw, h = (ti.h + (uint32_t)bh - 1) / (uint32_t)bh;
        const uint64_t one = w * h * (ti.depth ? ti.depth : 1) * (ti.layers ? ti.layers : 1) * (ti.samples ? ti.samples : 1) * (uint64_t)(bpb > 0 ? bpb : 0);
        *bytes += one;
        if (ns <= 300) { char m[200]; snprintf(m, sizeof m, "帧录：GPU 内容贴图 #%u 格式 %#x %ux%ux%u 层 %u 级 %u 采样 %u 约 %llu KB%s", ns, ti.nvn_format, ti.w, ti.h, ti.depth, ti.layers, ti.levels,
                                          ti.samples, (unsigned long long)(one >> 10), bpb > 0 ? "" : "（格式块字节未知，没计入）"); nvn_plat_log(NVN_PLAT_LOG_INFO, "frec", m); }
    }
    *n = ns; free(seen);
    pthread_mutex_unlock(&g_rmu);
}
// 帧回放（rp_frec.inc gpu_tex.bin）：录制那一刻内容只在 GPU 上的贴图存储，把录下的一级一层线性内容直接传进它的后端存储、归 GPU（同录制时的状态）。
//   不经游戏内存。原先交织写回游戏内存、标 CPU 写过、用时按 CPU 内容重传，错在两处（12-04 f6001 回放 3D 场景整片横条噪点、界面层正常）：
//   ① 这些存储大量同址（游戏的临时渲染目标堆在虚拟池里，f6600 录像 274 份里 123 份被后写回的同址存储盖住），游戏内存只装得下最后写的那份；
//   ② 标成 CPU 贴图的存储不进同址共享表（tex_resolve_locked 的 share），同一存储的另一个贴图对象（录像只存每份存储的一个对象）另建一份内容空白的存储：
//      本帧往这个对象画、从那个对象采样，两边不是同一张图。
//   新建存储按「内容归 GPU」建（g_res_frec_gpu），进同址共享表，与录制时一样；已建过（第 2 遍起）就沿用、重传内容。
//   r：这一级的整片区域（三维带全部片），row / img：src 的行距 / 片距（同录制 frec_gputex_cb 与 ReadTexels）。交后端时换成整个体积的字节数：nvn_gpu_tex_upload 的
//   image_bytes 是整块源的可读长度（upload_all 同口径），不是片距——12-04 真机 f5611 三维 64x64x64 贴图只给一片，BC 现解路线校验「源体积长度非法」整段失败，
//   非 BC 的三维也只暂存了第一片。调用方：不在提交里、持提交锁（同 ReadTexels 的旁路段）。返回 0 = 已录进一段旁路段并交出（src 返回即可释放）；-1 = 开不了段 / 建不出存储 / 缩放存储退不回原尺寸
int rp_res_frec_tex_put(const tex_t *t, unsigned level, unsigned layer, const NVNcopyRegion *r, const void *src, size_t row, size_t img) {
    if (!t || !t->serial || !r || !src) return -1;
    nvn_gpu_cmd c = rp_side_begin("frec gpu_tex");
    if (!c) return -1;
    rp_tex_hold_begin();
    res_lock();
    g_res_frec_gpu = 1; struct rp_tex *x = tex_resolve_locked(t, c, 0); g_res_frec_gpu = 0;
    if (x && x->rs == RS_SCALED) rs_cpu_back_locked(t, x);   // 上一遍被内部分辨率缩过：换回原尺寸存储再传原尺寸内容
    const int ok = x && x->rs != RS_SCALED;
    if (ok) { const size_t vol = img * (size_t)(r->depth > 1 ? r->depth : 1); nvn_gpu_tex_upload(c, x->g, level, layer, r, src, row, vol); mark_gpu_written_locked(t, 0); x->frec = 1; }   // 负对照锚点：frec-gputex（整行撤掉）、frec-gputex-vol（vol 撤成 img 即 12-04 真机的错）
    pthread_mutex_unlock(&g_rmu);
    const uint64_t f = rp_side_commit(c);
    rp_tex_hold_end();
    return ok && f ? 0 : -1;
}
int rp_res_frec_save(FILE *f) {
    pthread_mutex_lock(&g_rmu);
    uint32_t mg = 0x31524652u, nt = 0, ns = 0;   // "RFR1"
    for (int i = 0; i < g_ntreg; i++) if (g_treg[i].ok) nt++;
    for (int i = 0; i < g_nsreg; i++) if (g_sreg[i].ok) ns++;
    int e = rf_w(f, &mg, 4) | rf_w(f, &g_tpool_n, 4) | rf_w(f, &nt, 4);
    for (int i = 0; i < g_ntreg; i++) if (g_treg[i].ok) {
        const treg_t *r = &g_treg[i]; int32_t id = i; uint8_t hv = r->has_v;
        e |= rf_w(f, &id, 4) | rf_w(f, &r->t, sizeof r->t) | rf_w(f, &hv, 1) | rf_w(f, &r->v, sizeof r->v);
    }
    e |= rf_w(f, &ns, 4);
    for (int i = 0; i < g_nsreg; i++) if (g_sreg[i].ok) { int32_t id = i; e |= rf_w(f, &id, 4) | rf_w(f, &g_sreg[i].p, sizeof g_sreg[i].p); }
    e |= rf_hm_save(f, &g_cpu_ser) | rf_hm_save(f, &g_pool_gpu);
    pthread_mutex_unlock(&g_rmu);
    return e;
}
int rp_res_frec_load(FILE *f) {
    uint32_t mg, nt, ns; int32_t tpn;
    if (rf_r(f, &mg, 4) || mg != 0x31524652u || rf_r(f, &tpn, 4) || rf_r(f, &nt, 4)) return -1;
    nvn_be_set_tex_pool_n(tpn);
    for (uint32_t k = 0; k < nt; k++) {
        int32_t id; tex_t t; uint8_t hv; view_t v;
        if (rf_r(f, &id, 4) || rf_r(f, &t, sizeof t) || rf_r(f, &hv, 1) || rf_r(f, &v, sizeof v)) return -1;
        nvn_be_reg_tex(id, &t, hv ? &v : NULL);
    }
    if (rf_r(f, &ns, 4)) return -1;
    for (uint32_t k = 0; k < ns; k++) { int32_t id; samp_par p; if (rf_r(f, &id, 4) || rf_r(f, &p, sizeof p)) return -1; nvn_be_reg_samp(id, &p); }
    for (int which = 0; which < 2; which++) {
        uint32_t n; if (rf_r(f, &n, 4)) return -1;
        for (uint32_t k = 0; k < n; k++) {
            uint64_t key; if (rf_r(f, &key, 8)) return -1;
            if (which) nvn_be_pool_gpu_written((const void *)(uintptr_t)key);
            else { pthread_mutex_lock(&g_rmu); nvn_hm_put(&g_cpu_ser, &key, (void *)1); __atomic_fetch_add(&g_memo_gen, 1, __ATOMIC_RELEASE); rev_all(); pthread_mutex_unlock(&g_rmu); }   // 同 mark_cpu（恢复时还没有存储，只进表）
        }
    }
    return 0;
}
