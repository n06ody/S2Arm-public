// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
#include "spirv_write_bound.h"

// Recognize the translator's single std140 vec4 array. Inspect every access in
// the module, including helper functions and unselected entries. Unknown => 0.
static uint32_t ubo_read_end(struct wb_module *m, uint32_t var) {
    const uint32_t *v = wb_def(m, var, SpvOpVariable, 4);
    if (!v || v[3] != SpvStorageClassUniform || m->ids[var].escaped ||
        m->ids[var].stores || m->ids[var].loaded) return 0;
    const uint32_t *ptr = wb_def(m, v[1], SpvOpTypePointer, 4);
    if (!ptr || ptr[2] != SpvStorageClassUniform) return 0;
    const uint32_t *block = wb_def(m, ptr[3], SpvOpTypeStruct, 3);
    if (!block || wb_len(block) != 3 || !m->ids[ptr[3]].block || !m->ids[ptr[3]].member_zero) return 0;
    const uint32_t *array = wb_def(m, block[2], SpvOpTypeArray, 4);
    if (!array || m->ids[block[2]].stride != 16) return 0;
    const uint32_t *vec = wb_def(m, array[2], SpvOpTypeVector, 4);
    uint32_t nvec;
    if (!vec || vec[3] != 4 || !wb_scalar(m, vec[2]) || !wb_constant(m, array[3], &nvec)) return 0;

    uint32_t end = 0;
    for (uint32_t i = 1; i < m->bound; i++) {
        const struct wb_id *use = &m->ids[i];
        const uint32_t *p = use->def;
        if (!p || (wb_op(p) != SpvOpAccessChain && wb_op(p) != SpvOpInBoundsAccessChain) || p[3] != var) continue;
        uint32_t member, index;
        if (use->escaped || use->chained || use->stores || (wb_len(p) != 6 && wb_len(p) != 7) ||
            !wb_constant(m, p[4], &member) || member || !wb_constant(m, p[5], &index) ||
            index >= nvec || index >= 4096) return 0;
        if (wb_len(p) == 7) {
            uint32_t component;
            if (!wb_constant(m, p[6], &component) || component >= 4) return 0;
        }
        uint32_t upper = (index + 1) * 16;
        if (upper > end) end = upper;
    }
    return end;
}

static uint32_t *s2a_spirv_ubo_bounds(const uint32_t *words, size_t bytes,
                                      const nvn_gpu_layout_ent *ents, unsigned count) {
    if (!count || !words || ((uintptr_t)words & 3) || bytes < 20 || bytes % 4 ||
        bytes > (4u << 20) || words[0] != SpvMagicNumber || !words[3] || words[3] > 65536 ||
        count > 256) return NULL;
    int needed = 0;
    for (unsigned i = 0; i < count; i++) needed |= ents[i].src_kind == NVN_RB_CBUF;
    if (!needed) return NULL;
    struct wb_module m = {.words = words, .count = bytes / 4, .bound = words[3]};
    m.ids = calloc(m.bound, sizeof *m.ids);
    uint32_t *bounds = NULL;
    if (m.ids && wb_index(&m)) {
        for (unsigned i = 0; i < count; i++) {
            const nvn_gpu_layout_ent *e = &ents[i];
            if (e->src_kind != NVN_RB_CBUF || e->cls != NVN_GPU_RES_UBO ||
                e->count != 1 || e->access != NVN_GPU_ACC_R) continue;
            uint32_t end = ubo_read_end(&m, wb_descriptor(&m, e->set, e->binding));
            if (!end || end == 65536) continue;
            if (!bounds) bounds = calloc(count, sizeof *bounds);
            if (!bounds) break;
            bounds[i] = end;
        }
    }
    free(m.ids);
    return bounds;
}
