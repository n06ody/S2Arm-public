// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
#include "nvn_vk_program_result.h"
#include "../../../graphics/third_party/spirv_cross/spirv.h"
#include <stdlib.h>

struct nvk_binst_id {
    const uint32_t *def;
    uint32_t offset, binding, set;
    uint8_t has_binding, has_set, block, zero_member, stride16, pointer;
};

// Only the direct compiler's std140 block { vec4 data[N]; } is a byte-layout proof.
// A pointer produced by any other instruction must have consumed a tracked pointer;
// the use scan below rejects escapes even in another block or an uncalled function.
static inline int nvk_binst_const(const struct nvk_binst_id *ids, uint32_t bound, uint32_t id, uint32_t *value) {
    const uint32_t *c = id < bound ? ids[id].def : NULL;
    if (!c || (c[0] & 0xffffu) != SpvOpConstant || c[0] >> 16 != 4 || c[1] >= bound) return 0;
    const uint32_t *t = ids[c[1]].def;
    if (!t || (t[0] & 0xffffu) != SpvOpTypeInt || t[2] != 32) return 0;
    *value = c[3];
    return 1;
}

static inline int nvk_binst_classify(const uint32_t *w, size_t n, uint32_t set, uint32_t binding,
                                     struct nvk_binst_id *ids) {
    const uint32_t bound = w[3];
    int logical = 0, entry = 0, has_function = 0;
    for (size_t p = 5; p < n;) {
        const uint32_t *a = w + p;
        uint32_t wc = a[0] >> 16, op = a[0] & 0xffffu, id = 0;
        if (!wc || wc > n - p) return NVK_BINST_UNKNOWN;
        switch (op) {
        case SpvOpCapability:
            if (wc != 2 || a[1] == SpvCapabilityVariablePointers || a[1] == SpvCapabilityVariablePointersStorageBuffer ||
                a[1] == SpvCapabilityUntypedPointersKHR || a[1] == SpvCapabilityDescriptorHeapEXT) return NVK_BINST_UNKNOWN;
            break;
        case SpvOpFunction: has_function = 1; break;
        case SpvOpMemoryModel:
            if (wc != 3 || a[1] != SpvAddressingModelLogical) return NVK_BINST_UNKNOWN;
            logical = 1; break;
        case SpvOpEntryPoint: entry = 1; break;
        case SpvOpDecorationGroup: case SpvOpGroupDecorate: case SpvOpGroupMemberDecorate: case SpvOpDecorateId:
            return NVK_BINST_UNKNOWN;
        case SpvOpDecorate:
            if (wc < 3 || a[1] >= bound) return NVK_BINST_UNKNOWN;
            if (a[2] == SpvDecorationAliased || a[2] == SpvDecorationAliasedPointer) return NVK_BINST_UNKNOWN;
            if (a[2] == SpvDecorationBinding || a[2] == SpvDecorationDescriptorSet) {
                if (wc != 4) return NVK_BINST_UNKNOWN;
                if (a[2] == SpvDecorationBinding) { ids[a[1]].binding = a[3]; ids[a[1]].has_binding = 1; }
                else { ids[a[1]].set = a[3]; ids[a[1]].has_set = 1; }
            } else if (a[2] == SpvDecorationBlock) ids[a[1]].block = 1;
            else if (a[2] == SpvDecorationArrayStride && wc == 4) ids[a[1]].stride16 = a[3] == 16;
            break;
        case SpvOpMemberDecorate:
            if (wc < 4 || a[1] >= bound) return NVK_BINST_UNKNOWN;
            if (wc == 5 && a[2] == 0 && a[3] == SpvDecorationOffset) ids[a[1]].zero_member = a[4] == 0;
            break;
        case SpvOpTypeStruct:
            if (wc < 2) return NVK_BINST_UNKNOWN;
            id = a[1]; break;
        case SpvOpTypeFloat:
            if (wc < 3) return NVK_BINST_UNKNOWN;
            id = a[1]; break;
        case SpvOpTypeInt: case SpvOpTypeArray: case SpvOpTypeVector: case SpvOpTypePointer:
            if (wc != 4 || ((op == SpvOpTypeArray || op == SpvOpTypeVector) && a[2] >= bound) ||
                (op == SpvOpTypePointer && a[3] >= bound)) return NVK_BINST_UNKNOWN;
            id = a[1]; break;
        case SpvOpConstant: case SpvOpVariable:
            if (wc < 4 || a[1] >= bound) return NVK_BINST_UNKNOWN;
            id = a[2]; break;
        }
        if (id) {
            if (id >= bound || ids[id].def) return NVK_BINST_UNKNOWN;
            ids[id].def = a;
        }
        p += wc;
    }
    if (!logical || !entry || !has_function) return NVK_BINST_UNKNOWN;
    uint32_t root = 0;
    for (uint32_t i = 1; i < bound; ++i) {
        const uint32_t *var = ids[i].def;
        if (!var || (var[0] & 0xffffu) != SpvOpVariable) {
            if (ids[i].has_set && ids[i].has_binding && ids[i].set == set && ids[i].binding == binding)
                return NVK_BINST_UNKNOWN;
            continue;
        }
        if (var[3] == SpvStorageClassUniform && (!ids[i].has_set || !ids[i].has_binding)) return NVK_BINST_UNKNOWN;
        if (!ids[i].has_set || !ids[i].has_binding || ids[i].set != set || ids[i].binding != binding) continue;
        if (root || var[3] != SpvStorageClassUniform) return NVK_BINST_UNKNOWN;
        root = i;
    }
    if (!root) return NVK_BINST_UNREAD;
    ids[root].pointer = 1;
    const uint32_t *ptr = ids[ids[root].def[1]].def;
    if (!ptr || (ptr[0] & 0xffffu) != SpvOpTypePointer || ptr[2] != SpvStorageClassUniform) return NVK_BINST_UNKNOWN;
    const struct nvk_binst_id *block = &ids[ptr[3]];
    if (!block->def || block->def[0] != ((3u << 16) | SpvOpTypeStruct) || !block->block || !block->zero_member ||
        block->def[2] >= bound) return NVK_BINST_UNKNOWN;
    const struct nvk_binst_id *array = &ids[block->def[2]];
    uint32_t elements;
    if (!array->def || (array->def[0] & 0xffffu) != SpvOpTypeArray || !array->stride16 ||
        !nvk_binst_const(ids, bound, array->def[3], &elements)) return NVK_BINST_UNKNOWN;
    uint32_t vec_id = array->def[2];
    const uint32_t *vec = ids[vec_id].def;
    if (!vec || (vec[0] & 0xffffu) != SpvOpTypeVector || vec[3] != 4) return NVK_BINST_UNKNOWN;
    const uint32_t *scalar = ids[vec[2]].def;
    if (!scalar || ((scalar[0] & 0xffffu) != SpvOpTypeInt && (scalar[0] & 0xffffu) != SpvOpTypeFloat) ||
        scalar[2] != 32) return NVK_BINST_UNKNOWN;
    // Mark every direct access before checking uses (OpPhi can refer to later IDs).
    for (size_t p = 5; p < n; p += w[p] >> 16) {
        const uint32_t *a = w + p;
        uint32_t wc = a[0] >> 16, op = a[0] & 0xffffu;
        if (op != SpvOpAccessChain && op != SpvOpInBoundsAccessChain) continue;
        if (wc < 4) return NVK_BINST_UNKNOWN;
        if (a[3] != root) continue;
        uint32_t member, index, lane = 0;
        if ((wc != 6 && wc != 7) || a[1] >= bound || a[2] >= bound ||
            !nvk_binst_const(ids, bound, a[4], &member) || member ||
            !nvk_binst_const(ids, bound, a[5], &index) || index >= elements || index > (UINT32_MAX - 15) / 16 ||
            (wc == 7 && (!nvk_binst_const(ids, bound, a[6], &lane) || lane >= 4))) return NVK_BINST_UNKNOWN;
        const uint32_t *type = ids[a[1]].def;
        if (!type || (type[0] & 0xffffu) != SpvOpTypePointer || type[2] != SpvStorageClassUniform ||
            type[3] != (wc == 7 ? vec[2] : vec_id)) return NVK_BINST_UNKNOWN;
        ids[a[2]].pointer = wc == 7 ? 4 : 16;
        ids[a[2]].offset = index * 16 + lane * 4;
    }
    int function = 0, result = NVK_BINST_UNREAD;
    for (size_t p = 5; p < n; p += w[p] >> 16) {
        const uint32_t *a = w + p;
        uint32_t wc = a[0] >> 16, op = a[0] & 0xffffu;
        if (op == SpvOpFunction) function = 1;
        if (op == SpvOpFunctionEnd) function = 0;
        if (!function) {
            // Check initializers as well as uses inside functions. Aliasing via
            // variable pointers and untyped pointers was excluded at declaration.
            if (op == SpvOpVariable && wc == 5 && a[4] < bound && ids[a[4]].pointer) return NVK_BINST_UNKNOWN;
            continue;
        }
        for (uint32_t k = 1; k < wc; ++k) {
            if (a[k] >= bound || !ids[a[k]].pointer) continue;
            const struct nvk_binst_id *id = &ids[a[k]];
            if ((op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain) && wc >= 4 && a[3] == root &&
                (k == 2 || k == 3)) continue;
            if (op == SpvOpLoad && k == 3 && id->pointer != 1) {
                if (a[1] != (id->pointer == 16 ? vec_id : vec[2])) return NVK_BINST_UNKNOWN;
                if (id->offset < FD_C0_BASE_INSTANCE + 4 && (uint64_t)id->offset + id->pointer > FD_C0_BASE_INSTANCE)
                    result = NVK_BINST_READ;
            } else return NVK_BINST_UNKNOWN;
        }
    }
    return result;
}

static inline int nvn_vk_binst_spirv(const uint32_t *w, size_t n, uint32_t set, uint32_t binding) {
    if (!w || n < 5 || w[0] != SpvMagicNumber || !w[3] || w[3] > (1u << 18)) return NVK_BINST_UNKNOWN;
    struct nvk_binst_id *ids = calloc(w[3], sizeof *ids);
    if (!ids) return NVK_BINST_UNKNOWN;
    int result = nvk_binst_classify(w, n, set, binding, ids);
    free(ids);
    return result;
}
