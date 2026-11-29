// 内存池在后端的镜像缓冲，与缓冲类命令。
// iOS 上内存池就是零拷贝的 MTLBuffer（nvn_mtl.m pool_add @556），GPU 直接读游戏内存。Vulkan 没有通用的等价物，这里的做法是：
//   · 游戏内存是唯一真值；每个被当缓冲用到的池在后端有一份等大的镜像，按页同步；
//   · 同步点 = 每次使用点（绘制 / 派发 / 拷贝取这段地址时）：自上次同步后被写过的页，在当前段的 GPU 顺序里重传；
//   · 所以按 GPU 顺序生效的 CPU 数据写（OP_UPDATE_UB / OP_COPY_B2B / OP_CLEAR_BUF）只需要改游戏内存：
//     排在它前面的使用点已经带着旧内容同步过，排在它后面的使用点会看到页脏了再同步新内容。
// GPU 往池里写（贴图拷回缓冲、计算着色器写存储缓冲、变换反馈）要反方向回写游戏内存，随那几条命令一起接。
// 平台有零拷贝后备（安卓 AHB）时镜像与同步都可以省掉，那是平台接口「内存池后备」一组，接它不改这里的对外形状。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "rp_exec.h"
#include "nvn_wait_trace.h"
#include "rp_res.h"
#include "nvn_unimpl.h"
#include "nvn_plat.h"
#include "nvn_hmap.h"
#include "nvn_fmt_info.h"
#include "nvn_dirty.h"
#include "nvn_mtl.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#else
#include <sys/uio.h>
#include <unistd.h>
#endif

int nvn_gpu_mirror_state(nvn_gpu_buf b) __attribute__((weak));
// 弱链接[replay]：rp_xfer_cmd_pre_only
nvn_gpu_cmd rp_xfer_cmd_pre_only(void) __attribute__((weak));
// 弱链接[replay]：rp_xfer_cmd_is_pre
int rp_xfer_cmd_is_pre(nvn_gpu_cmd) __attribute__((weak));
// 弱链接[replay]：rp_xfer_diag_enabled
int rp_xfer_diag_enabled(void) __attribute__((weak));
// 弱链接[replay]：rp_xfer_cmd_tagged
nvn_gpu_cmd rp_xfer_cmd_tagged(uint64_t *, const struct rp_xfer_note *) __attribute__((weak));
// 弱链接[replay]：nvn_gpu_mirror_ordered_land
int nvn_gpu_mirror_ordered_land(nvn_gpu_buf b) __attribute__((weak));
// 弱链接[replay]：nvn_gpu_mirror_inherit_record
int nvn_gpu_mirror_inherit_record(nvn_gpu_cmd, nvn_gpu_buf, nvn_gpu_buf,
                                  const nvn_gpu_mirror_range *, unsigned) __attribute__((weak));
// 弱链接[replay]：nvn_dirty_mp_stats
void nvn_dirty_mp_stats(uint64_t *, uint64_t *, uint64_t *) __attribute__((weak));
uint64_t nvn_gpu_mirror_version_atom(nvn_gpu_buf b) __attribute__((weak));
void nvn_gpu_mirror_copy_span(nvn_gpu_cmd c, nvn_gpu_buf src, nvn_gpu_buf dst, uint64_t off, uint64_t bytes) __attribute__((weak));
static uint64_t res_now(void);
int nvn_gpu_mirror_flush(nvn_gpu_buf b, uint64_t off, uint64_t bytes) __attribute__((weak));
// 弱链接[replay]：nvn_gpu_mirror_state
// 弱链接[replay]：nvn_gpu_mirror_version_atom
// 弱链接[replay]：nvn_gpu_mirror_copy_span
// 弱链接[replay]：nvn_gpu_mirror_flush


// off/len 是镜像持有的完整区间；copy_len 是从 off 起需要回写到客体的字节数。只在同次提交、同一镜像内合并。
struct write_copy_span { uint64_t begin, end; };
struct write_copy_set {
    unsigned count;   // 0：存在未知写入范围或超容量，沿用 copy_len 包络
    struct write_copy_span spans[RP_GPU_WRITE_COPY_MAX];
};
struct land_admit_epoch { uint64_t pool, mapping, alias; };
enum { ROT_READY_COMPARE_MAX = 64, ROT_READY_COMPARE_MIRRORS = 256 };
struct land_rot_ready_compare {
    unsigned count;
    int overflow;
    struct write_copy_span spans[ROT_READY_COMPARE_MAX];
};
struct land_rot_range_proof {
    uint64_t sub, mapping, backing, alias;
    unsigned count;
    int overflow;
    struct write_copy_span spans[ROT_READY_COMPARE_MAX];
};
struct land_rot_ready {
    uint64_t mapping;
    struct write_copy_set spans;
    struct land_rot_ready_compare *compare;
};
struct gpu_write {
    uint64_t off, len, id;
    uint8_t mi, landing, origin, stage, rot_span_exact;
    uint64_t sub, copy_len, fence;
    struct write_copy_set copies;
    uint64_t provenance;   // Opt-in origin/stage pairs before registrations coalesce.
};
// 一份镜像。synced[i]：第 i 页上次同步取的脏页代号，0 = 从没同步；sub[i]：那次同步所在的提交序号；
// checked[i]：第 i 页上次逐页核对时的全局写代号（代号没动 = 那之后游戏没写过任何被跟踪的页，这一页不用再核）。
// use_sub / use_fence：最近一次用到这份镜像的提交（序号、栅栏值）；prev_fence：再往前一次用到它的提交的栅栏值——
// 它做完了，显卡就不再读这份镜像里的旧内容，这次提交第一次同步的页可以直接写。
// path：这份镜像走哪条核对路（建镜像时定，之后不变）：MP_LOG = 脏页追加日志（缺省，开关 nvk_buf_dirtylog=0 可关）；MP_PLAIN = 逐页（日志不可用时的退回路径）。
// 脏页追加日志（#1501 A②）：stale 每页一位 =「这份镜像里这页是旧的」，stale_sum 每位汇总 stale 的一个字（一位管 64 页，一个字管 4096 页）；
// log_cur / log_id：这份镜像在池的追加日志里读到哪（nvn_dirty_log_*）。两份镜像各有一套，互不影响。
enum { MP_PLAIN = 0, MP_LOG = 2, READ_BUCKETS = 32, EXACT_RANGES = 64 };
enum { EXACT_INITIAL = 128, EXACT_MAX = 4096, EXACT_BLOCK = 64 * 1024 };
struct read_range { uint64_t sub, lo, hi; };   // 页区间 [lo, hi]；同桶碰撞取包络，宁可多走有序传输
struct byte_range { uint64_t lo, hi; };        // 镜像内半开区间 [lo, hi)
struct mirror_exact {
    uint64_t sub;
    uint64_t *coarse;
    size_t coarse_words;
    unsigned n, capacity;
    int incomplete;
    unsigned ordered;  // 本次提交中已经排序的 host 写 / pre 上传，不参与主段相交判断
    struct byte_range ranges[];
};
struct mirror_deferred {
    struct mirror_deferred *next;
    struct nvn_dirty_deferred_source source;
    uint64_t write_id, cpu_stamp;
};
struct mirror_admit {
    struct land_admit_epoch epoch;
    uint64_t since_sub;
    uint64_t first, last;   // inclusive host-page envelope of untyped binds
    int untyped, readonly;
};
struct mirror { nvn_gpu_buf buf; struct ind_history *ind_history;
                struct mirror_deferred *deferred; uint64_t *synced, *sub, *checked; uint64_t seen_map; uint8_t seen_ok, path, rot_ready_missing, rot_ready_dirty_source; uint64_t use_sub, use_fence, prev_fence;
                uint64_t *stale, *stale_sum; uint64_t log_cur, log_id, alias_sub;
                struct read_range reads[READ_BUCKETS]; struct mirror_exact *exact, *legacy_exact, *cut_main;
                struct mirror_admit admit;
                struct land_rot_ready *rot_ready;
                struct land_rot_range_proof *rot_range; };
// 每个池最多两份镜像。平时只有第 0 份；游戏的 Finish 被放行、不等上一帧做完时（rp_exec.c nvn_be_finish_publish），每帧换一份用：
// 上一帧的活显卡还在做，读的是另一份。两份各记各的页代号，换回来时自己把这两帧里变过的页补上。
// landing：正在锁外把 GPU 写回的内容拷进游戏内存（拷贝是 13 MB/帧量级，压在全局锁里会把提交线程挡住 11–21 毫秒/帧）。
// 池销毁时须等拷贝完成再返回：调用方可能在返回后立即解除游戏内存的映射。
// landing/nlr：有多段「显卡写回」正在锁外拷进游戏内存。拷贝期间**只**禁止对这些区间做「直接写镜像」——
// 以前按整份池禁止，走路时剔除数据每帧都在落地，于是几乎每次解析都退回「录成 GPU 拷贝 + 全屏障」，
// 真机表现为走路一顿一顿（池镜像同步 4.2 MB/帧、其中直接写只剩 0.2 MB，见坑记录续 33）。
struct land_rng { uint64_t off, len; };
enum { LAND_VERSION_MAX = 16 };
struct land_version { uint64_t begin, end, fence; uint8_t mirror; };
struct land_versions { struct land_version span[LAND_VERSION_MAX]; unsigned next; };
enum { ROT_DEFAULT_MAX = 16, ROT_PENDING_SPAN_MAX = NVN_GPU_MIRROR_INHERIT_MAX * RP_GPU_WRITE_COPY_MAX,
       ROT_EDGE_MAX = 2 * NVN_GPU_MIRROR_INHERIT_MAX, ROT_EDGE_CAPTURE_BUDGET = 1024 * 1024 };
struct land_rot_span { struct write_copy_span bytes; uint64_t pending_id; };
struct land_rot_pending { uint64_t first_page, end_page, id; };
struct land_record_rot {
    nvn_gpu_mirror_range spans[NVN_GPU_MIRROR_INHERIT_MAX];
    uint64_t from_sub, fence, pool_epoch, mapping_epoch, alias_epoch, stamp;
    unsigned nspans, npending;
    struct land_rot_pending pending[];   // Allocate only the full, individually owned pages.
};
struct shadow { const uint8_t *mem; uint64_t size; struct mirror m[2]; uint64_t npages; uintptr_t page0; struct gpu_write *gw; int ngw, cgw; int landing;
                struct land_versions *versions;
                uint64_t version_atom, version_sub;
                int version_mi;
                uint64_t defer_sub;   // while a delayed producer exists, a submit uses its physical mirror
                int defer_mi;
                uint64_t inherit_sub;
                int inherit_mi;
                struct land_record_rot *record_rot;
                uint64_t record_rot_extra;
                uint64_t rot_first_sub, rot_self_sub;
                int rot_tracked;
                int log_on;
                int untracked;      // 整个池不在写跟踪里（nvn_dirty_span 取不到）：没有页代号可比，页新旧靠「本次提交里同步过」加「回放自己登记的写」判，见 page_fresh
                const void *span;   // 整池写跟踪句柄，日志和分代选页共用
                int land_read_failed;  // diagnostic snapshot cannot prove this backing still has valid GPU results
    int failed;   // 第一份镜像建不出来：记住，之后这个池直接按未接返回，不再每笔重建（池释放时随表项删掉，重建池会重试）
                struct land_rng lr[16]; int nlr; };
static int g_mirror_cur;   // 现在用第几份；只在提交锁里改（Finish 与提交互斥）
static pthread_mutex_t g_bmu = PTHREAD_MUTEX_INITIALIZER;
// 弱链接[replay]：nvn_dirty_cut_observe
__typeof__(nvn_dirty_cut_observe) nvn_dirty_cut_observe __attribute__((weak));
// 弱链接[replay]：nvn_dirty_cut_scope
__typeof__(nvn_dirty_cut_scope) nvn_dirty_cut_scope __attribute__((weak));
// 弱链接[replay]：nvn_dirty_cut_source
__typeof__(nvn_dirty_cut_source) nvn_dirty_cut_source __attribute__((weak));

static int cut_ready, cut_enabled, track_ind_history;
static uint64_t cut_entry_gen, cut_mapping;
enum { CUT_IND_NO_TABLE, CUT_IND_CROSS_SUB, CUT_IND_OVERFLOW, CUT_IND_NO_OVERLAP, CUT_IND_CAUSES };
static uint64_t cut_ind_unknown[CUT_IND_CAUSES];
static inline int rp_cut_origin_enabled(void) { return __atomic_load_n(&cut_enabled, __ATOMIC_RELAXED); }
static void cut_origin_log(void);
static void cut_origin_reset(void);
#include "rp_ind_extent.inc"
// Set with g_bmu at submit entry. In the common path reuse the existing
// mirror history gate, without initializing any per-mirror diagnostics.
static inline int ind_history_on(void) { return track_ind_history; }
static pthread_cond_t g_land_cv = PTHREAD_COND_INITIALIZER;
static nvn_hmap g_shadow = {.klen = 8};   // 池起点 → struct shadow *
static uint64_t g_sync_bytes, g_sync_runs;
static nvn_gpu_buf g_null_storage;
static int g_gw_live;   // 所有池的未落地登记数（含正在落地的项）
static int g_untracked_shadows;   // 不受写跟踪的池里有镜像的个数（原子读写）：为 0（受跟踪的游戏全程如此）时 rp_write_note 不多走一步
static int g_exact_on, g_exact_unknown;   // g_bmu 下，整次提交锁定，拆段不清零
static int g_exact_guard = -1;   // 精确保护按会话锁定，默认关
static int g_exact_prefix;       // 区分已排序写与主段消费者，按提交锁定
static int g_prefix_config = -1;
static int g_xfer_buf_diag;
static int g_span_hoist = -1;   // 写端在 g_bmu 内，窗口线程只原子读
enum span_hoist_outcome {
    SPAN_OK, SPAN_VERSION, SPAN_LAND_TABLE, SPAN_EXACT_OVERLAP, SPAN_EXACT_OVERFLOW,
    SPAN_UNKNOWN, SPAN_CPU_LAND_OR_GW, SPAN_SCAN_LIMIT, SPAN_NO_CPU, SPAN_PRE_FAIL,
    SPAN_CPU_SEGMENTS, SPAN_CPU_BYTES, SPAN_DIAG_FIELDS,
};
enum { SPAN_GW, SPAN_LAND, SPAN_SOURCES };
struct sync_cpu_uploads { uint64_t segments, bytes; };
struct span_diag_counts { uint64_t session, value[SPAN_SOURCES][SPAN_DIAG_FIELDS]; };
static struct span_diag_counts g_span_diag;
static uint64_t g_span_diag_seq;
static uint64_t g_exact_mapping, g_exact_pool;
static int g_gw_merge_on = -1; static unsigned g_gw_merge_k;   // 开关 nvk_land_merge 的缓存与读取计数（见 rp_buf_gpu_write_note2）
static int g_gw_disjoint_copy_on;   // 已证前缀（安卓须先打开 nvk_land_bound）才会走分离拷贝
// 收集由 g_bmu 串行。开关按会话读取；关闭时不取时钟，也不走锁或日志的额外路径。
struct land_account {
    uint64_t registered, window_bytes, prefix_bytes, entries, expected_bytes;
    uint64_t staged_bytes, mirror_bytes, mirror_unstaged_bytes, missing_bytes, cancelled_bytes, deferred_bytes;
    uint64_t copy_ns;
};
static struct land_account g_land_account[RP_LAND_ORIGINS][RP_LAND_STAGES];
enum land_pool_class { LAND_POOL_UNKNOWN, LAND_POOL_NO_ACCESS, LAND_POOL_UNCACHED, LAND_POOL_CACHED, LAND_POOL_CLASSES };
struct land_pool_account { uint64_t entries, expected_bytes, staged_bytes, mirror_bytes; };
static struct land_pool_account g_land_pools[RP_LAND_ORIGINS][RP_LAND_STAGES][LAND_POOL_CLASSES];
static uint64_t g_land_invalidate_calls, g_land_invalidate_bytes;
struct land_read_account { uint64_t bytes, reads, waits, retries, refused, outside, version_reads, version_bytes; };
static struct land_read_account g_land_reads[RP_LAND_READERS];
enum {
    LAND_ACCOUNT = 1, LAND_LAZY_UMA = 2, LAND_READ_PROBE = 4, LAND_DEFER_CS = 8,
    LAND_DEFER_INHERIT = 16, LAND_DEFER_ADMIT_DIAG = 32, LAND_DEFER_RECORD_ROT = 64,
    LAND_DEFER_RECORD_SUBPAGE = 128, LAND_DEFER_RECORD_REJECT_DIAG = 256,
    LAND_DEFER_RECORD_MIXED_COPY = 512, LAND_DEFER_RECORD_CAP32 = 1024,
};
enum { LAND_DEFER_ALIAS_LIMIT = 64 * 1024 * 1024 };
static size_t g_land_defer_alias_bytes;   // g_bmu
struct land_defer_counts {
    uint64_t candidates, deferred, fallback;
    uint64_t inherit_attempts, inherit_busy, inherit_backing, inherit_range, inherit_bytes, inherit_pools;
    uint64_t rejects[NVN_DEFER_REJECT_COUNT];
};
static struct land_defer_counts g_land_defer;   // g_bmu, page totals since prior log
enum { ROT_TWO_SLOT_BUSY, ROT_ALREADY_BOUND, ROT_MULTI_BACKING, ROT_OTHER, ROT_PRE_UNAVAILABLE, ROT_REJECTS };
enum rot_range_reason {
    ROT_RANGE_OK, ROT_RANGE_INVALID_SPAN, ROT_RANGE_UNALIGNED, ROT_RANGE_PENDING, ROT_RANGE_SPANS,
    ROT_RANGE_FRESH_UNTRACKED, ROT_RANGE_FRESH_NO_READY, ROT_RANGE_FRESH_GAP, ROT_RANGE_FRESH_UNCOVERED,
    ROT_RANGE_EPOCH, ROT_RANGE_EDGE_PROOF, ROT_RANGE_PENDING_WIDE, ROT_RANGE_SPANS_WIDE, ROT_RANGE_COUNT
};
enum rot_other_reason {
    ROT_OTHER_PROVIDER, ROT_OTHER_PRIOR_FAIL, ROT_OTHER_LANDING, ROT_OTHER_SOURCE_STAMP,
    ROT_OTHER_NONCOHERENT, ROT_OTHER_WRITER_ORIGIN, ROT_OTHER_WRITER_STAGE, ROT_OTHER_POOL_CLASS,
    ROT_OTHER_BUDGET_ALLOC_BACKEND, ROT_OTHER_COUNT
};
enum { ROT_ACCEPTED_CAP = 64, ROT_MIRROR_BUDGET = 64 * 1024 * 1024 };
struct land_rot_counts {
    uint64_t admit, reject[ROT_REJECTS], gpu_bytes, eager_bytes, replaced_pages;
    uint64_t cross_submit, same_submit_overlap, first[RP_BUF_FIRST_COUNT][2];
    uint64_t range[ROT_RANGE_COUNT];
    uint64_t other[ROT_OTHER_COUNT];
    uint64_t unaligned_head, unaligned_tail, unaligned_4b, unaligned_inner_bytes, unaligned_edge_bytes;
    uint64_t subpage_admit, complement_bytes;
    uint64_t mixed_copy_admit, mixed_copy_unproved;
    unsigned max_pending_writes, max_spans;
};
static struct land_rot_counts g_land_rot;
enum rot_ready_missing {
    READY_NEVER_SYNCED, READY_SYNC_BLOCKED, READY_SYNC_UNARMED, READY_SYNC_PARTIAL, READY_ALLOC_FAILED,
    READY_MAPPING_RESET, READY_LOG_RESET, READY_LOG_DIRTY, READY_REPLAY_DIRTY, READY_ALIAS_DIRTY, READY_MISSING_COUNT
};
enum rot_dirty_source { ROT_DIRTY_UNKNOWN, ROT_DIRTY_GUEST, ROT_DIRTY_EAGER_SAME, ROT_DIRTY_EAGER_OTHER,
                        ROT_DIRTY_DEFERRED, ROT_DIRTY_MIXED, ROT_DIRTY_PUBLISH_PEER, ROT_DIRTY_SOURCES };
struct land_rot_ready_counts {
    uint64_t dirty_emptied[ROT_DIRTY_SOURCES], dirty_no_ready[ROT_DIRTY_SOURCES];
    uint64_t merge_overflow, split_overflow, orig_uncovered, edge_pad_uncovered, log_emptied;
    uint64_t wider_covers, wider_misses, wider_unavailable, no_ready_wider_unchecked;
    uint64_t no_ready[READY_MISSING_COUNT];
    unsigned max_ready_spans, max_wider_spans;
};
static struct land_rot_ready_counts g_land_rot_ready;   // g_bmu
enum rot_proof_stage {
    ROT_PROOF_LIVE, ROT_PROOF_NO_TABLE, ROT_PROOF_OVERFLOW, ROT_PROOF_EMPTY,
    ROT_PROOF_SUB, ROT_PROOF_MAPPING, ROT_PROOF_BACKING, ROT_PROOF_ALIAS, ROT_PROOF_FENCE,
    ROT_PROOF_LOG_GAP, ROT_PROOF_UNCHECKED, ROT_PROOF_LOG_TRIM,
    ROT_PROOF_RAW_NONE, ROT_PROOF_RAW_PARTIAL, ROT_PROOF_EDGE_PAD, ROT_PROOF_STAGE_COUNT
};
enum rot_proof_post {
    ROT_POST_EPOCH, ROT_POST_MIRROR, ROT_POST_EDGE_PATH, ROT_POST_EDGE_ALLOC,
    ROT_POST_EDGE_CAPTURE, ROT_POST_PLAN_ALLOC, ROT_POST_PRE, ROT_POST_FINAL_LOG,
    ROT_POST_BACKEND, ROT_POST_COUNT
};
struct land_rot_range_counts {
    uint64_t rejects[ROT_PROOF_STAGE_COUNT], post[ROT_POST_COUNT], raw_required_bytes, raw_new_overlap_bytes;
    uint64_t legacy_missed_pages, proved_pages, recorded_pages, skipped_overlap_pages, unarmed_pages;
    uint64_t overflow, unavailable, would_cover, selected, accepted;
};
static struct land_rot_range_counts g_land_rot_range;
struct land_publish_counts {
    uint64_t eager_bytes, attempts, published_bytes, preserved_events;
};
static struct land_publish_counts g_land_publish;  // g_bmu
static unsigned g_rot_range_live;   // g_bmu
static unsigned g_rot_ready_compare_live;   // g_bmu, includes mirrors retained across windows
enum { ROT_WRITER_PAIRS = RP_LAND_ORIGINS * RP_LAND_STAGES, ROT_MIXED_MASKS = 16 };
_Static_assert(ROT_WRITER_PAIRS <= 64, "writer origin/stage provenance must fit its bitset");
enum rot_cap_shape { ROT_CAP_OTHER_GEN, ROT_CAP_BAD_SPAN, ROT_CAP_SPANS_OVER, ROT_CAP_EDGE_OUT, ROT_CAP_EDGE_IN };
struct land_rot_reject_diag {
    uint64_t writers[ROT_WRITER_PAIRS], mixed_members[ROT_WRITER_PAIRS];
    struct { uint64_t mask, count; } mixed[ROT_MIXED_MASKS];
    uint64_t mixed_unlisted;
    uint64_t cap_writes[NVN_GPU_MIRROR_INHERIT_MAX - ROT_DEFAULT_MAX + 1];   // 17..32, then 33+
    uint64_t cap_shape[ROT_CAP_EDGE_IN + 1];   // Only for bounded 17..32 cases.
};
static struct land_rot_reject_diag g_land_rot_reject;   // g_bmu
static const char *const land_origins[] = {"unknown", "ssbo", "ubop", "image_buffer", "texture_to_buffer",
                                          "update", "copy", "clear", "mixed"};
static const char *const land_stages[] = {"none", "vs", "fs", "gs", "tcs", "tes", "cs"};
static uint64_t g_rot_prev_mp, g_rot_prev_probe_mp, g_rot_extra_bytes;
static int g_rot_config = -1, g_rot_ready_diag, g_rot_range_proof, g_rot_protected_publish;   // g_bmu; see land_record_rot_config_locked
static struct { uint64_t sub, fence, bad_segment_sub; } g_rot_accepted[ROT_ACCEPTED_CAP];  // g_bmu
enum { ADMIT_NEITHER, ADMIT_OPEN, ADMIT_BORROW, ADMIT_BOTH, ADMIT_QUADRANTS };
enum { BORROW_READONLY, BORROW_DISJOINT, BORROW_OVERLAP, BORROW_UNKNOWN, BORROW_BUCKETS };
struct land_admit_counts { uint64_t quadrant[ADMIT_QUADRANTS], borrow[BORROW_BUCKETS]; };
static struct land_admit_counts g_land_admit;
static int g_land_admit_diag;   // g_bmu, latched by land_flags_init_locked
static struct {
    uint64_t spans, copied_bytes, candidate_pages, armed_pages;
} g_land_probe;    // g_bmu, interval totals

// Small replay-only fixtures need neither the Android mapper nor its mprotect owner.
// 弱链接[replay]：rp_platform_land_probe_arm
size_t rp_platform_land_probe_arm(const void *, size_t) __attribute__((weak));
// 弱链接[replay]：nvn_dirty_read_probe_access_begin
void nvn_dirty_read_probe_access_begin(struct nvn_dirty_probe_access *, const void *, size_t, int) __attribute__((weak));
// 弱链接[replay]：nvn_dirty_read_probe_access_end
void nvn_dirty_read_probe_access_end(struct nvn_dirty_probe_access *) __attribute__((weak));
// 弱链接[replay]：nvn_dirty_read_probe_stats
void nvn_dirty_read_probe_stats(struct nvn_dirty_read_probe_stats *) __attribute__((weak));
// 弱链接[replay]：rp_platform_land_defer_install
size_t rp_platform_land_defer_install(struct nvn_dirty_deferred_source *) __attribute__((weak));
// 弱链接[replay]：rp_platform_land_defer_release
void rp_platform_land_defer_release(struct nvn_dirty_deferred_source *) __attribute__((weak));
// 弱链接[replay]：nvn_dirty_land_defer_flush
int nvn_dirty_land_defer_flush(struct nvn_dirty_deferred_source *, enum nvn_defer_materialize) __attribute__((weak));
// 弱链接[replay]：nvn_dirty_land_defer_remaining
size_t nvn_dirty_land_defer_remaining(const struct nvn_dirty_deferred_source *) __attribute__((weak));
// 弱链接[replay]：nvn_dirty_land_defer_owns_page
// 弱链接[replay]：nvn_dirty_land_defer_flush_range
int nvn_dirty_land_defer_owns_page(const struct nvn_dirty_deferred_source *, uintptr_t) __attribute__((weak));
int nvn_dirty_land_defer_flush_range(struct nvn_dirty_deferred_source *, uintptr_t, size_t,
                                    enum nvn_defer_materialize) __attribute__((weak));
// 弱链接[replay]：nvn_dirty_read_probe_pin_export
void nvn_dirty_read_probe_pin_export(const void *, size_t, int) __attribute__((weak));
static int g_land_flags = -1;
static int land_flags(void) {
    const int flags = __atomic_load_n(&g_land_flags, __ATOMIC_ACQUIRE);
    return flags < 0 ? 0 : flags;
}
static int land_diag_active(void) { return (land_flags() & LAND_ACCOUNT) != 0; }
int rp_buf_land_guard_active(void) { return (land_flags() & (LAND_ACCOUNT | LAND_LAZY_UMA | LAND_DEFER_CS)) != 0; }
static int land_defer_inherit_on(void) { return (land_flags() & LAND_DEFER_INHERIT) != 0; }
int rp_buf_defer_prepare_on(void) { return land_defer_inherit_on(); }
int rp_buf_record_rot_on(void) { return (land_flags() & LAND_DEFER_RECORD_ROT) != 0; }

// Both the session latch and reset take g_bmu. Locked callers already acquire it.
static inline int record_rot_on_locked(void) {
    const int flags = __atomic_load_n(&g_land_flags, __ATOMIC_RELAXED);
    return flags >= 0 && (flags & LAND_DEFER_RECORD_ROT);
}

void rp_buf_record_rot_segment_failed(uint64_t sub) {
    pthread_mutex_lock(&g_bmu);
    const unsigned index = sub % ROT_ACCEPTED_CAP;
    if (g_rot_accepted[index].bad_segment_sub < sub) g_rot_accepted[index].bad_segment_sub = sub;
    pthread_mutex_unlock(&g_bmu);
}

void rp_buf_record_rot_submitted(uint64_t sub, uint64_t fence) {
    pthread_mutex_lock(&g_bmu);
    const unsigned index = sub % ROT_ACCEPTED_CAP;
    g_rot_accepted[index].sub = sub;
    g_rot_accepted[index].fence = fence;
    pthread_mutex_unlock(&g_bmu);
}
int rp_buf_replay_versioned(void) { return (land_flags() & LAND_LAZY_UMA) != 0; }

// 弱链接[replay]：nvn_gpu_fence_failed
__typeof__(nvn_gpu_fence_failed) nvn_gpu_fence_failed __attribute__((weak));

// Optional provenance, absent in legacy host substitutes.
// 弱链接[replay]：nvn_dirty_log_source_enable
__typeof__(nvn_dirty_log_source_enable) nvn_dirty_log_source_enable __attribute__((weak));
// 弱链接[replay]：nvn_dirty_log_read_source
__typeof__(nvn_dirty_log_read_source) nvn_dirty_log_read_source __attribute__((weak));
// 弱链接[replay]：nvn_dirty_log_eager_begin
__typeof__(nvn_dirty_log_eager_begin) nvn_dirty_log_eager_begin __attribute__((weak));
// 弱链接[replay]：nvn_dirty_log_eager_end
__typeof__(nvn_dirty_log_eager_end) nvn_dirty_log_eager_end __attribute__((weak));
// 弱链接[replay]：rp_platform_land_publish_protected
size_t rp_platform_land_publish_protected(const void *, size_t, void *, const void *, size_t, unsigned)
    __attribute__((weak));

// Proof begins at the first mirror upload, before any GPU write registration.
static int land_record_rot_config_locked(void) {
    if (g_rot_config < 0) {
        g_rot_config = nvn_plat_flag("nvk_land_defer_record_rot", 0) == 1 &&
                       nvn_plat_flag("nvk_land_defer_cs", 0) == 1;
        g_rot_ready_diag = g_rot_config && nvn_plat_flag("nvk_land_defer_record_rot_ready_diag", 0) == 1;
        g_rot_range_proof = g_rot_config && nvn_plat_flag("nvk_land_defer_record_rot_range_proof", 0) == 1;
        g_rot_protected_publish = g_rot_config && nvn_plat_flag("nvk_land_protected_publish", 0) == 1;
        if (g_rot_ready_diag && nvn_dirty_log_source_enable) nvn_dirty_log_source_enable(1);
    }
    return g_rot_config;
}

// Called with g_bmu. Invalidate can precede the first write registration.
static void land_flags_init_locked(void) {
    if (__atomic_load_n(&g_land_flags, __ATOMIC_RELAXED) >= 0) return;
    int flags = 0;
    if (nvn_plat_flag("nvk_land_accounting", 0)) flags |= LAND_ACCOUNT;
    if (nvn_plat_flag("nvk_land_lazy_uma", 0)) flags |= LAND_LAZY_UMA;
    if (nvn_plat_flag("nvk_land_read_probe", 0) == 1) flags |= LAND_READ_PROBE;
    if (nvn_plat_flag("nvk_land_defer_cs", 0) == 1) {
        flags |= LAND_DEFER_CS;
        if (nvn_plat_flag("nvk_land_defer_inherit", 0) == 1) flags |= LAND_DEFER_INHERIT;
        g_land_admit_diag = nvn_plat_flag("nvk_land_defer_admit_diag", 0) == 1;
        if (g_land_admit_diag) flags |= LAND_DEFER_ADMIT_DIAG;
        if (land_record_rot_config_locked()) {
            flags |= LAND_DEFER_RECORD_ROT;
            if (nvn_plat_flag("nvk_land_defer_record_rot_subpage", 0) == 1) flags |= LAND_DEFER_RECORD_SUBPAGE;
            if (nvn_plat_flag("nvk_land_defer_record_rot_reject_diag", 0) == 1) flags |= LAND_DEFER_RECORD_REJECT_DIAG;
            if (nvn_plat_flag("nvk_land_defer_record_rot_mixed_copy", 0) == 1) flags |= LAND_DEFER_RECORD_MIXED_COPY;
            if (nvn_plat_flag("nvk_land_defer_record_rot_cap32", 0) == 1) flags |= LAND_DEFER_RECORD_CAP32;
        }
    }
    __atomic_store_n(&g_land_flags, flags, __ATOMIC_RELEASE);
}
void rp_buf_land_invalidate_note(size_t bytes) {
    const int flags = __atomic_load_n(&g_land_flags, __ATOMIC_ACQUIRE);
    if (flags >= 0 && !(flags & LAND_ACCOUNT)) return;
    pthread_mutex_lock(&g_bmu);
    land_flags_init_locked();
    if (land_diag_active()) {
        g_land_invalidate_calls++;
        g_land_invalidate_bytes += bytes <= UINT64_MAX - g_land_invalidate_bytes ?
                                  bytes : UINT64_MAX - g_land_invalidate_bytes;
    }
    pthread_mutex_unlock(&g_bmu);
}

// 写端已经持有 g_bmu。发布整笔结果与实际交给后端的 CPU 上传量；取窗不抢锁。
static void span_diag_note(int source, enum span_hoist_outcome outcome, struct sync_cpu_uploads uploads) {
    uint64_t *value = g_span_diag.value[source == RP_PERF_MIRROR_FB_LAND ? SPAN_LAND : SPAN_GW];
    __atomic_fetch_add(&g_span_diag_seq, 1, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&value[outcome], 1, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&value[SPAN_CPU_SEGMENTS], uploads.segments, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&value[SPAN_CPU_BYTES], uploads.bytes, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&g_span_diag_seq, 1, __ATOMIC_SEQ_CST);
}

static void span_diag_log(void) {
    if (__atomic_load_n(&g_span_hoist, __ATOMIC_RELAXED) <= 0) return;
    static const char *const sources[SPAN_SOURCES] = {"gw", "land"};
    static const char *const fields[SPAN_DIAG_FIELDS] = {
        [SPAN_OK] = "ok", [SPAN_VERSION] = "version", [SPAN_LAND_TABLE] = "land_table",
        [SPAN_EXACT_OVERLAP] = "exact_overlap", [SPAN_EXACT_OVERFLOW] = "exact_overflow",
        [SPAN_UNKNOWN] = "unknown", [SPAN_CPU_LAND_OR_GW] = "cpu_land_or_gw",
        [SPAN_SCAN_LIMIT] = "scan_limit", [SPAN_NO_CPU] = "no_cpu", [SPAN_PRE_FAIL] = "pre_fail",
        [SPAN_CPU_SEGMENTS] = "cpu_segments", [SPAN_CPU_BYTES] = "cpu_bytes",
    };
    static struct span_diag_counts previous;   // 仅在上屏窗口线程使用
    struct span_diag_counts snapshot;
    // 只接受整笔一致的快照。窗口恰好撞录制写入时有限次重试，未取到的计数自然留到下窗。
    int stable = 0;
    for (unsigned retry = 0; retry < 4 && !stable; retry++) {
        const uint64_t seq = __atomic_load_n(&g_span_diag_seq, __ATOMIC_SEQ_CST);
        if (seq & 1) continue;
        snapshot.session = __atomic_load_n(&g_span_diag.session, __ATOMIC_SEQ_CST);
        for (unsigned i = 0; i < SPAN_SOURCES; i++)
            for (unsigned j = 0; j < SPAN_DIAG_FIELDS; j++)
                snapshot.value[i][j] = __atomic_load_n(&g_span_diag.value[i][j], __ATOMIC_SEQ_CST);
        stable = seq == __atomic_load_n(&g_span_diag_seq, __ATOMIC_SEQ_CST);
    }
    if (!stable) return;

    char line[1024] = "镜像前移二次拒绝（本窗口）";
    size_t used = strlen(line);
    for (unsigned i = 0; i < SPAN_SOURCES; i++) {
        uint64_t delta[SPAN_DIAG_FIELDS], attempts = 0;
        for (unsigned j = 0; j < SPAN_DIAG_FIELDS; j++) {
            delta[j] = snapshot.value[i][j] - (snapshot.session == previous.session ? previous.value[i][j] : 0);
            if (j < SPAN_CPU_SEGMENTS) attempts += delta[j];
        }
        for (unsigned j = 0; j <= SPAN_DIAG_FIELDS; j++) {
            const char *field = j ? fields[j - 1] : "attempt";
            const uint64_t value = j ? delta[j - 1] : attempts;
            const int n = snprintf(line + used, sizeof line - used, " %s_%s=%llu",
                                   sources[i], field, (unsigned long long)value);
            if (n < 0 || (size_t)n >= sizeof line - used) return;
            used += (size_t)n;
        }
    }
    previous = snapshot;
    nvn_plat_log(NVN_PLAT_LOG_INFO, "mirror-span-diag", line);
}

