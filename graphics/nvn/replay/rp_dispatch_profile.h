// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#ifndef RP_DISPATCH_PROFILE_H
#define RP_DISPATCH_PROFILE_H

#include <stdint.h>

enum rp_dispatch_part {
    RP_DP_OTHER, RP_DP_MIRROR, RP_DP_WRITE, RP_DP_DESC_BUILD, RP_DP_DESC_UPDATE,
    RP_DP_DESC_BIND, RP_DP_DQ_PUSH, RP_DP_DQ_DRAIN, RP_DP_PARTS
};

struct rp_dispatch_profile {
    uint64_t (*now)(void);
    uint64_t last, ns[RP_DP_PARTS], count[RP_DP_PARTS];
    enum rp_dispatch_part part, dq_parent;
};

static inline enum rp_dispatch_part rp_dp_switch(struct rp_dispatch_profile *p, enum rp_dispatch_part part) {
    if (!p) return RP_DP_OTHER;
    const uint64_t now = p->now();
    const enum rp_dispatch_part old = p->part;
    p->ns[old] += now - p->last;
    p->last = now;
    p->part = part;
    return old;
}

struct rp_dp_scope { struct rp_dispatch_profile *profile; enum rp_dispatch_part parent; };

static inline struct rp_dp_scope rp_dp_begin(struct rp_dispatch_profile *p, enum rp_dispatch_part part) {
    if (p) p->count[part]++;
    return (struct rp_dp_scope){p, rp_dp_switch(p, part)};
}

static inline void rp_dp_end(struct rp_dp_scope *s) {
    rp_dp_switch(s->profile, s->parent);
    s->profile = 0;
}

// 切到内层时停止外层计时。早退也恢复原段，保证同一派发里的各项墙钟互斥。
#define RP_DP_SCOPE(name, profile, part) \
    struct rp_dp_scope name __attribute__((cleanup(rp_dp_end))) = rp_dp_begin((profile), (part))

#endif
