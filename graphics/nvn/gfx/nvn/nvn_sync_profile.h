// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#ifndef NVN_SYNC_PROFILE_H
#define NVN_SYNC_PROFILE_H

#include <stdint.h>

// Pick the same fence on the waiter and completer. An odd prime rotates across
// the two regular submits per frame (and across the 64-slot submission stride).
static inline int nvn_sync_profile_sample(uint64_t fence) {
    return fence && fence % 17 == 0;
}

enum nvn_sync_writer {
    NVN_SYNC_WRITE_OTHER, NVN_SYNC_WRITE_GFX_SSBO, NVN_SYNC_WRITE_CS_SSBO,
    NVN_SYNC_WRITE_CS_INDIRECT, NVN_SYNC_WRITE_CS_PREFIX, NVN_SYNC_WRITE_CS_UBOP,
    NVN_SYNC_WRITE_GFX_IMAGE_BUFFER, NVN_SYNC_WRITE_CS_IMAGE_BUFFER,
    NVN_SYNC_WRITE_T2B, NVN_SYNC_WRITE_COPY, NVN_SYNC_WRITE_CLEAR, NVN_SYNC_WRITE_UPDATE,
    NVN_SYNC_WRITERS
};

enum nvn_sync_pass_reason {
    NVN_SYNC_PASS_OTHER, NVN_SYNC_PASS_CLEAR_ONLY, NVN_SYNC_PASS_CLEAR,
    NVN_SYNC_PASS_TARGET, NVN_SYNC_PASS_BARRIER, NVN_SYNC_PASS_LONG,
    NVN_SYNC_PASS_TRANSFER, NVN_SYNC_PASS_AREA, NVN_SYNC_PASS_FEEDBACK,
    NVN_SYNC_PASS_BOUNDARY, NVN_SYNC_PASS_ATTACHMENT, NVN_SYNC_PASS_REASONS
};

enum { NVN_SYNC_LAND_TOP = 3 };
struct nvn_sync_land_span {
    uint64_t range, bytes, wall_ns, cpu_ns;
    uint16_t writers;  // bit set per producer; merged spans can have more than one
};
struct nvn_sync_land {
    uint64_t begin_ns, end_ns, copy_ns, copy_cpu_ns, bytes;
    uint64_t registered_bytes[NVN_SYNC_WRITERS + 1], requested_bytes[NVN_SYNC_WRITERS + 1];
    uint64_t landed_bytes[NVN_SYNC_WRITERS + 1]; // last bucket = mixed writer span

    uint32_t registered[NVN_SYNC_WRITERS + 1], copies;
    struct nvn_sync_land_span top[NVN_SYNC_LAND_TOP];
};

#endif