static void land_defer_log_pages(const char *tag, const char *const *names, const uint64_t *pages, size_t count) {
    char line[768] = {0};
    size_t len = 0;
    for (size_t i = 0; i < count; i++) {
        int written = snprintf(line + len, sizeof line - len, "%s%s=%llu", i ? " " : "", names[i],
                               (unsigned long long)pages[i]);
        if (written < 0 || (size_t)written >= sizeof line - len) break;
        len += (size_t)written;
    }
    nvn_plat_log(NVN_PLAT_LOG_INFO, tag, line);
}

static void land_admit_log(const struct land_admit_counts *counts) {
    static const char *const quadrants[] = {"neither", "replay_open_only", "later_borrow_only", "both"};
    static const char *const buckets[] = {"confirmed_readonly", "disjoint_write", "overlapping_write", "unknown"};
    const size_t page = nvn_dirty_page_size();
    uint64_t quadrant_bytes[ADMIT_QUADRANTS], borrow_bytes[BORROW_BUCKETS];
    for (unsigned i = 0; i < ADMIT_QUADRANTS; i++) quadrant_bytes[i] = counts->quadrant[i] * page;
    for (unsigned i = 0; i < BORROW_BUCKETS; i++) borrow_bytes[i] = counts->borrow[i] * page;
    land_defer_log_pages("land-defer-admit-pages", quadrants, counts->quadrant, ADMIT_QUADRANTS);
    land_defer_log_pages("land-defer-admit-bytes", quadrants, quadrant_bytes, ADMIT_QUADRANTS);
    land_defer_log_pages("land-defer-borrow-pages", buckets, counts->borrow, BORROW_BUCKETS);
    land_defer_log_pages("land-defer-borrow-bytes", buckets, borrow_bytes, BORROW_BUCKETS);
}

static void record_rot_reject_log(double frames, const struct land_rot_reject_diag *diag, uint64_t origin_rejects) {
    char line[480];
    uint64_t origins = 0;
    for (unsigned pair = 0; pair < ROT_WRITER_PAIRS; pair++) {
        const char *origin = land_origins[pair / RP_LAND_STAGES], *stage = land_stages[pair % RP_LAND_STAGES];
        if (diag->writers[pair]) {
            origins += diag->writers[pair];
            snprintf(line, sizeof line, "frames=%.0f origin=%s stage=%s count=%llu", frames,
                     origin, stage, (unsigned long long)diag->writers[pair]);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-writer", line);
        }
        if (diag->mixed_members[pair]) {
            snprintf(line, sizeof line, "frames=%.0f origin=%s stage=%s count=%llu", frames,
                     origin, stage, (unsigned long long)diag->mixed_members[pair]);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-mixed-member", line);
        }
    }
    // Each mask row is exclusive; member rows above still cover all masks
    // when the bounded per-window mask table fills. Bit index is origin*7+stage.
    for (unsigned i = 0; i < ROT_MIXED_MASKS && diag->mixed[i].count; i++) {
        snprintf(line, sizeof line, "frames=%.0f mask=0x%016llx count=%llu", frames,
                 (unsigned long long)diag->mixed[i].mask, (unsigned long long)diag->mixed[i].count);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-mixed", line);
    }
    snprintf(line, sizeof line, "frames=%.0f writer_origin=%llu bucketed=%llu mixed_unlisted=%llu", frames,
             (unsigned long long)origin_rejects, (unsigned long long)origins, (unsigned long long)diag->mixed_unlisted);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-writer-sum", line);

    const unsigned overflow = NVN_GPU_MIRROR_INHERIT_MAX - ROT_DEFAULT_MAX;
    uint64_t bounded = 0;
    for (unsigned i = 0; i < overflow; i++) {
        if (!diag->cap_writes[i]) continue;
        bounded += diag->cap_writes[i];
        snprintf(line, sizeof line, "frames=%.0f writes=%u count=%llu", frames, ROT_DEFAULT_MAX + 1 + i,
                 (unsigned long long)diag->cap_writes[i]);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-cap-writes", line);
    }
    const uint64_t *shape = diag->cap_shape;
    snprintf(line, sizeof line, "frames=%.0f writes_17_32=%llu writes_33_plus=%llu same_generation=%llu "
             "other_generation=%llu invalid_span=%llu spans_le16=%llu spans_gt16=%llu edge_in_pool=%llu edge_outside_pool=%llu",
             frames, (unsigned long long)bounded, (unsigned long long)diag->cap_writes[overflow],
             (unsigned long long)(bounded - shape[ROT_CAP_OTHER_GEN]), (unsigned long long)shape[ROT_CAP_OTHER_GEN],
             (unsigned long long)shape[ROT_CAP_BAD_SPAN],
             (unsigned long long)(shape[ROT_CAP_EDGE_IN] + shape[ROT_CAP_EDGE_OUT]), (unsigned long long)shape[ROT_CAP_SPANS_OVER],
             (unsigned long long)shape[ROT_CAP_EDGE_IN], (unsigned long long)shape[ROT_CAP_EDGE_OUT]);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-cap", line);
}

static void record_rot_ready_log(double frames, const struct land_rot_ready_counts *ready) {
    char line[640];
    snprintf(line, sizeof line,
             "frames=%.0f ready_merge_overflow=%llu ready_split_overflow=%llu orig_uncovered=%llu "
             "edge_pad_uncovered=%llu log_emptied=%llu wider_covers=%llu wider_misses=%llu wider_unavailable=%llu "
             "max_ready_spans=%u max_wider_spans=%u",
             frames, (unsigned long long)ready->merge_overflow, (unsigned long long)ready->split_overflow,
             (unsigned long long)ready->orig_uncovered, (unsigned long long)ready->edge_pad_uncovered,
             (unsigned long long)ready->log_emptied, (unsigned long long)ready->wider_covers,
             (unsigned long long)ready->wider_misses, (unsigned long long)ready->wider_unavailable,
             ready->max_ready_spans, ready->max_wider_spans);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-ready", line);
    snprintf(line, sizeof line,
             "frames=%.0f never_synced=%llu sync_blocked=%llu sync_unarmed=%llu sync_partial=%llu "
             "alloc_failed=%llu mapping_reset=%llu log_reset=%llu log_dirty=%llu replay_dirty=%llu "
             "alias_dirty=%llu wider_unchecked=%llu",
             frames, (unsigned long long)ready->no_ready[READY_NEVER_SYNCED],
             (unsigned long long)ready->no_ready[READY_SYNC_BLOCKED], (unsigned long long)ready->no_ready[READY_SYNC_UNARMED],
             (unsigned long long)ready->no_ready[READY_SYNC_PARTIAL], (unsigned long long)ready->no_ready[READY_ALLOC_FAILED],
             (unsigned long long)ready->no_ready[READY_MAPPING_RESET], (unsigned long long)ready->no_ready[READY_LOG_RESET],
             (unsigned long long)ready->no_ready[READY_LOG_DIRTY], (unsigned long long)ready->no_ready[READY_REPLAY_DIRTY],
             (unsigned long long)ready->no_ready[READY_ALIAS_DIRTY], (unsigned long long)ready->no_ready_wider_unchecked);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-no-ready", line);
    const uint64_t *e = ready->dirty_emptied, *n = ready->dirty_no_ready;
    snprintf(line, sizeof line,
             "frames=%.0f emptied_unknown=%llu emptied_guest=%llu emptied_eager_same=%llu "
             "emptied_eager_other=%llu emptied_deferred=%llu emptied_mixed=%llu emptied_publish_peer=%llu "
             "no_ready_unknown=%llu no_ready_guest=%llu no_ready_eager_same=%llu "
             "no_ready_eager_other=%llu no_ready_deferred=%llu no_ready_mixed=%llu no_ready_publish_peer=%llu",
             frames, (unsigned long long)e[ROT_DIRTY_UNKNOWN], (unsigned long long)e[ROT_DIRTY_GUEST],
             (unsigned long long)e[ROT_DIRTY_EAGER_SAME], (unsigned long long)e[ROT_DIRTY_EAGER_OTHER],
             (unsigned long long)e[ROT_DIRTY_DEFERRED], (unsigned long long)e[ROT_DIRTY_MIXED],
             (unsigned long long)e[ROT_DIRTY_PUBLISH_PEER], (unsigned long long)n[ROT_DIRTY_UNKNOWN], (unsigned long long)n[ROT_DIRTY_GUEST],
             (unsigned long long)n[ROT_DIRTY_EAGER_SAME], (unsigned long long)n[ROT_DIRTY_EAGER_OTHER],
             (unsigned long long)n[ROT_DIRTY_DEFERRED], (unsigned long long)n[ROT_DIRTY_MIXED],
             (unsigned long long)n[ROT_DIRTY_PUBLISH_PEER]);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-dirty", line);
}

static void record_rot_range_log(double frames, const struct land_rot_range_counts *range, int enabled) {
    char line[560];
    snprintf(line, sizeof line,
             "frames=%.0f enabled=%d legacy_missed_pages=%llu proved_pages=%llu recorded_pages=%llu "
             "skipped_overlap_pages=%llu unarmed_pages=%llu overflow=%llu unavailable=%llu "
             "would_cover=%llu selected=%llu accepted=%llu",
             frames, enabled, (unsigned long long)range->legacy_missed_pages, (unsigned long long)range->proved_pages,
             (unsigned long long)range->recorded_pages, (unsigned long long)range->skipped_overlap_pages,
             (unsigned long long)range->unarmed_pages, (unsigned long long)range->overflow,
             (unsigned long long)range->unavailable, (unsigned long long)range->would_cover,
             (unsigned long long)range->selected, (unsigned long long)range->accepted);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-range-proof", line);
    static const char *const stages[ROT_PROOF_STAGE_COUNT] = {
        [ROT_PROOF_NO_TABLE] = "no_table", [ROT_PROOF_OVERFLOW] = "table_overflow", [ROT_PROOF_EMPTY] = "table_empty",
        [ROT_PROOF_SUB] = "producer_sub", [ROT_PROOF_MAPPING] = "mapping", [ROT_PROOF_BACKING] = "backing",
        [ROT_PROOF_ALIAS] = "alias", [ROT_PROOF_FENCE] = "fence", [ROT_PROOF_LOG_GAP] = "log_gap",
        [ROT_PROOF_UNCHECKED] = "unchecked", [ROT_PROOF_LOG_TRIM] = "log_trim",
        [ROT_PROOF_RAW_NONE] = "raw_no_overlap", [ROT_PROOF_RAW_PARTIAL] = "raw_partial",
        [ROT_PROOF_EDGE_PAD] = "edge_pad",
    };
    size_t at = (size_t)snprintf(line, sizeof line,
        "frames=%.0f raw_required_bytes=%llu raw_new_overlap_bytes=%llu",
        frames, (unsigned long long)range->raw_required_bytes, (unsigned long long)range->raw_new_overlap_bytes);
    for (unsigned i = 1; i < ROT_PROOF_STAGE_COUNT && at < sizeof line; i++)
        at += (size_t)snprintf(line + at, sizeof line - at, " %s=%llu", stages[i], (unsigned long long)range->rejects[i]);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-range-detail", line);
    static const char *const post[ROT_POST_COUNT] = {
        "epoch", "mirror", "edge_path", "edge_alloc", "edge_capture", "plan_alloc", "pre", "final_log", "backend"
    };
    at = (size_t)snprintf(line, sizeof line, "frames=%.0f", frames);
    for (unsigned i = 0; i < ROT_POST_COUNT && at < sizeof line; i++)
        at += (size_t)snprintf(line + at, sizeof line - at, " %s=%llu", post[i], (unsigned long long)range->post[i]);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-range-post", line);
}

void rp_buf_land_diag_log(double frames) {
    if (rp_ind_extent_mode()) ind_log_window();
    if (rp_cut_origin_enabled()) cut_origin_log();
    span_diag_log();
    if (land_flags() & LAND_READ_PROBE) {
        struct nvn_dirty_read_probe_stats stats = {0};
        pthread_mutex_lock(&g_bmu);
        const uint64_t spans = g_land_probe.spans, bytes = g_land_probe.copied_bytes;
        const uint64_t candidate = g_land_probe.candidate_pages, armed = g_land_probe.armed_pages;
        memset(&g_land_probe, 0, sizeof g_land_probe);
        pthread_mutex_unlock(&g_bmu);
        if (nvn_dirty_read_probe_stats) nvn_dirty_read_probe_stats(&stats);
        char line[768];
        snprintf(line, sizeof line, "frames=%.0f spans=%llu copied_bytes=%llu candidate_pages=%llu armed_pages=%llu page_bytes=%zu sum_armed=%llu sum_cpu_read_fault=%llu sum_cpu_write_fault=%llu sum_host_read_preflight=%llu sum_host_write_preflight=%llu sum_host_read_fault=%llu sum_host_write_fault=%llu sum_censored=%llu sum_mp_calls=%llu sum_mp_ns=%llu sum_mp_failed=%llu sum_exports=%llu sum_export_refused_pages=%llu export_table_full=%d",
                 frames, (unsigned long long)spans, (unsigned long long)bytes, (unsigned long long)candidate,
                 (unsigned long long)armed, nvn_dirty_page_size(), (unsigned long long)stats.armed,
                 (unsigned long long)stats.read, (unsigned long long)stats.write,
                 (unsigned long long)stats.host_read, (unsigned long long)stats.host_write,
                 (unsigned long long)stats.host_fault_read, (unsigned long long)stats.host_fault_write,
                 (unsigned long long)stats.censored, (unsigned long long)stats.mp_calls,
                 (unsigned long long)stats.mp_ns, (unsigned long long)stats.failed,
                 (unsigned long long)stats.export_calls, (unsigned long long)stats.export_refused_pages,
                 stats.export_table_full);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "land-read-probe", line);
    }
    if (land_flags() & LAND_DEFER_CS) {
        static const char *const rejects[NVN_DEFER_REJECT_COUNT] = {
            "no_provider", "replay_open", "later_borrow", "alias_limit", "alloc", "no_heap", "no_alias",
            "bad_source", "vm_busy", "pinned", "host_active", "no_owner", "epoch_table", "page_state", "protect_failed",
            "noncoherent",
        };
        static const char *const materialized[NVN_DEFER_MATERIALIZE_COUNT] = {
            "guest_read", "guest_write", "host_read", "host_write", "host_fault_read", "host_fault_write",
            "export", "vm", "range_change", "reprotect", "prep_write", "range_drop", "mirror_borrow", "mirror_drop",
            "gpu_write",
        };
        struct nvn_dirty_read_probe_stats stats = {0};
        pthread_mutex_lock(&g_bmu);
        const struct land_defer_counts counts = g_land_defer;
        const size_t aliases = g_land_defer_alias_bytes;
        const int admit_diag = g_land_admit_diag;
        const int rot_diag = rp_buf_record_rot_on();
        const int flags = land_flags();
        const int reject_diag = flags & LAND_DEFER_RECORD_REJECT_DIAG;
        const int ready_diag = g_rot_ready_diag;
        const int publish_on = g_rot_protected_publish;
        struct land_publish_counts publish;
        if (publish_on) {
            publish = g_land_publish;
            memset(&g_land_publish, 0, sizeof g_land_publish);
        }
        const int range_on = g_rot_range_proof;
        const int range_diag = ready_diag || range_on;
        struct land_rot_range_counts range_proof;
        if (range_diag) {
            range_proof = g_land_rot_range;
            memset(&g_land_rot_range, 0, sizeof g_land_rot_range);
        }
        struct land_rot_ready_counts ready;
        if (ready_diag) {
            ready = g_land_rot_ready;
            memset(&g_land_rot_ready, 0, sizeof g_land_rot_ready);
        }
        struct land_rot_counts rot;
        if (rot_diag) {
            rot = g_land_rot;
            memset(&g_land_rot, 0, sizeof g_land_rot);
        }
        struct land_rot_reject_diag reject;
        if (reject_diag) {
            reject = g_land_rot_reject;
            memset(&g_land_rot_reject, 0, sizeof g_land_rot_reject);
        }
        struct land_admit_counts admit;
        if (admit_diag) {
            admit = g_land_admit;
            memset(&g_land_admit, 0, sizeof g_land_admit);
        }
        memset(&g_land_defer, 0, sizeof g_land_defer);
        pthread_mutex_unlock(&g_bmu);
        if (nvn_dirty_read_probe_stats) nvn_dirty_read_probe_stats(&stats);
        char line[576];
        if (rot_diag) {
            uint64_t total_mp = 0, pages, ns;
            if (nvn_dirty_mp_stats) nvn_dirty_mp_stats(&total_mp, &pages, &ns);
            // probe_mp() calls mp(); its counter is a subset of the total.
            pthread_mutex_lock(&g_bmu);
            const uint64_t calls = total_mp >= g_rot_prev_mp ? total_mp - g_rot_prev_mp : total_mp;
            const uint64_t probe_calls = stats.mp_calls >= g_rot_prev_probe_mp ?
                                         stats.mp_calls - g_rot_prev_probe_mp : stats.mp_calls;
            g_rot_prev_mp = total_mp;
            g_rot_prev_probe_mp = stats.mp_calls;
            pthread_mutex_unlock(&g_bmu);
            uint64_t range = 0;
            for (unsigned i = 1; i < ROT_RANGE_COUNT; i++) range += rot.range[i];
            snprintf(line, sizeof line,
                     "frames=%.0f rot_admit=%llu two_slot_busy=%llu already_bound=%llu multi_backing=%llu range=%llu other=%llu gpu_inherit_bytes=%llu eager_writeback_bytes=%llu mprotect_calls=%llu replace_pages=%llu cross_submit=%llu same_submit_overlap=%llu pre_unavailable=%llu mprotect_probe_calls=%llu",
                     frames, (unsigned long long)rot.admit, (unsigned long long)rot.reject[ROT_TWO_SLOT_BUSY],
                     (unsigned long long)rot.reject[ROT_ALREADY_BOUND], (unsigned long long)rot.reject[ROT_MULTI_BACKING],
                     (unsigned long long)range, (unsigned long long)rot.reject[ROT_OTHER],
                     (unsigned long long)rot.gpu_bytes, (unsigned long long)rot.eager_bytes,
                     (unsigned long long)calls, (unsigned long long)rot.replaced_pages,
                     (unsigned long long)rot.cross_submit, (unsigned long long)rot.same_submit_overlap,
                     (unsigned long long)rot.reject[ROT_PRE_UNAVAILABLE], (unsigned long long)probe_calls);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-rot", line);
            snprintf(line, sizeof line,
                     "frames=%.0f invalid_span=%llu unaligned_subpage=%llu pending_gt16=%llu spans_gt16=%llu "
                     "freshness_untracked=%llu freshness_no_ready=%llu freshness_gap=%llu freshness_uncovered=%llu "
                     "epoch_mismatch=%llu max_pending_writes=%u max_spans=%u pending_gt32=%llu spans_gt32=%llu",
                     frames, (unsigned long long)rot.range[ROT_RANGE_INVALID_SPAN],
                     (unsigned long long)rot.range[ROT_RANGE_UNALIGNED], (unsigned long long)rot.range[ROT_RANGE_PENDING],
                     (unsigned long long)rot.range[ROT_RANGE_SPANS], (unsigned long long)rot.range[ROT_RANGE_FRESH_UNTRACKED],
                     (unsigned long long)rot.range[ROT_RANGE_FRESH_NO_READY], (unsigned long long)rot.range[ROT_RANGE_FRESH_GAP],
                     (unsigned long long)rot.range[ROT_RANGE_FRESH_UNCOVERED], (unsigned long long)rot.range[ROT_RANGE_EPOCH],
                     rot.max_pending_writes, rot.max_spans,
                     (unsigned long long)rot.range[ROT_RANGE_PENDING_WIDE], (unsigned long long)rot.range[ROT_RANGE_SPANS_WIDE]);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-range", line);
            snprintf(line, sizeof line,
                     "frames=%.0f provider=%llu prior_fail=%llu landing=%llu source_stamp=%llu noncoherent=%llu "
                     "writer_origin=%llu writer_stage=%llu pool_class=%llu budget_alloc_backend=%llu",
                     frames, (unsigned long long)rot.other[ROT_OTHER_PROVIDER], (unsigned long long)rot.other[ROT_OTHER_PRIOR_FAIL],
                     (unsigned long long)rot.other[ROT_OTHER_LANDING], (unsigned long long)rot.other[ROT_OTHER_SOURCE_STAMP],
                     (unsigned long long)rot.other[ROT_OTHER_NONCOHERENT], (unsigned long long)rot.other[ROT_OTHER_WRITER_ORIGIN],
                     (unsigned long long)rot.other[ROT_OTHER_WRITER_STAGE], (unsigned long long)rot.other[ROT_OTHER_POOL_CLASS],
                     (unsigned long long)rot.other[ROT_OTHER_BUDGET_ALLOC_BACKEND]);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-other", line);
            snprintf(line, sizeof line,
                     "frames=%.0f unaligned_head=%llu unaligned_tail=%llu unaligned_4b=%llu "
                     "unaligned_inner_bytes=%llu unaligned_edge_bytes=%llu edge_proof=%llu "
                     "subpage_admit=%llu complement_bytes=%llu",
                     frames, (unsigned long long)rot.unaligned_head, (unsigned long long)rot.unaligned_tail,
                     (unsigned long long)rot.unaligned_4b, (unsigned long long)rot.unaligned_inner_bytes,
                     (unsigned long long)rot.unaligned_edge_bytes, (unsigned long long)rot.range[ROT_RANGE_EDGE_PROOF],
                     (unsigned long long)rot.subpage_admit, (unsigned long long)rot.complement_bytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-subpage", line);
            static const char *const names[RP_BUF_FIRST_COUNT] = {
                [RP_BUF_FIRST_OTHER] = "other", [RP_BUF_FIRST_VTX] = "vtx",
                [RP_BUF_FIRST_GFX_SSBO] = "gfx_ssbo", [RP_BUF_FIRST_CBUF] = "cbuf",
                [RP_BUF_FIRST_INDIRECT] = "indirect", [RP_BUF_FIRST_CS] = "cs",
                [RP_BUF_FIRST_WRITE_REG] = "write_reg",
            };
            char first[768];
            size_t used = (size_t)snprintf(first, sizeof first, "frames=%.0f", frames);
            for (unsigned i = 0; i < RP_BUF_FIRST_COUNT && used < sizeof first; i++)
                used += (size_t)snprintf(first + used, sizeof first - used, " %s_overlap=%llu %s_disjoint=%llu",
                                          names[i], (unsigned long long)rot.first[i][1],
                                          names[i], (unsigned long long)rot.first[i][0]);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-first", first);
            if (reject_diag) record_rot_reject_log(frames, &reject, rot.other[ROT_OTHER_WRITER_ORIGIN]);
            if (publish_on) {
                snprintf(line, sizeof line,
                         "frames=%.0f eager_bytes=%llu attempts=%llu published_bytes=%llu fallback_bytes=%llu preserved_events=%llu",
                         frames, (unsigned long long)publish.eager_bytes, (unsigned long long)publish.attempts,
                         (unsigned long long)publish.published_bytes,
                         (unsigned long long)(publish.eager_bytes - publish.published_bytes),
                         (unsigned long long)publish.preserved_events);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-protected-publish", line);
            }
            if (ready_diag) record_rot_ready_log(frames, &ready);
            if (range_diag) record_rot_range_log(frames, &range_proof, range_on);
            if (flags & LAND_DEFER_RECORD_MIXED_COPY) {
                snprintf(line, sizeof line, "frames=%.0f admit=%llu range_unproved=%llu", frames,
                         (unsigned long long)rot.mixed_copy_admit, (unsigned long long)rot.mixed_copy_unproved);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-record-mixed-copy", line);
            }
        }
        snprintf(line, sizeof line, "frames=%.0f candidate_pages=%llu deferred_pages=%llu eager_pages=%llu page_bytes=%zu retained_alias_bytes=%zu sum_published=%llu sum_materialized=%llu sum_replaced=%llu",
                 frames, (unsigned long long)counts.candidates, (unsigned long long)counts.deferred,
                 (unsigned long long)counts.fallback,
                 nvn_dirty_page_size(), aliases, (unsigned long long)stats.defer_published,
                 (unsigned long long)stats.defer_materialized, (unsigned long long)stats.defer_replaced);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-cs", line);
        if (admit_diag) land_admit_log(&admit);
        if (land_defer_inherit_on()) {
            snprintf(line, sizeof line,
                     "frames=%.0f attempts=%llu admitted=%llu bytes=%llu busy=%llu backing=%llu range=%llu",
                     frames, (unsigned long long)counts.inherit_attempts, (unsigned long long)counts.inherit_pools,
                     (unsigned long long)counts.inherit_bytes, (unsigned long long)counts.inherit_busy,
                     (unsigned long long)counts.inherit_backing, (unsigned long long)counts.inherit_range);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "land-defer-inherit", line);
        }
        land_defer_log_pages("land-defer-reject-pages", rejects, counts.rejects, NVN_DEFER_REJECT_COUNT);
        land_defer_log_pages("land-defer-materialized-sum", materialized, stats.defer_by_reason, NVN_DEFER_MATERIALIZE_COUNT);
    }
    if (!land_diag_active()) return;
    struct land_account counts[RP_LAND_ORIGINS][RP_LAND_STAGES];
    struct land_pool_account pools[RP_LAND_ORIGINS][RP_LAND_STAGES][LAND_POOL_CLASSES];
    struct land_read_account reads[RP_LAND_READERS];
    pthread_mutex_lock(&g_bmu);
    memcpy(counts, g_land_account, sizeof counts);
    memset(g_land_account, 0, sizeof g_land_account);
    memcpy(pools, g_land_pools, sizeof pools);
    memset(g_land_pools, 0, sizeof g_land_pools);
    const uint64_t invalidate_calls = g_land_invalidate_calls, invalidate_bytes = g_land_invalidate_bytes;
    g_land_invalidate_calls = g_land_invalidate_bytes = 0;
    memcpy(reads, g_land_reads, sizeof reads);
    memset(g_land_reads, 0, sizeof g_land_reads);
    pthread_mutex_unlock(&g_bmu);
    static const char *const pool_classes[] = {"UNKNOWN", "NO_ACCESS", "UNCACHED", "CACHED"};
    for (unsigned i = 0; i < RP_LAND_ORIGINS; i++) for (unsigned j = 0; j < RP_LAND_STAGES; j++) {
        const struct land_account *a = &counts[i][j];
        if (!a->registered && !a->entries) continue;
        char line[512];
        snprintf(line, sizeof line,
                 "frames=%.0f origin=%s stage=%s registered=%llu window_bytes=%llu prefix_bytes=%llu entries=%llu expected_bytes=%llu staged_bytes=%llu mirror_bytes=%llu mirror_unstaged_bytes=%llu missing_bytes=%llu cancelled_bytes=%llu copy_ns=%llu deferred_bytes=%llu",
                 frames, land_origins[i], land_stages[j], (unsigned long long)a->registered, (unsigned long long)a->window_bytes,
                 (unsigned long long)a->prefix_bytes, (unsigned long long)a->entries, (unsigned long long)a->expected_bytes,
                 (unsigned long long)a->staged_bytes, (unsigned long long)a->mirror_bytes, (unsigned long long)a->mirror_unstaged_bytes,
                 (unsigned long long)a->missing_bytes, (unsigned long long)a->cancelled_bytes, (unsigned long long)a->copy_ns,
                 (unsigned long long)a->deferred_bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "land-accounting", line);
        for (unsigned p = 0; p < LAND_POOL_CLASSES; p++) {
            const struct land_pool_account *b = &pools[i][j][p];
            if (!b->entries) continue;
            snprintf(line, sizeof line,
                     "frames=%.0f origin=%s stage=%s pool_flags=%s entries=%llu expected_bytes=%llu staged_bytes=%llu mirror_bytes=%llu",
                     frames, land_origins[i], land_stages[j], pool_classes[p],
                     (unsigned long long)b->entries, (unsigned long long)b->expected_bytes,
                     (unsigned long long)b->staged_bytes, (unsigned long long)b->mirror_bytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "land-accounting-pool", line);
        }
    }
    for (unsigned i = 0; i < RP_LAND_READERS; i++) {
        const struct land_read_account *r = &reads[i];
        if (!r->reads && !r->retries && !r->refused && !r->outside) continue;
        char line[256];
        snprintf(line, sizeof line,
                 "frames=%.0f reader=%s reads=%llu bytes=%llu waited=%llu retry=%llu refused=%llu outside_pool=%llu",
                 frames, i == RP_LAND_READ_REPLAY ? "replay" : "host", (unsigned long long)r->reads,
                 (unsigned long long)r->bytes, (unsigned long long)r->waits, (unsigned long long)r->retries,
                 (unsigned long long)r->refused, (unsigned long long)r->outside);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "land-accounting-read", line);
        if (r->version_reads) {
            snprintf(line, sizeof line, "frames=%.0f reader=%s matched_reads=%llu matched_bytes=%llu",
                     frames, i == RP_LAND_READ_REPLAY ? "replay" : "host",
                     (unsigned long long)r->version_reads, (unsigned long long)r->version_bytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "land-accounting-version-read", line);
        }
    }
    char line[128];
    snprintf(line, sizeof line, "frames=%.0f calls=%llu requested_bytes=%llu", frames,
             (unsigned long long)invalidate_calls, (unsigned long long)invalidate_bytes);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "land-accounting-invalidate", line);
}

static int g_land_noresync = -1;   // g_bmu 内按会话锁定
static int land_noresync_on(void) {
    if (g_land_noresync < 0) {
        g_land_noresync = nvn_plat_flag("nvk_land_noresync", 1) != 0;
        nvn_plat_log(NVN_PLAT_LOG_INFO, "buf", g_land_noresync ?
                     "在途整页免同步（debug.s2a.nvk_land_noresync）=1" :
                     "在途整页免同步（debug.s2a.nvk_land_noresync）=0");
    }
    return g_land_noresync;
}
#ifdef S2A_GPU_LAND_TEST
int rp_test_gw_live(void) { return __atomic_load_n(&g_gw_live, __ATOMIC_ACQUIRE); }
void rp_test_gw_merge_reload(void) { __atomic_store_n(&g_gw_merge_on, -1, __ATOMIC_RELAXED); }   // 单测换开关值后让下一次登记立刻重读
int rp_test_gw_get(uint64_t pool_key, int i, uint64_t *off, uint64_t *len) {   // 这个池登记表第 i 条的区间；返回表里的条数（池没有镜像 = -1）
    pthread_mutex_lock(&g_bmu);
    struct shadow *s = nvn_hm_get(&g_shadow, &pool_key); int n = s ? s->ngw : -1;
    if (s && i >= 0 && i < s->ngw) { if (off) *off = s->gw[i].off; if (len) *len = s->gw[i].len; }
    pthread_mutex_unlock(&g_bmu);
    return n;
}
#endif

int rp_pool_find(uint64_t addr, uint64_t len, const uint8_t **mem, uint64_t *size);   // rp_entry.c
// 只链接镜像的后端夹具可能没有回放通道或池表。缺少任一证明时保留原同步顺序。
// 弱链接[replay]：rp_pass_is_open
int rp_pass_is_open(void) __attribute__((weak));
// 弱链接[replay]：rp_pool_mirror_epoch
uint64_t rp_pool_mirror_epoch(const uint8_t *mem, uint64_t size) __attribute__((weak));
// 弱链接[replay]：rp_pool_snapshot_key
int rp_pool_snapshot_key(uint64_t, size_t, uint64_t *, uint64_t *) __attribute__((weak));
// 弱链接[replay]：rp_pool_land_flags
unsigned rp_pool_land_flags(const uint8_t *, uint64_t, uint64_t) __attribute__((weak));
static enum land_pool_class land_pool_class(unsigned flags) {
    if (flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) return LAND_POOL_UNKNOWN;
    flags &= NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_CPU_CACHED;
    switch (flags) {
        case NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS: return LAND_POOL_NO_ACCESS;
        case NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED: return LAND_POOL_UNCACHED;
        case NVN_MEMORY_POOL_FLAGS_CPU_CACHED: return LAND_POOL_CACHED;
        default: return LAND_POOL_UNKNOWN;
    }
}
// 弱链接[replay]：nvn_sparse_snapshot_trylock
// 弱链接[replay]：nvn_sparse_snapshot_unlock
int nvn_sparse_snapshot_trylock(void) __attribute__((weak));
void nvn_sparse_snapshot_unlock(void) __attribute__((weak));

// ---------- 回放窗口：别的线程销毁池时，回放手里的镜像缓冲不能当场放 ----------
// 一次提交的回放（rp_exec.c nvn_be_sub_begin → nvn_be_sub_commit）里，回放线程从 rp_buf_resolve 取到镜像缓冲句柄，到后端 cmd_ref 登记它之间没有任何锁护着；
// 游戏的别的线程这时销毁池（MapVirtual 合并 / 拆分 run 时对被动到的 run 先 pool_del 再 pool_add，或 MemoryPoolFinalize），镜像缓冲当场 release，
// 回放线程随后录制它 = 后端「release 之后仍在使用句柄」契约违规：整段提交失败，时间线进失败终态，恢复只能重开会话。
// 窗口开着、销毁来自别的线程：池表项与影子照常撤（之后的解析看不到这个池），镜像缓冲进待放列表，窗口收尾（rp_buf_hold_end）时一并 release；
// 命令已经 cmd_ref 的缓冲由后端引用计数保活到段完成。窗口外、或销毁来自开窗口的那个线程（同线程不会在回放中途销毁池）：原样当场放。
// 窗口只记「开了没有」不计层数：漏了配对的 end 时，下一次完整的 begin / end 自愈。
static int g_hold; static pthread_t g_hold_tid;   // 开着的回放窗口及开它的线程（持 g_bmu 读写）
static nvn_gpu_buf *g_limbo; static int g_nlimbo, g_climbo; static uint64_t g_limbo_total;   // 待放的镜像缓冲、累计延后放掉的个数（日志限流用）
static int limbo_push(nvn_gpu_buf b) {   // 调用方持 g_bmu；0 = 记不下（内存不足），调用方当场放
    if (g_nlimbo == g_climbo) {
        const int cap = g_climbo ? g_climbo * 2 : 8; nvn_gpu_buf *p = realloc(g_limbo, (size_t)cap * sizeof *p);
        if (!p) return 0;
        g_limbo = p; g_climbo = cap;
    }
    g_limbo[g_nlimbo++] = b; return 1;
}
// g_bmu serializes every source-slot borrow with completion publication.
// The ready pages themselves retire independently on XSTACK or host preflight.
static void mirror_deferred_reap(struct mirror *m, enum nvn_defer_materialize reason) {
    struct mirror_deferred **link = &m->deferred;
    while (*link) {
        struct mirror_deferred *record = *link;
        if (nvn_dirty_land_defer_remaining(&record->source)) {
            if (reason == NVN_DEFER_MATERIALIZE_COUNT) { link = &record->next; continue; }
            if (!nvn_dirty_land_defer_flush(&record->source, reason)) {
                nvn_plat_log(NVN_PLAT_LOG_RED, "land-defer-cs", "镜像仍持有未物化页，不能复用");
                abort();
            }
        }
        *link = record->next;
        rp_platform_land_defer_release(&record->source);
        g_land_defer_alias_bytes -= record->source.length;
        free(record);
    }
}

static int mirror_deferred_page(const struct mirror *m, uintptr_t address) {
    for (const struct mirror_deferred *r = m->deferred; r; r = r->next)
        if (nvn_dirty_land_defer_owns_page(&r->source, address)) return 1;
    return 0;
}

