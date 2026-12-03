// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include <stdio.h>
#include <string.h>

#include "spirv_write_bound.h"

static const nvn_gpu_layout_ent layout[] = {
    {.set = 0, .binding = 0, .count = 1, .src_kind = NVN_RB_SBUFP, .access = NVN_GPU_ACC_W},
    {.set = 0, .binding = 1, .count = 1, .src_kind = NVN_RB_DRV0, .access = NVN_GPU_ACC_R},
};

static int check(const char *arm, const uint32_t *module, size_t bytes, uint32_t expected) {
    struct s2a_write_bound *bounds = s2a_spirv_write_bounds(module, bytes, "main", layout, 2);
    uint32_t end = bounds ? bounds[0].end_first_group + bounds[0].group_stride : 0;
    printf("land-bound host %s upper=%u expected=%u\n", arm, end, expected);
    free(bounds);
    return end == expected;
}

int main(int argc, char **argv) {
    FILE *file = argc == 2 ? fopen(argv[1], "rb") : NULL;
    if (!file) return 2;
    uint32_t module[1024];
    size_t bytes = fread(module, 1, sizeof module, file);
    int read_ok = feof(file) && !ferror(file) && bytes >= 20 && !(bytes % sizeof(uint32_t));
    fclose(file);
    if (!read_ok) return 2;

    uint32_t *copy = NULL, *int_width = NULL, float_type = 0;
    for (uint32_t *p = module + 5; p < module + bytes / sizeof(uint32_t); p += p[0] >> 16) {
        unsigned len = p[0] >> 16;
        if (!len || len > module + bytes / sizeof(uint32_t) - p) return 2;
        unsigned op = p[0] & 65535u;
        if (op == SpvOpCopyObject && len == 4 && !copy) copy = p;
        if (op == SpvOpTypeInt && len == 4 && p[3] == 1) int_width = p + 2;
        if (op == SpvOpTypeFloat && len == 3) float_type = p[1];
    }
    if (!copy || !int_width || !float_type) return 2;

    int ok = check("signed-mask", module, bytes, 2604);
    // Malformed reflection inputs only. The Vulkan test submits the valid module.
    *int_width = 64;
    ok &= check("non-32-bit", module, bytes, 0);
    *int_width = 32;
    uint32_t type = copy[1];
    copy[1] = float_type;
    ok &= check("float", module, bytes, 0);
    copy[1] = type;
    copy[3] = copy[2];
    ok &= check("cycle", module, bytes, 0);
    copy[3] = module[3];
    ok &= check("id-out-of-range", module, bytes, 0);
    return ok ? 0 : 1;
}
