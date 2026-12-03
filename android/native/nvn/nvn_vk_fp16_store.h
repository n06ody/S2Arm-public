// SPDX-License-Identifier: Apache-2.0
// Select Float32 writes to scalar 3D storage image descriptors.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../direct/spirv_result.h"

struct half_store_binding {
    uint32_t set;
    uint32_t binding;
    uint32_t ent;
    bool enabled;
    bool matched;
};

struct half_store_id {
    const uint32_t *instruction;
    uint32_t set_plus_one;
    uint32_t binding_plus_one;
};

static unsigned half_store_op(const uint32_t *instruction) { return instruction[0] & 0xffffu; }

static const uint32_t *half_store_definition(const struct half_store_id *ids, uint32_t bound,
                                             uint32_t id, unsigned opcode, unsigned min_words) {
    if (!id || id >= bound || !ids[id].instruction) return NULL;
    const uint32_t *instruction = ids[id].instruction;
    return half_store_op(instruction) == opcode && instruction[0] >> 16 >= min_words ? instruction : NULL;
}

static struct half_store_binding *half_store_target(const struct half_store_id *ids, uint32_t bound,
                                                      const uint32_t *store, uint32_t vec4,
                                                      struct half_store_binding *bindings, size_t nbindings) {
    if (store[0] >> 16 < 4 || store[3] >= bound) return NULL;
    const uint32_t *load = half_store_definition(ids, bound, store[1], SpvOpLoad, 4);
    if (!load) return NULL;
    const uint32_t *image = half_store_definition(ids, bound, load[1], SpvOpTypeImage, 9);
    if (!image || image[3] != SpvDim3D || image[5] || image[6] || image[7] != 2) return NULL;
    if (image[8] != SpvImageFormatUnknown && image[8] != SpvImageFormatRgba16f &&
        image[8] != SpvImageFormatRg16f && image[8] != SpvImageFormatR16f) return NULL;
    const uint32_t *variable = half_store_definition(ids, bound, load[3], SpvOpVariable, 4);
    if (!variable || variable[3] != SpvStorageClassUniformConstant) return NULL;
    const uint32_t *pointer = half_store_definition(ids, bound, variable[1], SpvOpTypePointer, 4);
    if (!pointer || pointer[2] != SpvStorageClassUniformConstant || pointer[3] != load[1]) return NULL;
    const uint32_t *texel = ids[store[3]].instruction;
    if (!texel) return NULL;
    bool has_result, has_type;
    SpvHasResultAndType((SpvOp)half_store_op(texel), &has_result, &has_type);
    if (!has_type || texel[0] >> 16 < 3 || texel[1] != vec4) return NULL;
    const struct half_store_id *descriptor = &ids[load[3]];
    if (!descriptor->set_plus_one || !descriptor->binding_plus_one) return NULL;
    for (size_t i = 0; i < nbindings; i++) {
        if (bindings[i].set == descriptor->set_plus_one - 1 && bindings[i].binding == descriptor->binding_plus_one - 1)
            return &bindings[i];
    }
    return NULL;
}

#define HALF_STORE_OP(op, ...) do { \
    const uint32_t args[] = {__VA_ARGS__}; \
    const uint32_t nargs = sizeof args / sizeof args[0]; \
    *out++ = ((nargs + 1u) << 16) | SpvOp##op; \
    memcpy(out, args, sizeof args); \
    out += nargs; \
} while (0)

static uint32_t *half_store_emit_saturation(uint32_t *out, uint32_t *next, uint32_t float_vec,
                                           uint32_t uint_vec, uint32_t bool_vec, const uint32_t *constants,
                                           uint32_t texel, uint32_t *result) {
    const uint32_t bits = (*next)++, magnitude = (*next)++, above_limit = (*next)++, finite = (*next)++;
    const uint32_t saturate = (*next)++, sign = (*next)++, endpoint = (*next)++, selected = (*next)++;
    *result = (*next)++;
    HALF_STORE_OP(Bitcast, uint_vec, bits, texel);
    HALF_STORE_OP(BitwiseAnd, uint_vec, magnitude, bits, constants[0]);
    HALF_STORE_OP(UGreaterThan, bool_vec, above_limit, magnitude, constants[1]);
    HALF_STORE_OP(ULessThan, bool_vec, finite, magnitude, constants[2]);
    HALF_STORE_OP(LogicalAnd, bool_vec, saturate, above_limit, finite);
    HALF_STORE_OP(BitwiseAnd, uint_vec, sign, bits, constants[3]);
    HALF_STORE_OP(BitwiseOr, uint_vec, endpoint, sign, constants[1]);
    HALF_STORE_OP(Select, uint_vec, selected, saturate, endpoint, bits);
    HALF_STORE_OP(Bitcast, float_vec, *result, selected);
    return out;
}