// An overlapping write must preserve the older CPU-visible version before
// any new GPU write can modify the source. Foreign-mirror CPU uploads also
// need the exact intersecting guest bytes. Merely binding a mirror does not.
static int mirror_deferred_flush_span(struct shadow *s, uintptr_t addr, size_t len,
                                      enum nvn_defer_materialize reason, int only_mi) {
    for (int i = 0; i < 2; i++) {
        if (only_mi >= 0 && i != only_mi) continue;
        for (struct mirror_deferred *r = s->m[i].deferred; r; r = r->next) {
            const uintptr_t begin = (uintptr_t)r->source.destination;
            if (begin < addr + len && addr < begin + r->source.length &&
                !nvn_dirty_land_defer_flush_range(&r->source, addr, len, reason)) return 0;
        }
    }
    return 1;
}

static void mirror_free(struct mirror *m, int defer) {
    if (m->deferred) mirror_deferred_reap(m, NVN_DEFER_MIRROR_DROP);
    if (m->buf && !(defer && limbo_push(m->buf))) nvn_gpu_buf_release(m->buf, NULL, NULL);
    if (m->exact) free(m->exact->coarse);
    if (m->legacy_exact) free(m->legacy_exact->coarse);
    free(m->ind_history);
    free(m->legacy_exact);
    free(m->cut_main);
    free(m->synced); free(m->sub); free(m->checked); free(m->stale); free(m->stale_sum); free(m->exact);
    if (m->rot_ready && m->rot_ready->compare) {
        free(m->rot_ready->compare);
        --g_rot_ready_compare_live;
    }
    free(m->rot_ready);
    if (m->rot_range) {
        free(m->rot_range);
        --g_rot_range_live;
    }
    memset(m, 0, sizeof *m);
}
static void shadow_free(struct shadow *s, int defer) { if (s->ngw) __atomic_sub_fetch(&g_gw_live, s->ngw, __ATOMIC_RELEASE); if (s->untracked) __atomic_sub_fetch(&g_untracked_shadows, 1, __ATOMIC_RELEASE);
                                                       mirror_free(&s->m[0], defer); mirror_free(&s->m[1], defer); free(s->gw); free(s->versions); free(s->record_rot); g_rot_extra_bytes -= s->record_rot_extra; free(s); }
// 镜像映射代号：新建镜像、换镜像都会让「同一段地址解析出的 (缓冲, 偏移)」变掉。回放核心的解析结果缓存按它作废。

// ---------- 脏页追加日志（nvk_buf_dirtylog，#1501 A②）----------
// 解析一段时不按范围逐页比代号，只做两件事：把池日志里本镜像游标之后的事件灌进本镜像的「旧页」位图（O(新事件数)），
// 再在位图里取 [p, q] 内的置位页同步（O(范围 / 4096 + 旧页数)）。间接带索引绘制「索引地址到池尾」二十多万页的范围也是这个价。
// 一页只在「加保护之后、此刻只读」时才清位：加保护被并发的解保护挡住的页（nvn_dirty_page_armed 为 0）留着，下次再同步。
// 日志不可用（环绕、跟踪不可靠、换底、与别的池重叠）时按逐页代号重建一次位图（先起游标、后读代号），重建不了就整份镜像退回逐页路径。
static void stale_set(struct mirror *m, uint64_t p, uint64_t q) {   // [p, q]（含）置旧
    for (uint64_t w = p >> 6; w <= q >> 6; w++) {
        const uint64_t lo = w == p >> 6 ? (p & 63) : 0, hi = w == q >> 6 ? (q & 63) : 63;
        m->stale[w] |= (hi - lo == 63 ? ~0ull : ((1ull << (hi - lo + 1)) - 1) << lo);
        m->stale_sum[w >> 6] |= 1ull << (w & 63);
    }
}
static void stale_clear_mask(struct mirror *m, uint64_t w, uint64_t mask) {
    m->stale[w] &= ~mask;
    if (!m->stale[w]) m->stale_sum[w >> 6] &= ~(1ull << (w & 63));
}
static void stale_clear(struct mirror *m, uint64_t k) {
    stale_clear_mask(m, k >> 6, 1ull << (k & 63));
}

static int record_rot_trim(struct write_copy_span *spans, unsigned *count, unsigned cap, uint64_t lo, uint64_t hi) {
    int overflow = 0;
    for (unsigned i = 0; i < *count;) {
        struct write_copy_span *span = &spans[i];
        if (span->end <= lo || hi <= span->begin) { i++; continue; }
        if (lo <= span->begin && span->end <= hi) {
            --*count;
            memmove(span, span + 1, (*count - i) * sizeof *span);
            continue;
        }
        if (lo <= span->begin) span->begin = hi;
        else if (span->end <= hi) span->end = lo;
        else {
            const uint64_t end = span->end;
            span->end = lo;
            if (*count < cap) {
                memmove(span + 2, span + 1, (*count - i - 1) * sizeof *span);
                span[1] = (struct write_copy_span){hi, end};
                ++*count;
            } else overflow = 1;
        }
        i++;
    }
    return overflow;
}

static void record_rot_ready_peak(const struct land_rot_ready *ready) {
    if (ready->spans.count > g_land_rot_ready.max_ready_spans)
        g_land_rot_ready.max_ready_spans = ready->spans.count;
    const struct land_rot_ready_compare *compare = ready->compare;
    if (compare && !compare->overflow && compare->count > g_land_rot_ready.max_wider_spans)
        g_land_rot_ready.max_wider_spans = compare->count;
}

static void record_rot_ready_dirty(struct mirror *m, uint64_t lo, uint64_t hi, enum rot_ready_missing cause) {
    struct land_rot_range_proof *range = m->rot_range;
    if (range && !range->overflow && record_rot_trim(range->spans, &range->count, ROT_READY_COMPARE_MAX, lo, hi)) {
        range->overflow = 1;
        g_land_rot_range.overflow++;
    }
    if (!m->rot_ready) return;
    struct land_rot_ready *ready = m->rot_ready;
    const unsigned before = ready->spans.count;
    const int overflow = record_rot_trim(ready->spans.spans, &ready->spans.count, RP_GPU_WRITE_COPY_MAX, lo, hi);
    if (!g_rot_ready_diag) return;
    if (before && !ready->spans.count) m->rot_ready_missing = cause;
    g_land_rot_ready.split_overflow += overflow;
    struct land_rot_ready_compare *compare = ready->compare;
    if (compare && !compare->overflow)
        compare->overflow = record_rot_trim(compare->spans, &compare->count, ROT_READY_COMPARE_MAX, lo, hi);
    record_rot_ready_peak(ready);
}

static void record_rot_ready_reset(struct mirror *m, enum rot_ready_missing cause) {
    struct land_rot_ready *ready = m->rot_ready;
    if (!ready) return;
    ready->spans.count = 0;
    if (g_rot_ready_diag) m->rot_ready_missing = cause;
    if (ready->compare) {
        ready->compare->count = 0;
        ready->compare->overflow = 0;
    }
}

static void record_rot_ready_log_reset(struct mirror *m) {
    if (m->rot_range) m->rot_range->count = 0;
    const int remapped = g_rot_ready_diag && m->rot_ready &&
                         m->rot_ready->mapping != nvn_dirty_mapping_generation();
    record_rot_ready_reset(m, remapped ? READY_MAPPING_RESET : READY_LOG_RESET);
}

