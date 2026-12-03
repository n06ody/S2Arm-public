// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once

#include <stdint.h>

// Bits of debug.s2a.nvk_diag, latched when the Vulkan session opens.
enum {
    NVN_DIAG_SYNC          = 1u << 0,
    NVN_DIAG_LAND          = 1u << 1,
    NVN_DIAG_GPUTIME       = 1u << 2,
    NVN_DIAG_MIRROR        = 1u << 3,
    NVN_DIAG_LONGFRAME     = 1u << 4,
    NVN_DIAG_WRITEBOUND    = 1u << 5,
    NVN_DIAG_DIRTY_PROBE   = 1u << 6,
    NVN_DIAG_HAZARD_SHADOW = 1u << 7,
    NVN_DIAG_ALL          = (1u << 8) - 1,
};

extern uint32_t g_nvn_diag;

static inline int diag_on(unsigned bit) {
    return (g_nvn_diag & bit) != 0;
}
