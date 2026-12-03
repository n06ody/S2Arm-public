// Per-submit-thread slow-path accounting. Submitters and frame cuts take turns
// under the frontend submit mutex. Workers never enter the foreground scope.
#ifndef S2A_RP_LONGFRAME_H
#define S2A_RP_LONGFRAME_H
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <time.h>

enum rp_lf_kind {
    LF_PROBE_HIT, LF_PROBE_REQUIRED, LF_PROBE_ERROR, LF_DEMAND_WAIT, LF_SYNC_BUILD,
    LF_LIBRARY, LF_TRANSLATE, LF_FIRST_UPLOAD, LF_REUPLOAD, LF_STAGING_LOCK,
    LF_TEXTURE_ALLOC, LF_BUFFER_ALLOC, LF_KINDS
};
struct rp_lf_stat {
    uint64_t n, exclusive_ns, max_wall_ns, bytes;
};
struct rp_lf_frame {
    struct rp_lf_stat stat[LF_KINDS];
    uint64_t accounted_ns;
};
struct rp_lf_book {
    _Atomic int enabled;
    struct rp_lf_frame pending;
    _Atomic uint64_t upload_bytes, upload_ns, lib_ns, pso_ns;
};
// Isolated host fixtures also link individual replay/backend files without
// rp_entry. A weak zero book keeps those fixtures on the production off path.
#if defined(__ANDROID__) || defined(__OHOS__)
extern struct rp_lf_book rp_lf;
extern _Thread_local int rp_lf_foreground;
#else
__attribute__((weak)) struct rp_lf_book rp_lf;
__attribute__((weak)) _Thread_local int rp_lf_foreground;
#endif

struct rp_lf_scope { uint64_t start, accounted; };
static inline uint64_t rp_lf_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
static inline int rp_lf_active(void) { return rp_lf.enabled && rp_lf_foreground; }
static inline struct rp_lf_scope rp_lf_start(void) {
    if (!rp_lf_active()) return (struct rp_lf_scope){0};
    return (struct rp_lf_scope){rp_lf_now(), rp_lf.pending.accounted_ns};
}
static inline void rp_lf_end_at(struct rp_lf_scope scope, enum rp_lf_kind k,
                                uint64_t end, uint64_t bytes) {
    if (!scope.start || end < scope.start) return;
    struct rp_lf_frame *f = &rp_lf.pending;
    struct rp_lf_stat *s = &f->stat[k];
    uint64_t wall = end - scope.start;
    uint64_t children = f->accounted_ns - scope.accounted;
    uint64_t own = wall > children ? wall - children : 0;
    f->accounted_ns += own;
    s->n++;
    s->exclusive_ns += own;
    s->bytes += bytes;
    if (wall > s->max_wall_ns) s->max_wall_ns = wall;
    if (k == LF_FIRST_UPLOAD || k == LF_REUPLOAD) {
        atomic_fetch_add_explicit(&rp_lf.upload_bytes, bytes, memory_order_relaxed);
        atomic_fetch_add_explicit(&rp_lf.upload_ns, wall, memory_order_relaxed);
    } else if (k == LF_LIBRARY || k == LF_TRANSLATE) {
        atomic_fetch_add_explicit(&rp_lf.lib_ns, own, memory_order_relaxed);
    } else if (k <= LF_SYNC_BUILD) {
        atomic_fetch_add_explicit(&rp_lf.pso_ns, own, memory_order_relaxed);
    }
}
static inline void rp_lf_end(struct rp_lf_scope scope, enum rp_lf_kind k, uint64_t bytes) {
    if (scope.start) rp_lf_end_at(scope, k, rp_lf_now(), bytes);
}
int rp_lf_cut(uint64_t interval_ns, struct rp_lf_frame *out);
void rp_lf_format(char *out, size_t size, uint64_t frame, const struct rp_lf_frame *snapshot,
                  uint64_t mp_calls, uint64_t mp_ns);
#endif