struct log_fill { struct shadow *s; struct mirror *m; uint64_t n; };
static void log_event_source(void *user, uintptr_t a, uintptr_t b, enum nvn_dirty_log_source source) {   // 事件 [a, b)：宿主页对齐地址，裁到这个池
    struct log_fill *f = user; struct shadow *s = f->s; const size_t ps = nvn_dirty_page_size();
    const uintptr_t lo = s->page0, hi = s->page0 + (uintptr_t)(s->npages * ps);
    f->n++;
    if (b <= lo || a >= hi) return;
    if (a < lo) a = lo;
    if (b > hi) b = hi;
    stale_set(f->m, (a - lo) / ps, (b - 1 - lo) / ps);
    const uintptr_t pool = (uintptr_t)s->mem;
    if (b <= pool) return;
    if (g_rot_protected_publish && (source == NVN_DIRTY_LOG_PUBLISH_0 || source == NVN_DIRTY_LOG_PUBLISH_1) &&
        f->m == &s->m[source == NVN_DIRTY_LOG_PUBLISH_1]) {
        // The completed bytes came from this physical mirror. Keep only
        // prior proof; ordinary CPU writes still trim it via their own event.
        g_land_publish.preserved_events++;
        return;
    }
    const int had_ready = g_rot_ready_diag && f->m->rot_ready && f->m->rot_ready->spans.count;
    record_rot_ready_dirty(f->m, a > pool ? a - pool : 0, b - pool, READY_LOG_DIRTY);
    if (had_ready && !f->m->rot_ready->spans.count) {
        enum rot_dirty_source reason = ROT_DIRTY_UNKNOWN;
        switch (source) {
            case NVN_DIRTY_LOG_GUEST_FAULT: reason = ROT_DIRTY_GUEST; break;
            case NVN_DIRTY_LOG_EAGER_0:
            case NVN_DIRTY_LOG_EAGER_1:
                reason = (&s->m[source == NVN_DIRTY_LOG_EAGER_1] == f->m) ? ROT_DIRTY_EAGER_SAME : ROT_DIRTY_EAGER_OTHER;
                break;
            case NVN_DIRTY_LOG_DEFERRED: reason = ROT_DIRTY_DEFERRED; break;
            case NVN_DIRTY_LOG_MIXED: reason = ROT_DIRTY_MIXED; break;
            case NVN_DIRTY_LOG_PUBLISH_0:
            case NVN_DIRTY_LOG_PUBLISH_1:
                if (g_rot_protected_publish) reason = ROT_DIRTY_PUBLISH_PEER;
                break;
            default: break;
        }
        f->m->rot_ready_dirty_source = reason;
    }
}
static void log_event(void *user, uintptr_t a, uintptr_t b) {
    log_event_source(user, a, b, NVN_DIRTY_LOG_UNKNOWN);
}
static int mirror_log_read(struct log_fill *f) {
    struct mirror *m = f->m;
    if ((g_rot_ready_diag || g_rot_protected_publish) && nvn_dirty_log_read_source)
        return nvn_dirty_log_read_source(f->s->span, m->log_id, &m->log_cur, log_event_source, f);
    return nvn_dirty_log_read(f->s->span, m->log_id, &m->log_cur, log_event, f);
}
// 重建：先起游标（之后的写都会进日志），再按逐页代号标旧（这一刻之前的写），两者合起来不漏。整池 O(页数)，只在日志不可用时付一次。
static int log_rebuild(struct shadow *s, struct mirror *m) {
    record_rot_ready_log_reset(m);
    if (!nvn_dirty_log_open(s->span, &m->log_id, &m->log_cur)) return 0;
    const size_t ps = nvn_dirty_page_size();
    enum { CH = 4096 };
    uint64_t gens[CH];
    for (uint64_t p = 0; p < s->npages; p += CH) {
        const uint64_t n = s->npages - p < CH ? s->npages - p : CH;
        uintptr_t a = s->page0 + (uintptr_t)(p * ps), e = s->page0 + (uintptr_t)((p + n) * ps);
        if (a < (uintptr_t)s->mem) a = (uintptr_t)s->mem;
        if (e > (uintptr_t)s->mem + s->size) e = (uintptr_t)s->mem + s->size;
        if (nvn_dirty_page_gens(s->span, (const void *)a, e - a, gens, CH) != (long)n) return 0;
        for (uint64_t k = 0; k < n; k++) if (!m->synced[p + k] || gens[k] > m->synced[p + k]) stale_set(m, p + k, p + k);
    }
    rp_perf_add(RP_PERF_BUF_LOG_REBUILD, 1);
    return 1;
}
// 新镜像：一页都没同步过，整份置旧；游标从现在起。
static int log_arm(struct shadow *s, struct mirror *m) {
    const uint64_t words = (s->npages + 63) / 64, sums = (words + 63) / 64;
    m->stale = calloc(words ? (size_t)words : 1, sizeof *m->stale);
    m->stale_sum = calloc(sums ? (size_t)sums : 1, sizeof *m->stale_sum);
    if (!m->stale || !m->stale_sum || !nvn_dirty_log_open(s->span, &m->log_id, &m->log_cur)) {
        free(m->stale); free(m->stale_sum); m->stale = m->stale_sum = NULL; return 0;
    }
    if (s->npages) stale_set(m, 0, s->npages - 1);
    return 1;
}
// 日志不可用且重建不了：这份镜像改走逐页路径（synced 一直按同步时刻记着，逐页路径接得上；checked 没维护，关掉它的快路一次）
static void log_drop(struct mirror *m) {
    free(m->stale);
    free(m->stale_sum);
    m->stale = m->stale_sum = NULL;
    m->path = MP_PLAIN;
    m->seen_ok = 0;
    record_rot_ready_log_reset(m);
}
// 弱链接[replay]：nvn_vk_cold_mirror_track
// 弱链接[replay]：nvn_vk_load_dc_mirror_write_begin
void nvn_vk_load_dc_mirror_write_begin(nvn_gpu_buf, uint64_t, uint64_t, uint64_t, uint64_t) __attribute__((weak));
// 弱链接[replay]：nvn_vk_cold_mirror_host_write
void nvn_vk_cold_mirror_track(nvn_gpu_buf) __attribute__((weak));
void nvn_vk_cold_mirror_host_write(nvn_gpu_buf, uint64_t, uint64_t) __attribute__((weak));
static int mirror_make(struct shadow *s, int i) {
    struct mirror *m = &s->m[i];
    nvn_gpu_buf b = NULL; nvn_gpu_err err = {0};
    const int mem = nvn_gpu_mirror_state ? NVN_GPU_MEM_POOL_MIRROR : NVN_GPU_MEM_SHARED;
    if (!nvn_gpu_ok(nvn_gpu_buf_create(s->size, mem, NULL, &b, &err))) {
        // 完整原因：池大小、申请字节、单次分配上限、SSBO 范围上限、错误码、后端原文。按池大小去重（同一池每笔都会走到这里）。
        nvn_gpu_caps cp; nvn_gpu_caps_get(&cp);
        static uint64_t said_size[8]; static int nsaid;
        int dup = 0; for (int k = 0; k < nsaid; k++) if (said_size[k] == s->size) dup = 1;
        if (!dup && nsaid < 8) { said_size[nsaid++] = s->size;
            char t[200]; snprintf(t, sizeof t, "池镜像（第 %d 份）建不出来：池 %p+%llu 字节，申请 %llu，分配上限 %llu，SSBO 范围上限 %llu，错误 %d：%s",
                                  i, (const void *)s->mem, (unsigned long long)s->size, (unsigned long long)s->size,
                                  (unsigned long long)cp.max_buf_bytes, (unsigned long long)cp.max_ssbo_range, (int)err.rc.code, err.why);
            nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", t); }
        return 0; }
    m->buf = b;
    if (nvn_vk_cold_mirror_track) nvn_vk_cold_mirror_track(b);
    rp_perf_add(RP_PERF_MIRROR_N, 1);
    m->synced = calloc(s->npages ? s->npages : 1, sizeof *m->synced);
    m->sub = calloc(s->npages ? s->npages : 1, sizeof *m->sub);
    m->checked = calloc(s->npages ? s->npages : 1, sizeof *m->checked);
    if (!m->synced || !m->sub || !m->checked) { mirror_free(m, 0); return 0; }   // 页表没分出来：不留半份镜像（之后每次使用都会读它）
    if (s->log_on && log_arm(s, m)) m->path = MP_LOG;   // 起不了日志就沿用逐页路径
    return 1;
}
static struct shadow *shadow_get(const uint8_t *mem, uint64_t size) {
    uint64_t k = (uint64_t)(uintptr_t)mem;
    struct shadow *s = nvn_hm_get(&g_shadow, &k);
    if (s) {
        if (s->failed) { nvn_unimpl("gpu", "buf_create_pool_mirror", mem); return NULL; }
        return s;
    }
    size_t ps = nvn_dirty_page_size();
    s = calloc(1, sizeof *s);
    if (!s) { nvn_unimpl("gpu", "pool_mirror_alloc_failed", mem); return NULL; }
    s->mem = mem; s->size = size;
    s->page0 = (uintptr_t)mem & ~(uintptr_t)(ps - 1);
    s->npages = ((uintptr_t)mem + size - s->page0 + ps - 1) / ps;
    s->span = nvn_dirty_span(mem, (size_t)size);
    s->untracked = s->span == NULL;   // 池登记时就定了（写跟踪在登记池的同一刻起区间），之后不变
    s->rot_tracked = s->span && land_record_rot_config_locked() && rp_pool_land_flags &&
                     land_pool_class(rp_pool_land_flags(mem, 0, size)) == LAND_POOL_UNCACHED;
    // 脏页追加日志：开关开着、写跟踪给这个池起了日志（nvk_session 在登记任何池之前配置）才用；整池的范围句柄在这里取一次
    if (nvn_plat_flag("nvk_buf_dirtylog", 1) && s->span) { uint64_t id, cur; s->log_on = nvn_dirty_log_open(s->span, &id, &cur); }
    if (!mirror_make(s, 0)) { s->failed = 1; s->untracked = 0; nvn_hm_put(&g_shadow, &k, s); nvn_unimpl("gpu", "buf_create_pool_mirror", mem); return NULL; }
    if (nvn_gpu_mirror_state && nvn_gpu_mirror_version_atom && nvn_gpu_mirror_copy_span)
        s->version_atom = nvn_gpu_mirror_version_atom(s->m[0].buf);
    if (s->untracked) __atomic_add_fetch(&g_untracked_shadows, 1, __ATOMIC_RELEASE);
    nvn_hm_put(&g_shadow, &k, s);
    return s;
}
static int gw_covers(const struct shadow *s, int mi, uint64_t a, uint64_t b);
static void pages_invalidate_locked(struct shadow *s, uint64_t off, uint64_t len, int skip_mi);

// 上传按宿主页裁到池边界。只检查当前绑定会同步的页与在途写的非一致原子边沿相交的部分。
static int dirty_atom_edge(const struct shadow *s, uint64_t lo, uint64_t hi,
                           uint64_t first_page, uint64_t last_page, size_t ps) {
    const struct mirror *m = &s->m[s->version_mi];
    const uint64_t prefix = (uintptr_t)s->mem - s->page0;
    while (lo < hi) {
        const uint64_t page = (prefix + lo) / ps;
        if (page > last_page) break;
        const uint64_t step = ps - (prefix + lo) % ps;
        const uint64_t end = step < hi - lo ? lo + step : hi;
        if (page >= first_page && !gw_covers(s, s->version_mi, lo, end)) {
            uint64_t gen;
            if (nvn_dirty_page_gens(s->span, s->mem + lo, 1, &gen, 1) == 1 &&
                (!m->synced[page] || gen > m->synced[page] ||
                 (m->path == MP_LOG && ((m->stale[page >> 6] >> (page & 63)) & 1))))
                return 1;
        }
        lo = end;
    }
    return 0;
}

static int mirror_upload_overlaps(const struct shadow *s, uint64_t off, uint64_t len) {
    if (!s->ngw || !s->span || !len || off > s->size || len > s->size - off) return 0;
    const uint64_t atom = s->version_atom;
    const size_t ps = nvn_dirty_page_size();
    const uint64_t first = (uintptr_t)s->mem - s->page0 + off;
    const uint64_t first_page = first / ps, last_page = (first + len - 1) / ps;
    for (int i = 0; i < s->ngw; i++) {
        const struct gpu_write *w = &s->gw[i];
        if (w->mi != s->version_mi) continue;
        const uint64_t a = w->off, b = a + w->len;
        const uint64_t atom_lo = a & ~(atom - 1);
        const uint64_t pad = (0 - b) & (atom - 1);
        const uint64_t atom_hi = b + (pad < s->size - b ? pad : s->size - b);
        if (dirty_atom_edge(s, atom_lo, a, first_page, last_page, ps) ||
            dirty_atom_edge(s, b, atom_hi, first_page, last_page, ps)) return 1;
    }
    return 0;
}

static void inherit_retire(struct shadow *s) {
    free(s->record_rot);
    s->record_rot = NULL;
    // A shortened writeback may leave old CPU pages held alongside new
    // ones. Bring these pages back to guest memory before ordinary rotation.
    struct mirror *to = &s->m[s->inherit_mi];
    struct mirror *from = &s->m[s->inherit_mi ^ 1];
    mirror_deferred_reap(to, NVN_DEFER_MATERIALIZE_COUNT);
    mirror_deferred_reap(from, to->deferred ? NVN_DEFER_MIRROR_BORROW : NVN_DEFER_MATERIALIZE_COUNT);
    s->inherit_sub = 0;
}

static int mirror_index(struct shadow *s, uint64_t off, uint64_t len) {
    const uint64_t sub = rp_sub_serial();
    if (s->defer_sub && s->defer_sub == sub) return s->defer_mi;
    if (s->inherit_sub) {
        if (s->inherit_sub == sub || s->ngw) {
            s->defer_sub = sub;
            return s->defer_mi = s->inherit_mi;
        }
        inherit_retire(s);
    }
    if (s->m[0].deferred || s->m[1].deferred) {
        for (int mi = 0; mi < 2; mi++) {
            struct mirror *m = &s->m[mi];
            if (!m->deferred) continue;
            mirror_deferred_reap(m, NVN_DEFER_MATERIALIZE_COUNT);
            if (m->deferred) {
                s->defer_sub = rp_sub_serial();
                return s->defer_mi = mi;
            }
        }
    }
    if (s->version_atom) {
        const uint64_t sub = rp_sub_serial();
        if (s->version_sub == sub) return s->version_mi;
        s->version_sub = sub;
        // 一个提交里的首次选择固定全部别名。后续才出现的相交上传沿用有序传输与落地等待。
        if (!mirror_upload_overlaps(s, off, len)) return s->version_mi;
        const int next = s->version_mi ^ 1;
        struct mirror *m = &s->m[next];
        if ((!m->buf && !mirror_make(s, next)) || nvn_gpu_mirror_version_atom(m->buf) != s->version_atom ||
            (m->use_fence && nvn_gpu_mirror_state(m->buf) != NVN_GPU_MIRROR_CPU_IDLE))
            return s->version_mi;
        // 旧代在 GPU 与回写回调中仍在使用。新代上的旧页先作废，按需继承旧代还没回写的字节。
        m->seen_ok = 0;
        const uint64_t page = nvn_dirty_page_size();
        for (int i = 0; i < s->ngw; i++) {
            const struct gpu_write *w = &s->gw[i];
            const uint64_t a = (uintptr_t)s->mem + w->off - s->page0;
            pages_invalidate_locked(s, w->off, w->len, next ^ 1);
            if (m->path == MP_LOG) stale_set(m, a / page, (a + w->len - 1) / page);
        }
        return s->version_mi = next;
    }
    int i = g_mirror_cur;
    for (int k = 0; k < s->ngw; k++) if (s->gw[k].off < off + len && off < s->gw[k].off + s->gw[k].len) { i = s->gw[k].mi; break; }
    return i;
}

static void mirror_admit_new_use(struct mirror *m, uint64_t sub);

static void mirror_mark_use(struct mirror *m, uint64_t sub) {
    if (m->use_sub == sub) return;
    m->prev_fence = m->use_fence;
    m->use_sub = sub;
    m->use_fence = rp_sub_fence();
    if (__builtin_expect(g_land_admit_diag, 0)) mirror_admit_new_use(m, sub);
}

// 默认把未落地的 GPU 字节绑定回原镜像。记录每份物理镜像自己的使用栅栏。
static struct mirror *mirror_pick(struct shadow *s, uint64_t off, uint64_t len, int *mi) {
    int i = mirror_index(s, off, len);
    if (!s->m[i].buf && !mirror_make(s, i)) i = 0;
    struct mirror *m = &s->m[i];
    mirror_mark_use(m, rp_sub_serial());
    if (mi) *mi = i;
    return m;
}

void rp_buf_frame_flip(void) { pthread_mutex_lock(&g_bmu); g_mirror_cur ^= 1; pthread_mutex_unlock(&g_bmu); }

// 第 i 页在镜像里还是新的吗（新的 = 这次使用不用再传）。
//   · 受写跟踪的池：同步之后页代号没有超过同步时取的那个值，就是没人写过；
//   · 不受写跟踪的池（整池 nvn_dirty_span 取不到：安卓的虚拟池映射段属于这一类）没有代号可比。以前每次使用都整段重传，
//     而这类池的用法是一笔绘制取三四段、一帧取上千次：同一页一帧被重传几百次，每次再因「同一次提交里的第二次同步」把当前通道切开。
//     现在：本次提交里同步过的页算新的（命令按 NVN 的规矩只读提交那一刻之前写好的内容，提交之后游戏对同一处的改写不归这次提交），
//     回放自己在这次提交中途改了这一页（三条按序写命令、显卡写回落地）由 pages_invalidate_locked 作废。
//   · 受写跟踪的池遇到跟踪不可靠 / 一段页数太多（got != n）：仍然每次都传，行为不变。
static inline int page_fresh(const struct shadow *s, const struct mirror *m, uint64_t i, int tracked, const uint64_t *gens, uint64_t p, uint64_t sub0) {
    if (!m->synced[i]) return 0;
    if (tracked) return gens[i - p] <= m->synced[i];
    return s->untracked && m->sub[i] == sub0;
}
// 回放自己改了游戏内存池内偏移 [off, off + len)：两份镜像里（skip_mi 那份除外）这几页作废，下次使用必须重新同步。
// 只清 synced，不动 sub：sub 还记着「这页本次提交里用过」，重新同步时 sync_run 据此录成 GPU 上有序的拷贝，不会直接写进显卡可能正在读的镜像。
static void pages_invalidate_locked(struct shadow *s, uint64_t off, uint64_t len, int skip_mi) {
    if (!len || off >= s->size) return;
    if (len > s->size - off) len = s->size - off;
    const size_t ps = nvn_dirty_page_size();
    const uint64_t a = (uint64_t)(uintptr_t)s->mem + off, p = (a - s->page0) / ps, q = (a + len - 1 - s->page0) / ps;
    for (int i = 0; i < 2; i++) {
        struct mirror *m = &s->m[i];
        if (i == skip_mi || !m->synced) continue;
        record_rot_ready_dirty(m, off, off + len, READY_REPLAY_DIRTY);
        for (uint64_t k = p; k <= q && k < s->npages; k++) m->synced[k] = 0;
    }
}
#include "rp_buf_alias.inc"

static uint64_t unique_backing_epoch(const struct shadow *s) {
    const uint64_t epoch = rp_pool_mirror_epoch ? rp_pool_mirror_epoch(s->mem, s->size) : 0;
    if (!epoch) return 0;
    for (size_t i = 0; i < alias_count; i++)
        if (aliases[i].pool == (uintptr_t)s->mem) return 0;
    return epoch;
}

static int land_admit_epoch_eq(struct land_admit_epoch a, struct land_admit_epoch b) {
    return a.pool == b.pool && a.mapping == b.mapping && a.alias == b.alias;
}

static __attribute__((noinline)) void mirror_admit_epoch_note(struct mirror *m, uint64_t sub) {
    if (!rp_pool_mirror_epoch) return;
    const struct land_admit_epoch now = {rp_pool_mirror_epoch(NULL, 0), nvn_dirty_mapping_generation(), alias_epoch};
    if (!m->admit.since_sub || !land_admit_epoch_eq(m->admit.epoch, now)) {
        m->admit.epoch = now;
        m->admit.since_sub = sub;
    }
}

static __attribute__((noinline)) void mirror_admit_new_use(struct mirror *m, uint64_t sub) {
    m->admit.untyped = m->admit.readonly = 0;
    mirror_admit_epoch_note(m, sub);
}

// Called before resolving any resource of this dispatch. The first borrow of
// a pool fixes its physical mirror for the submission, including other views.
static void inherit_cs_locked(struct shadow *s, uintptr_t addr, uint64_t len) {
    if (s->inherit_sub) {
        if (s->inherit_sub == rp_sub_serial() || s->ngw) return;
        inherit_retire(s);
    }
    int from = s->m[0].deferred ? 0 : 1;
    struct mirror *src = &s->m[from];
    if (!src->deferred) return;
    mirror_deferred_reap(src, NVN_DEFER_MATERIALIZE_COUNT);
    if (!src->deferred) return;
    struct mirror *dst = &s->m[from ^ 1];
    const uint64_t sub = rp_sub_serial();
    g_land_defer.inherit_attempts++;
    mirror_deferred_reap(dst, NVN_DEFER_MATERIALIZE_COUNT);
    if (s->ngw || dst->deferred || src->use_sub == sub || dst->use_sub == sub ||
        !rp_fence_done(dst->use_fence)) {
        g_land_defer.inherit_busy++;
        return;
    }
    if (!unique_backing_epoch(s)) {
        g_land_defer.inherit_backing++;
        return;
    }
    // Seed all held ranges of the canonical pool. Range limits and full
    // ownership keep an uncovered page from silently taking another version.
    const size_t page = nvn_dirty_page_size();
    for (struct mirror_deferred *r = src->deferred; r; r = r->next) {
        const uintptr_t start = (uintptr_t)r->source.destination;
        const uint64_t off = start - (uintptr_t)s->mem;
        if (start < addr || start - addr >= len || r->source.length > len - (start - addr) ||
            (off & 3) || !rp_fence_done(r->source.version) ||
            nvn_dirty_land_defer_remaining(&r->source) != r->source.length / page) {
            g_land_defer.inherit_range++;
            return;
        }
    }
    if ((!dst->buf && !mirror_make(s, from ^ 1)) ||
        !nvn_gpu_mirror_ordered_land(dst->buf)) {
        g_land_defer.inherit_busy++;
        return;
    }
    uint64_t last = 0;
    nvn_gpu_cmd cmd = rp_xfer_cmd(&last);
    if (!cmd) return;
    // Both buffers are referenced even if binding later rejects this dispatch.
    mirror_mark_use(src, sub);
    mirror_mark_use(dst, sub);
    for (struct mirror_deferred *r = src->deferred; r; r = r->next) {
        const uintptr_t start = (uintptr_t)r->source.destination;
        const uint64_t off = start - (uintptr_t)s->mem;
        nvn_gpu_copy_buf(cmd, src->buf, off, dst->buf, off, r->source.length);
        const uint64_t first = (start - s->page0) / page, n = r->source.length / page;
        for (uint64_t i = first; i < first + n; i++) {
            dst->synced[i] = 0;
            // A CPU upload that follows a racing first access must run
            // after this inheritance, even when it uses the same mirror.
            dst->sub[i] = sub;
        }
        if (dst->path == MP_LOG) stale_set(dst, first, first + n - 1);
        g_land_defer.inherit_bytes += r->source.length;
    }
    dst->seen_ok = 0;
    g_land_defer.inherit_pools++;
    s->inherit_sub = s->defer_sub = sub;
    s->inherit_mi = s->defer_mi = from ^ 1;
}

void rp_buf_cs_inherit_prepare(uint64_t addr, uint64_t len) {
    const uint8_t *mem = NULL;
    uint64_t size;
    if (!nvn_gpu_mirror_ordered_land || !addr || !len || !rp_pool_find(addr, len, &mem, &size)) return;
    const uint64_t key = (uintptr_t)mem;
    pthread_mutex_lock(&g_bmu);
    struct shadow *s = nvn_hm_get(&g_shadow, &key);
    if (s && s->size == size) inherit_cs_locked(s, addr, len);
    pthread_mutex_unlock(&g_bmu);
}

// The expansion only uses two fully contained intervals in the same physical
// NVN pool. A virtual or separately mapped pool cannot prove non-aliasing.
int rp_buf_disjoint_attachment(uint64_t addr, uint64_t len, nvn_gpu_buf buf, uint64_t off, const tex_t *t) {
    const pool_t *pool = t->pool;
    if (!pool || !pool->mem || (pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) ||
        !addr || !len || len > UINT64_MAX - addr || !t->L.size || t->off < 0)
        return 0;
    const uint64_t base = (uintptr_t)pool->mem, start = (uintptr_t)t->mem;
    if (pool->size > UINT64_MAX - base || addr < base || addr + len > base + pool->size ||
        start < base || start - base != (uint64_t)t->off || start > base + pool->size ||
        t->L.size > base + pool->size - start ||
        (addr < start + t->L.size && start < addr + len)) return 0;
    const uint8_t *mem;
    if (!rp_pool_find(addr, len, &mem, NULL) || mem != pool->mem ||
        !rp_pool_find(start, t->L.size, &mem, NULL) || mem != pool->mem) return 0;
    if (!buf && !__atomic_load_n(&aliases_live, __ATOMIC_ACQUIRE)) return 1;
    pthread_mutex_lock(&g_bmu);
    const size_t a = alias_lower_bound(addr), b = alias_lower_bound(start);
    int disjoint = (a == alias_count || aliases[a].lo >= addr + len) &&
                   (b == alias_count || aliases[b].lo >= start + t->L.size);
    if (disjoint && buf) {
        const struct shadow *s = nvn_hm_get(&g_shadow, &base);
        disjoint = s && off == addr - base && (s->m[0].buf == buf || s->m[1].buf == buf);
    }
    pthread_mutex_unlock(&g_bmu);
    return disjoint;
}

// 回放在 CPU 上改了游戏内存 [addr, addr + n)（rp_write_note 调）：落在不受写跟踪的池里就作废镜像里的对应页。
// 受跟踪的池靠写跟踪发现这些写，不需要；没有任何不受跟踪的池时（原子读）一步都不走。
static void buf_invalidate_written(uint64_t addr, uint64_t n) {
    if (!n || (!__atomic_load_n(&g_untracked_shadows, __ATOMIC_ACQUIRE) && !__atomic_load_n(&aliases_live, __ATOMIC_ACQUIRE))) return;
    const uint8_t *mem; uint64_t size;
    if (!rp_pool_find(addr, n, &mem, &size)) return;
    uint64_t k = (uint64_t)(uintptr_t)mem;
    pthread_mutex_lock(&g_bmu);
    struct shadow *s = nvn_hm_get(&g_shadow, &k);
    if (s && s->untracked) pages_invalidate_locked(s, addr - k, n, -1);
    if (s && alias_count) {
        for (size_t i = 0; i < alias_count; i++) {
            const struct buf_alias *a = &aliases[i];
            if (a->pool == k && a->phys < addr + n && addr < a->phys + (a->hi - a->lo)) {
                for (int mi = 0; mi < 2; mi++) alias_stale(s, &s->m[mi], addr, n);
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_bmu);
}

// 当前镜像的在途登记可以首尾相接；另一份镜像里的字节不能证明本页完整。
static int gw_covers(const struct shadow *s, int mi, uint64_t a, uint64_t b) {
    while (a < b) {
        uint64_t end = a;
        for (int i = 0; i < s->ngw; i++) {
            const struct gpu_write *w = &s->gw[i];
            if (w->mi == mi && w->off <= a && w->off + w->len > end) end = w->off + w->len;
        }
        if (end == a) return 0;
        a = end;
    }
    return 1;
}
static int gw_covers_page(const struct shadow *s, int mi, uint64_t k, size_t ps, uint64_t *bytes) {
    const uintptr_t base = (uintptr_t)s->mem;
    const uintptr_t page = s->page0 + (uintptr_t)(k * ps);
    const uintptr_t a = page > base ? page : base;
    const uintptr_t end = page + ps < base + s->size ? page + ps : base + s->size;
    *bytes = end - a;
    return gw_covers(s, mi, a - base, end - base);
}
// 有序并集的尾端随起点严格递增。插入时并相邻段，查交时跳过相邻段。
static unsigned exact_first_range(const struct mirror_exact *x, uint64_t lo, int adjacent) {
    unsigned first = 0, end = x->n;
    while (first < end) {
        const unsigned mid = first + (end - first) / 2;
        const uint64_t hi = x->ranges[mid].hi;
        if (hi < lo || (hi == lo && !adjacent)) first = mid + 1;
        else end = mid;
    }
    return first;
}

// 只把溢出的区间按 64 KiB 块记到池大小限定的位图。位图分配失败时放弃本提交的前移证明。
static void exact_spill(struct mirror_exact *x, uint64_t size, uint64_t lo, uint64_t hi) {
    if (!x->coarse) {
        const uint64_t words = (size - 1) / EXACT_BLOCK / 64 + 1;
        if (words <= SIZE_MAX / sizeof *x->coarse)
            x->coarse = calloc((size_t)words, sizeof *x->coarse);
        if (!x->coarse) { x->incomplete = 1; return; }
        x->coarse_words = (size_t)words;
    }
    const uint64_t first = lo / EXACT_BLOCK, last = (hi - 1) / EXACT_BLOCK;
    for (uint64_t i = first / 64; i <= last / 64; i++) {
        const uint64_t low = i == first / 64 ? UINT64_MAX << (first % 64) : UINT64_MAX;
        const uint64_t high = i == last / 64 ? UINT64_MAX >> (63 - last % 64) : UINT64_MAX;
        x->coarse[i] |= low & high;
    }
}

static int exact_coarse_hit(const struct mirror_exact *x, uint64_t lo, uint64_t hi) {
    if (!x->coarse) return 0;
    const uint64_t first = lo / EXACT_BLOCK, last = (hi - 1) / EXACT_BLOCK;
    for (uint64_t i = first / 64; i <= last / 64; i++) {
        const uint64_t low = i == first / 64 ? UINT64_MAX << (first % 64) : UINT64_MAX;
        const uint64_t high = i == last / 64 ? UINT64_MAX >> (63 - last % 64) : UINT64_MAX;
        if (x->coarse[i] & low & high) return 1;
    }
    return 0;
}

static void exact_touch(struct mirror_exact **table, uint64_t size, uint64_t lo, uint64_t hi) {
    struct mirror_exact *x = *table;
    if (x->incomplete || lo >= hi) return;
    const unsigned first = exact_first_range(x, lo, 1);
    unsigned next = first;
    while (next < x->n && x->ranges[next].lo <= hi) {
        const struct byte_range r = x->ranges[next++];
        if (r.lo <= lo && hi <= r.hi) return;
        if (r.lo < lo) lo = r.lo;
        if (r.hi > hi) hi = r.hi;
    }
    if (next == first && x->n == x->capacity) {
        if (x->capacity == EXACT_MAX) { exact_spill(x, size, lo, hi); return; }
        const unsigned cap = x->capacity * 2;
        struct mirror_exact *grown = realloc(x, sizeof *x + cap * sizeof *x->ranges);
        if (!grown) { x->incomplete = 1; return; }
        *table = x = grown;
        x->capacity = cap;
    }
    if (next != first + 1 && next < x->n)
        memmove(&x->ranges[first + 1], &x->ranges[next], (x->n - next) * sizeof *x->ranges);
    x->ranges[first] = (struct byte_range){lo, hi};
    x->n = x->n - (next - first) + 1;
}

enum mirror_touch_order { MIRROR_MAIN, MIRROR_PRE, MIRROR_HOST };

// 主段读写保留到客体提交结束。已排序上传只能与随后 pre 中的上传同序，
// 不会挡住前移；所有已经绑定或登记 GPU 写的范围仍按旧范围保守跟踪。
static int mirror_touch_range(struct mirror_exact **table, uint64_t size, uint64_t lo, uint64_t hi,
                              enum mirror_touch_order order) {
    if (g_exact_guard && hi > size) return 0;
    const uint64_t sub = rp_sub_serial();
    if (!*table) {
        const unsigned cap = g_exact_guard ? EXACT_INITIAL : EXACT_RANGES;
        *table = calloc(1, sizeof(struct mirror_exact) + cap * sizeof(struct byte_range));
        if (!*table) return 0;
        (*table)->capacity = cap;
    }
    struct mirror_exact *x = *table;
    if (x->sub != sub) {
        x->sub = sub;
        x->n = 0;
        x->incomplete = 0;
        x->ordered = 0;
        if (x->coarse) memset(x->coarse, 0, x->coarse_words * sizeof *x->coarse);
    }
    if (order != MIRROR_MAIN) { x->ordered |= (1u << order); return 1; }
    if (g_exact_guard) { exact_touch(table, size, lo, hi); return 1; }
    if (x->n > EXACT_RANGES) return 1;
    for (unsigned i = 0; i < x->n;) {
        const struct byte_range r = x->ranges[i];
        if (r.lo <= lo && hi <= r.hi) return 1;
        if (r.hi < lo || hi < r.lo) { i++; continue; }
        if (r.lo < lo) lo = r.lo;
        if (r.hi > hi) hi = r.hi;
        x->ranges[i] = x->ranges[--x->n];
    }
    if (x->n == EXACT_RANGES) { x->n++; return 1; }
    x->ranges[x->n++] = (struct byte_range){lo, hi};
    return 1;
}

static inline void mirror_track_order(struct mirror *m, uint64_t size, uint64_t lo, uint64_t hi,
                                      enum mirror_touch_order order) {
    if ((!g_exact_on && !g_xfer_buf_diag) || g_exact_unknown) return;
    const int side_table = g_xfer_buf_diag && !g_exact_prefix;
    if (side_table && g_exact_on && !mirror_touch_range(&m->legacy_exact, size, lo, hi, MIRROR_MAIN))
        g_exact_unknown = 1;
    if (!mirror_touch_range(&m->exact, size, lo, hi, order)) {
        if (side_table) { if (m->exact) m->exact->incomplete = 1; }
        else g_exact_unknown = 1;
    }
}

static inline void cut_main_touch(struct mirror *m, uint64_t size, uint64_t lo, uint64_t hi) {
    if (!mirror_touch_range(&m->cut_main, size, lo, hi, MIRROR_MAIN) && m->cut_main)
        m->cut_main->incomplete = 1;
}

static inline void mirror_touch(struct mirror *m, uint64_t size, uint64_t lo, uint64_t hi, enum mirror_touch_order order) {
    if (ind_history_on() && order == MIRROR_MAIN) {
        ind_touch(m, lo, hi, RP_SYNC_OTHER);
        if (rp_cut_origin_enabled()) cut_main_touch(m, size, lo, hi);
    }
    mirror_track_order(m, size, lo, hi, order);
}

static void mirror_unknown_address(void) {
    pthread_mutex_lock(&g_bmu);
    g_exact_unknown = 1;
    pthread_mutex_unlock(&g_bmu);
}

static struct write_copy_set write_copies(const struct gpu_write *write);

struct sync_span { uint64_t end; const struct gpu_write *inherit; int gpu_owned; };

// 证明前移和实际录制共用区间划分，均在 g_bmu 下读同一份在途登记。
static struct sync_span sync_next_span(const struct shadow *s, uint64_t a, uint64_t b) {
    uint64_t stop = b, skip_to = 0;
    const struct gpu_write *newest = NULL;
    for (int i = 0; i < s->ngw; i++) {
        const struct gpu_write *w = &s->gw[i];
        if (s->record_rot && w->sub == s->record_rot->from_sub) {
            const struct write_copy_set ranges = write_copies(w);
            for (unsigned j = 0; j < ranges.count; j++) {
                const struct write_copy_span span = ranges.spans[j];
                if (span.begin <= a && a < span.end) {
                    if (span.end > skip_to) skip_to = span.end;
                } else if (span.begin > a && span.begin < stop) {
                    stop = span.begin;
                }
            }
            continue;
        }
        const uint64_t end = w->off + w->len;
        if (w->off <= a && a < end) {
            if (end > skip_to) skip_to = end;
            if (s->version_atom && (!newest || w->sub > newest->sub)) newest = w;
        } else if (w->off > a && w->off < stop) {
            stop = w->off;
        }
    }
    if (newest) {
        const uint64_t end = newest->off + newest->len;
        return (struct sync_span){end < stop ? end : stop, newest, 1};
    }
    if (skip_to) return (struct sync_span){skip_to < b ? skip_to : b, NULL, 1};
    return (struct sync_span){stop, NULL, 0};
}

// GPU 待回写区间的最新字节在镜像里；客体源只用于其余区间。
static inline __attribute__((always_inline)) int sync_write(nvn_gpu_cmd xc, uint8_t *direct, struct shadow *s,
        struct mirror *m, uint64_t a, uint64_t b, int flush, struct sync_cpu_uploads *uploads) {
    while (a < b) {
        const struct sync_span span = sync_next_span(s, a, b);
        const uint64_t stop = span.end;
        if (span.gpu_owned) {
            if (span.inherit) {
                struct mirror *src = &s->m[span.inherit->mi];
                if (src != m) nvn_gpu_mirror_copy_span(xc, src->buf, m->buf, a, stop - a);
            }
            a = stop;
            continue;
        }
        const uint64_t begin = a;
        if (direct) {
            if (nvn_vk_load_dc_mirror_write_begin)
                nvn_vk_load_dc_mirror_write_begin(m->buf, a, stop - a, rp_sub_serial(), rp_seg_serial());
            memcpy(direct + a, s->mem + a, (size_t)(stop - a));
            if (flush && !nvn_gpu_mirror_flush(m->buf, a, stop - a)) return 0;
        }
        else {
            nvn_gpu_buf_write(xc, m->buf, a, s->mem + a, stop - a);
            if (uploads) {
                uploads->segments++;
                uploads->bytes += stop - a;
            }
        }
        enum mirror_touch_order order = MIRROR_MAIN;
        if ((g_exact_prefix || g_xfer_buf_diag) && !s->version_atom) {
            if (direct && !flush) order = MIRROR_HOST;
            else if (rp_xfer_cmd_is_pre && rp_xfer_cmd_is_pre(xc)) order = MIRROR_PRE;
        }
        // The conservative ordering ledger can group pre/host uploads with
        // main accesses. Attribute only transfers actually recorded on main.
        if (ind_history_on()) {
            const int on_main = xc && rp_xfer_cmd_is_pre && !rp_xfer_cmd_is_pre(xc);
            if (on_main) ind_touch(m, a, stop, RP_SYNC_OTHER);
            if (rp_cut_origin_enabled() && (on_main || s->version_atom || (direct && flush)))
                cut_main_touch(m, s->size, a, stop);
        }
        mirror_track_order(m, s->size, a, stop, order);
        a = stop;
        if (direct && nvn_vk_cold_mirror_host_write) nvn_vk_cold_mirror_host_write(m->buf, begin, stop - begin);
    }
    return 1;
}

static void write_copy_union(struct write_copy_set *set, const struct write_copy_set *other) {
    if (!other->count) set->count = 0;
    for (unsigned i = 0; i < other->count && set->count; i++) {
        struct write_copy_span span = other->spans[i];
        unsigned first = 0;
        while (first < set->count && set->spans[first].end < span.begin) first++;
        unsigned end = first;
        while (end < set->count && set->spans[end].begin <= span.end) {
            if (set->spans[end].begin < span.begin) span.begin = set->spans[end].begin;
            if (set->spans[end].end > span.end) span.end = set->spans[end].end;
            end++;
        }
        if (first == end && set->count == RP_GPU_WRITE_COPY_MAX) {
            set->count = 0;
            break;
        }
        memmove(set->spans + first + 1, set->spans + end, (set->count - end) * sizeof span);
        set->spans[first] = span;
        set->count = set->count - (end - first) + 1;
    }
}

static struct write_copy_set write_copies(const struct gpu_write *write) {
    if (write->copies.count) return write->copies;
    return (struct write_copy_set){1, {{write->off, write->off + write->copy_len}}};
}

static int record_rot_copies_match(const struct gpu_write *w, const struct write_copy_set *exact) {
    const struct write_copy_set landed = write_copies(w);
    if (exact->count != landed.count) return 0;
    for (unsigned i = 0; i < exact->count; i++)
        if (exact->spans[i].begin != landed.spans[i].begin || exact->spans[i].end != landed.spans[i].end)
            return 0;
    return 1;
}

static int record_rot_decline(unsigned reason) {
    g_land_rot.reject[reason]++;
    return 0;
}

static int record_rot_range_decline(enum rot_range_reason reason) {
    g_land_rot.range[reason]++;
    return 0;
}

static int record_rot_other_decline(enum rot_other_reason reason) {
    g_land_rot.other[reason]++;
    return record_rot_decline(ROT_OTHER);
}

static unsigned record_rot_writer_pair(unsigned origin, unsigned stage) {
    return origin * RP_LAND_STAGES + stage;
}

static void record_rot_note_writer(const struct gpu_write *w) {
    struct land_rot_reject_diag *diag = &g_land_rot_reject;
    diag->writers[record_rot_writer_pair(w->origin, w->stage)]++;
    if (w->origin != RP_LAND_MIXED) return;
    const uint64_t mask = w->provenance;
    for (uint64_t bits = mask; bits; bits &= bits - 1)
        diag->mixed_members[__builtin_ctzll(bits)]++;
    for (unsigned i = 0; i < ROT_MIXED_MASKS; i++) {
        if (diag->mixed[i].count && diag->mixed[i].mask != mask) continue;
        diag->mixed[i].mask = mask;
        diag->mixed[i].count++;
        return;
    }
    diag->mixed_unlisted++;
}

// Apply the same exact sorted union to the proof and to its wider comparison.
// A full set can still absorb a touching or overlapping insertion.
static int record_rot_insert(struct write_copy_span *spans, unsigned *count, unsigned cap,
                             struct write_copy_span span) {
    unsigned first = 0;
    while (first < *count && spans[first].end < span.begin) first++;
    unsigned end = first;
    while (end < *count && spans[end].begin <= span.end) {
        if (spans[end].begin < span.begin) span.begin = spans[end].begin;
        if (spans[end].end > span.end) span.end = spans[end].end;
        end++;
    }
    if (first == end && *count == cap) return 0;
    memmove(spans + first + 1, spans + end, (*count - end) * sizeof span);
    spans[first] = span;
    *count = *count - (end - first) + 1;
    return 1;
}

static void record_rot_ready_add(struct mirror *m, uint64_t mapping, uint64_t first, uint64_t end) {
    const int diag = g_rot_ready_diag;
    if (!m->rot_ready) {
        m->rot_ready = calloc(1, sizeof *m->rot_ready);
        if (!m->rot_ready) {
            if (diag) m->rot_ready_missing = READY_ALLOC_FAILED;
            return;
        }
        if (diag && g_rot_ready_compare_live < ROT_READY_COMPARE_MIRRORS) {
            m->rot_ready->compare = calloc(1, sizeof *m->rot_ready->compare);
            if (m->rot_ready->compare) ++g_rot_ready_compare_live;
        }
    }
    struct land_rot_ready *ready = m->rot_ready;
    if (ready->mapping != mapping) {
        record_rot_ready_reset(m, READY_MAPPING_RESET);
        ready->mapping = mapping;
    }
    const struct write_copy_span span = {first, end};
    const int inserted = record_rot_insert(ready->spans.spans, &ready->spans.count, RP_GPU_WRITE_COPY_MAX, span);
    if (!inserted) ready->spans = (struct write_copy_set){1, {span}};
    if (diag) {
        g_land_rot_ready.merge_overflow += !inserted;
        struct land_rot_ready_compare *compare = ready->compare;
        if (compare && !compare->overflow)
            compare->overflow = !record_rot_insert(compare->spans, &compare->count, ROT_READY_COMPARE_MAX, span);
        record_rot_ready_peak(ready);
    }
}

// The regular uploader proves initialized RO pages as it clears stale bits.
// Consume only intervening write events, including unprotect before a write.
// A gap or a reserved but not yet published event leaves the source unproven.
static int record_rot_log_current(const struct shadow *s, const struct mirror *m) {
    uint64_t ident, head;
    return nvn_dirty_log_open(s->span, &ident, &head) && ident == m->log_id && head == m->log_cur;
}

static int record_rot_covers(const struct shadow *s, const struct land_record_rot *plan, size_t page, int pad,
                             const struct write_copy_span *spans, unsigned count) {
    unsigned j = 0;
    for (unsigned i = 0; i < plan->nspans; i++) {
        const nvn_gpu_mirror_range span = plan->spans[i];
        uint64_t lo = span.off, end = lo + span.bytes;
        if (pad) {
            // Boundary ownership was checked before rounding out the proof
            // (the Vulkan copy still uses the exact byte range).
            lo -= ((uintptr_t)s->mem + lo) & (page - 1);
            end += (-(uintptr_t)(s->mem + end)) & (page - 1);
        }
        while (j < count && spans[j].end <= lo) j++;
        if (j == count || lo < spans[j].begin || end > spans[j].end) return 0;
    }
    return 1;
}

static int record_rot_range_covers(const struct shadow *s, const struct land_record_rot *plan, size_t page, int pad,
                                   const struct write_copy_set *old, const struct land_rot_range_proof *proof) {
    unsigned a = 0, b = 0;
    for (unsigned i = 0; i < plan->nspans; i++) {
        uint64_t lo = plan->spans[i].off, end = lo + plan->spans[i].bytes;
        if (pad) {
            lo -= ((uintptr_t)s->mem + lo) & (page - 1);
            end += (-(uintptr_t)(s->mem + end)) & (page - 1);
        }
        while (lo < end) {
            while (old && a < old->count && old->spans[a].end <= lo) a++;
            while (b < proof->count && proof->spans[b].end <= lo) b++;
            uint64_t next = lo;
            if (old && a < old->count && old->spans[a].begin <= lo) next = old->spans[a].end;
            if (b < proof->count && proof->spans[b].begin <= lo && proof->spans[b].end > next)
                next = proof->spans[b].end;
            if (next == lo) return 0;
            lo = next;
        }
    }
    return 1;
}

static void record_rot_no_ready_note(const struct mirror *m, const struct land_record_rot *plan) {
    if (!g_rot_ready_diag) return;
    g_land_rot_ready.no_ready[m->rot_ready_missing]++;
    if (m->rot_ready_missing == READY_LOG_DIRTY)
        g_land_rot_ready.dirty_no_ready[m->rot_ready_dirty_source]++;
    // The production early return has not consumed the dirty log.
    // A nonempty comparison here is not proof of current coverage.
    const struct land_rot_ready_compare *compare = m->rot_ready ? m->rot_ready->compare : NULL;
    if (compare && compare->count && !compare->overflow && m->rot_ready->mapping == plan->mapping_epoch)
        g_land_rot_ready.no_ready_wider_unchecked++;
}

static enum rot_proof_stage record_rot_proof_stage(const struct land_rot_range_proof *proof,
                                                   const struct land_record_rot *plan) {
    if (!proof) return ROT_PROOF_NO_TABLE;
    if (proof->overflow) return ROT_PROOF_OVERFLOW;
    if (!proof->count) return ROT_PROOF_EMPTY;
    if (proof->sub != plan->from_sub) return ROT_PROOF_SUB;
    if (proof->mapping != plan->mapping_epoch) return ROT_PROOF_MAPPING;
    if (proof->backing != plan->pool_epoch) return ROT_PROOF_BACKING;
    if (proof->alias != plan->alias_epoch) return ROT_PROOF_ALIAS;
    if (g_rot_accepted[plan->from_sub % ROT_ACCEPTED_CAP].bad_segment_sub == plan->from_sub) return ROT_PROOF_FENCE;
    if (nvn_gpu_fence_failed) {
        const uint64_t failed = nvn_gpu_fence_failed();
        if (failed && failed <= plan->fence) return ROT_PROOF_FENCE;
    }
    return ROT_PROOF_LIVE;
}

static uint64_t record_rot_proof_overlap(const struct land_record_rot *plan, const struct land_rot_range_proof *proof) {
    uint64_t overlap = 0;
    unsigned j = 0;
    for (unsigned i = 0; i < plan->nspans; i++) {
        const uint64_t lo = plan->spans[i].off, hi = lo + plan->spans[i].bytes;
        g_land_rot_range.raw_required_bytes += hi - lo;
        while (j < proof->count && proof->spans[j].end <= lo) j++;
        for (unsigned k = j; k < proof->count && proof->spans[k].begin < hi; k++) {
            const uint64_t a = proof->spans[k].begin > lo ? proof->spans[k].begin : lo;
            const uint64_t b = proof->spans[k].end < hi ? proof->spans[k].end : hi;
            overlap += b - a;
        }
    }
    g_land_rot_range.raw_new_overlap_bytes += overlap;
    return overlap;
}

static enum rot_range_reason record_rot_fresh(struct shadow *s, struct mirror *m, const struct land_record_rot *plan,
                                              size_t page, int has_edges, int *uses_range) {
    if (!s->rot_tracked || m->path != MP_LOG) return ROT_RANGE_FRESH_UNTRACKED;
    const int diag = g_rot_ready_diag;
    const struct land_rot_ready *ready = m->rot_ready;
    if (diag && ready) record_rot_ready_peak(ready);
    const int had_ready = ready && ready->spans.count;
    if (had_ready && ready->mapping != plan->mapping_epoch) {
        if (diag) g_land_rot_range.rejects[ROT_PROOF_MAPPING]++;
        return ROT_RANGE_EPOCH;
    }
    enum rot_proof_stage stage = record_rot_proof_stage(m->rot_range, plan);
    const struct land_rot_range_proof *proof = stage == ROT_PROOF_LIVE ? m->rot_range : NULL;
    if (!had_ready && !(g_rot_range_proof && proof)) {
        record_rot_no_ready_note(m, plan);
        if (diag) g_land_rot_range.rejects[proof ? ROT_PROOF_UNCHECKED : stage]++;
        return ROT_RANGE_FRESH_NO_READY;
    }

    struct log_fill f = {s, m, 0};
    if (!mirror_log_read(&f)) {
        record_rot_ready_log_reset(m);
        if (diag) g_land_rot_range.rejects[ROT_PROOF_LOG_GAP]++;
        return ROT_RANGE_FRESH_GAP;
    }
    rp_perf_add(RP_PERF_BUF_LOG_EV, f.n);
    if (!record_rot_log_current(s, m)) {
        if (diag) g_land_rot_range.rejects[ROT_PROOF_LOG_GAP]++;
        return ROT_RANGE_FRESH_GAP;
    }
    const struct write_copy_set *old = had_ready ? &ready->spans : NULL;
    if (old && record_rot_covers(s, plan, page, has_edges, old->spans, old->count)) return ROT_RANGE_OK;
    if (proof && !proof->overflow && proof->count &&
        record_rot_range_covers(s, plan, page, has_edges, old, proof)) {
        g_land_rot_range.would_cover++;
        if (g_rot_range_proof) {
            *uses_range = 1;
            g_land_rot_range.selected++;
            return ROT_RANGE_OK;
        }
    } else if (diag) {
        if (proof) {
            if (proof->overflow) stage = ROT_PROOF_OVERFLOW;
            else if (!proof->count) stage = ROT_PROOF_LOG_TRIM;
            else {
                const uint64_t overlap = record_rot_proof_overlap(plan, proof);
                if (has_edges && record_rot_range_covers(s, plan, page, 0, old, proof))
                    stage = ROT_PROOF_EDGE_PAD;
                else stage = overlap ? ROT_PROOF_RAW_PARTIAL : ROT_PROOF_RAW_NONE;
            }
        }
        g_land_rot_range.rejects[stage]++;
    }
    if (!had_ready) {
        record_rot_no_ready_note(m, plan);
        return ROT_RANGE_FRESH_NO_READY;
    }
    if (diag) {
        if (!ready->spans.count) {
            g_land_rot_ready.log_emptied++;
            g_land_rot_ready.dirty_emptied[m->rot_ready_dirty_source]++;
        } else if (has_edges && record_rot_covers(s, plan, page, 0, ready->spans.spans, ready->spans.count))
            g_land_rot_ready.edge_pad_uncovered++;
        else g_land_rot_ready.orig_uncovered++;
        const struct land_rot_ready_compare *compare = ready->compare;
        if (!compare || compare->overflow) g_land_rot_ready.wider_unavailable++;
        else if (record_rot_covers(s, plan, page, has_edges, compare->spans, compare->count))
            g_land_rot_ready.wider_covers++;
        else g_land_rot_ready.wider_misses++;
    }
    return ROT_RANGE_FRESH_UNCOVERED;
}

// Sort bounded source spans once, then merge the copy union without losing
// the individual write IDs needed to retire pending ranges on completion.
static unsigned record_rot_merge_spans(struct land_record_rot *plan, struct land_rot_span *raw,
                                       unsigned count_raw, unsigned limit, uint64_t *total) {
    for (unsigned i = 1; i < count_raw; i++) {
        const struct land_rot_span item = raw[i];
        unsigned j = i;
        while (j && raw[j - 1].bytes.begin > item.bytes.begin) {
            raw[j] = raw[j - 1];
            j--;
        }
        raw[j] = item;
    }
    for (unsigned i = 0; i < count_raw; i++) {
        const uint64_t off = raw[i].bytes.begin, bytes = raw[i].bytes.end - off;
        if (plan->nspans) {
            nvn_gpu_mirror_range *last = &plan->spans[plan->nspans - 1];
            const uint64_t end = last->off + last->bytes;
            if (off <= end) {
                if (off + bytes > end) {
                    last->bytes = off + bytes - last->off;
                    *total += off + bytes - end;
                }
                continue;
            }
        }
        const unsigned count = plan->nspans + 1;
        if (count > limit) return count;
        plan->spans[plan->nspans++] = (nvn_gpu_mirror_range){off, bytes};
        *total += bytes;
    }
    return plan->nspans;
}

struct record_rot_edges { uint64_t off[ROT_EDGE_MAX]; unsigned count; };

static int record_rot_edge_pages(const struct shadow *s, const struct land_record_rot *plan, size_t page,
                                 struct record_rot_edges *edges) {
    for (unsigned i = 0; i < plan->nspans; i++) {
        const nvn_gpu_mirror_range span = plan->spans[i];
        const uint64_t ends[] = {span.off, span.off + span.bytes};
        for (unsigned j = 0; j < 2; j++) {
            const uint64_t remainder = ((uintptr_t)s->mem + ends[j]) & (page - 1);
            if (!remainder) continue;
            if (ends[j] < remainder) return 0;
            const uint64_t off = ends[j] - remainder;
            if (page > s->size - off) return 0;
            if (!edges->count || edges->off[edges->count - 1] != off) edges->off[edges->count++] = off;
        }
    }
    return 1;
}

// Only simulate the accepted producer generation and the copy shape. Keep
// dirty-log cursors, mirror/guest bytes, plans and GPU recording untouched.
static enum rot_cap_shape record_rot_cap_shape(const struct shadow *s, const struct gpu_write *first,
                                               size_t page, int subpages) {
    for (int i = 0; i < s->ngw; i++) {
        const struct gpu_write *w = &s->gw[i];
        if (w->mi != first->mi || w->sub != first->sub || w->fence != first->fence || w->landing)
            return ROT_CAP_OTHER_GEN;
    }
    struct land_rot_span raw[ROT_PENDING_SPAN_MAX];
    unsigned nraw = 0;
    for (int i = 0; i < s->ngw; i++) {
        const struct write_copy_set writes = write_copies(&s->gw[i]);
        for (unsigned j = 0; j < writes.count; j++) {
            const struct write_copy_span span = writes.spans[j];
            if (span.begin >= span.end || span.end > s->size) return ROT_CAP_BAD_SPAN;
            const uint64_t len = span.end - span.begin;
            if ((span.begin | len) & 3) return ROT_CAP_BAD_SPAN;
            if (!subpages && (((uintptr_t)(s->mem + span.begin) | len) & (page - 1)))
                return ROT_CAP_BAD_SPAN;
            raw[nraw++] = (struct land_rot_span){.bytes = span};
        }
    }
    struct land_record_rot shape = {0};
    uint64_t total = 0;
    if (record_rot_merge_spans(&shape, raw, nraw, ROT_DEFAULT_MAX, &total) > ROT_DEFAULT_MAX)
        return ROT_CAP_SPANS_OVER;
    struct record_rot_edges edges = {0};
    return record_rot_edge_pages(s, &shape, page, &edges) ? ROT_CAP_EDGE_IN : ROT_CAP_EDGE_OUT;
}

static void record_rot_note_cap(const struct shadow *s, const struct gpu_write *first, size_t page, int subpages) {
    const unsigned count = (unsigned)s->ngw;
    const unsigned bucket = count > NVN_GPU_MIRROR_INHERIT_MAX ? NVN_GPU_MIRROR_INHERIT_MAX + 1 : count;
    g_land_rot_reject.cap_writes[bucket - ROT_DEFAULT_MAX - 1]++;
    if (count <= NVN_GPU_MIRROR_INHERIT_MAX)
        g_land_rot_reject.cap_shape[record_rot_cap_shape(s, first, page, subpages)]++;
}

static int record_rot_capture_edges(const struct shadow *s, const struct record_rot_edges *edges,
                                    size_t page, uint8_t *captured) {
    for (unsigned i = 0; i < edges->count; i++) {
        const uint8_t *guest = s->mem + edges->off[i];
        if (!nvn_dirty_page_armed(s->span, guest)) return 0;
        // The old GPU writer still owns its mirror, and cannot start the
        // guest writeback under g_bmu. Only CPU-owned gaps are uploaded.
        memcpy(captured + i * page, guest, page);
        if (!nvn_dirty_page_armed(s->span, guest)) return 0;
    }
    return 1;
}

static uint64_t record_rot_seed_edges(nvn_gpu_cmd pre, struct mirror *dst, const struct shadow *s,
                                      const struct land_record_rot *plan, const struct record_rot_edges *edges,
                                      size_t page, const uint8_t *captured, uint64_t sub) {
    uint64_t uploaded = 0;
    for (unsigned i = 0; i < edges->count; i++) {
        const uint64_t off = edges->off[i], end = off + page;
        const uint8_t *data = captured + i * page;
        uint64_t cursor = off;
        for (unsigned j = 0; j < plan->nspans && cursor < end; j++) {
            const nvn_gpu_mirror_range span = plan->spans[j];
            if (span.off >= end) break;
            if (span.off + span.bytes <= cursor) continue;
            if (span.off > cursor) {
                nvn_gpu_buf_write(pre, dst->buf, cursor, data + (cursor - off), span.off - cursor);
                uploaded += span.off - cursor;
            }
            cursor = span.off + span.bytes;
        }
        if (cursor < end) {
            nvn_gpu_buf_write(pre, dst->buf, cursor, data + (cursor - off), end - cursor);
            uploaded += end - cursor;
        }
        const uint64_t k = ((uintptr_t)(s->mem + off) - s->page0) / page;
        dst->synced[k] = plan->stamp ? plan->stamp : 1;
        dst->sub[k] = sub;
        if (dst->path == MP_LOG) stale_clear(dst, k);
    }
    if (uploaded) nvn_gpu_barrier(pre, NVN_BARRIER_ORDER_INDIRECT_DATA_BIT | NVN_BARRIER_INVALIDATE_SHADER_BIT);
    return uploaded;
}

static void mirror_note_read(struct mirror *m, uint64_t lo, uint64_t hi);

// All outstanding producer writes in the pool must use the same accepted
// command submission and physical buffer. The destination is fixed before
// any binding of this pool can escape into the successor's command buffer.
static int record_rot_try(struct shadow *s, const struct gpu_write *first, uint64_t sub) {
    if (s->inherit_sub == sub) return 1;
    if (s->inherit_sub) return record_rot_decline(ROT_TWO_SLOT_BUSY);
    if (s->m[0].use_sub == sub || s->m[1].use_sub == sub)
        return record_rot_decline(ROT_ALREADY_BOUND);
    if (!rp_xfer_cmd_pre_only || !nvn_gpu_mirror_inherit_record || !nvn_gpu_mirror_state ||
        !rp_pool_land_flags || !rp_platform_land_defer_install)
        return record_rot_other_decline(ROT_OTHER_PROVIDER);
    if (s->land_read_failed) return record_rot_other_decline(ROT_OTHER_PRIOR_FAIL);
    const uint64_t epoch = unique_backing_epoch(s);
    if (!epoch) return record_rot_decline(ROT_MULTI_BACKING);
    const int from = first->mi, to = from ^ 1;
    struct mirror *src = &s->m[from], *dst = &s->m[to];
    mirror_deferred_reap(src, NVN_DEFER_MATERIALIZE_COUNT);
    mirror_deferred_reap(dst, NVN_DEFER_MATERIALIZE_COUNT);
    if (src->deferred || dst->deferred || !rp_fence_done(dst->use_fence))
        return record_rot_decline(ROT_TWO_SLOT_BUSY);
    if (first->landing) return record_rot_other_decline(ROT_OTHER_LANDING);
    if (src->use_sub != first->sub || src->use_fence != first->fence)
        return record_rot_other_decline(ROT_OTHER_SOURCE_STAMP);
    if (nvn_gpu_mirror_state(src->buf) != NVN_GPU_MIRROR_COHERENT)
        return record_rot_other_decline(ROT_OTHER_NONCOHERENT);

    const size_t page = nvn_dirty_page_size();
    const int flags = land_flags();
    const int subpages = (flags & LAND_DEFER_RECORD_SUBPAGE) != 0;
    const int reject_diag = flags & LAND_DEFER_RECORD_REJECT_DIAG;
    const int wide = flags & LAND_DEFER_RECORD_CAP32;
    const unsigned limit = wide ? NVN_GPU_MIRROR_INHERIT_MAX : ROT_DEFAULT_MAX;
    const uint64_t copy_cs = (UINT64_C(1) << record_rot_writer_pair(RP_LAND_COPY, 0)) |
                             (UINT64_C(1) << record_rot_writer_pair(RP_LAND_SSBO, NVN_GPU_SH_CS + 1));
    struct land_record_rot plan = {
        .from_sub = first->sub, .fence = first->fence, .pool_epoch = epoch,
        .mapping_epoch = nvn_dirty_mapping_generation(), .alias_epoch = alias_epoch, .stamp = nvn_dirty_now(),
    };
    struct land_rot_span raw[ROT_PENDING_SPAN_MAX];
    unsigned writes_seen = 0, nraw = 0, pending_count = 0;
    int has_mixed_copy = 0;
    for (int i = 0; i < s->ngw; i++) {
        const struct gpu_write *w = &s->gw[i];
        if (w->mi != from || w->sub != plan.from_sub || w->fence != plan.fence || w->landing)
            return record_rot_decline(ROT_TWO_SLOT_BUSY);
        if (w->origin != RP_LAND_SSBO) {
            const int mixed_copy = (flags & LAND_DEFER_RECORD_MIXED_COPY) &&
                                   w->origin == RP_LAND_MIXED && w->provenance == copy_cs;
            if (!mixed_copy || !w->rot_span_exact) {
                if (mixed_copy) g_land_rot.mixed_copy_unproved++;
                if (reject_diag) record_rot_note_writer(w);
                return record_rot_other_decline(ROT_OTHER_WRITER_ORIGIN);
            }
            has_mixed_copy = 1;
        } else if (w->stage != NVN_GPU_SH_CS + 1) {
            return record_rot_other_decline(ROT_OTHER_WRITER_STAGE);
        }
        if (land_pool_class(rp_pool_land_flags(s->mem, w->off, w->len)) != LAND_POOL_UNCACHED)
            return record_rot_other_decline(ROT_OTHER_POOL_CLASS);
        const struct write_copy_set writes = write_copies(w);
        for (unsigned j = 0; j < writes.count; j++) {
            const struct write_copy_span span = writes.spans[j];
            if (span.begin >= span.end || span.end > s->size) return record_rot_range_decline(ROT_RANGE_INVALID_SPAN);
            const uint64_t len = span.end - span.begin;
            const uintptr_t begin = (uintptr_t)(s->mem + span.begin);
            const uintptr_t end = begin + len;
            const uint64_t head = (-begin) & (page - 1);
            const uint64_t tail = end & (page - 1);
            const int unaligned_4b = ((span.begin | len) & 3) != 0;
            if (head || tail || unaligned_4b) {
                // A checked span can have both edges. The byte counters still
                // partition its exact length into full pages and remainder.
                const uint64_t inner = len > head ? (len - head) & ~(page - 1) : 0;
                g_land_rot.unaligned_head += head != 0;
                g_land_rot.unaligned_tail += tail != 0;
                g_land_rot.unaligned_4b += unaligned_4b;
                g_land_rot.unaligned_inner_bytes += inner;
                g_land_rot.unaligned_edge_bytes += len - inner;
                if (!subpages || unaligned_4b) return record_rot_range_decline(ROT_RANGE_UNALIGNED);
            }
            if (!j) {
                writes_seen++;
                if (writes_seen > g_land_rot.max_pending_writes) g_land_rot.max_pending_writes = writes_seen;
                if (writes_seen > limit) {
                    if (reject_diag && !wide) record_rot_note_cap(s, first, page, subpages);
                    return record_rot_range_decline(wide ? ROT_RANGE_PENDING_WIDE : ROT_RANGE_PENDING);
                }
            }
            // A mixed writer keeps its eager landing. Only the original CS
            // path can suppress synchronization for an entire pending page.
            const uint64_t first_page = (begin - s->page0) / page + (head != 0);
            const uint64_t end_page = (end - s->page0) / page;
            const uint64_t id = w->origin == RP_LAND_SSBO && first_page < end_page ? w->id : 0;
            raw[nraw++] = (struct land_rot_span){span, id};
            pending_count += id != 0;
        }
    }
    uint64_t total = 0;
    const unsigned spans = record_rot_merge_spans(&plan, raw, nraw, limit, &total);
    if (spans > g_land_rot.max_spans) g_land_rot.max_spans = spans;
    if (spans > limit) return record_rot_range_decline(wide ? ROT_RANGE_SPANS_WIDE : ROT_RANGE_SPANS);
    struct record_rot_edges edges = {0};
    if (subpages && !record_rot_edge_pages(s, &plan, page, &edges))
        return record_rot_range_decline(ROT_RANGE_EDGE_PROOF);
    if (edges.count && (page > SIZE_MAX / edges.count || (wide && page > ROT_EDGE_CAPTURE_BUDGET / edges.count)))
        return record_rot_other_decline(ROT_OTHER_BUDGET_ALLOC_BACKEND);
    int uses_range = 0;
    const enum rot_range_reason stale = record_rot_fresh(s, src, &plan, page, edges.count != 0, &uses_range);
    if (stale != ROT_RANGE_OK) return record_rot_range_decline(stale);
    if (plan.mapping_epoch != nvn_dirty_mapping_generation() || unique_backing_epoch(s) != plan.pool_epoch) {
        if (uses_range) g_land_rot_range.post[ROT_POST_EPOCH]++;
        return record_rot_range_decline(ROT_RANGE_EPOCH);
    }
    if (!dst->buf) {
        if (s->size > ROT_MIRROR_BUDGET - g_rot_extra_bytes || !mirror_make(s, to)) {
            if (uses_range) g_land_rot_range.post[ROT_POST_MIRROR]++;
            return record_rot_other_decline(ROT_OTHER_BUDGET_ALLOC_BACKEND);
        }
        s->record_rot_extra += s->size;
        g_rot_extra_bytes += s->size;
    }
    uint8_t *captured = NULL;
    if (edges.count) {
        if (dst->path != MP_LOG) {
            if (uses_range) g_land_rot_range.post[ROT_POST_EDGE_PATH]++;
            return record_rot_range_decline(ROT_RANGE_EDGE_PROOF);
        }
        captured = malloc(edges.count * page);
        if (!captured) {
            if (uses_range) g_land_rot_range.post[ROT_POST_EDGE_ALLOC]++;
            return record_rot_other_decline(ROT_OTHER_BUDGET_ALLOC_BACKEND);
        }
        if (!record_rot_capture_edges(s, &edges, page, captured)) {
            if (uses_range) g_land_rot_range.post[ROT_POST_EDGE_CAPTURE]++;
            free(captured);
            return record_rot_range_decline(ROT_RANGE_EDGE_PROOF);
        }
    }
    struct land_record_rot *shape = malloc(sizeof *shape + pending_count * sizeof shape->pending[0]);
    if (!shape) {
        if (uses_range) g_land_rot_range.post[ROT_POST_PLAN_ALLOC]++;
        free(captured);
        return record_rot_other_decline(ROT_OTHER_BUDGET_ALLOC_BACKEND);
    }
    nvn_gpu_cmd pre = rp_xfer_cmd_pre_only();
    if (!pre) {
        if (uses_range) g_land_rot_range.post[ROT_POST_PRE]++;
        free(captured);
        free(shape);
        return record_rot_decline(ROT_PRE_UNAVAILABLE);
    }
    if (captured || uses_range) {
        enum rot_range_reason invalid = ROT_RANGE_OK;
        if (plan.mapping_epoch != nvn_dirty_mapping_generation() ||
            unique_backing_epoch(s) != plan.pool_epoch) invalid = ROT_RANGE_EPOCH;
        else if (!record_rot_log_current(s, src)) invalid = ROT_RANGE_FRESH_GAP;
        if (invalid != ROT_RANGE_OK) {
            if (uses_range) g_land_rot_range.post[invalid == ROT_RANGE_EPOCH ? ROT_POST_EPOCH : ROT_POST_FINAL_LOG]++;
            free(captured);
            free(shape);
            return record_rot_range_decline(invalid);
        }
    }
    if (!nvn_gpu_mirror_ordered_land(dst->buf) ||
        !nvn_gpu_mirror_inherit_record(pre, src->buf, dst->buf, plan.spans, plan.nspans)) {
        if (uses_range) g_land_rot_range.post[ROT_POST_BACKEND]++;
        free(captured);
        free(shape);
        return record_rot_other_decline(ROT_OTHER_BUDGET_ALLOC_BACKEND);
    }
    *shape = plan;
    for (unsigned i = 0; i < nraw; i++) {
        if (!raw[i].pending_id) continue;
        const uint64_t lo = (uintptr_t)(s->mem + raw[i].bytes.begin) - s->page0;
        const uint64_t hi = (uintptr_t)(s->mem + raw[i].bytes.end) - s->page0;
        shape->pending[shape->npending++] =
            (struct land_rot_pending){lo / page + (lo % page != 0), hi / page, raw[i].pending_id};
    }
    s->record_rot = shape;
    s->inherit_sub = s->defer_sub = sub;
    s->inherit_mi = s->defer_mi = to;
    mirror_mark_use(src, sub);
    mirror_mark_use(dst, sub);
    for (unsigned j = 0; j < plan.nspans; j++) {
        const nvn_gpu_mirror_range span = plan.spans[j];
        const uint64_t off = (uintptr_t)(s->mem + span.off) - s->page0;
        const uint64_t first_page = off / page, last_page = (off + span.bytes - 1) / page;
        memset(dst->synced + first_page, 0, (last_page - first_page + 1) * sizeof *dst->synced);
        record_rot_ready_dirty(dst, span.off, span.off + span.bytes, READY_REPLAY_DIRTY);
        // The earlier transfer belongs to this command. If CPU bytes later
        // have to be uploaded here, order them on the GPU after inheritance.
        mirror_note_read(dst, first_page, last_page);
        if (dst->path == MP_LOG) stale_set(dst, first_page, last_page);
    }
    if (captured) {
        g_land_rot.complement_bytes += record_rot_seed_edges(pre, dst, s, &plan, &edges, page, captured, sub);
        g_land_rot.subpage_admit++;
        free(captured);
    }
    dst->seen_ok = 0;
    rp_gpu_wr_gen++;
    g_land_rot.admit++;
    g_land_rot_range.accepted += uses_range;
    g_land_rot.mixed_copy_admit += has_mixed_copy;
    g_land_rot.gpu_bytes += total;
    return 1;
}

static int record_rot_write_intersects(const struct gpu_write *write, uint64_t off, uint64_t end) {
    const struct write_copy_set copies = write_copies(write);
    for (unsigned i = 0; i < copies.count; i++)
        if (copies.spans[i].begin < end && off < copies.spans[i].end) return 1;
    return 0;
}

// Both normal and batched resolution come here before returning a physical
// handle. Write registration can also be the first event for the canonical pool.
static __attribute__((noinline)) void record_rot_first_touch(struct shadow *s, uint64_t off, uint64_t len,
                                                             enum rp_buf_first_origin origin) {
    const uint64_t sub = rp_sub_serial();
    if (s->rot_first_sub == sub || !g_hold || !pthread_equal(g_hold_tid, pthread_self())) return;
    s->rot_first_sub = sub;
    const struct gpu_write *first = NULL;
    int overlap = 0;
    for (int i = 0; i < s->ngw; i++) {
        const struct gpu_write *w = &s->gw[i];
        if (!w->fence || w->sub >= sub) continue;
        const unsigned index = w->sub % ROT_ACCEPTED_CAP;
        if (g_rot_accepted[index].sub != w->sub || g_rot_accepted[index].fence != w->fence) continue;
        if (!first) first = w;
        if (!overlap) overlap = record_rot_write_intersects(w, off, off + len);
    }
    if (!first) return;
    g_land_rot.cross_submit++;
    g_land_rot.first[origin][overlap]++;
    // Even a disjoint first binding fixes this pool's physical handle. Seed
    // only proved F1 bytes and account for the actual transfer bytes.
    record_rot_try(s, first, sub);
}

static void record_rot_self_overlap(struct shadow *s, const struct gpu_write *w, uint64_t sub,
                                    uint64_t off, uint64_t end) {
    if (s->rot_self_sub != sub && w->sub == sub && record_rot_write_intersects(w, off, end)) {
        s->rot_self_sub = sub;
        g_land_rot.same_submit_overlap++;
    }
}

// A later producer may replace only part of the old span. Dropping the whole
// candidate makes the remainder fall back to the already published guest bytes.
static void land_version_forget(struct shadow *s, uint64_t begin, uint64_t end) {
    if (!s->versions) return;
    for (unsigned i = 0; i < LAND_VERSION_MAX; i++) {
        struct land_version *v = &s->versions->span[i];
        if (v->fence && v->begin < end && begin < v->end) v->fence = 0;
    }
}
static void land_version_publish(struct shadow *s, const struct write_copy_set *copies,
                                 uint64_t fence, uint64_t id, unsigned mi) {
    if (!fence) return;
    if (!s->versions) s->versions = calloc(1, sizeof *s->versions);
    if (!s->versions) return;
    for (unsigned i = 0; i < copies->count; i++) {
        const struct write_copy_span span = copies->spans[i];
        int superseded = 0;
        for (int j = 0; j < s->ngw; j++) {
            const struct gpu_write *w = &s->gw[j];
            if (w->id > id && w->off < span.end && span.begin < w->off + w->len) { superseded = 1; break; }
        }
        if (superseded) continue;
        land_version_forget(s, span.begin, span.end);
        struct land_versions *v = s->versions;
        v->span[v->next] = (struct land_version){span.begin, span.end, fence, (uint8_t)mi};
        v->next = (v->next + 1) % LAND_VERSION_MAX;
    }
}

// GPU 往池里写（计算着色器写存储缓冲）。提交线程登记这一段，返回登记号；段完成时 rp_buf_gpu_write_land 把结果拷回游戏内存、撤掉登记。
// pool_key：这段所在池的起点（落地时凭它找镜像：池已经销毁就什么都不做）。0 = 地址不在登记过的池里。
// 同段合并（开关 nvk_land_merge，缺省开）：本次提交里已经登记过、同一份镜像、还没开始落地、区间与这一段相交或首尾相接的那一条，
// 直接扩成并集，不另起一条（merged 非空时才合并；返回已有那条的登记号，*merged 置 1，调用方不要再把它记进本次提交的落地表）。
// 保护区只并相交 / 首尾相接的登记；这一区间决定镜像选择和阻止上传的范围，直到所有拷贝完成。
// 已证明的回写前缀独立求并集：复制包络会把两个前缀间未写过的镜像字节盖回客体。未知范围或超容量时保留原包络算法。
uint64_t rp_buf_gpu_write_note_tagged(uint64_t addr, uint64_t len, uint64_t copy_len, uint64_t *pool_key,
                                    int *merged, enum rp_land_origin origin, unsigned stage) {
    static uint64_t next_id;
    const uint8_t *mem; uint64_t size;
    if (merged) *merged = 0;
    if (!copy_len || copy_len > len) return 0;
    addr = buf_address(addr, len);
    if (!rp_pool_find(addr, len, &mem, &size)) { mirror_unknown_address(); return 0; }
    if (g_gw_merge_on < 0 || !(++g_gw_merge_k & 255)) {   // 开关：每 256 次登记重读一次
        g_gw_merge_on = nvn_plat_flag("nvk_land_merge", 1) != 0;
        g_gw_disjoint_copy_on = nvn_plat_flag("nvk_land_disjoint_copy", 1) != 0;
    }
    const int merge_on = g_gw_merge_on;
    pthread_mutex_lock(&g_bmu);
    land_flags_init_locked();
    const int flags = land_flags();
    const int audit = flags & LAND_ACCOUNT;
    const int classify_origin = audit || (flags & (LAND_READ_PROBE | LAND_DEFER_CS));
    if ((unsigned)origin >= RP_LAND_ORIGINS || stage >= RP_LAND_STAGES) { origin = RP_LAND_UNKNOWN; stage = 0; }
    const int prove_mixed = flags & LAND_DEFER_RECORD_MIXED_COPY;
    const int note_provenance = flags & (LAND_DEFER_RECORD_REJECT_DIAG | LAND_DEFER_RECORD_MIXED_COPY);
    uint64_t provenance = note_provenance ? UINT64_C(1) << record_rot_writer_pair(origin, stage) : 0;
    struct shadow *s = shadow_get(mem, size); uint64_t id = 0;
    if (s) {
        const uint64_t off = addr - (uint64_t)(uintptr_t)mem, sub = rp_sub_serial();
        const int record_rot = record_rot_on_locked();
        if (record_rot) record_rot_first_touch(s, off, copy_len, RP_BUF_FIRST_WRITE_REG);
        const int mi_for_flush = s->inherit_sub ? mirror_index(s, off, len) : -1;
        const int only_mi = s->inherit_sub && mi_for_flush == s->inherit_mi ? mi_for_flush : -1;
        if ((s->m[0].deferred || s->m[1].deferred) &&
            !mirror_deferred_flush_span(s, addr, len, NVN_DEFER_GPU_WRITE, only_mi)) {
            nvn_plat_log(NVN_PLAT_LOG_RED, "land-defer-cs", "未能保全重叠 GPU 写的旧镜像字节");
            abort();
        }
        land_version_forget(s, off, off + len);
        struct write_copy_set copies = {0};
        if (g_gw_disjoint_copy_on && copy_len < len)
            copies = (struct write_copy_set){1, {{off, off + copy_len}}};
        rp_perf_add(RP_PERF_GW_REG_N, 1); rp_perf_add(RP_PERF_GW_REG_KB, len / 1024);
        struct land_account *count = audit ? &g_land_account[origin][stage] : NULL;
        if (merged && merge_on) {
            // Full copies use the old implicit envelope even when they merge
            // with a short shader prefix. Verify the original union separately
            // so rotation cannot treat an unwritten gap as GPU-owned.
            struct write_copy_set exact = {0};
            if (prove_mixed) exact = (struct write_copy_set){1, {{off, off + copy_len}}};
            const int mi = mirror_index(s, off, len);
            // 同一份镜像、同一次提交、没开始落地的登记之间两两互不相接（每次登记都经过这里合并），所以与这一段相接的记录只可能直接与这一段相接，单遍扫描即可。
            // 那一份镜像还没建出来 = 不可能有记在它上面的登记，也就没有可并的：走下面的老路（mirror_pick 会建它）。
            enum rp_land_origin merged_origin = origin;
            unsigned merged_stage = stage;
            int hit = -1; uint64_t lo = off, hi = off + len, copy_hi = off + copy_len, old_sum = 0;   // 并集 [lo, hi)；old_sum = 被并掉的旧记录原长度之和
            for (int k = 0; s->m[mi].buf && k < s->ngw; k++) {
                struct gpu_write *g = &s->gw[k];
                if (record_rot) record_rot_self_overlap(s, g, sub, off, off + copy_len);
                if (k == hit || g->sub != sub || g->mi != mi || g->landing || g->off > hi || lo > g->off + g->len) continue;   // 相交或首尾相接才并
                if (note_provenance) provenance |= g->provenance;
                if (exact.count) {
                    if (g->rot_span_exact) {
                        const struct write_copy_set prior = write_copies(g);
                        write_copy_union(&exact, &prior);
                    } else {
                        exact.count = 0;
                    }
                }
                if (classify_origin && (g->origin != merged_origin || g->stage != merged_stage)) {
                    merged_origin = RP_LAND_MIXED;
                    merged_stage = 0;
                }
                if (g->off < lo) lo = g->off;
                if (g->off + g->len > hi) hi = g->off + g->len;
                if (g->off + g->copy_len > copy_hi) copy_hi = g->off + g->copy_len;
                if (copies.count) write_copy_union(&copies, &g->copies);
                old_sum += g->len;
                if (hit < 0) { hit = k; id = g->id; }
                else {   // 又一条与并集相接：吸进第一条，自己撤掉（它的登记号还在本次提交的落地表里，迟到的落地按「找不到」忽略）
                    rp_perf_add(RP_PERF_GW_MERGED_N, 1);
                    s->gw[k] = s->gw[--s->ngw]; __atomic_sub_fetch(&g_gw_live, 1, __ATOMIC_RELEASE);
                    if (hit == s->ngw) hit = k;   // 被换走的是最后一条、恰好是 hit：它现在在 k
                    k--;                          // 换过来的那条还没看
                }
            }
            if (hit >= 0) {
                struct gpu_write *g = &s->gw[hit];
                g->off = lo; g->len = hi - lo; g->copy_len = copy_hi - lo;
                g->copies = copies;
                g->origin = (uint8_t)merged_origin;
                g->stage = (uint8_t)merged_stage;
                if (note_provenance) g->provenance = provenance;
                if (prove_mixed) g->rot_span_exact = record_rot_copies_match(g, &exact);
                mirror_touch(&s->m[mi], s->size, off, off + len, MIRROR_MAIN);
                const uint64_t grow = g->len > old_sum ? g->len - old_sum : 0;   // 这一段真正新增的字节；其余是和已登记的重叠（本来要多拷一遍的）
                rp_perf_add(RP_PERF_GW_MERGED_N, 1);
                rp_perf_add(RP_PERF_GW_MERGED_KB, (len > grow ? len - grow : 0) / 1024);
                if (count) { count->registered++; count->window_bytes += len; count->prefix_bytes += copy_len; }
                *pool_key = (uint64_t)(uintptr_t)mem; *merged = 1;
                pthread_mutex_unlock(&g_bmu);
                return id;
            }
        }
        if (record_rot && (!merged || !merge_on))
            for (int i = 0; i < s->ngw && s->rot_self_sub != sub; i++)
                record_rot_self_overlap(s, &s->gw[i], sub, off, off + copy_len);
        if (s->ngw == s->cgw) { int nc = s->cgw ? s->cgw * 2 : 8; struct gpu_write *n = realloc(s->gw, (size_t)nc * sizeof *n); if (n) { s->gw = n; s->cgw = nc; } }
        if (s->ngw < s->cgw) { int mi = 0; mirror_pick(s, off, len, &mi);   // 和取这段缓冲时（rp_buf_resolve）挑的是同一份
            id = ++next_id;
            s->gw[s->ngw++] = (struct gpu_write){
                .off = off, .len = len, .copy_len = copy_len, .id = id, .mi = (uint8_t)mi,
                .origin = (uint8_t)origin, .stage = (uint8_t)stage, .sub = sub, .copies = copies,
                .provenance = provenance, .rot_span_exact = prove_mixed != 0,
            };
            *pool_key = (uint64_t)(uintptr_t)mem;
            // The first producer can resolve its buffer before the session flags are latched.
            if (__builtin_expect(g_land_admit_diag, 0) && !s->m[mi].admit.since_sub)
                mirror_admit_epoch_note(&s->m[mi], sub);
            mirror_touch(&s->m[mi], s->size, off, off + len, MIRROR_MAIN);
            if (count) { count->registered++; count->window_bytes += len; count->prefix_bytes += copy_len; }
            __atomic_add_fetch(&g_gw_live, 1, __ATOMIC_RELEASE); }
    }
    if (!id) g_exact_unknown = 1;
    pthread_mutex_unlock(&g_bmu);
    return id;
}
uint64_t rp_buf_gpu_write_note_prefix(uint64_t addr, uint64_t len, uint64_t copy_len, uint64_t *key, int *merged) {
    return rp_buf_gpu_write_note_tagged(addr, len, copy_len, key, merged, RP_LAND_UNKNOWN, 0);
}
uint64_t rp_buf_gpu_write_note2(uint64_t addr, uint64_t len, uint64_t *key, int *merged) {
    return rp_buf_gpu_write_note_prefix(addr, len, len, key, merged);
}
uint64_t rp_buf_gpu_write_note(uint64_t addr, uint64_t len, uint64_t *pool_key) { return rp_buf_gpu_write_note2(addr, len, pool_key, NULL); }   // 不合并的老入口（单测与只登记一条的调用方）
// 锁内查落地表。表满时有区间没记下，不能证明不相交。
static int landing_hit(const struct shadow *s, uint64_t lo, uint64_t hi) {
    if (s->landing > s->nlr) return 1;
    for (int i = 0; i < s->nlr; i++)
        if (s->lr[i].off < hi && lo < s->lr[i].off + s->lr[i].len) return 1;
    return 0;
}

static int gpu_write_hit(const struct shadow *s, uint64_t lo, uint64_t hi) {
    for (int i = 0; i < s->ngw; i++)
        if (s->gw[i].off < hi && lo < s->gw[i].off + s->gw[i].len) return 1;
    return 0;
}

int rp_buf_gpu_write_pending(uint64_t addr, uint64_t len) {
    addr = buf_address(addr, len);
    const uint8_t *mem; uint64_t size;
    if (!len || !rp_pool_find(addr, len, &mem, &size)) return -1;
    const uint64_t off = addr - (uint64_t)(uintptr_t)mem, key = (uint64_t)(uintptr_t)mem;
    int hit = 0;
    pthread_mutex_lock(&g_bmu);
    struct shadow *s = nvn_hm_get(&g_shadow, &key);
    if (s) hit = gpu_write_hit(s, off, off + len) || landing_hit(s, off, off + len);
    pthread_mutex_unlock(&g_bmu);
    return hit;
}
// The eager copy is still authoritative. A completed mirror is only a
// candidate until its bytes match this owned guest copy. Raw CPU writes may
// bypass dirty tracking, including via an NVN2 address or a physical alias.
static uint64_t land_version_match(const struct shadow *s, uint64_t off, size_t len, const void *owned) {
    if (!s || !s->versions) return 0;
    for (unsigned i = 0; i < LAND_VERSION_MAX; i++) {
        const struct land_version *v = &s->versions->span[i];
        if (!v->fence || off < v->begin || off + len > v->end) continue;
        const struct mirror *m = &s->m[v->mirror];
        const uint64_t completed = nvn_gpu_fence_done();
        if (!m->buf || v->fence > completed || m->use_fence > completed ||
            (nvn_gpu_mirror_state && nvn_gpu_mirror_state(m->buf) == NVN_GPU_MIRROR_GPU_BUSY))
            return 0;
        const uint8_t *src = nvn_gpu_buf_cpu(m->buf);
        return src && !memcmp(owned, src + off, len) ? v->fence : 0;
    }
    return 0;
}

// A fault during a guest read declines the shortcut without stopping the
// replay thread. Read bytes only while their mapping/ownership proof is held.
static int ind_read_bytes(uint64_t addr, void *dst, size_t len) {
#if defined(__APPLE__)
    vm_size_t copied = 0;
    return vm_read_overwrite(mach_task_self(), addr, len, (uintptr_t)dst, &copied) == KERN_SUCCESS && copied == len;
#else
    struct iovec local = {dst, len}, remote = {(void *)(uintptr_t)addr, len};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)len;
#endif
}
enum rp_ind_source rp_ind_copy_cpu(uint64_t addr, size_t len, void *dst, uint64_t index, uint64_t tail) {
    if (!len || !tail || len > UINT64_MAX - addr || tail > UINT64_MAX - index ||
        !rp_pool_snapshot_key || !rp_pool_land_flags || !rp_pool_mirror_epoch ||
        nvn_dirty_tracking_unreliable()) return RP_IND_MAPPING;
    enum rp_ind_source result = RP_IND_MAPPING;
    pthread_mutex_lock(&g_bmu);
    uint64_t key, ikey, epoch, iepoch;
    if (rp_pool_snapshot_key(addr, len, &key, &epoch) ||
        rp_pool_snapshot_key(index, tail, &ikey, &iepoch) || epoch != iepoch) goto out;
    // Synthetic virtual runs have no original pool flags. A one-byte alias
    // lookup would not prove what the shortened binding resolves to.
    unsigned flags = rp_pool_land_flags((const uint8_t *)(uintptr_t)key, addr - key, len);
    unsigned iflags = rp_pool_land_flags((const uint8_t *)(uintptr_t)ikey, index - ikey, tail);
    if (!(flags & (NVN_MEMORY_POOL_FLAGS_CPU_CACHED | NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED)) ||
        !iflags || ((flags | iflags) & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) goto out;
    for (size_t i = 0; i < alias_count; ++i)
        if (aliases[i].pool == key || aliases[i].pool == ikey ||
            (addr < aliases[i].hi && aliases[i].lo < addr + len) ||
            (index < aliases[i].hi && aliases[i].lo < index + tail)) goto out;
    struct shadow *s = nvn_hm_get(&g_shadow, &key), *is = nvn_hm_get(&g_shadow, &ikey);
    if (!s || !s->span || s->failed || s->land_read_failed) goto out;
    uint64_t lo = addr - key, hi = lo + len;
    if (gpu_write_hit(s, lo, hi) || landing_hit(s, lo, hi)) { result = RP_IND_GPU; goto out; }
    if (s->version_atom || s->inherit_sub || s->defer_sub || s->m[0].deferred || s->m[1].deferred ||
        (is && (is->version_atom || is->defer_sub || is->inherit_sub || is->m[0].deferred || is->m[1].deferred ||
                (is->m[1].buf && is->ngw)))) {
        result = RP_IND_VERSION;
        goto out;
    }
    const uint64_t stamp = nvn_dirty_now(), map = nvn_dirty_mapping_generation();
    // A deferred/probed host page can fault while being accessed. Route it
    // through the same read scope used by the replay snapshot entry.
    const int scope = (land_flags() & (LAND_DEFER_CS | LAND_READ_PROBE)) != 0;
    if (scope && (!nvn_dirty_read_probe_access_begin || !nvn_dirty_read_probe_access_end)) goto out;
    struct nvn_dirty_probe_access access;
    if (scope) nvn_dirty_read_probe_access_begin(&access, (const void *)(uintptr_t)addr, len, 0);
    int ok = ind_read_bytes(addr, dst, len);
    if (scope) nvn_dirty_read_probe_access_end(&access);
    if (ok && stamp == nvn_dirty_now() && map == nvn_dirty_mapping_generation() &&
        epoch == rp_pool_mirror_epoch(NULL, 0)) result = RP_IND_CPU;
out:
    pthread_mutex_unlock(&g_bmu);
    return result;
}

enum snapshot_kind { SNAPSHOT_GUEST, SNAPSHOT_REPLAY, SNAPSHOT_READY };
// At most one software-fence wait, outside all memory locks. The producer
// stays in the ledger until the last eager copy finishes. Pool and alias epochs
// prevent a wait from silently switching to another backing at the same address.
static int land_snapshot(uint64_t addr, void *dst, size_t len, enum rp_land_reader reader,
                         enum snapshot_kind kind, int wait, uint64_t *producer) {
    const int flags = land_flags();
    if (producer) *producer = 0;
    if (!(flags & (LAND_ACCOUNT | LAND_LAZY_UMA | LAND_DEFER_CS)) ||
        (kind != SNAPSHOT_GUEST && !(flags & LAND_LAZY_UMA))) return ENOSYS;
    if (!len) return 0;
    if (!addr || len > PTRDIFF_MAX || addr > UINTPTR_MAX || len > UINTPTR_MAX - addr ||
        (unsigned)reader >= RP_LAND_READERS ||
        (kind != SNAPSHOT_READY && (!dst || len > UINTPTR_MAX - (uintptr_t)dst ||
         (addr < (uintptr_t)dst + len && (uintptr_t)dst < addr + len))))
        return EINVAL;
    if (!rp_pool_snapshot_key || !rp_pool_mirror_epoch) return EAGAIN;

    struct land_read_account *const count = (flags & LAND_ACCOUNT) && kind != SNAPSHOT_READY ?
                                           &g_land_reads[reader] : NULL;
    const int has_vp_lock = nvn_sparse_snapshot_trylock && nvn_sparse_snapshot_unlock;
    uint64_t epoch = 0, aliases_before = 0, waited = 0;
    int result, vp_locked = 0;
    for (;;) {
        vp_locked = has_vp_lock && !nvn_sparse_snapshot_trylock();
        pthread_mutex_lock(&g_bmu);
        uint64_t canonical = addr, key = 0, current_epoch = 0, fence = 0;
        size_t i = alias_lower_bound(addr);
        const int alias = i < alias_count && aliases[i].lo < addr + len;
        if ((has_vp_lock && !vp_locked) || !rp_buf_land_guard_active() ||
            (waited && alias_epoch != aliases_before)) {
            result = EAGAIN;
            break;
        }
        if (alias) {
            if (aliases[i].lo > addr || aliases[i].hi < addr + len) {
                result = EAGAIN;
                break;
            }
            canonical = aliases[i].phys + (addr - aliases[i].lo);
        }
        result = rp_pool_snapshot_key(canonical, len, &key, &current_epoch);
        if ((waited && current_epoch != epoch) ||
            (alias && (result == ENOSYS || (!result && key != aliases[i].pool)))) result = EAGAIN;
        if (result) break;
        epoch = current_epoch;
        aliases_before = alias_epoch;
        if (kind != SNAPSHOT_READY && canonical < (uintptr_t)dst + len && (uintptr_t)dst < canonical + len) {
            result = EINVAL;
            break;
        }
        const struct shadow *s = nvn_hm_get(&g_shadow, &key);
        if (s && s->land_read_failed) { result = EIO; break; }
        const uint64_t off = canonical - key;
        for (int j = 0; s && j < s->ngw; j++) {
            const struct gpu_write *w = &s->gw[j];
            if (w->off >= off + len || off >= w->off + w->len) continue;
            if (!wait || !w->fence || waited) { result = EAGAIN; break; }
            if (w->fence > fence) fence = w->fence;
        }
        if (result) break;
        if (fence) {
            pthread_mutex_unlock(&g_bmu);
            if (vp_locked) nvn_sparse_snapshot_unlock();
            vp_locked = 0;
            const nvn_gpu_rc rc = nvn_gpu_fence_wait(fence, 5000000000ull, NULL);
            waited = fence;
            if (nvn_gpu_ok(rc)) continue;
            pthread_mutex_lock(&g_bmu);
            result = rc.code == NVN_GPU_E_TIMEOUT || rc.code == NVN_GPU_E_ARG ||
                     rc.code == NVN_GPU_E_ORDER ? EAGAIN : EIO;
            break;
        }
        if (kind != SNAPSHOT_READY) {
            // Kernel copies do not issue a user fault. Keep the exact source
            // and canonical backing open across the copy.
            const int scope = (flags & (LAND_READ_PROBE | LAND_DEFER_CS)) &&
                              nvn_dirty_read_probe_access_begin && nvn_dirty_read_probe_access_end;
            struct nvn_dirty_probe_access access, backing;
            if (scope) {
                nvn_dirty_read_probe_access_begin(&access, (const void *)(uintptr_t)addr, len, 0);
                if (canonical != addr)
                    nvn_dirty_read_probe_access_begin(&backing, (const void *)(uintptr_t)canonical, len, 0);
            }
            // Use the original address so an alias cannot grant read permission
            // that the guest mapping itself lacks. No signal handler reads guest bytes.
            if (!ind_read_bytes(addr, dst, len)) result = EFAULT;
            if (scope) {
                if (canonical != addr) nvn_dirty_read_probe_access_end(&backing);
                nvn_dirty_read_probe_access_end(&access);
            }
        }
        const uint64_t matched = !result && kind == SNAPSHOT_REPLAY && (producer || count) ?
                                 land_version_match(s, off, len, dst) : 0;
        if (rp_pool_mirror_epoch(NULL, 0) != epoch) result = EAGAIN;
        if (!result && matched) {
            if (producer) *producer = matched;
            if (count) { count->version_reads++; count->version_bytes += len; }
        }
        break;
    }
    if (count) {
        if (waited) count->waits++;
        if (result == EAGAIN) count->retries++;
        else if (result == ENOSYS) count->outside++;
        else if (result) count->refused++;
        else { count->reads++; count->bytes += len; }
    }
    pthread_mutex_unlock(&g_bmu);
    if (vp_locked) nvn_sparse_snapshot_unlock();
    return result;
}
int rp_buf_guest_snapshot(uint64_t addr, void *dst, size_t len, enum rp_land_reader reader) {
    return land_snapshot(addr, dst, len, reader, SNAPSHOT_GUEST, 1, NULL);
}
int rp_buf_replay_snapshot(uint64_t addr, void *dst, size_t len, int wait, uint64_t *producer) {
    return land_snapshot(addr, dst, len, RP_LAND_READ_REPLAY, SNAPSHOT_REPLAY, wait, producer);
}
int rp_buf_replay_wait(uint64_t addr, size_t len) {
    return land_snapshot(addr, NULL, len, RP_LAND_READ_REPLAY, SNAPSHOT_READY, 1, NULL);
}

// UBO 间接指针可能尚未经有序上传进入镜像。对非一致镜像从游戏内存取真值，
// 先等早先提交的写落地。在本提交中由 GPU 刚生成、尚未落地的指针明确拒绝。
int rp_buf_read_pointer(nvn_gpu_buf b, uint64_t off, uint64_t addr, uint64_t *value) {
    if (rp_buf_land_guard_active()) {
        const int error = rp_buf_guest_snapshot(addr, value, sizeof *value, RP_LAND_READ_REPLAY);
        if (error != ENOSYS) return error == 0;
    }
    if (!nvn_gpu_mirror_state || nvn_gpu_mirror_state(b) == NVN_GPU_MIRROR_COHERENT) {
        const uint8_t *cpu = nvn_gpu_buf_cpu(b);
        if (!cpu) return 0;
        memcpy(value, cpu + off, sizeof *value);
        return 1;
    }

    const uint8_t *mem; uint64_t size;
    addr = buf_address(addr, sizeof *value);
    if (!rp_pool_find(addr, sizeof *value, &mem, &size)) return 0;
    const uint64_t key = (uint64_t)(uintptr_t)mem;
    const uint64_t src_off = addr - key;
    for (int attempt = 0; attempt < 2; attempt++) {
        uint64_t fence = 0;
        pthread_mutex_lock(&g_bmu);
        struct shadow *s = nvn_hm_get(&g_shadow, &key);
        int hit = 0;
        for (int i = 0; s && i < s->ngw; i++) {
            const struct gpu_write *w = &s->gw[i];
            if (w->off >= src_off + sizeof *value || src_off >= w->off + w->len) continue;
            hit = 1;
            if (w->sub == rp_sub_serial()) { fence = 0; break; }
            const struct mirror *m = &s->m[w->mi];
            const uint64_t f = m->use_sub == rp_sub_serial() ? m->prev_fence : m->use_fence;
            if (f > fence) fence = f;
        }
        const int found = s != NULL;
        if (found && !hit) memcpy(value, mem + src_off, sizeof *value);
        pthread_mutex_unlock(&g_bmu);
        if (!hit) return found;
        if (!fence || attempt || !nvn_gpu_ok(nvn_gpu_fence_wait(fence, 5000000000ull, NULL))) return 0;
    }
    return 0;
}

int rp_buf_cpu_read_source(uint64_t addr, uint64_t len, const uint8_t **source) {
    if (!len || len > UINT64_MAX - addr || !rp_pool_find(addr, len, NULL, NULL)) return -1;
    // 整段必须在同一份后备里，不能把跨映射的读降成虚拟池字节而漏掉物理池的在途写。
    if (__atomic_load_n(&aliases_live, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&g_bmu);
        const size_t i = alias_lower_bound(addr);
        if (i < alias_count && aliases[i].lo < addr + len) {
            const struct buf_alias *alias = &aliases[i];
            if (addr < alias->lo || len > alias->hi - addr) {
                pthread_mutex_unlock(&g_bmu);
                return -1;
            }
            addr = alias->phys + (addr - alias->lo);
        }
        pthread_mutex_unlock(&g_bmu);
    }
    const int pending = rp_buf_gpu_write_pending(addr, len);
    if (!pending) {
        *source = (const uint8_t *)(uintptr_t)addr;
        if ((land_flags() & (LAND_READ_PROBE | LAND_DEFER_CS)) && nvn_dirty_read_probe_pin_export)
            nvn_dirty_read_probe_pin_export(*source, (size_t)len, 0);
    }
    return pending;
}
// 在途可以用多个登记的并集盖住一页，撤掉其中任一段就要重新检查。池首尾的半个宿主页也可能在途免同步。
static void land_restale(struct shadow *s, int mi, uint64_t off, uint64_t len) {
    struct mirror *m = &s->m[mi];
    if (!land_noresync_on() || m->path != MP_LOG || !len) return;
    const size_t ps = nvn_dirty_page_size();
    const uint64_t lo = (uintptr_t)(s->mem + off) - s->page0;
    stale_set(m, lo / ps, (lo + len - 1) / ps);
}
// refs 按池和登记号排序。同一池只走一趟账本；已合并撤销的登记留空。
void rp_buf_land_seal(const struct rp_gpu_write_ref *refs, uint32_t count, uint64_t fence) {
    pthread_mutex_lock(&g_bmu);
    for (uint32_t i = 0; i < count; i++) {
        struct shadow *s = nvn_hm_get(&g_shadow, &refs[i].pool_key);
        for (int j = 0; s && j < s->ngw; j++)
            if (s->gw[j].id == refs[i].id) { s->gw[j].fence = fence; break; }
    }
    pthread_mutex_unlock(&g_bmu);
}

void rp_buf_gpu_write_snapshot(const struct rp_gpu_write_ref *refs, uint32_t count, nvn_gpu_readback_span *spans) {
    for (uint32_t first = 0; first < count;) {
        const uint64_t key = refs[first].pool_key;
        uint32_t end = first + 1;
        while (end < count && refs[end].pool_key == key) end++;
        pthread_mutex_lock(&g_bmu);
        const struct shadow *s = nvn_hm_get(&g_shadow, &key);
        for (int i = 0; s && i < s->ngw; i++) {
            const struct gpu_write *w = &s->gw[i];
            if (w->sub != rp_sub_serial() || w->landing) continue;
            uint32_t lo = first, hi = end;
            while (lo < hi) {
                const uint32_t mid = lo + (hi - lo) / 2;
                if (refs[mid].id < w->id) lo = mid + 1;
                else hi = mid;
            }
            if (lo < end && refs[lo].id == w->id) {
                const struct write_copy_set copies = write_copies(w);
                nvn_gpu_readback_span *out = spans + refs[lo].index * RP_GPU_WRITE_COPY_MAX;
                for (unsigned j = 0; j < copies.count; j++) {
                    const struct write_copy_span span = copies.spans[j];
                    out[j] = (nvn_gpu_readback_span){s->m[w->mi].buf, span.begin, span.end - span.begin, UINT64_MAX};
                }
            }
        }
        pthread_mutex_unlock(&g_bmu);
        first = end;
    }
}
struct land_publish_scope {
    struct land_publish_counts counts;
    size_t pool_size;
    int count, eligible;
};
static void land_eager_copy(void *dst, const void *src, size_t n, int diagnose,
                             uintptr_t pool, unsigned writer, int origin_diag, struct land_publish_scope *publish) {
    if (!n) return;
    if (publish->count) {
        publish->counts.eager_bytes += n;
        if (publish->eligible) {
            publish->counts.attempts++;
            const size_t done = rp_platform_land_publish_protected((const void *)pool, publish->pool_size, dst, src, n, writer);
            if (done > n) {
                nvn_plat_log(NVN_PLAT_LOG_RED, "land-defer-protected-publish", "平台发布返回了越界字节数");
                abort();
            }
            publish->counts.published_bytes += done;
            if (done == n) return;
            dst = (uint8_t *)dst + done;
            src = (const uint8_t *)src + done;
            n -= done;
        }
    }
    const int tag = origin_diag && nvn_dirty_log_eager_begin && nvn_dirty_log_eager_end;
    struct nvn_dirty_log_eager eager;
    const int cut = rp_cut_origin_enabled() && nvn_dirty_cut_scope;
    const enum nvn_dirty_cut_source prior = cut ? nvn_dirty_cut_scope(NVN_CUT_HOST) : NVN_CUT_UNKNOWN;
    if (tag) nvn_dirty_log_eager_begin(&eager, pool, writer, dst, n);
    const int scope = diagnose && nvn_dirty_read_probe_access_begin && nvn_dirty_read_probe_access_end;
    struct nvn_dirty_probe_access access;
    if (scope) nvn_dirty_read_probe_access_begin(&access, dst, n, 1);
#ifdef S2A_GPU_LAND_TEST
    extern void rp_test_land_copy(void *, const void *, size_t);
    rp_test_land_copy(dst, src, n);
#else
    memcpy(dst, src, n);
#endif
    if (scope) nvn_dirty_read_probe_access_end(&access);
    if (tag) nvn_dirty_log_eager_end(&eager);
    if (cut) nvn_dirty_cut_scope(prior);
}

static int land_defer_other_registered(const struct shadow *s, int mi) {
    for (int i = 0; i < s->ngw; i++) if (s->gw[i].mi != mi) return 1;
    return 0;
}

static int land_defer_other_busy(struct shadow *s, int mi) {
    struct mirror *other = &s->m[mi ^ 1];
    if (other->deferred) mirror_deferred_reap(other, NVN_DEFER_MATERIALIZE_COUNT);
    return other->deferred || land_defer_other_registered(s, mi);
}

static int land_admit_other_busy(const struct shadow *s, int mi) {
    // Observe the same gate without reaping an alias, even if replay_open
    // would have short-circuited the real check.
    for (const struct mirror_deferred *r = s->m[mi ^ 1].deferred; r; r = r->next)
        if (nvn_dirty_land_defer_remaining(&r->source)) return 1;
    return land_defer_other_registered(s, mi);
}

// Count host pages using the registered write envelope, which is an upper
// bound on the bytes a conditional or indirect dispatch actually mutates.
static int land_admit_borrow_pages(const struct shadow *s, int mi, uint64_t writer_sub,
                                  uint64_t fence, uintptr_t start, size_t length, size_t page,
                                  uint64_t out[BORROW_BUCKETS]) {
    const struct mirror *m = &s->m[mi];
    if (m->use_sub <= writer_sub || !rp_pool_mirror_epoch) return 0;
    const struct land_admit_epoch observed = {
        unique_backing_epoch(s), nvn_dirty_mapping_generation(), alias_epoch
    };
    if (!observed.pool || !m->admit.since_sub || writer_sub < m->admit.since_sub ||
        !land_admit_epoch_eq(m->admit.epoch, observed)) return 0;
    const uint64_t lo = (start - s->page0) / page, hi = lo + length / page;
    const uint64_t prefix = (uintptr_t)s->mem - s->page0;
    struct write_copy_set spans = {0};
    int registered = 0;
    for (int i = 0; i < s->ngw; i++) {
        const struct gpu_write *w = &s->gw[i];
        if (w->mi != mi || w->sub <= writer_sub) continue;
        registered = 1;
        const uint64_t first = (prefix + w->off) / page;
        const uint64_t last = (prefix + w->off + w->len - 1) / page + 1;
        if (first >= hi || last <= lo) continue;
        const struct write_copy_set next = {1, {{first < lo ? lo : first, last > hi ? hi : last}}};
        if (spans.count) write_copy_union(&spans, &next);
        else spans = next;
        if (!spans.count) return 0;   // evidence exceeded the bounded interval table
    }
    // Only the latest closed borrow carries a complete access envelope.
    // Older uses and an open replay can still add unregistered accesses.
    const int closed = !g_hold && m->prev_fence == fence;
    const int proven_read = m->admit.readonly && !m->admit.untyped;
    unsigned span = 0;
    for (uint64_t p = lo; p < hi; p++) {
        while (span < spans.count && spans.spans[span].end <= p) span++;
        if (span < spans.count && spans.spans[span].begin <= p) {
            out[BORROW_OVERLAP]++;
        } else if (!closed || m->sub[p] > writer_sub ||
                   (m->admit.untyped && m->admit.first <= p && p <= m->admit.last)) {
            out[BORROW_UNKNOWN]++;
        } else if (registered) {
            out[BORROW_DISJOINT]++;
        } else {
            out[proven_read ? BORROW_READONLY : BORROW_UNKNOWN]++;
        }
    }
    return rp_pool_mirror_epoch(NULL, 0) == observed.pool && nvn_dirty_mapping_generation() == observed.mapping;
}

static __attribute__((noinline)) void land_defer_admit_note(const struct shadow *s, int mi,
                                                            uint64_t writer_sub, uint64_t fence, int inherited,
                                                            uintptr_t start, size_t length, size_t page) {
    const struct mirror *m = &s->m[mi];
    const int later = m->use_sub != writer_sub || m->use_fence != fence ||
                      (!inherited && land_admit_other_busy(s, mi));
    const unsigned quadrant = (g_hold ? ADMIT_OPEN : ADMIT_NEITHER) | (later ? ADMIT_BORROW : ADMIT_NEITHER);
    g_land_admit.quadrant[quadrant] += length / page;
    if (!later) return;

    uint64_t counts[BORROW_BUCKETS] = {0};
    if (land_admit_borrow_pages(s, mi, writer_sub, fence, start, length, page, counts)) {
        for (unsigned i = 0; i < BORROW_BUCKETS; i++) g_land_admit.borrow[i] += counts[i];
    } else {
        g_land_admit.borrow[BORROW_UNKNOWN] += length / page;
    }
}

static const struct nvn_dirty_deferred_source *inherit_expected_source(const struct mirror *m,
                                                                       uintptr_t start, size_t *length) {
    const struct nvn_dirty_deferred_source *source = NULL;
    for (const struct mirror_deferred *r = m->deferred; r; r = r->next) {
        const uintptr_t base = (uintptr_t)r->source.destination;
        if (base > start && base - start < *length) {
            *length = base - start;
        } else if (base <= start && start - base < r->source.length &&
                   nvn_dirty_land_defer_remaining(&r->source)) {
            const size_t span = r->source.length - (start - base);
            if (span < *length) *length = span;
            source = &r->source;
        }
    }
    return source;
}

static size_t land_defer_hold(struct shadow *s, int mi, uint64_t id, uint64_t writer_sub, uint64_t fence,
                              void *dst, const uint8_t *src, size_t *span) {
    pthread_mutex_lock(&g_bmu);
    struct mirror *m = &s->m[mi];
    const int inherited = s->inherit_sub == writer_sub && s->inherit_sub && s->inherit_mi == mi;
    const struct nvn_dirty_deferred_source *expected =
        inherited ? inherit_expected_source(&s->m[mi ^ 1], (uintptr_t)dst, span) : NULL;
    const size_t length = *span;
    const size_t page = nvn_dirty_page_size();
    const struct land_record_rot *rot = s->record_rot;
    uint64_t protected_stamp = 0;
    if (rot && mi == (s->inherit_mi ^ 1) && writer_sub == rot->from_sub && fence == rot->fence &&
        rot->alias_epoch == alias_epoch && rot->mapping_epoch == nvn_dirty_mapping_generation() &&
        unique_backing_epoch(s) == rot->pool_epoch) {
        const uint64_t off = (uintptr_t)dst - (uintptr_t)s->mem;
        for (unsigned j = 0; j < rot->nspans; j++) {
            const nvn_gpu_mirror_range range = rot->spans[j];
            if (range.off <= off && off - range.off < range.bytes && length <= range.bytes - (off - range.off)) {
                protected_stamp = rot->stamp;
                break;
            }
        }
    }
    if (__builtin_expect(g_land_admit_diag, 0))
        land_defer_admit_note(s, mi, writer_sub, fence, inherited, (uintptr_t)dst, length, page);
    enum nvn_defer_reject reason;
    size_t installed = 0;
    // No replay window may hold an unrecorded or cached handle. A later
    // borrow changes the mirror's use serial even before its GPU submission.
    if (!fence || !rp_platform_land_defer_install || !rp_platform_land_defer_release ||
        !nvn_dirty_land_defer_flush || !nvn_dirty_land_defer_remaining ||
        !nvn_dirty_land_defer_owns_page || !nvn_dirty_land_defer_flush_range) reason = NVN_DEFER_NO_PROVIDER;
    else if (nvn_gpu_mirror_state && nvn_gpu_mirror_state(m->buf) != NVN_GPU_MIRROR_COHERENT)
        reason = NVN_DEFER_NONCOHERENT;   // A disjoint access can still share a host visibility atom.
    else if (!protected_stamp && g_hold) reason = NVN_DEFER_REPLAY_OPEN;
    else if (!protected_stamp && (m->use_sub != writer_sub || m->use_fence != fence ||
                                  (!inherited && land_defer_other_busy(s, mi))))
        reason = NVN_DEFER_LATER_BORROW;
    else if (inherited && !unique_backing_epoch(s)) reason = NVN_DEFER_NO_OWNER;
    else {
        if (m->deferred) mirror_deferred_reap(m, NVN_DEFER_MATERIALIZE_COUNT);
        reason = NVN_DEFER_ALIAS_LIMIT;
        if (length <= LAND_DEFER_ALIAS_LIMIT - g_land_defer_alias_bytes) {
            reason = NVN_DEFER_ALLOC;
            struct mirror_deferred *record = calloc(1, sizeof *record);
            if (record) {
                record->write_id = id;
                record->cpu_stamp = nvn_dirty_now();
                record->source = (struct nvn_dirty_deferred_source){
                    .destination = dst, .completed_bytes = src, .length = length, .version = fence,
                    // GPU inheritance initializes all bytes that a partial
                    // or conditional store can leave unchanged.
                    .replace_verified = expected != NULL, .replace_source = expected,
                    .protected_stamp = protected_stamp,
                };
                installed = rp_platform_land_defer_install(&record->source);
                record->source.replace_source = NULL;
                if (installed) {
                    if (rot && inherited) g_land_rot.replaced_pages += record->source.replaced_pages;
                    record->next = m->deferred;
                    m->deferred = record;
                    g_land_defer_alias_bytes += length;
                } else {
                    reason = record->source.reject;
                    free(record);
                }
            }
        }
    }
    const size_t pages = length / page;
    g_land_defer.candidates += pages;
    if (installed) g_land_defer.deferred += pages;
    else { g_land_defer.fallback += pages; g_land_defer.rejects[reason] += pages; }
    pthread_mutex_unlock(&g_bmu);
    return installed;
}

// Retire the broad in-flight suppression first. Only whole pages still owned
// by this completed producer are fresh without reading the guest mapping.
static void mirror_deferred_publish(struct shadow *s, int mi, uint64_t id, const struct write_copy_set *copies) {
    const size_t ps = nvn_dirty_page_size();
    const uintptr_t prefix = (uintptr_t)s->mem - s->page0;
    struct mirror *other = &s->m[mi ^ 1];
    for (unsigned j = 0; j < copies->count; j++) {
        const struct write_copy_span span = copies->spans[j];
        pages_invalidate_locked(s, span.begin, span.end - span.begin, mi);
        if (other->path == MP_LOG) stale_set(other, (prefix + span.begin) / ps, (prefix + span.end - 1) / ps);
    }
    struct mirror *m = &s->m[mi];
    for (const struct mirror_deferred *r = m->deferred; r; r = r->next) {
        if (r->write_id != id) continue;
        const uintptr_t begin = (uintptr_t)r->source.destination;
        const uintptr_t end = begin + r->source.length;
        for (uintptr_t address = begin; address < end; address += ps) {
            if (!nvn_dirty_land_defer_owns_page(&r->source, address)) continue;
            const uint64_t page = (address - s->page0) / ps;
            m->synced[page] = r->cpu_stamp ? r->cpu_stamp : 1;
            if (m->path == MP_LOG) stale_clear(m, page);
        }
    }
}

void rp_buf_gpu_write_land(uint64_t pool_key, uint64_t id, int ok) {
    rp_buf_gpu_write_land_from(pool_key, id, ok ? NVN_GPU_DONE_OK : NVN_GPU_DONE_FAILED, NULL, NULL);
}
void rp_buf_gpu_write_land_from(uint64_t pool_key, uint64_t id, uint32_t status,
                              const uint8_t *staged, const uint64_t *readback_plus_one) {   // 线程：[完成回调]
    const int ok = status != NVN_GPU_DONE_FAILED;
    const int observe = (land_flags() & LAND_READ_PROBE) != 0;
    const int defer = (land_flags() & LAND_DEFER_CS) != 0;
    int cs_uncached = 0;
    uint64_t candidate_pages = 0, armed_pages = 0, deferred_bytes = 0;
    // 登记保留到锁外拷贝结束：同步和镜像选择都必须避开尚未完整落地的区间。
    // 锁内只标记正在拷，13 MB 的拷贝放到锁外做：这一段原来持锁拷贝，
    // 与提交线程的缓冲解析抢同一把锁，重叠档实测「锁等待」11.1–21.2 毫秒/帧（见坑记录续 25）。
    const uint8_t *mirror = NULL, *mem = NULL; uint64_t off = 0, len = 0; struct shadow *s = NULL; int wmi = 0;
    struct write_copy_set copies = {0};
    struct land_account *account = NULL;
    struct land_pool_account *pool_account = NULL;
    uint64_t expected_bytes = 0, staged_bytes = 0, mirror_bytes = 0, version_fence = 0, writer_sub = 0;
    struct nvn_wait_trace_land trace = {.begin=nvn_wait_trace_stamp(), .id=id};
    struct land_publish_scope publish = {0};
    pthread_mutex_lock(&g_bmu);
    const int origin_diag = g_rot_ready_diag;
    if (trace.begin) trace.locked = nvn_wait_trace_stamp();
    s = nvn_hm_get(&g_shadow, &pool_key);
    if (s) for (int i = 0; i < s->ngw; i++) if (s->gw[i].id == id && !s->gw[i].landing) {
        mem = s->mem; off = s->gw[i].off; len = s->gw[i].len; wmi = s->gw[i].mi;
        version_fence = s->gw[i].fence;
        writer_sub = s->gw[i].sub;
        copies = write_copies(&s->gw[i]);
        uint64_t bytes = 0;
        int need_mirror = !staged;
        for (unsigned j = 0; j < copies.count; j++) {
            bytes += copies.spans[j].end - copies.spans[j].begin;
            if (staged && !readback_plus_one[j]) need_mirror = 1;
        }
        if (ok && need_mirror) mirror = nvn_gpu_buf_cpu(s->m[wmi].buf);
        if (land_diag_active() || observe || defer) {
            const unsigned origin = s->gw[i].origin, stage = s->gw[i].stage;
            const unsigned flags = rp_pool_land_flags ? rp_pool_land_flags(mem, off, len) : 0;
            const enum land_pool_class pool_class = land_pool_class(flags);
            if (land_diag_active()) {
                account = &g_land_account[origin][stage];
                pool_account = &g_land_pools[origin][stage][pool_class];
            }
            cs_uncached = status == NVN_GPU_DONE_OK && origin == RP_LAND_SSBO &&
                          stage == NVN_GPU_SH_CS + 1 && pool_class == LAND_POOL_UNCACHED;
        }
        if (g_rot_protected_publish && cs_uncached) {
            publish.count = 1;
            publish.pool_size = s->size;
            publish.eligible = !staged && mirror && version_fence && s->rot_tracked && s->m[wmi].path == MP_LOG &&
                               rp_platform_land_publish_protected && nvn_dirty_log_read_source && unique_backing_epoch(s) &&
                               nvn_gpu_mirror_state && nvn_gpu_mirror_state(s->m[wmi].buf) == NVN_GPU_MIRROR_COHERENT;
        }
        expected_bytes = bytes;
        rp_perf_add(RP_PERF_LAND_N, 1); rp_perf_add(RP_PERF_LAND_KB, bytes / 1024);
        s->gw[i].landing = 1;
        s->landing++;
        if (s->nlr < 16) s->lr[s->nlr++] = (struct land_rng){off, len};   // 锁外拷贝期间要避开的区间
        break; }
    pthread_mutex_unlock(&g_bmu);
    if (!copies.count) return;
    if (trace.begin) {
        trace.registered = len;
        trace.copy_begin = nvn_wait_trace_stamp();
    }
    const uint64_t copy_start = account && ok ? res_now() : 0;
    int failed = !ok;
    for (unsigned j = 0; ok && j < copies.count; j++) {
        const struct write_copy_span span = copies.spans[j];
        const uint8_t *src = staged && readback_plus_one[j] ? staged + (readback_plus_one[j] - 1) :
                             mirror ? mirror + span.begin : NULL;
        if (!src) { failed = 1; continue; }
        uint8_t *dst = (uint8_t *)(uintptr_t)(mem + span.begin);
        const size_t n = (size_t)(span.end - span.begin);
        size_t skipped = 0;
        int handled = 0;
        if (defer && cs_uncached && !staged) {
            const size_t page = nvn_dirty_page_size();
            const size_t head = (-(uintptr_t)dst) & (page - 1);
            const size_t body = head < n ? (n - head) & ~(page - 1) : 0;
            if (body) {
                size_t b = head;
                while (b < head + body) {
                    size_t span = head + body - b;
                    if (land_defer_hold(s, wmi, id, writer_sub, version_fence, dst + b, src + b, &span))
                        skipped += span;
                    else if (span == body)
                        break;   // Preserve the single eager copy for an unsplit rejection.
                    else
                        land_eager_copy(dst + b, src + b, span, 1, pool_key, (unsigned)wmi, origin_diag, &publish);
                    b += span;
                }
                if (b == head + body) {
                    land_eager_copy(dst, src, head, 1, pool_key, (unsigned)wmi, origin_diag, &publish);
                    land_eager_copy(dst + head + body, src + head + body, n - head - body, 1, pool_key, (unsigned)wmi, origin_diag, &publish);
                    handled = 1;
                }
            }
        }
        if (!handled) land_eager_copy(dst, src, n, observe || defer, pool_key, (unsigned)wmi, origin_diag, &publish);
        if (trace.begin) trace.copied += n - skipped;
        deferred_bytes += skipped;
        if (account) {
            if (staged && readback_plus_one[j]) staged_bytes += n;
            else mirror_bytes += n - skipped;
        }
    }
    const uint64_t copy_ns = copy_start ? res_now() - copy_start : 0;
    if (!failed && observe && cs_uncached) {
        const size_t page = nvn_dirty_page_size();
        for (unsigned j = 0; j < copies.count; j++) {
            const struct write_copy_span span = copies.spans[j];
            const uintptr_t lo = (uintptr_t)(mem + span.begin);
            const uintptr_t hi = (uintptr_t)(mem + span.end);
            const uintptr_t first = (lo + page - 1) & ~(page - 1), last = hi & ~(page - 1);
            if (last <= first) continue;
            candidate_pages += (last - first) / page;
            if (rp_platform_land_probe_arm)
                armed_pages += rp_platform_land_probe_arm((const void *)first, last - first);
        }
    }
    if (trace.begin) trace.copy_end = nvn_wait_trace_stamp();
    pthread_mutex_lock(&g_bmu);
    if (trace.begin) trace.relocked = nvn_wait_trace_stamp();
    g_land_publish.eager_bytes += publish.counts.eager_bytes;
    g_land_publish.attempts += publish.counts.attempts;
    g_land_publish.published_bytes += publish.counts.published_bytes;
    if (!failed && observe && cs_uncached) {
        g_land_probe.spans += copies.count;
        g_land_probe.copied_bytes += expected_bytes - deferred_bytes;
        g_land_probe.candidate_pages += candidate_pages;
        g_land_probe.armed_pages += armed_pages;
    }
    if (!failed && cs_uncached && rp_buf_record_rot_on()) g_land_rot.eager_bytes += expected_bytes - deferred_bytes;
    if (s->record_rot && writer_sub == s->record_rot->from_sub) {
        struct land_record_rot *rot = s->record_rot;
        for (unsigned i = 0; i < rot->npending;) {
            if (rot->pending[i].id == id) rot->pending[i] = rot->pending[--rot->npending];
            else i++;
        }
    }
    if (failed && rp_buf_land_guard_active()) s->land_read_failed = 1;
    if (!failed && !staged && !deferred_bytes && rp_buf_replay_versioned())
        land_version_publish(s, &copies, version_fence, id, (unsigned)wmi);
    if (account) {
        account->entries++;
        account->expected_bytes += expected_bytes;
        account->staged_bytes += staged_bytes;
        account->mirror_bytes += mirror_bytes;
        account->deferred_bytes += deferred_bytes;
        if (staged) account->mirror_unstaged_bytes += mirror_bytes;
        if (ok) account->missing_bytes += expected_bytes - staged_bytes - mirror_bytes - deferred_bytes;
        else account->cancelled_bytes += expected_bytes;
        account->copy_ns += copy_ns;
        pool_account->entries++;
        pool_account->expected_bytes += expected_bytes;
        pool_account->staged_bytes += staged_bytes;
        pool_account->mirror_bytes += mirror_bytes;
    }
    for (int i = 0; i < s->ngw; i++) if (s->gw[i].id == id) { s->gw[i] = s->gw[--s->ngw]; break; }
    for (int i = s->nlr - 1; i >= 0; i--) if (s->lr[i].off == off && s->lr[i].len == len) { s->lr[i] = s->lr[--s->nlr]; break; }
    // 登记撤掉之后同一段改用当前那份镜像：不受写跟踪的池里，那份镜像此前同步这些页时按登记跳过了这段字节，落地的内容它没有——作废这几页，下次使用重新同步。
    // 写它的那一份镜像里本来就是新的，不动（受跟踪的池里落地的 memcpy 自己会让页变脏）。
    if (ok && s->untracked) pages_invalidate_locked(s, off, len, wmi);
    if (failed && s->inherit_sub && wmi == s->inherit_mi) {
        alias_stale(s, &s->m[wmi], (uintptr_t)mem + off, len);
        s->m[wmi].seen_ok = 0;
    }
    land_restale(s, wmi, off, len);
    if (deferred_bytes) mirror_deferred_publish(s, wmi, id, &copies);
    s->landing--;
    __atomic_sub_fetch(&g_gw_live, 1, __ATOMIC_RELEASE);   // 锁内撤登记与计数保持一致
    if (!s->landing) pthread_cond_broadcast(&g_land_cv);   // 池销毁 / 会话收尾可安全解除目标映射
    pthread_mutex_unlock(&g_bmu);
    if (trace.begin) {
        trace.end = nvn_wait_trace_stamp();
        nvn_wait_trace_emit_land(&trace);
    }
}

// 每次成功解析只写一个桶，不逐页扫描；碰撞合并包络不会漏掉已读范围。
// 只在脏页要同步时扫固定数量的桶；同一提交即使拆段也不能直接覆盖先前绘制会读的镜像。
static void mirror_note_read(struct mirror *m, uint64_t lo, uint64_t hi) {
    uint64_t sub = rp_sub_serial();
    uint64_t h = lo ^ (hi * UINT64_C(0x9e3779b97f4a7c15));
    struct read_range *r = &m->reads[(h ^ (h >> 32)) & (READ_BUCKETS - 1)];
    if (r->sub != sub) { *r = (struct read_range){sub, lo, hi}; return; }
    if (lo < r->lo) r->lo = lo;
    if (hi > r->hi) r->hi = hi;
}
static int mirror_read_hit(struct mirror *m, uint64_t lo, uint64_t hi) {
    uint64_t sub = rp_sub_serial();
    for (int i = 0; i < READ_BUCKETS; i++) {
        const struct read_range *r = &m->reads[i];
        if (r->sub == sub && r->lo <= hi && lo <= r->hi) return 1;
    }
    return 0;
}

static int mirror_sync_class(const struct shadow *s, const struct mirror *m, uint64_t lo, uint64_t hi) {
    const struct mirror_exact *x = g_xfer_buf_diag && !g_exact_prefix ? m->legacy_exact : m->exact;
    if (g_exact_unknown || !x || x->sub != rp_sub_serial() ||
        (!g_exact_guard && (x->n > EXACT_RANGES || s->ngw || s->landing)) ||
        s->untracked || nvn_dirty_tracking_unreliable() ||
        g_exact_mapping != nvn_dirty_mapping_generation() ||
        !g_exact_pool || g_exact_pool != rp_pool_mirror_epoch(s->mem, s->size))
        return g_exact_guard ? RP_PERF_MIRROR_FB_UNKNOWN : RP_PERF_MIRROR_FALLBACK;
    if (g_exact_guard) {
        if (lo >= hi || hi > s->size) return RP_PERF_MIRROR_FB_UNKNOWN;
        // 完成线程登记区间后才释放 g_bmu、开始拷客体内存。同步也持这把锁。
        if (landing_hit(s, lo, hi)) return RP_PERF_MIRROR_FB_LAND;
        if (s->ngw) {
            uint64_t a = lo, b = hi;
            const uint64_t atom = nvn_gpu_mirror_version_atom ? nvn_gpu_mirror_version_atom(m->buf) : 0;
            if (atom) {
                // 分代非一致镜像的在途保护按完整原子算，并裁到池尾。
                a &= ~(atom - 1);
                const uint64_t pad = (0 - b) & (atom - 1);
                b += pad < s->size - b ? pad : s->size - b;
            }
            if (gpu_write_hit(s, a, b)) return RP_PERF_MIRROR_FB_GW;
        }
        const unsigned first = exact_first_range(x, lo, 0);
        if (first < x->n && x->ranges[first].lo < hi) return RP_PERF_MIRROR_OVERLAP;
        if (x->incomplete || exact_coarse_hit(x, lo, hi)) return RP_PERF_MIRROR_FB_OVERFLOW;
        return RP_PERF_MIRROR_HOIST;
    }
    for (unsigned i = 0; i < x->n; i++) {
        const struct byte_range r = x->ranges[i];
        if (r.lo < hi && lo < r.hi) return RP_PERF_MIRROR_OVERLAP;
    }
    return RP_PERF_MIRROR_HOIST;
}

static enum span_hoist_outcome mirror_cpu_span_proof(const struct shadow *s, const struct mirror *m,
                                                     uint64_t a, uint64_t b) {
    // 分代的继承拷贝另有 GPU 源依赖；落地表不全时也保留原顺序。
    if (s->version_atom) return SPAN_VERSION;
    if (s->landing > s->nlr) return SPAN_LAND_TABLE;
    enum { SPAN_PROOF_LIMIT = 16 };
    unsigned count = 0;
    int has_cpu_span = 0;
    while (a < b && count++ < SPAN_PROOF_LIMIT) {
        const struct sync_span span = sync_next_span(s, a, b);
        if (!span.gpu_owned) {
            switch (mirror_sync_class(s, m, a, span.end)) {
                case RP_PERF_MIRROR_HOIST: has_cpu_span = 1; break;
                case RP_PERF_MIRROR_OVERLAP: return SPAN_EXACT_OVERLAP;
                case RP_PERF_MIRROR_FB_OVERFLOW: return SPAN_EXACT_OVERFLOW;
                case RP_PERF_MIRROR_FB_GW:
                case RP_PERF_MIRROR_FB_LAND: return SPAN_CPU_LAND_OR_GW;
                default: return SPAN_UNKNOWN;
            }
        }
        a = span.end;
    }
    if (a != b) return SPAN_SCAN_LIMIT;
    // 整串已受保护时交给整页免传路径，当前尝试不新建空前置段。
    return has_cpu_span ? SPAN_OK : SPAN_NO_CPU;
}

struct span_hoist_attempt {
    int source;
    enum span_hoist_outcome outcome;
    struct sync_cpu_uploads uploads;
};

static struct rp_xfer_note mirror_xfer_note(const struct shadow *s, const struct mirror *m, uint64_t lo,
                                            uint64_t hi, int result, const struct span_hoist_attempt *diag) {
    struct rp_xfer_note note = {.reason = "mirror-ordered", .buffer = m->buf, .begin = lo, .end = hi,
        .pool_epoch = rp_pool_mirror_epoch(s->mem, s->size), .mapping_epoch = nvn_dirty_mapping_generation()};
    const struct mirror_exact *x = m->exact;
    if (x && x->sub == rp_sub_serial()) note.ordered = x->ordered;
    if (!g_exact_pool || g_exact_pool != note.pool_epoch || g_exact_mapping != note.mapping_epoch) {
        note.reason = "mirror-alias-or-mapping";
        return note;
    } else if (diag && diag->outcome == SPAN_EXACT_OVERLAP) {
        note.reason = "mirror-main-or-ordered-span";
    } else if (result == RP_PERF_MIRROR_OVERLAP) {
        note.reason = g_exact_prefix ? "mirror-main-access" : "mirror-main-or-ordered";
    } else if (result == RP_PERF_MIRROR_FB_LAND) {
        note.reason = s->landing > s->nlr ? "mirror-landing-overflow" : "mirror-landing";
        for (int i = 0; i < s->nlr; i++) {
            const uint64_t a = s->lr[i].off, b = a + s->lr[i].len;
            if (a >= hi || b <= lo) continue;
            note.conflict_begin = a; note.conflict_end = b;
            break;
        }
    } else if (result == RP_PERF_MIRROR_FB_GW) {
        note.reason = "mirror-pending-gpu-write";
        for (int i = 0; i < s->ngw; i++) {
            const struct gpu_write *w = &s->gw[i];
            if (w->off >= hi || w->off + w->len <= lo) continue;
            note.conflict_begin = w->off; note.conflict_end = w->off + w->len;
            note.producer_sub = w->sub;
            break;
        }
    } else if (result == RP_PERF_MIRROR_FB_OVERFLOW) {
        note.reason = "mirror-proof-overflow";
    } else if (result == RP_PERF_MIRROR_FB_UNKNOWN || g_exact_unknown) {
        note.reason = "mirror-proof-unknown";
    }
    if (x && x->sub == rp_sub_serial() && !x->incomplete && (g_exact_guard || x->n <= EXACT_RANGES) &&
        (result == RP_PERF_MIRROR_OVERLAP || (diag && diag->outcome == SPAN_EXACT_OVERLAP))) {
        uint64_t a = lo;
        for (unsigned i = 0; a < hi && i < 16; i++) {
            const struct sync_span span = sync_next_span(s, a, hi);
            if (!span.gpu_owned) {
                unsigned first = g_exact_guard ? exact_first_range(x, a, 0) : 0;
                for (unsigned j = first; j < x->n; j++) {
                    const struct byte_range hit = x->ranges[j];
                    if (g_exact_guard && hit.lo >= span.end) break;
                    if (hit.hi <= a || hit.lo >= span.end) continue;
                    note.reason = "mirror-main-access";
                    note.conflict_begin = hit.lo; note.conflict_end = hit.hi;
                    return note;
                }
            }
            a = span.end;
        }
        if (a == hi && note.ordered && !x->coarse && !g_exact_unknown) note.reason = "mirror-ordered-prefix";
    }
    return note;
}

#include "rp_cut_origin.inc"

#ifdef S2A_TEST_TREG_SCRUB
void rp_test_cut_origin(uint64_t addr) {
    if (!rp_cut_origin_enabled()) return;
    const uint8_t *mem = (const uint8_t *)(uintptr_t)addr;
    const uint64_t page = nvn_dirty_page_size();
    struct shadow s = {.mem = mem, .page0 = addr, .size = page, .span = nvn_dirty_span(mem, page)};
    uint64_t synced = 1;
    struct mirror m = {.synced = &synced};
    struct ind_history history = {.sub = rp_sub_serial() - 1, .overflow = 1};
    pthread_mutex_lock(&g_bmu);
    (void)ind_conflict(&m, 0, page); // missing history
    m.ind_history = &history;
    (void)ind_conflict(&m, 0, page); // prior submission wins over overflow
    history.sub = rp_sub_serial();
    (void)ind_conflict(&m, 0, page); // overflow
    history.overflow = 0;
    history.n = 1;
    history.accesses[0] = (struct ind_access){{page, 2 * page}, IND_INDEX};
    (void)ind_conflict(&m, 0, page); // touching endpoints are disjoint
    cut_main_touch(&m, s.size, 0, page);
    cut_origin_record(&s, &m, 0, page, nvn_dirty_now()); // tracked entry generation, stale on this mirror
    free(m.cut_main);
    pthread_mutex_unlock(&g_bmu);
}
#endif

static void cut_origin_reset(void) {
    if (__atomic_exchange_n(&cut_enabled, 0, __ATOMIC_RELAXED) && nvn_dirty_cut_observe)
        nvn_dirty_cut_observe(0);
    cut_ready = 0;
    track_ind_history = ind_mode != 0;
    memset(&cut_window, 0, sizeof cut_window);
    memset(cut_ind_unknown, 0, sizeof cut_ind_unknown);
}

// 弱链接[replay]：rp_draw_sync_role
__typeof__(rp_draw_sync_role) rp_draw_sync_role __attribute__((weak));
static int g_sync_record_diag = -1;
// 关着时两处内联都用常量 NULL，原同步路径不做统计、不为统计重扫区间。
static inline __attribute__((always_inline)) int sync_record_run(struct shadow *s, struct mirror *m,
        uint64_t lo, uint64_t hi, uint64_t *last, int classify, int result, struct span_hoist_attempt *diag, uint64_t stamp) {
    const int tracing = __builtin_expect(g_sync_record_diag > 0, 0) && rp_pass_is_open;
    const int was_open = (tracing || (ind_history_on() && rp_pass_is_open)) && rp_pass_is_open();
    if (result == RP_PERF_MIRROR_HOIST) *last = 0;
    nvn_gpu_cmd xc;
    if (__builtin_expect(g_xfer_buf_diag, 0) && rp_xfer_cmd_tagged) {
        const struct rp_xfer_note note = mirror_xfer_note(s, m, lo, hi, result, diag);
        xc = rp_xfer_cmd_tagged(last, &note);
    } else xc = rp_xfer_cmd(last);
    if (!xc) {
        if (diag) span_diag_note(diag->source, result == RP_PERF_MIRROR_HOIST ? SPAN_PRE_FAIL : diag->outcome,
                                diag->uploads);
        return 0;
    }
    if (ind_history_on() && was_open && !rp_pass_is_open()) {
        const unsigned role = ind_conflict(m, lo, hi);
        if (ind_mode) ++ind_stats.cuts[role];
        if (rp_cut_origin_enabled()) cut_origin_record(s, m, lo, hi, stamp);
    }
    if (tracing) {
        struct sync_cpu_uploads uploads = {0};
        if (!sync_write(xc, NULL, s, m, lo, hi, 0, &uploads)) return 0;
        if (diag) diag->uploads = uploads;
        const int role = rp_draw_sync_role ? rp_draw_sync_role() : RP_SYNC_OTHER;
        const int id = RP_PERF_SYNC_RECORD + role * RP_SYNC_FIELDS;
        rp_perf_add(id + (was_open ? RP_SYNC_OPEN : RP_SYNC_CLOSED), 1);
        if (was_open && !rp_pass_is_open()) rp_perf_add(id + RP_SYNC_CUT, 1);
        rp_perf_add(id + RP_SYNC_UPLOAD_BYTES, uploads.bytes);
    } else if (!sync_write(xc, NULL, s, m, lo, hi, 0, diag ? &diag->uploads : NULL)) return 0;
    if (classify) {
        if (result == RP_PERF_MIRROR_HOIST && !rp_pass_is_open()) {
            rp_perf_add(RP_PERF_P_CUT_XFER, 1);   // 前置段分配失败，主段仍然收了通道
            result = g_exact_guard ? RP_PERF_MIRROR_FB_OTHER : RP_PERF_MIRROR_FALLBACK;
            if (diag) diag->outcome = SPAN_PRE_FAIL;
        }
        rp_perf_add(result, 1);
        if (diag) {
            span_diag_note(diag->source, diag->outcome, diag->uploads);
            if (result == RP_PERF_MIRROR_HOIST)
                rp_perf_add(diag->source == RP_PERF_MIRROR_FB_GW ? RP_PERF_MIRROR_SPAN_GW : RP_PERF_MIRROR_SPAN_LAND, 1);
        }
    }
    return 1;
}

// Check the same upload run before sync_cpu_run can open a deferred page.
static int record_rot_upload_disjoint(const struct shadow *s, uint64_t lo, uint64_t hi) {
    if (s->inherit_sub || landing_hit(s, lo, hi)) return 0;
    for (int i = 0; i < s->ngw; i++) {
        const struct gpu_write *write = &s->gw[i];
        if (lo < write->off + write->len && write->off < hi) return 0;
    }
    const uintptr_t a = (uintptr_t)s->mem + lo, b = (uintptr_t)s->mem + hi;
    for (int i = 0; i < 2; i++)
        for (const struct mirror_deferred *d = s->m[i].deferred; d; d = d->next) {
            const uintptr_t begin = (uintptr_t)d->source.destination;
            if (a < begin + d->source.length && begin < b) return 0;
        }
    return 1;
}

static void record_rot_upload_proof(const struct shadow *s, struct mirror *m, uint64_t mapping, uint64_t backing,
                                    uint64_t first, uint64_t last, size_t page, int recorded, int legacy_missed) {
    if (!backing || mapping != nvn_dirty_mapping_generation() || backing != unique_backing_epoch(s)) return;
    struct land_rot_range_proof *proof = m->rot_range;
    if (!proof && g_rot_range_live < ROT_READY_COMPARE_MIRRORS) {
        proof = m->rot_range = calloc(1, sizeof *proof);
        if (proof) g_rot_range_live++;
    }
    if (!proof) {
        g_land_rot_range.unavailable++;
        return;
    }
    const uint64_t sub = rp_sub_serial();
    if (proof->sub != sub || proof->mapping != mapping || proof->backing != backing || proof->alias != alias_epoch) {
        proof->sub = sub;
        proof->mapping = mapping;
        proof->backing = backing;
        proof->alias = alias_epoch;
        proof->count = 0;
        proof->overflow = 0;
    }
    for (uint64_t k = first; k <= last;) {
        uintptr_t a = s->page0 + k * page;
        if (a < (uintptr_t)s->mem || a + page > (uintptr_t)s->mem + s->size) {
            k++;
            continue;
        }
        if (!nvn_dirty_page_armed(s->span, (const void *)a)) {
            g_land_rot_range.unarmed_pages++;
            k++;
            continue;
        }
        const uint64_t begin = k++;
        for (; k <= last; k++) {
            const uintptr_t b = s->page0 + k * page;
            if (b + page > (uintptr_t)s->mem + s->size ||
                !nvn_dirty_page_armed(s->span, (const void *)b)) break;
        }
        const uint64_t pages = k - begin;
        g_land_rot_range.proved_pages += pages;
        if (recorded) g_land_rot_range.recorded_pages += pages;
        if (legacy_missed) g_land_rot_range.legacy_missed_pages += pages;
        const uint64_t off = a - (uintptr_t)s->mem;
        const struct write_copy_span span = {off, off + pages * page};
        if (!proof->overflow && !record_rot_insert(proof->spans, &proof->count, ROT_READY_COMPARE_MAX, span)) {
            proof->overflow = 1;
            g_land_rot_range.overflow++;
        }
    }
}

// 锁内版：调用方已持有 g_bmu，mem/size 是调用方查好的池。一笔绘制常要解析 3~4 段（顶点流 + 存储缓冲），
// 逐段各抢一次全局锁时「找池取镜像」在重叠档读到 13.7–16.6 毫秒/帧（5627 次、每次约 2.4 微秒）——
// 大头是这把锁与完成线程（落地 GPU 写）互抢，所以另给批量入口，一笔绘制只抢一次。
// 把第 i..j 页（池内页号，含）这一串从游戏内存同步进镜像：先保护、取代号、再读；记下同步代号与所在提交（两条核对路共用）。
static inline int sync_cpu_run(struct shadow *s, struct mirror *m, const uint8_t *mem, uint64_t size, uint64_t i, uint64_t j) {
        const size_t ps = nvn_dirty_page_size();
        uintptr_t a = s->page0 + (uintptr_t)(i * ps), b = s->page0 + (uintptr_t)((j + 1) * ps);   // 这一串脏页，裁到池的范围
        if (a < (uintptr_t)mem) a = (uintptr_t)mem;
        if (b > (uintptr_t)mem + size) b = (uintptr_t)mem + size;
        const uint64_t lo = a - (uintptr_t)mem, hi = b - (uintptr_t)mem;
        const int range_diag = (g_rot_range_proof || g_rot_ready_diag) && s->rot_tracked && m->path == MP_LOG;
        const int legacy_missed = range_diag && (s->ngw || s->inherit_sub || s->m[0].deferred || s->m[1].deferred);
        const int disjoint = range_diag && record_rot_upload_disjoint(s, lo, hi);
        const uint64_t backing = disjoint ? unique_backing_epoch(s) : 0;
        const uint64_t mapping = backing ? nvn_dirty_mapping_generation() : 0;
        if (range_diag && !disjoint) g_land_rot_range.skipped_overlap_pages += j - i + 1;
        if ((s->m[0].deferred || s->m[1].deferred) &&
            !mirror_deferred_flush_span(s, a, b - a, NVN_DEFER_MIRROR_BORROW, -1)) return 0;
        nvn_dirty_protect((const void *)a, b - a); uint64_t st = nvn_dirty_now(); if (!st) st = 1;   // 先保护、取代号、再读
        uint64_t last = 0; for (uint64_t k = i; k <= j; k++) if (m->sub[k] > last) last = m->sub[k];
        if (mirror_read_hit(m, i, j)) last = rp_sub_serial();   // 干净读取也属于本次提交，不得在 GPU 读之前直写镜像
        // 本次提交里第一次同步这一串：镜像是 CPU 也能写的共享缓冲，直接写进去，不录成 GPU 上的拷贝（理由与真机读数见坑记录）。
        // 正在拷回的段数多于登记数（表满 16 段没记上）→ 说不清哪段在拷，按原口径整池退回录拷贝
        const int landing = landing_hit(s, lo, hi);
        int state = NVN_GPU_MIRROR_COHERENT;
        uint8_t *d = last != rp_sub_serial() && rp_fence_done(m->prev_fence) && !landing ? nvn_gpu_buf_cpu(m->buf) : NULL;
        if (d && nvn_gpu_mirror_state) {
            state = nvn_gpu_mirror_state(m->buf);
            // 非一致的 flush 会访问整颗原子。尚有写回登记时，不在 CPU 上改这份映射。
            if (state != NVN_GPU_MIRROR_COHERENT && (state == NVN_GPU_MIRROR_GPU_BUSY || s->ngw || !nvn_gpu_mirror_flush)) d = NULL;
        }
        if (d) {
            if (!sync_write(NULL, d, s, m, lo, hi, state == NVN_GPU_MIRROR_CPU_IDLE, NULL)) return 0;
            last = rp_sub_serial();
            rp_perf_add(RP_PERF_BUF_SYNC_DIRECT_KB, (b - a) / 1024);
        } else {
            // 证明针对实际写入的整组裁剪页，不能只看当前绑定请求的字节。
            const int classify = g_exact_on && last == rp_sub_serial() && rp_pass_is_open();
            const int result = classify ? mirror_sync_class(s, m, lo, hi) : RP_PERF_MIRROR_FALLBACK;
            if (__atomic_load_n(&g_span_hoist, __ATOMIC_RELAXED) > 0 &&
                (result == RP_PERF_MIRROR_FB_GW || result == RP_PERF_MIRROR_FB_LAND)) {
                struct span_hoist_attempt diag = {.source = result, .outcome = mirror_cpu_span_proof(s, m, lo, hi)};
                const int route = diag.outcome == SPAN_OK ? RP_PERF_MIRROR_HOIST : result;
                if (!sync_record_run(s, m, lo, hi, &last, classify, route, &diag, st)) return 0;
            } else if (!sync_record_run(s, m, lo, hi, &last, classify, result, NULL, st)) return 0;
        }
        if (backing) record_rot_upload_proof(s, m, mapping, backing, i, j, ps, !d, legacy_missed);
        for (uint64_t k = i; k <= j; k++) { m->synced[k] = st; m->sub[k] = last; }
        g_sync_bytes += b - a; g_sync_runs++; rp_perf_add(RP_PERF_BUF_SYNC_KB, (b - a) / 1024);
        return 1;
}
// Return the exclusive page boundary of this pending span, or of the
// uncovered run before the next one. The caller advances to that boundary.
static int record_rot_pending_run(const struct land_record_rot *rot, uint64_t first, uint64_t *until) {
    uint64_t covered = first;
    for (unsigned i = 0; i < rot->npending; i++) {
        const struct land_rot_pending pending = rot->pending[i];
        if (pending.first_page <= first && pending.end_page > covered) covered = pending.end_page;
        if (first < pending.first_page && pending.first_page < *until) *until = pending.first_page;
    }
    if (covered == first) return 0;
    if (covered < *until) *until = covered;
    return 1;
}

static int retained_page(const struct mirror *m, const struct mirror *inherited, uintptr_t address) {
    return (m->deferred && mirror_deferred_page(m, address)) ||
           (inherited && mirror_deferred_page(inherited, address));
}

static inline int sync_run(struct shadow *s, struct mirror *m, const uint8_t *mem, uint64_t size, uint64_t i, uint64_t j) {
    const int inflight = s->ngw && land_noresync_on();
    const struct mirror *inherited = s->inherit_sub && m == &s->m[s->inherit_mi] &&
                                     s->m[s->inherit_mi ^ 1].deferred ? &s->m[s->inherit_mi ^ 1] : NULL;
    if (!inflight && !m->deferred && !inherited && !s->record_rot) {
        return sync_cpu_run(s, m, mem, size, i, j);
    }
    const size_t ps = nvn_dirty_page_size();
    const int mi = (int)(m - s->m);
    uint64_t skipped = 0;
    const struct land_record_rot *rot = s->inherit_sub && m == &s->m[s->inherit_mi] ? s->record_rot : NULL;
    uint64_t until = i;
    for (uint64_t k = i; k <= j;) {
        if (k == until) {
            until = j + 1;
            if (rot && record_rot_pending_run(rot, k, &until)) {
                if (m->path == MP_LOG) { // resolve_log passes a run within one stale word.
                    const uint64_t count = until - k;
                    const uint64_t mask = count == 64 ? ~0ull : ((1ull << count) - 1) << (k & 63);
                    stale_clear_mask(m, k >> 6, mask);
                }
                skipped += (until - k) * ps;
                k = until;
                continue;
            }
        }
        uint64_t bytes = ps;
        const int retained = retained_page(m, inherited, s->page0 + k * ps);
        if (retained || (inflight && gw_covers_page(s, mi, k, ps, &bytes))) {
            // 没有 CPU 字节要搬，避免布防、取传输段和切通道。撤登记后恢复同步。
            if (m->path == MP_LOG) stale_clear(m, k);
            else if (!retained) m->synced[k] = 0;   // 仍在途的页暂不可当成已同步
            skipped += bytes;
            k++;
            continue;
        }
        const uint64_t first = k++;
        while (k < until && !retained_page(m, inherited, s->page0 + k * ps) &&
               !(inflight && gw_covers_page(s, mi, k, ps, &bytes))) k++;
        if (!sync_cpu_run(s, m, mem, size, first, k - 1)) return 0;
    }
    if (skipped) rp_perf_add(RP_PERF_BUF_SYNC_GW_KB, skipped / 1024);
    return 1;
}
static int resolve_part_locked(uint64_t addr, uint64_t len, const uint8_t *mem, uint64_t size, struct shadow *s, struct mirror *m, int count_resolve);
// 脏页追加日志这条路的解析（见 log_arm 一节）：不逐页比代号，只灌新事件、在旧页位图里求交。
static int resolve_log(uint64_t addr, uint64_t len, const uint8_t *mem, uint64_t size, struct shadow *s, struct mirror *m) {
    rp_perf_add(RP_PERF_RES_N, 1);
    struct log_fill f = {s, m, 0};
    if (!mirror_log_read(&f)) {
        rp_perf_add(RP_PERF_BUF_LOG_EV, f.n);
        if (!log_rebuild(s, m)) { log_drop(m); return resolve_part_locked(addr, len, mem, size, s, m, 0); }
    } else rp_perf_add(RP_PERF_BUF_LOG_EV, f.n);
    const size_t ps = nvn_dirty_page_size();
    const uint64_t p = ((uintptr_t)addr - s->page0) / ps, q = ((uintptr_t)addr + len - 1 - s->page0) / ps;
    const int prove = s->rot_tracked && !s->ngw && !s->inherit_sub && !s->m[0].deferred && !s->m[1].deferred;
    const uint64_t mapping = prove ? nvn_dirty_mapping_generation() : 0;
    const int diag = s->rot_tracked && g_rot_ready_diag;
    uint64_t words = 0, pages = 0;
    for (uint64_t w = p >> 6; w <= q >> 6;) {   // 每次跳到下一个非零字：汇总字为 0 的整 4096 页一步跨过
        const uint64_t sw = w >> 6, sbits = m->stale_sum[sw] >> (w & 63);
        words++;
        if (!sbits) { w = (sw + 1) << 6; continue; }
        w += (uint64_t)__builtin_ctzll(sbits);
        if (w > q >> 6) break;
        uint64_t bits = m->stale[w];
        if (w == p >> 6) bits &= ~0ull << (p & 63);
        if (w == q >> 6 && (q & 63) != 63) bits &= (1ull << ((q & 63) + 1)) - 1;
        while (bits) {   // 字内连续的旧页成一串同步
            const uint64_t i = (w << 6) + (uint64_t)__builtin_ctzll(bits);
            uint64_t j = i; while (j + 1 <= q && j + 1 < ((w + 1) << 6) && (bits >> ((j + 1) & 63) & 1)) j++;
            if (!sync_run(s, m, mem, size, i, j)) return 0;
            pages += j - i + 1;
            const uint64_t mask = j - i == 63 ? ~0ull : ((1ull << (j - i + 1)) - 1) << (i & 63);
            for (uint64_t k = i; k <= j; k++) {   // 此刻只读的页才清：之后的写必然进日志；被并发解保护挡住的页留着，下次再同步
                if ((m->stale[w] >> (k & 63) & 1) &&
                    nvn_dirty_page_armed(s->span, (const void *)(s->page0 + (uintptr_t)(k * ps)))) stale_clear(m, k);
            }
            bits &= ~mask;
            if (diag && !m->rot_ready) {
                // Prior established proofs retain the reason that emptied
                // them. Before the first proof, record the last sync outcome.
                if (!prove) m->rot_ready_missing = READY_SYNC_BLOCKED;
                else if (m->stale[w] & mask) m->rot_ready_missing = READY_SYNC_UNARMED;
                else m->rot_ready_missing = READY_SYNC_PARTIAL;
            }
            if (prove && !(m->stale[w] & mask)) {
                const uintptr_t lo = s->page0 + i * ps, hi = s->page0 + (j + 1) * ps;
                // Only complete host pages belong in the proof.
                const uintptr_t first = lo < (uintptr_t)mem ? lo + ps : lo;
                const uintptr_t end = hi > (uintptr_t)mem + size ? hi - ps : hi;
                if (first < end) record_rot_ready_add(m, mapping, first - (uintptr_t)mem, end - (uintptr_t)mem);
            }
        }
        w++;
    }
    rp_perf_add(RP_PERF_BUF_LOG_WORDS, words);
    if (pages) { rp_perf_add(RP_PERF_BUF_SLOW_N, 1); rp_perf_add(RP_PERF_BUF_PAGES_N, pages); } else rp_perf_add(RP_PERF_BUF_FAST_N, 1);
    return 1;
}
static int g_res_tm = -1; static unsigned g_res_tmk;
static uint64_t res_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static int resolve_part_locked(uint64_t addr, uint64_t len, const uint8_t *mem, uint64_t size,
                               struct shadow *s, struct mirror *m, int count_resolve) {
    if (g_res_tm < 0 || !(++g_res_tmk & 255)) g_res_tm = nvn_plat_flag("nvk_res_tm", 0) != 0;
    const uint64_t q0 = g_res_tm ? res_now() : 0;
    if (count_resolve) rp_perf_add(RP_PERF_RES_N, 1);
    if (!s) s = shadow_get(mem, size);
    if (!s) return 0;
    if (!m) m = mirror_pick(s, addr - (uint64_t)(uintptr_t)mem, len, NULL);
    size_t ps = nvn_dirty_page_size();
    uint64_t p = ((uintptr_t)addr - s->page0) / ps, q = ((uintptr_t)addr + len - 1 - s->page0) / ps, n = q - p + 1;
    uint64_t now0 = nvn_dirty_now();
    uint64_t map0 = nvn_dirty_mapping_generation();   // 跟踪的区间有增减 / 换底：代际变，快路径作废
    if (m->seen_ok && m->seen_map == map0 && !nvn_dirty_tracking_unreliable()) {
        // 快路径：要用的每一页都在「全局写代号 = 现在这个值」时核对过（核对过 = 当时是干净的或当场同步了），之后没有任何写。
        // 必须按页记：只记「镜像上次核对时的代号」不够——上次核对的是别的页，这几页可能在那之前就脏了（11-11 真机：镜头一动几何全碎）
        int all = 1; for (uint64_t i = p; i <= q; i++) if (!m->synced[i] || m->checked[i] != now0) { all = 0; break; }
        if (all) { rp_perf_add(RP_PERF_BUF_FAST_N, 1); if (q0) rp_perf_add(RP_PERF_RES_FIND_NS, res_now() - q0); return 1; }
    }
    uint64_t stack[256], *gens = n <= 256 ? stack : malloc((size_t)n * sizeof *gens);
    long got = gens ? nvn_dirty_page_gens(nvn_dirty_span((const void *)(uintptr_t)addr, (size_t)len), (const void *)(uintptr_t)addr, (size_t)len, gens, (size_t)n) : -1;
    int tracked = got == (long)n;   // 没被写跟踪的池：见 page_fresh
    if (tracked) { rp_perf_add(RP_PERF_BUF_SLOW_N, 1); rp_perf_add(RP_PERF_BUF_PAGES_N, n); } else rp_perf_add(RP_PERF_BUF_NOSPAN_N, 1);
    const uint64_t sub0 = rp_sub_serial(); uint64_t synced_pages = 0;
    for (uint64_t i = p; i <= q;) {
        if (page_fresh(s, m, i, tracked, gens, p, sub0)) { i++; continue; }
        uint64_t j = i; while (j + 1 <= q && !page_fresh(s, m, j + 1, tracked, gens, p, sub0)) j++;
        if (!sync_run(s, m, mem, size, i, j)) {
            if (gens != stack) free(gens);
            return 0;
        }
        synced_pages += j - i + 1;
        i = j + 1;
    }
    if (!tracked && s->untracked && !synced_pages) rp_perf_add(RP_PERF_BUF_NOSPAN_FRESH_N, 1);   // 不受写跟踪、这一段本次提交里都同步过：免传
    if (gens != stack) free(gens);
    m->seen_ok = (uint8_t)tracked; m->seen_map = map0;
    for (uint64_t i = p; i <= q; i++) m->checked[i] = now0;   // now0 取在读各页代号之前：这之后才写的页，代号已经不等于 now0
    if (q0) rp_perf_add(RP_PERF_RES_LA_NS, res_now() - q0);
    return 1;
}
static int resolve_inner(uint64_t addr, uint64_t len, const uint8_t *mem, uint64_t size, struct shadow *s, struct mirror *m) {
    if (m->path == MP_LOG) return resolve_log(addr, len, mem, size, s, m);
    return resolve_part_locked(addr, len, mem, size, s, m, 1);   // 日志不可用（不受写跟踪 / 重叠池 / 跟踪不可靠 / 开关关）
}
static __attribute__((noinline)) void mirror_admit_resolved(const struct shadow *s, struct mirror *m,
                                                           uint64_t addr, uint64_t len, int readonly) {
    if (readonly) { m->admit.readonly = 1; return; }
    const size_t ps = nvn_dirty_page_size();
    const uint64_t first = (addr - s->page0) / ps;
    const uint64_t last = (addr + len - 1 - s->page0) / ps;
    if (!m->admit.untyped || first < m->admit.first) m->admit.first = first;
    if (!m->admit.untyped || last > m->admit.last) m->admit.last = last;
    m->admit.untyped = 1;
}

static int resolve_locked(uint64_t addr, uint64_t len, const uint8_t *mem, uint64_t size,
                          int readonly, enum rp_buf_first_origin origin, int uniform_slot) {
    struct shadow *s = shadow_get(mem, size);
    if (!s) { g_exact_unknown = 1; return 0; }
    const uint64_t offset = addr - (uintptr_t)mem;
    if (__builtin_expect(record_rot_on_locked(), 0)) record_rot_first_touch(s, offset, len, origin);
    // 整段先选一次镜像：未落地的 GPU 写可能只覆盖其中一个摘要块。
    struct mirror *m = mirror_pick(s, offset, len, NULL);
    // 虚拟地址上的 CPU 写不经过物理地址的页保护。提交内首次访问这份镜像时
    // 将对应物理页置旧，按实际绑定范围按需同步，其余页沿用物理池的脏页日志。
    if (alias_count && m->alias_sub != rp_sub_serial()) {
        for (size_t i = 0; i < alias_count; i++) {
            const struct buf_alias *a = &aliases[i];
            if (a->pool == (uintptr_t)mem) alias_stale(s, m, a->phys, a->hi - a->lo);
        }
        m->alias_sub = rp_sub_serial();
    }
    int ok = resolve_inner(addr, len, mem, size, s, m);
    if (__builtin_expect(g_land_admit_diag, 0)) mirror_admit_resolved(s, m, addr, len, readonly && ok);
    if (ok) {
        const size_t ps = nvn_dirty_page_size();
        uint64_t lo = ((uintptr_t)addr - s->page0) / ps, hi = ((uintptr_t)addr + len - 1 - s->page0) / ps;
        mirror_note_read(m, lo, hi);
        // 按整个绑定范围记读，着色器实际用了其中哪些字节不用猜。
        const uint64_t off = addr - (uintptr_t)mem;
        if (ind_history_on()) {
            int role = uniform_slot ? RP_SYNC_CBUF : rp_draw_sync_role ? rp_draw_sync_role() : RP_SYNC_OTHER;
            ind_touch(m, off, off + len, role);
            if (rp_cut_origin_enabled()) cut_main_touch(m, s->size, off, off + len);
        }
        mirror_track_order(m, s->size, off, off + len, MIRROR_MAIN);
    } else g_exact_unknown = 1;
    return ok;
}
// 宿主用例的替身钩子（弱符号，生产里没有实现）：返回非 0 时解析一律失败，
// 用来构造「准备阶段给不出镜像」这条只能靠故障注入覆盖的路径。
int rp_test_buf_resolve_block(void) __attribute__((weak));

int rp_buf_resolve_tagged(uint64_t addr, uint64_t len, nvn_gpu_buf *buf, uint64_t *off,
                          int readonly, enum rp_buf_first_origin origin) {
    if (rp_test_buf_resolve_block && rp_test_buf_resolve_block()) { mirror_unknown_address(); return 0; }
    addr = buf_address(addr, len);
    const uint8_t *mem; uint64_t size;
    if (!len || !rp_pool_find(addr, len, &mem, &size)) {
        if (len) mirror_unknown_address();
        nvn_unimpl("buf", "address_outside_pools", (const void *)(uintptr_t)addr);
        return 0;
    }
    pthread_mutex_lock(&g_bmu);
    int r = resolve_locked(addr, len, mem, size, readonly, origin, 0);
    if (r) {
        struct shadow *s = shadow_get(mem, size);
        if (s) {
            struct mirror *m = mirror_pick(s, addr - (uint64_t)(uintptr_t)mem, len, NULL);
            if (buf) *buf = m->buf;
            if (off) *off = addr - (uint64_t)(uintptr_t)mem;
        } else r = 0;
    }
    pthread_mutex_unlock(&g_bmu);
    return r;
}
int rp_buf_resolve(nvn_gpu_cmd c, uint64_t addr, uint64_t len, nvn_gpu_buf *buf, uint64_t *off) {
    (void)c;
    return rp_buf_resolve_tagged(addr, len, buf, off, 0, RP_BUF_FIRST_OTHER);
}

int rp_buf_resolve_readonly(nvn_gpu_cmd c, uint64_t addr, uint64_t len, nvn_gpu_buf *buf, uint64_t *off) {
    (void)c;
    return rp_buf_resolve_tagged(addr, len, buf, off, 1, RP_BUF_FIRST_OTHER);
}

// 批量：一次抢锁解析多段（顶点流 / 存储缓冲），成功写 1、失败写 0。
static void resolve_multi_chunk(int n, const uint64_t *guest, const uint64_t *len, nvn_gpu_buf *buf,
                                uint64_t *off, unsigned char *ok, enum rp_buf_first_origin origin, uint64_t uniform_slots) {
    uint64_t addr[16];
    for (int i = 0; i < n; i++) addr[i] = buf_address(guest[i], len[i]);
    const uint8_t *mem[16]; uint64_t size[16];
    for (int i = 0; i < n; i++) { mem[i] = NULL; size[i] = 0; ok[i] = 0; if (len[i]) rp_pool_find(addr[i], len[i], &mem[i], &size[i]); }
    const uint64_t w0 = (g_res_tm && n) ? res_now() : 0;
    pthread_mutex_lock(&g_bmu);
    if (w0) rp_perf_add(RP_PERF_RES_LW_NS, res_now() - w0);
    for (int i = 0; i < n; i++) {
        if (!mem[i]) { if (len[i]) g_exact_unknown = 1; continue; }
        struct shadow *s = shadow_get(mem[i], size[i]);
        if (!s) { g_exact_unknown = 1; continue; }
        if (!resolve_locked(addr[i], len[i], mem[i], size[i], 0, origin, (uniform_slots >> i) & 1)) continue;
        struct mirror *m = mirror_pick(s, addr[i] - (uint64_t)(uintptr_t)mem[i], len[i], NULL);
        buf[i] = m->buf; off[i] = addr[i] - (uint64_t)(uintptr_t)mem[i]; ok[i] = 1;
    }
    pthread_mutex_unlock(&g_bmu);
}
int rp_buf_resolve_batch(int n, const uint64_t *addr, const uint64_t *len, nvn_gpu_buf *buf, uint64_t *off,
                                unsigned char *ok, enum rp_buf_first_origin origin, uint64_t uniform_slots) {
    // Storage bindings can exceed the 16 vertex streams. Resolve every item;
    // the fixed scratch arrays bound each lock acquisition, not the request.
    while (n > 0) {
        int count = n < 16 ? n : 16;
        resolve_multi_chunk(count, addr, len, buf, off, ok, origin, uniform_slots);
        uniform_slots >>= count;
        n -= count; addr += count; len += count; buf += count; off += count; ok += count;
    }
    return 1;
}

int rp_buf_resolve_multi_tagged(int n, const uint64_t *addr, const uint64_t *len, nvn_gpu_buf *buf, uint64_t *off,
                                unsigned char *ok, enum rp_buf_first_origin origin) {
    return rp_buf_resolve_batch(n, addr, len, buf, off, ok, origin, 0);
}
int rp_buf_resolve_multi(int n, const uint64_t *addr, const uint64_t *len, nvn_gpu_buf *buf, uint64_t *off, unsigned char *ok) {
    return rp_buf_resolve_multi_tagged(n, addr, len, buf, off, ok, RP_BUF_FIRST_OTHER);
}

// Only warm already-used, physically identified mirrors with reliable dirty
// tracking. Do not select a new bank, mark a future GPU read, or return a
// binding. Consumption will canonicalize the address and choose its bank again.
void rp_buf_pre_resolve_indirect(int n, const uint64_t *addr, const uint64_t *len) {
    if (!rp_pool_snapshot_key || nvn_dirty_tracking_unreliable()) return;
    const uint64_t sub = rp_sub_serial();
    for (int start = 0; start < n; start += 16) {
        const int end = n - start < 16 ? n : start + 16;
        pthread_mutex_lock(&g_bmu);
        for (int i = start; i < end; i++) {
            uint64_t key, epoch;
            if ((len[i] != 16 && len[i] != 20) || (addr[i] & 3) || addr[i] > UINT64_MAX - len[i] ||
                rp_pool_snapshot_key(addr[i], (size_t)len[i], &key, &epoch)) continue;
            struct shadow *s = nvn_hm_get(&g_shadow, &key);
            if (!s || s->failed || !s->span ||
                s->defer_sub == sub || s->inherit_sub || s->record_rot ||
                s->m[0].deferred || s->m[1].deferred || s->landing > s->nlr) continue;
            // Even another virtual address can write a physical page without
            // hitting its dirty tracker. Leave aliased pools to consumption.
            int aliased = 0;
            for (size_t k = 0; k < alias_count && !aliased; k++)
                aliased = aliases[k].pool == key ||
                    (addr[i] < aliases[k].hi && addr[i] + len[i] > aliases[k].lo);
            if (aliased) continue;
            const uint64_t lo = addr[i] - key, hi = lo + len[i];
            if (landing_hit(s, lo, hi)) continue;
            if (gpu_write_hit(s, lo, hi) || (s->version_atom && s->version_sub != sub)) continue;
            struct mirror *m = &s->m[s->version_atom ? s->version_mi : g_mirror_cur];
            if (!m->buf || m->use_sub != sub) continue;
            if (!resolve_inner(addr[i], len[i], s->mem, s->size, s, m)) break;
        }
        pthread_mutex_unlock(&g_bmu);
    }
}

void rp_buf_pool_gone(const void *mem) {
    uint64_t k = (uint64_t)(uintptr_t)mem;
    char said[192]; said[0] = 0;
    pthread_mutex_lock(&g_bmu);
    size_t kept = 0;
    for (size_t i = 0; i < alias_count; i++)
        if (aliases[i].pool != k) aliases[kept++] = aliases[i];
    alias_count = kept;
    __atomic_store_n(&aliases_live, kept != 0, __ATOMIC_RELEASE);
    struct shadow *s = nvn_hm_del(&g_shadow, &k);
#ifdef S2A_GPU_LAND_TEST
    extern void rp_test_pool_gone(void);
    rp_test_pool_gone();
#endif
    if (s) {
        while (s->landing) pthread_cond_wait(&g_land_cv, &g_bmu);   // 等待不持锁，允许落地完成；返回后调用方才可解除映射
        // 等待之后再判窗口：等的时候窗口可能已经收了。镜像缓冲是后端自己的存储（不是游戏内存的别名），晚放不碍调用方解除映射
        const int defer = g_hold && !pthread_equal(g_hold_tid, pthread_self());
        const int nb = (s->m[0].buf != NULL) + (s->m[1].buf != NULL);
        shadow_free(s, defer);
        if (defer && nb) {   // 只记前几次和 2 的幂次的累计数：真机上这条每次都意味着一次本来会撞契约违规的销毁
            const uint64_t n = (g_limbo_total += (uint64_t)nb);
            if (n <= 8 || !(n & (n - 1))) snprintf(said, sizeof said, "池销毁撞上回放窗口：池 %p 的 %d 份镜像缓冲延到提交收尾再放（累计 %llu 份）", mem, nb, (unsigned long long)n);
        }
    }
    pthread_mutex_unlock(&g_bmu);
    if (said[0]) nvn_plat_log(NVN_PLAT_LOG_INFO, "buf", said);
}
void rp_buf_hold_begin(void) {
    (void)rp_ind_extent_mode();
    const int exact = rp_pass_is_open && rp_pool_mirror_epoch && nvn_plat_flag("nvk_mirror_disjoint", 0) != 0;
    const int sync_diag = nvn_plat_flag("nvk_sync_record_diag", 0) == 1;
    pthread_mutex_lock(&g_bmu);
    g_sync_record_diag = sync_diag;
    if (!cut_ready) {
        const int enabled = nvn_plat_flag("nvk_cut_origin_diag", 0) == 1;
        if (enabled && nvn_dirty_cut_observe) nvn_dirty_cut_observe(1);
        __atomic_store_n(&cut_enabled, enabled, __ATOMIC_RELAXED);
        track_ind_history = ind_mode || enabled;
        cut_ready = 1;
    }
    if (rp_cut_origin_enabled()) {
        cut_entry_gen = nvn_dirty_now();
        cut_mapping = nvn_dirty_mapping_generation();
        if (nvn_dirty_cut_scope) nvn_dirty_cut_scope(NVN_CUT_HOST);
    }
    g_hold = 1; g_hold_tid = pthread_self();
    g_exact_on = exact; g_exact_unknown = 0;
    g_xfer_buf_diag = rp_pool_mirror_epoch && rp_xfer_diag_enabled && rp_xfer_diag_enabled();
    if (exact || g_xfer_buf_diag) {
        if (g_exact_guard < 0) g_exact_guard = nvn_plat_flag("nvk_mirror_exact_guard", 0) != 0;
        if (__atomic_load_n(&g_span_hoist, __ATOMIC_RELAXED) < 0)
            __atomic_store_n(&g_span_hoist, nvn_plat_flag("nvk_mirror_span_hoist", 0) != 0, __ATOMIC_RELAXED);
        g_exact_pool = rp_pool_mirror_epoch(NULL, 0);
        g_exact_mapping = nvn_dirty_mapping_generation();
    }
    if (exact && g_exact_guard && g_prefix_config < 0)
        g_prefix_config = nvn_plat_flag("nvk_mirror_prefix_hoist", 0) != 0;
    g_exact_prefix = exact && g_exact_guard && g_prefix_config > 0;
    pthread_mutex_unlock(&g_bmu);
}
void rp_buf_hold_end(void) {
    nvn_gpu_buf *take = NULL; int n = 0;
    pthread_mutex_lock(&g_bmu);
    if (rp_cut_origin_enabled() && nvn_dirty_cut_scope) nvn_dirty_cut_scope(NVN_CUT_UNKNOWN);
    g_hold = 0; g_exact_on = 0; g_xfer_buf_diag = 0;
    if (g_nlimbo) { take = g_limbo; n = g_nlimbo; g_limbo = NULL; g_nlimbo = g_climbo = 0; }
    pthread_mutex_unlock(&g_bmu);
    for (int i = 0; i < n; i++) nvn_gpu_buf_release(take[i], NULL, NULL);   // 后端按引用计数退役：已被命令登记的缓冲留到段完成
    free(take);
}
nvn_gpu_buf rp_buf_for_null_storage(void) {
    pthread_mutex_lock(&g_bmu);
    if (!g_null_storage) {
        // 对齐 Ryujinx DescriptorSetUpdater：不支持 nullDescriptor 时，未使用的缓冲绑定用 64 KiB 物理对象。
        // 只初始化一次；着色器写入后不承诺内容仍为零，也不把写入落到任何 guest 地址。
        void *zero = calloc(1, 0x10000);
        nvn_gpu_err err = {0};
        if (!zero || !nvn_gpu_ok(nvn_gpu_buf_create(0x10000, NVN_GPU_MEM_SHARED, zero, &g_null_storage, &err))) {
            g_null_storage = NULL;
            if (nvn_unimpl("gpu", "null_storage_create", NULL) == 1 && err.why[0]) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err.why);
        }
        free(zero);
    }
    nvn_gpu_buf result = g_null_storage;
    pthread_mutex_unlock(&g_bmu); return result;
}

void rp_buf_reset(void) {
    pthread_mutex_lock(&g_bmu);
    // 收尾也不能释放正在被锁外拷贝引用的镜像；等待期间表可能变化，醒来重新扫描。
    for (;;) {
        int landing = 0;
        for (uint32_t i = 0; i < g_shadow.cap; i++) { struct shadow *s = g_shadow.vals[i]; if (s && s->landing) { landing = 1; break; } }
        if (!landing) break;
        pthread_cond_wait(&g_land_cv, &g_bmu);
    }
    for (uint32_t i = 0; i < g_shadow.cap; i++) { struct shadow *s = g_shadow.vals[i]; if (s) shadow_free(s, 0); }
    for (int i = 0; i < g_nlimbo; i++) nvn_gpu_buf_release(g_limbo[i], NULL, NULL);   // 收尾：没配上 end 的窗口里延后的缓冲也放掉
    free(g_limbo); g_limbo = NULL; g_nlimbo = g_climbo = 0; g_hold = 0; g_exact_on = 0;
    if (g_null_storage) nvn_gpu_buf_release(g_null_storage, NULL, NULL);
    g_null_storage = NULL;
    free(aliases); aliases = NULL; alias_count = alias_cap = 0;
    __atomic_store_n(&aliases_live, 0, __ATOMIC_RELEASE);
    free(g_shadow.keys); free(g_shadow.vals); nvn_hm_init(&g_shadow, 8); g_mirror_cur = 0;
    g_land_noresync = -1; g_exact_guard = -1; g_prefix_config = -1;
    g_sync_record_diag = -1;
    cut_origin_reset();
    if (__atomic_exchange_n(&g_span_hoist, -1, __ATOMIC_RELAXED) > 0) {
        __atomic_fetch_add(&g_span_diag_seq, 1, __ATOMIC_SEQ_CST);
        for (unsigned i = 0; i < SPAN_SOURCES; i++)
            for (unsigned j = 0; j < SPAN_DIAG_FIELDS; j++)
                __atomic_store_n(&g_span_diag.value[i][j], 0, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&g_span_diag.session, 1, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&g_span_diag_seq, 1, __ATOMIC_SEQ_CST);
    }
    if (land_diag_active()) {
        memset(g_land_account, 0, sizeof g_land_account);
        memset(g_land_pools, 0, sizeof g_land_pools);
        memset(g_land_reads, 0, sizeof g_land_reads);
        g_land_invalidate_calls = g_land_invalidate_bytes = 0;
    }
    memset(&g_land_probe, 0, sizeof g_land_probe);
    memset(&g_land_defer, 0, sizeof g_land_defer);
    memset(&g_land_admit, 0, sizeof g_land_admit);
    memset(&g_land_rot, 0, sizeof g_land_rot);
    memset(&g_land_rot_ready, 0, sizeof g_land_rot_ready);
    memset(&g_land_rot_range, 0, sizeof g_land_rot_range);
    memset(&g_land_publish, 0, sizeof g_land_publish);
    memset(&g_land_rot_reject, 0, sizeof g_land_rot_reject);
    memset(g_rot_accepted, 0, sizeof g_rot_accepted);
    g_rot_prev_mp = g_rot_prev_probe_mp = 0;
    g_rot_config = -1;
    g_rot_ready_diag = g_rot_range_proof = g_rot_protected_publish = 0;
    g_land_admit_diag = 0;
    if (rp_buf_land_guard_active()) alias_epoch++;
    __atomic_store_n(&g_land_flags, -1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_bmu);
}
void rp_buf_stats(uint64_t *bytes, uint64_t *runs) { pthread_mutex_lock(&g_bmu); if (bytes) *bytes = g_sync_bytes; if (runs) *runs = g_sync_runs; pthread_mutex_unlock(&g_bmu); }
int rp_buf_mirrors(void) { pthread_mutex_lock(&g_bmu); int n = (int)g_shadow.n; pthread_mutex_unlock(&g_bmu); return n; }

// ---------- 缓冲类命令：只改游戏内存（见文件头）----------
static int in_pool(uint64_t a, uint64_t n) { return n && rp_pool_find(a, n, NULL, NULL); }
// 回放时在 CPU 上改游戏缓冲内容的三个命令：改一次代号加一（rp_draw 的段内常量缓冲切片按它失效）
uint64_t rp_cpu_write_gen;
// 写入区间日志（开关 nvk_slc_gen 用）：只记这三个命令改写过的 [a, b)，给「暂存片还能不能用」逐区间判定。
// 用全局写代号判会让所有区间一起作废；按区间判的话，每帧固定的那几块常量缓冲（内容没变）就能一直用同一片暂存。
enum { WL_N = 128 };
static struct wl_ent { uint64_t seq, a, b; } g_wl[WL_N];
static uint64_t g_wl_seq, g_wl_put;
uint64_t rp_write_mark(void) { return g_wl_seq; }
void rp_write_note(uint64_t a, uint64_t n) {
    a = buf_address(a, n);
    g_wl[g_wl_put].seq = ++g_wl_seq; g_wl[g_wl_put].a = a; g_wl[g_wl_put].b = a + n; g_wl_put = (g_wl_put + 1) % WL_N;
    buf_invalidate_written(a, n);   // 不受写跟踪的池靠这条知道「回放自己改了哪几页」（受跟踪的池由写跟踪看到）
}
// mark 之后有没有人写过和 [a, a+n) 重叠的区间。只顺着记号扫「mark 之后的那几条」——
// 一帧要问 8000 次左右，扫满 128 条就是一百万次比较（实测这样做的缓存反而更慢）。
// 日志绕一圈（mark 太旧、记录已被覆盖）时保守当作写过。
int rp_write_touched(uint64_t mark, uint64_t a, uint64_t n) {
    const uint64_t seq = __atomic_load_n(&g_wl_seq, __ATOMIC_RELAXED);
    if (mark == seq) return 0;
    if (seq - mark > WL_N) return 1;
    a = buf_address(a, n);
    const uint64_t b = a + n;
    for (uint64_t s = mark + 1; s <= seq; s++) {   // 第 s 次写入放在下标 (s-1)%WL_N（rp_write_note 的写法）
        const struct wl_ent *w = &g_wl[(s - 1) % WL_N];
        if (w->seq == s && w->a < b && a < w->b) return 1;
    }
    return 0;
}
// [addr, addr+len) 与还没落地的 GPU 写相交吗（登记着的、正在锁外拷回的；表满说不清的按相交算）。线程：[提交]
int rp_buf_gpu_pending(uint64_t addr, uint64_t len) {
    if (!len || !__atomic_load_n(&g_gw_live, __ATOMIC_ACQUIRE)) return 0;
    addr = buf_address(addr, len);
    const uint8_t *mem; uint64_t size;
    if (!rp_pool_find(addr, len, &mem, &size)) return 0;
    uint64_t k = (uint64_t)(uintptr_t)mem, a = addr - k, b = a + len; int hit = 0;
    pthread_mutex_lock(&g_bmu);
    struct shadow *s = nvn_hm_get(&g_shadow, &k);
    if (s) {
        for (int i = 0; i < s->ngw && !hit; i++) hit = s->gw[i].off < b && a < s->gw[i].off + s->gw[i].len;
        if (!hit) hit = s->landing > s->nlr;
        for (int i = 0; i < s->nlr && !hit; i++) hit = s->lr[i].off < b && a < s->lr[i].off + s->lr[i].len;
    }
    pthread_mutex_unlock(&g_bmu);
    return hit;
}

// 三条 CPU 改游戏内存的命令遇到还没落地的 GPU 写（#1022、#697）：CPU 现在读写游戏内存，读到的是 GPU 写之前的旧内容；写进去的又会被稍后的落地盖掉。
// 这时改在 GPU 上按提交顺序做（照 iOS mtl_sub_copy / mtl_sub_fill）：在镜像里拷 / 填 / 写，目标登记成本次提交的 GPU 写——镜像同步跳过它、段完成时落回游戏内存；
// 常量缓冲绑到这段时直接绑镜像（rp_draw.c）。不相交就返回 0，调用方照旧在 CPU 上做（绝大多数情况，零额外开销）。
// 独立缓冲传输夹具不链接资源回放，生产路径由 rp_res 提供诊断通知。
// 弱链接[replay]：rp_bc7_note_region
void rp_bc7_note_region(nvn_gpu_cmd c, nvn_gpu_tex storage, const tex_t *t) __attribute__((weak));

// 弱链接[replay]：rp_post_gpu_write_tagged
int rp_post_gpu_write_tagged(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t, uint32_t,
                             enum rp_land_origin, unsigned) __attribute__((weak));
static int gpu_dst_done(uint64_t d, uint64_t n, enum rp_land_origin origin, const char *what, const void *rec) {
    const int registered = rp_post_gpu_write_tagged ?
        rp_post_gpu_write_tagged(d, n, n, n, n, 1, 1, origin, 0) : rp_post_gpu_write(d, n);
    if (!registered) nvn_unimpl("buf", what, rec);   // 登记不上：结果留在镜像里、落不回游戏内存（记账，不静默）
    rp_cpu_write_gen++; rp_write_note(d, n); rp_gpu_wr_gen++;   // 目标内容变了（游戏内存要到落地才变）：段内切片表、整组沿用、base instance 批量表按它作废
    rp_perf_add(RP_PERF_BUF_GPU_ORDER_N, 1);
    return 1;
}
int rp_op_update_ub_gpu(nvn_gpu_cmd c, const void *a, const void *rec) {
    uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, (const uint8_t *)a + 8, 8);
    if (!c || !n || !in_pool(d, n) || !rp_buf_gpu_pending(d, n)) return 0;
    rp_pass_flush_tag(c, "gpu-update-uniform");
    nvn_gpu_buf db; uint64_t off;
    if (!rp_buf_resolve(c, d, n, &db, &off)) return 0;
    nvn_gpu_buf_write(c, db, off, (const uint8_t *)a + 16, n);
    return gpu_dst_done(d, n, RP_LAND_UPDATE, "update_gpu_write_note_failed", rec);
}
int rp_op_copy_b2b_gpu(nvn_gpu_cmd c, const void *a, const void *rec) {
    uint64_t s, d, n; memcpy(&s, a, 8); memcpy(&d, (const uint8_t *)a + 8, 8); memcpy(&n, (const uint8_t *)a + 16, 8);
    if (!c || !n || !in_pool(s, n) || !in_pool(d, n) || (!rp_buf_gpu_pending(s, n) && !rp_buf_gpu_pending(d, n))) return 0;
    s = buf_address(s, n); d = buf_address(d, n);
    if (s < d + n && d < s + n) { nvn_unimpl("buf", "copy_overlap_gpu_pending", rec); return 0; }   // 源目标重叠（GPU 拷贝不许）：照旧 CPU 做，记账
    rp_pass_flush_tag(c, "gpu-copy-buffer");
    nvn_gpu_buf sb, db; uint64_t so, doff;
    if (!rp_buf_resolve(c, s, n, &sb, &so) || !rp_buf_resolve(c, d, n, &db, &doff)) return 0;
    nvn_gpu_copy_buf(c, sb, so, db, doff, n);
    return gpu_dst_done(d, n, RP_LAND_COPY, "copy_gpu_write_note_failed", rec);
}
int rp_op_clear_buf_gpu(nvn_gpu_cmd c, const p_clear_buf *cb, const void *rec) {
    if (!c || !cb->size || !in_pool(cb->addr, cb->size) || !rp_buf_gpu_pending(cb->addr, cb->size)) return 0;
    if ((cb->addr | cb->size) & 3) { nvn_unimpl("buf", "clear_unaligned_gpu_pending", rec); return 0; }   // GPU 填充要 4 字节对齐：照旧 CPU 做，记账
    rp_pass_flush_tag(c, "gpu-clear-buffer");
    nvn_gpu_buf db; uint64_t off;
    if (!rp_buf_resolve(c, cb->addr, cb->size, &db, &off)) return 0;
    nvn_gpu_fill_buf(c, db, off, cb->size, cb->value);
    return gpu_dst_done(cb->addr, cb->size, RP_LAND_CLEAR, "clear_gpu_write_note_failed", rec);
}
void rp_op_update_ub(const void *a, const void *rec) {
    uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, (const uint8_t *)a + 8, 8);
    if (!n) return;
    if (!in_pool(d, n)) { nvn_unimpl("buf", "update_outside_pools", rec); return; }
    rp_ub_fill_fence(d, n);
    const int cut = rp_cut_origin_enabled() && nvn_dirty_cut_scope;
    const enum nvn_dirty_cut_source prior = cut ? nvn_dirty_cut_scope(NVN_CUT_UPDATE) : NVN_CUT_UNKNOWN;
    memcpy((void *)(uintptr_t)d, (const uint8_t *)a + 16, (size_t)n);
    if (cut) nvn_dirty_cut_scope(prior);
    rp_cpu_write_gen++; rp_write_note(d, n);
}
void rp_op_copy_b2b(const void *a, const void *rec) {
    uint64_t s, d, n; memcpy(&s, a, 8); memcpy(&d, (const uint8_t *)a + 8, 8); memcpy(&n, (const uint8_t *)a + 16, 8);
    if (!n) return;
    if (!in_pool(s, n) || !in_pool(d, n)) { nvn_unimpl("buf", "copy_outside_pools", rec); return; }
    rp_ub_fill_fence(d, n);
    const int cut = rp_cut_origin_enabled() && nvn_dirty_cut_scope;
    const enum nvn_dirty_cut_source prior = cut ? nvn_dirty_cut_scope(NVN_CUT_COPY) : NVN_CUT_UNKNOWN;
    memmove((void *)(uintptr_t)d, (const void *)(uintptr_t)s, (size_t)n);
    if (cut) nvn_dirty_cut_scope(prior);
    rp_cpu_write_gen++; rp_write_note(d, n);
}
void rp_op_clear_buf(const p_clear_buf *cb, const void *rec) {   // 32 位样式填充（不是按字节）
    if (!cb->size) return;
    if (!in_pool(cb->addr, cb->size)) { nvn_unimpl("buf", "clear_outside_pools", rec); return; }
    rp_ub_fill_fence(cb->addr, cb->size); uint8_t *p = (uint8_t *)(uintptr_t)cb->addr; uint64_t n = cb->size, i = 0; rp_cpu_write_gen++; rp_write_note(cb->addr, cb->size);
    const int cut = rp_cut_origin_enabled() && nvn_dirty_cut_scope;
    const enum nvn_dirty_cut_source prior = cut ? nvn_dirty_cut_scope(NVN_CUT_CLEAR) : NVN_CUT_UNKNOWN;
    for (; i + 4 <= n; i += 4) memcpy(p + i, &cb->value, 4);
    if (i < n) memcpy(p + i, &cb->value, (size_t)(n - i));
    if (cut) nvn_dirty_cut_scope(prior);
}