// A descriptor is eligible only if the traced instruction has a scalar descriptor
// and writes a float32 vec4 to a 3D image. The caller selects physical FP16 views.
// Without enabled bindings, only identify candidates and leave the module untouched.
static int half_store_rewrite(const uint32_t *source, size_t count, struct half_store_binding *bindings,
                              size_t nbindings, uint32_t **words, size_t *word_count) {
    *words = NULL;
    *word_count = 0;
    if (count < 5 || source[0] != SpvMagicNumber || count > 1048576 || !source[3] || source[3] > 65536)
        return 0;
    const uint32_t bound = source[3];
    const uint32_t *end = source + count;
    struct half_store_id *ids = calloc(bound, sizeof *ids);
    if (!ids) return -1;
    int status = 0;
    uint32_t float_type = 0, uint_type = 0, bool_type = 0;
    const uint32_t *functions = NULL;
    for (const uint32_t *p = source + 5; p < end; p += p[0] >> 16) {
        unsigned opcode = half_store_op(p), length = p[0] >> 16;
        if (!length || length > (size_t)(end - p)) goto done;
        bool has_result, has_type;
        SpvHasResultAndType((SpvOp)opcode, &has_result, &has_type);
        if (has_result) {
            unsigned result = has_type ? 2 : 1;
            if (length <= result || !p[result] || p[result] >= bound || ids[p[result]].instruction) goto done;
            ids[p[result]].instruction = p;
        }
        if (opcode == SpvOpTypeFloat && length == 3 && p[2] == 32) float_type = p[1];
        if (opcode == SpvOpTypeInt && length == 4 && p[2] == 32 && !p[3]) uint_type = p[1];
        if (opcode == SpvOpTypeBool && length == 2) bool_type = p[1];
        if (opcode == SpvOpFunction && !functions) functions = p;
        if (opcode == SpvOpDecorate && length == 4 && p[1] < bound && p[3] != UINT32_MAX) {
            if (p[2] == SpvDecorationDescriptorSet) ids[p[1]].set_plus_one = p[3] + 1;
            if (p[2] == SpvDecorationBinding) ids[p[1]].binding_plus_one = p[3] + 1;
        }
    }
    if (!functions || !float_type) goto done;
    uint32_t float_vec = 0, uint_vec = 0, bool_vec = 0;
    for (uint32_t id = 1; id < bound; id++) {
        const uint32_t *p = half_store_definition(ids, bound, id, SpvOpTypeVector, 4);
        if (!p || p[3] != 4) continue;
        if (p[2] == float_type) float_vec = id;
        if (p[2] == uint_type) uint_vec = id;
        if (p[2] == bool_type) bool_vec = id;
    }
    if (!float_vec) goto done;
    unsigned nstores = 0;
    for (const uint32_t *p = functions; p < end; p += p[0] >> 16) {
        if (half_store_op(p) != SpvOpImageWrite) continue;
        struct half_store_binding *target = half_store_target(ids, bound, p, float_vec, bindings, nbindings);
        if (!target) continue;
        target->matched = true;
        nstores += target->enabled;
    }
    if (!nstores) goto done;
    // Up to two scalar types and two vector types, 44 words of constants and 44 words per store.
    uint32_t *data = malloc((count + 59 + (size_t)nstores * 44) * sizeof *data);
    if (!data) {
        status = -1;
        goto done;
    }
    size_t preamble = (size_t)(functions - source);
    memcpy(data, source, preamble * sizeof *data);
    uint32_t *out = data + preamble;
    uint32_t next = bound;
    if (!uint_type) {
        uint_type = next++;
        HALF_STORE_OP(TypeInt, uint_type, 32, 0);
    }
    if (!bool_type) {
        bool_type = next++;
        HALF_STORE_OP(TypeBool, bool_type);
    }
    if (!uint_vec) {
        uint_vec = next++;
        HALF_STORE_OP(TypeVector, uint_vec, uint_type, 4);
    }
    if (!bool_vec) {
        bool_vec = next++;
        HALF_STORE_OP(TypeVector, bool_vec, bool_type, 4);
    }
    const uint32_t limits[] = {0x7fffffff, 0x477fe000, 0x7f800000, 0x80000000};
    uint32_t constants[4];
    for (unsigned i = 0; i < 4; i++) {
        uint32_t scalar = next++;
        constants[i] = next++;
        HALF_STORE_OP(Constant, uint_type, scalar, limits[i]);
        HALF_STORE_OP(ConstantComposite, uint_vec, constants[i], scalar, scalar, scalar, scalar);
    }
    for (const uint32_t *p = functions; p < end; p += p[0] >> 16) {
        unsigned length = p[0] >> 16;
        struct half_store_binding *target = half_store_op(p) == SpvOpImageWrite ?
            half_store_target(ids, bound, p, float_vec, bindings, nbindings) : NULL;
        uint32_t texel = 0;
        if (target && target->enabled)
            out = half_store_emit_saturation(out, &next, float_vec, uint_vec, bool_vec, constants, p[3], &texel);
        memcpy(out, p, length * sizeof *out);
        if (texel) out[3] = texel;
        out += length;
    }
    data[3] = next;
    *words = data;
    *word_count = (size_t)(out - data);
    status = 1;
done:
    free(ids);
    return status;
}
#undef HALF_STORE_OP
