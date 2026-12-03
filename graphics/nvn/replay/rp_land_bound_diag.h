// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once

#include "nvn_backend.h"

enum { RP_LAND_BOUND_DIAG_MIN = 1024 * 1024 };

struct rp_land_bound_info {
    uint8_t digest[32], key[8];
    const char *reason;
    uint16_t opcode;
    uint8_t library;
};

struct rp_land_bound_event {
    uint64_t binding_bytes, copy_bytes, bound_end, head_padding;
    uint32_t groups[3];
    uint16_t slot, set, binding;
    struct rp_land_bound_info info;
};

// Use the same fence selection as the sync profile.
static inline int rp_land_bound_diag_sample(uint64_t fence) {
    return fence && fence % 17 == 0;
}

int rp_land_bound_diag_active(void);
int rp_post_gpu_write_diag(uint64_t addr, const struct rp_land_bound_event *event, unsigned writer);
void rp_land_bound_diag_merge(uint64_t removed, uint64_t kept);
struct nvn_sync_land;
uint64_t rp_buf_gpu_write_land_diag(uint64_t pool_key, uint64_t id, int ok, const uint8_t *staged, struct nvn_sync_land *profile);
void nvn_gpu_shader_land_bound_info(nvn_gpu_shader sh, unsigned index, struct rp_land_bound_info *out);