// 缓冲到贴图：未落地的 GPU 写在池镜像中，纯 CPU 源仍走上传入口（含格式转换）。
void rp_op_copy_b2t(nvn_gpu_cmd c, const p_copy_b2t *o, const void *rec) {
    const tex_t *t = o->tex;
    if (!t || !c) return;
    nvn_fmt_info fi;
    if (!nvn_fmt_info_of(t->d.format, &fi) || o->r.width <= 0 || o->r.height <= 0 || o->r.depth < 0) {
        nvn_unimpl("tex", "b2t_bad_format_or_region", rec); return;
    }
    uint32_t level = o->has_view && o->view.set_levels ? o->view.base_level : 0;
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    uint32_t layer0 = !is3d && o->has_view && o->view.set_layers ? o->view.min_layer : 0;
    uint32_t nz = o->r.depth ? (uint32_t)o->r.depth : 1;
    if (level >= (t->d.levels ? t->d.levels : 1u) || level >= 32) {
        nvn_unimpl("tex", "b2t_bounds", rec); return;
    }
    uint32_t w = t->d.width >> level, h = t->d.height >> level;
    if (!w) w = 1;
    if (!h || rp_fold_1d_target(t->d.target) != t->d.target) h = 1;
    uint32_t layers = is3d ? t->d.depth >> level : rp_tex_layer_count(t);
    if (is3d && !layers) layers = 1;
    uint64_t end_x = (uint64_t)(uint32_t)o->r.xoffset + (uint32_t)o->r.width;
    uint64_t end_y = (uint64_t)(uint32_t)o->r.yoffset + (uint32_t)o->r.height;
    if (o->r.xoffset < 0 || o->r.yoffset < 0 || o->r.zoffset < 0 ||
        end_x > w || end_y > h || (uint64_t)layer0 + (uint32_t)o->r.zoffset + nz > layers ||
        o->r.xoffset % fi.bw || o->r.yoffset % fi.bh ||
        (o->r.width % fi.bw && end_x != w) || (o->r.height % fi.bh && end_y != h)) {
        nvn_unimpl("tex", "b2t_bounds", rec); return;
    }
    uint64_t bytes = (((uint64_t)o->r.width + fi.bw - 1) / fi.bw) * fi.bytes;
    uint64_t rows = ((uint64_t)o->r.height + fi.bh - 1) / fi.bh;
    uint64_t row = o->row_stride ? o->row_stride : bytes;
    if (row < bytes || (!fi.expand && row % fi.bytes) ||
        row / fi.bytes > UINT32_MAX / fi.bw || row > UINT64_MAX / rows) {
        nvn_unimpl("tex", "b2t_bad_stride", rec); return;
    }
    uint64_t img = o->image_stride ? o->image_stride : row * rows;
    if (img < row * rows || img / row > UINT32_MAX / fi.bh || img > (UINT64_MAX - o->src) / nz) {
        nvn_unimpl("tex", "b2t_bad_stride", rec); return;
    }
    uint64_t total = img * nz;
    if (!in_pool(o->src, total)) { nvn_unimpl("buf", "b2t_source_outside_pools", rec); return; }
    nvn_gpu_buf source = NULL;
    uint64_t off = 0;
    if (rp_buf_gpu_pending(o->src, total)) {
        // 上传入口要在 CPU 上展开 / 转深度或拆深度模板面，不能拿旧客体字节做转换。
        if (fi.expand || (fi.depth && fi.stencil) || (rp_fmt_caps(t->d.format) & NVN_GPU_FMT_SUBST)) {
            nvn_unimpl("tex", "b2t_gpu_source_requires_conversion", rec); return;
        }
        if (!rp_buf_resolve(c, o->src, total, &source, &off)) {
            nvn_unimpl("buf", "b2t_pending_source_unavailable", rec); return;
        }
        if ((off & 3) || off % fi.bytes || (nz > 1 && ((img & 3) || img % fi.bytes))) {
            nvn_unimpl("tex", "b2t_gpu_source_alignment", rec); return;
        }
    }
    nvn_gpu_tex g = rp_tex_resolve_plain(t, c);
    if (!g) return;
    if (t->d.target == NVN_TEXTURE_TARGET_3D && nvn_plat_flag("nvk_drawlog", 0)) {   // 调试开关下：三维贴图的每次上传打一行
        char b[200]; snprintf(b, sizeof b, "三维贴图上传 #%llu 格式 %#x 尺寸 %dx%dx%d 级 %u：区域 %d,%d,%d %dx%dx%d 行距 %llu 片距 %llu（记录里 行 %llu 片 %llu）块 %dx%d 每块 %d 字节",
                             (unsigned long long)t->serial, (unsigned)t->d.format, t->d.width, t->d.height, t->d.depth, level, o->r.xoffset, o->r.yoffset, o->r.zoffset, o->r.width, o->r.height, o->r.depth,
                             (unsigned long long)row, (unsigned long long)img, (unsigned long long)o->row_stride, (unsigned long long)o->image_stride, fi.bw, fi.bh, fi.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "tex", b);
    }
    for (uint32_t z = 0; z < nz; z++) {
        NVNcopyRegion r = o->r; r.depth = 1;
        // 第几层 / 第几片都经 layer 交给后端（三维贴图的 layer 就是深度方向的片号；视图的起始层只对分层贴图有意义）
        uint32_t layer = (uint32_t)o->r.zoffset + z + (t->d.target == NVN_TEXTURE_TARGET_3D ? 0 : layer0);
        r.zoffset = 0;
        if (source) nvn_gpu_copy_buf_tex(c, source, off + z * img, row, img, g, level, layer, &r);
        else nvn_gpu_tex_upload(c, g, level, layer, &r, (const void *)(uintptr_t)(o->src + z * img), row, img);
    }
    if (rp_bc7_note_region) rp_bc7_note_region(c, g, t);
    rp_tex_mark_gpu_written(t);   // 这张贴图的内容从此不再从它自己的存储重传
}

// 贴图 → 贴图的拷贝（nvn_mtl.m copy_t2t_ @14049）。源 / 目标各按自己视图的级与起始层；同尺寸、同格式、不镜像的逐层直接拷（三维的一次拷若干片）；
// 降采样记录（DM_COPY_RESOLVE）在两边采样数、格式、尺寸都相同时就是整张拷贝。缩放、换格式、镜像、多重采样解析：iOS 是画出来 / 解析出来的，这里还没接，分开记账。
void rp_op_copy_t2t(nvn_gpu_cmd c, const p_copy_t2t *o, const void *rec) {
    const tex_t *s = o->src, *d = o->dst; if (!s || !d || !c) return;
    uint32_t sl = o->has_sv && o->sv.set_levels ? o->sv.base_level : 0, dl = o->has_dv && o->dv.set_levels ? o->dv.base_level : 0;
    uint32_t sz0 = o->has_sv && o->sv.set_layers ? o->sv.min_layer : 0, dz0 = o->has_dv && o->dv.set_layers ? o->dv.min_layer : 0;
    int sfmt = o->has_sv && o->sv.set_format ? o->sv.format : s->d.format, dfmt = o->has_dv && o->dv.set_format ? o->dv.format : d->d.format;
    int s3 = s->d.target == NVN_TEXTURE_TARGET_3D, d3 = d->d.target == NVN_TEXTURE_TARGET_3D;
    NVNcopyRegion sr = o->sr, dr = o->dr;
    if (nvn_plat_flag("nvk_drawlog", 0)) { static int said; if (said < 8) { said++; char b[260];
        snprintf(b, sizeof b, "贴图拷贝 #%llu(%#x %dx%d 采样 %d 级 %u 层 %u) %d,%d %dx%dx%d → #%llu(%#x %dx%d 采样 %d 级 %u 层 %u) %d,%d %dx%dx%d 标志 %#x", (unsigned long long)s->serial, (unsigned)sfmt, s->d.width, s->d.height, s->d.samples, sl, sz0,
                 sr.xoffset, sr.yoffset, sr.width, sr.height, sr.depth, (unsigned long long)d->serial, (unsigned)dfmt, d->d.width, d->d.height, d->d.samples, dl, dz0, dr.xoffset, dr.yoffset, dr.width, dr.height, dr.depth, (unsigned)o->flags);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "copy", b); } }
    if (o->flags & DM_COPY_RESOLVE) {
        int ss = s->d.samples > 1 ? s->d.samples : 1, ds = d->d.samples > 1 ? d->d.samples : 1;
        uint32_t sw = (uint32_t)s->d.width >> sl, sh = (uint32_t)s->d.height >> sl; if (!sw) sw = 1; if (!sh) sh = 1;
        uint32_t dw = (uint32_t)d->d.width >> dl, dh = (uint32_t)d->d.height >> dl; if (!dw) dw = 1; if (!dh) dh = 1;
        if (ss > 1 && ds == 1 && sfmt == dfmt && sfmt == s->d.format && dfmt == d->d.format &&
            dw <= sw && dh <= sh && !s3 && !d3 && sl == 0 && dl == 0) {
            nvn_fmt_info f;
            int color_ok = nvn_fmt_info_of((uint32_t)sfmt, &f) && !f.depth && !f.stencil &&
                           f.kind != NVN_FMT_UINT && f.kind != NVN_FMT_SINT && f.bw == 1 && f.bh == 1;
            int depth_ok = nvn_fmt_info_of((uint32_t)sfmt, &f) && f.depth && !f.stencil &&
                           (sfmt == NVN_FORMAT_DEPTH32F || sfmt == NVN_FORMAT_DEPTH16 || sfmt == NVN_FORMAT_DEPTH24);
            if (!color_ok && !depth_ok) {
                nvn_unimpl("tex", "t2t_multisample_resolve", rec); return;
            }
            view_t vs = {0}, vd = {0};
            vs.set_levels = vd.set_levels = 1; vs.nlevels = vd.nlevels = 1;
            vs.set_layers = vd.set_layers = 1; vs.min_layer = (int)sz0; vd.min_layer = (int)dz0; vs.nlayers = vd.nlayers = 1;
            rp_view_pin_begin();   // 连取两个视图：取第二个时不能把第一个轮转放掉
            nvn_gpu_view gv = rp_view_for_plain(s, &vs, c), hv = rp_view_for_plain(d, &vd, c);
            if (!gv || !hv) { rp_view_pin_end(); return; }
            uint32_t rx = 0, ry = 0;
            if (dw < sw || dh < sh) {
                rx = sr.xoffset > 0 ? (uint32_t)sr.xoffset : 0; if (rx > sw - dw) rx = sw - dw;
                ry = sr.yoffset > 0 ? (uint32_t)sr.yoffset : 0; if (ry > sh - dh) ry = sh - dh;
            }
            NVNcopyRegion ra = {(int)rx, (int)ry, 0, (int)dw, (int)dh, 1}, rb = {0, 0, 0, (int)dw, (int)dh, 1};
            nvn_gpu_blit(c, gv, &ra, hv, &rb, 0);
            rp_view_pin_end();
            rp_tex_mark_gpu_written(d);
            return;
        }
        // 1x -> 1x 换格式或异尺寸 Downsample（对照 nvn_mtl.m #751 RGBA8->BGRA8 等）：复用原生颜色 blit，不静默丢弃。
        if (ss == 1 && ds == 1 && (sfmt != dfmt || sw != dw || sh != dh)) {
            nvn_fmt_info fa, fb;
            int color_ok = !s3 && !d3 && sfmt == s->d.format && dfmt == d->d.format &&
                           nvn_fmt_info_of((uint32_t)sfmt, &fa) && nvn_fmt_info_of((uint32_t)dfmt, &fb) &&
                           !fa.depth && !fa.stencil && fa.kind != NVN_FMT_UINT && fa.kind != NVN_FMT_SINT && fa.bw == 1 && fa.bh == 1 &&
                           !fb.depth && !fb.stencil && fb.kind != NVN_FMT_UINT && fb.kind != NVN_FMT_SINT && fb.bw == 1 && fb.bh == 1;
            nvn_gpu_caps caps; nvn_gpu_caps_get(&caps);
            if (!color_ok || !(caps.caps & NVN_GPU_CAP_BLIT_SCALED)) {
                nvn_unimpl("tex", "t2t_downsample_case", rec); return;
            }
            view_t vs = {0}, vd = {0};
            vs.set_levels = 1; vs.base_level = (int)sl; vs.nlevels = 1; vs.set_layers = 1; vs.min_layer = (int)sz0; vs.nlayers = 1;
            vd.set_levels = 1; vd.base_level = (int)dl; vd.nlevels = 1; vd.set_layers = 1; vd.min_layer = (int)dz0; vd.nlayers = 1;
            rp_view_pin_begin();
            nvn_gpu_view gv = rp_view_for_plain(s, &vs, c), hv = rp_view_for_plain(d, &vd, c);
            if (!gv || !hv) { rp_view_pin_end(); return; }
            NVNcopyRegion ra = {0, 0, 0, (int)sw, (int)sh, 1}, rb = {0, 0, 0, (int)dw, (int)dh, 1};
            nvn_gpu_blit(c, gv, &ra, hv, &rb, sw != dw || sh != dh);
            rp_view_pin_end();
            rp_tex_mark_gpu_written(d);
            return;
        }
        if (ss != ds || sfmt != dfmt || sw != dw || sh != dh) { nvn_unimpl("tex", ss > 1 && ds == 1 ? "t2t_multisample_resolve" : "t2t_downsample_case", rec); return; }
        sr = (NVNcopyRegion){0, 0, 0, (int)sw, (int)sh, 1}; dr = sr;
    } else {
        int nz = sr.depth > 0 ? sr.depth : 1, dnz = dr.depth > 0 ? dr.depth : 1;
        int mirror = o->flags & (NVN_COPY_FLAGS_MIRROR_X_BIT | NVN_COPY_FLAGS_MIRROR_Y_BIT);
        if ((o->flags & NVN_COPY_FLAGS_MIRROR_Z_BIT) || (mirror && s->serial == d->serial)) { nvn_unimpl("tex", "t2t_mirror", rec); return; }
        if (mirror || sr.width != dr.width || sr.height != dr.height || sfmt != dfmt) {
            // 缩放 / 换格式：二维、单层、单采样。颜色走原生 blit；同格式 D24S8/D32FS8 最近点缩放由后端能力位声明。
            nvn_fmt_info fa, fb; int ia = !nvn_fmt_info_of((uint32_t)sfmt, &fa) || fa.kind == NVN_FMT_UINT || fa.kind == NVN_FMT_SINT || fa.depth || fa.stencil;
            int ib = !nvn_fmt_info_of((uint32_t)dfmt, &fb) || fb.kind == NVN_FMT_UINT || fb.kind == NVN_FMT_SINT || fb.depth || fb.stencil;
            int depth_pair = sfmt == dfmt && sfmt == s->d.format && dfmt == d->d.format &&
                (sfmt == NVN_FORMAT_DEPTH24_STENCIL8 || sfmt == NVN_FORMAT_DEPTH32F_STENCIL8) && !mirror && !(o->flags & NVN_COPY_FLAGS_LINEAR_FILTER_BIT);
            if (s3 || d3 || nz != 1 || dnz != 1 || s->d.samples > 1 || d->d.samples > 1 || ((ia || ib) && !depth_pair)) { nvn_unimpl("tex", mirror ? "t2t_mirror" : sfmt != dfmt ? "t2t_format_change" : "t2t_scaled", rec); return; }
            nvn_gpu_caps caps; nvn_gpu_caps_get(&caps);
            if (depth_pair ? !(caps.caps & NVN_GPU_CAP_BLIT_DEPTH_STENCIL) : !(caps.caps & NVN_GPU_CAP_BLIT_SCALED)) {
                nvn_unimpl("tex", mirror ? "t2t_mirror" : depth_pair ? "t2t_scaled" : "t2t_scaled_no_native_blit", rec); return;
            }
            // NVN 区域仍为正尺寸；先防止反向端点的有符号加法溢出。
            if (mirror && (sr.width <= 0 || sr.height <= 0 || dr.width <= 0 || dr.height <= 0 ||
                sr.xoffset < 0 || sr.yoffset < 0 || (int64_t)sr.xoffset + sr.width > INT32_MAX ||
                (int64_t)sr.yoffset + sr.height > INT32_MAX)) { nvn_unimpl("tex", "t2t_mirror", rec); return; }
            // 视图只取级与层：拷贝按存储的格式做
            view_t vs, vd; memset(&vs, 0, sizeof vs); memset(&vd, 0, sizeof vd);
            vs.set_levels = 1; vs.base_level = (int)sl; vs.nlevels = 1; vs.set_layers = 1; vs.min_layer = (int)(sz0 + (uint32_t)sr.zoffset); vs.nlayers = 1;
            vd.set_levels = 1; vd.base_level = (int)dl; vd.nlevels = 1; vd.set_layers = 1; vd.min_layer = (int)(dz0 + (uint32_t)dr.zoffset); vd.nlayers = 1;
            // 一次取源 / 目标两个视图再 blit：同一段取用窗口，第二个不许把第一个轮转淘汰（#699）。
            // 两笔连续取用本身最多推进一次轮转，但要和 pass 内多附件守同一条不变量。
            rp_view_pin_begin();
            nvn_gpu_view gv = rp_view_for_plain(s, &vs, c), hv = rp_view_for_plain(d, &vd, c);
            if (!gv || !hv) { rp_view_pin_end(); return; }
            NVNcopyRegion a = sr, b = dr; a.zoffset = b.zoffset = 0; a.depth = b.depth = 1;
            // Ryujinx ExtentsToOffset3D 同样保留两端次序：镜像沿源矩形反向行走。
            if (mirror & NVN_COPY_FLAGS_MIRROR_X_BIT) { a.xoffset += a.width; a.width = -a.width; }
            if (mirror & NVN_COPY_FLAGS_MIRROR_Y_BIT) { a.yoffset += a.height; a.height = -a.height; }
            nvn_gpu_blit(c, gv, &a, hv, &b, (o->flags & NVN_COPY_FLAGS_LINEAR_FILTER_BIT) != 0);
            rp_view_pin_end();
            rp_tex_mark_gpu_written(d);
            return;
        }
        if (nz != dnz) { nvn_unimpl("tex", "t2t_scaled", rec); return; }
        if (s3 != d3) { nvn_unimpl("tex", "t2t_3d_mismatch", rec); return; }
    }
    if (sr.width <= 0 || sr.height <= 0) return;
    nvn_gpu_tex gs = rp_tex_resolve_plain(s, c), gd = rp_tex_resolve_plain(d, c);
    if (!gs || !gd) return;
    int nz = sr.depth > 0 ? sr.depth : 1;
    if (s3) nvn_gpu_copy_tex(c, gs, sl, 0, &sr, gd, dl, 0, &dr);   // 三维：片在区域的深度方向上，一次拷完
    else for (int z = 0; z < nz; z++) {
        NVNcopyRegion a = sr, b = dr; a.zoffset = b.zoffset = 0; a.depth = b.depth = 1;
        nvn_gpu_copy_tex(c, gs, sl, sz0 + (uint32_t)sr.zoffset + (uint32_t)z, &a, gd, dl, dz0 + (uint32_t)dr.zoffset + (uint32_t)z, &b);
    }
    rp_tex_mark_gpu_written(d);   // 目标的内容从此以 GPU 为准
}
