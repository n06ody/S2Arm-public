// Fragment outputs of a Dsh library module carry the guest register bits. The packed
// Float form and integer specializations differ at the export (Spirv/Instructions.cs,
// GenerateLoadOrStore). Keep arithmetic, IDs and descriptor reflection intact.
#ifndef S2A_LIBPACK_FOUT_H
#define S2A_LIBPACK_FOUT_H
#include "../../../graphics/third_party/spirv_cross/spirv.h"

enum { FOUT_FLOAT = 1, FOUT_UINT, FOUT_SINT, FOUT_KINDS };
enum { FOUT_SCALAR, FOUT_VEC4, FOUT_SHAPES };
enum { FOUT_VARIABLE = 1, FOUT_COMPONENT };
// Bound parsing work and the ID table independently. Larger fragments need
// more instruction words without necessarily declaring more IDs.
enum { FOUT_MAX_WORDS = 128 * 1024 / sizeof(uint32_t), FOUT_MAX_ID_BOUND = 16384 };

struct fout_id {
    uint32_t pointee, value_type;
    uint8_t kind, shape, location, in_main, small_index;
    uint8_t role, target, root_location;
};

struct fout_types {
    uint32_t value[FOUT_KINDS][FOUT_SHAPES];
    uint32_t pointer[FOUT_KINDS][FOUT_SHAPES];
};

// No global type is mutated: two MRT outputs may share the same Float pointer type.
// Move only changed variables to the end of the global declarations, where all original
// types dominate them. Allocate missing integer types once for the entire module.
static size_t fout_declarations(uint32_t *dst, uint32_t *next, struct fout_types *types,
                                const struct fout_id *ids, const uint32_t variables[8]) {
    size_t at = 0;
    for (unsigned location = 0; location < 8; location++) {
        uint32_t var = variables[location];
        unsigned kind = ids[var].target;
        if (!kind) continue;
        uint32_t *value = types->value[kind], *pointer = types->pointer[kind];
        if (!value[FOUT_SCALAR]) {
            uint32_t def[] = {4u << 16 | SpvOpTypeInt, (*next)++, 32, kind == FOUT_SINT};
            memcpy(dst + at, def, sizeof def);
            at += 4;
            value[FOUT_SCALAR] = def[1];
        }
        unsigned shape = ids[var].shape;
        if (shape == FOUT_VEC4 && !value[shape]) {
            uint32_t def[] = {4u << 16 | SpvOpTypeVector, (*next)++, value[FOUT_SCALAR], 4};
            memcpy(dst + at, def, sizeof def);
            at += 4;
            value[shape] = def[1];
        }
        for (unsigned i = 0; i <= shape; i++) {
            if (pointer[i]) continue;
            uint32_t def[] = {4u << 16 | SpvOpTypePointer, (*next)++, SpvStorageClassOutput, value[i]};
            memcpy(dst + at, def, sizeof def);
            at += 4;
            pointer[i] = def[1];
        }
        uint32_t decl[] = {4u << 16 | SpvOpVariable, pointer[shape], var, SpvStorageClassOutput};
        memcpy(dst + at, decl, sizeof decl);
        at += 4;
    }
    return at;
}

static void lp_adapt_fout(uint8_t **bytes, size_t *len, const struct s2a_frag_outputs *base,
                          uint8_t active, uint8_t u, uint8_t s) {
    const uint32_t *w = (const uint32_t *)*bytes;
    size_t n = *len / 4;
    // Only Float -> integer is supported. Never undo a specialization supplied by the pack.
    if ((base->uint_locations & active & ~u) || (base->sint_locations & active & ~s) ||
        (*len & 3) || n < 5 || n > FOUT_MAX_WORDS || w[0] != SpvMagicNumber || !w[3] || w[3] > FOUT_MAX_ID_BOUND) return;
    uint32_t bound = w[3], entry = 0, variables[8] = {0};
    struct fout_id *ids = calloc(bound, sizeof *ids);
    if (!ids) return;
    struct fout_types types = {0};
    size_t functions = 0, stores = 0;
    unsigned changed = 0, written = 0;
    int logical = 0;

    for (size_t i = 5; i < n;) {
        const uint32_t *p = w + i;
        unsigned wc = p[0] >> 16, op = p[0] & 65535;
        if (!wc || wc > n - i) goto done;
        switch (op) {
        case SpvOpMemoryModel:
            if (wc != 3 || logical || p[1] != SpvAddressingModelLogical || p[2] != SpvMemoryModelGLSL450) goto done;
            logical = 1;
            break;
        case SpvOpEntryPoint:
            if (wc < 5 || entry || p[1] != SpvExecutionModelFragment || !p[2] || p[2] >= bound ||
                memcmp(p + 3, "main\0", 5)) goto done;
            entry = p[2];
            for (unsigned j = 5; j < wc; j++) {
                if (!p[j] || p[j] >= bound || ids[p[j]].in_main) goto done;
                ids[p[j]].in_main = 1;
            }
            break;
        case SpvOpExecutionMode:
            if (wc != 3 || !entry || p[1] != entry ||
                (p[2] != SpvExecutionModeOriginUpperLeft && p[2] != SpvExecutionModeEarlyFragmentTests)) goto done;
            break;
        case SpvOpName: {
            if (wc < 3 || !p[1] || p[1] >= bound) goto done;
            const uint8_t *last = (const uint8_t *)(p + wc - 1);
            const uint8_t *zero = memchr(p + 2, 0, (wc - 2) * sizeof *p);
            if (!zero || zero < last) goto done;
            for (const uint8_t *b = zero + 1; b < last + sizeof *p; b++) if (*b) goto done;
            break;
        }
        case SpvOpExtension: case SpvOpExecutionModeId: case SpvOpDecorationGroup:
        case SpvOpGroupDecorate: case SpvOpGroupMemberDecorate: case SpvOpDecorateId:
        case SpvOpDecorateString: case SpvOpMemberDecorateString:
            goto done;
        case SpvOpMemberDecorate:
            if (wc != 5 || p[3] != SpvDecorationOffset) goto done;
            break;
        case SpvOpDecorate:
            if (wc < 3 || p[1] >= bound) goto done;
            if (p[2] == SpvDecorationRelaxedPrecision || p[2] == SpvDecorationFPFastMathMode ||
                p[2] == SpvDecorationIndex || p[2] == SpvDecorationComponent) goto done;
            if (p[2] == SpvDecorationLocation) {
                if (wc != 4 || p[3] >= 255 || ids[p[1]].location) goto done;
                ids[p[1]].location = p[3] + 1;
            }
            break;
        case SpvOpTypeInt: case SpvOpTypeFloat: {
            int integer = op == SpvOpTypeInt;
            if (wc != (integer ? 4u : 3u) || !p[1] || p[1] >= bound || (integer && p[3] > 1)) goto done;
            if (p[2] != 32) break;
            unsigned kind = integer ? (p[3] ? FOUT_SINT : FOUT_UINT) : FOUT_FLOAT;
            ids[p[1]].kind = kind;
            types.value[kind][FOUT_SCALAR] = p[1];
            break;
        }
        case SpvOpTypeVector:
            if (wc != 4 || !p[1] || p[1] >= bound || p[2] >= bound) goto done;
            if (p[3] == 4 && ids[p[2]].kind && ids[p[2]].shape == FOUT_SCALAR) {
                unsigned kind = ids[p[2]].kind;
                ids[p[1]].kind = kind;
                ids[p[1]].shape = FOUT_VEC4;
                types.value[kind][FOUT_VEC4] = p[1];
            }
            break;
        case SpvOpTypePointer:
            if (wc != 4 || !p[1] || p[1] >= bound || p[3] >= bound) goto done;
            if (p[2] == SpvStorageClassOutput) {
                ids[p[1]].pointee = p[3];
                if (ids[p[3]].kind) types.pointer[ids[p[3]].kind][ids[p[3]].shape] = p[1];
            }
            break;
        case SpvOpVariable: {
            if (wc < 4 || !p[2] || p[2] >= bound || p[1] >= bound) goto done;
            if (p[3] != SpvStorageClassOutput) break;
            struct fout_id *var = &ids[p[2]];
            const struct fout_id *type = &ids[ids[p[1]].pointee];
            if (wc != 4 || functions || !var->in_main || !type->kind || !var->location || var->location > 8) goto done;
            unsigned location = var->location - 1, bit = 1u << location;
            if (variables[location]) goto done;
            variables[location] = p[2];
            var->role = FOUT_VARIABLE;
            var->root_location = location;
            var->shape = type->shape;
            unsigned target = (u & bit) ? FOUT_UINT : (s & bit) ? FOUT_SINT : FOUT_FLOAT;
            if ((active & bit) && target != type->kind) {
                if (type->kind != FOUT_FLOAT || target == FOUT_FLOAT) goto done;
                changed |= bit;
                var->target = target;
            }
            break;
        }
        case SpvOpConstant:
            if (wc < 4 || !p[2] || p[2] >= bound || p[1] >= bound) goto done;
            if (wc == 4 && ids[p[1]].kind >= FOUT_UINT && p[3] < 4) ids[p[2]].small_index = 1;
            ids[p[2]].value_type = p[1];
            break;
        // Store values must have an identified original 32-bit Float scalar/vec4 type.
        // Unrecognized producers conservatively leave this shader to the final numeric gate.
        case SpvOpLoad: case SpvOpBitcast: case SpvOpConstantComposite: case SpvOpCompositeExtract:
        case SpvOpCompositeConstruct: case SpvOpVectorShuffle: case SpvOpCopyObject: case SpvOpSelect:
        case SpvOpPhi: case SpvOpFAdd: case SpvOpFMul: case SpvOpFDiv: case SpvOpFSub:
        case SpvOpFNegate: case SpvOpExtInst: case SpvOpConvertSToF: case SpvOpConvertUToF:
        case SpvOpImageSampleImplicitLod: case SpvOpImageSampleExplicitLod:
            if (wc < (op == SpvOpExtInst ? 5u : 4u) || !p[2] || p[2] >= bound || p[1] >= bound) goto done;
            ids[p[2]].value_type = p[1];
            break;
        case SpvOpAccessChain: case SpvOpInBoundsAccessChain: {
            if (wc < 5 || !p[2] || p[2] >= bound || p[3] >= bound || p[1] >= bound) goto done;
            const struct fout_id *var = &ids[p[3]];
            if (!var->role) break;
            if (var->role != FOUT_VARIABLE || var->shape != FOUT_VEC4 || wc != 5 || p[4] >= bound ||
                !ids[p[4]].small_index || !ids[p[1]].pointee) goto done;
            if (var->target && ids[p[1]].pointee != types.value[FOUT_FLOAT][FOUT_SCALAR]) goto done;
            ids[p[2]].role = FOUT_COMPONENT;
            ids[p[2]].root_location = var->root_location;
            ids[p[2]].target = var->target;
            break;
        }
        case SpvOpFunction:
            if (!functions) functions = i;
            break;
        default: break;
        }
        i += wc;
    }
    if (!logical || !entry || !functions || !changed) goto done;

    // Check every use, including forward references. Unknown instructions/aliases,
    // pointer reads, function arguments and stores with memory operands all decline.
    for (size_t i = 5; i < n;) {
        const uint32_t *p = w + i;
        unsigned wc = p[0] >> 16, op = p[0] & 65535;
        // OpName's target names an ID, and its remaining words encode a string.
        // Only ExtInst's instruction number is literal; the set and arguments are IDs.
        for (unsigned j = 1; j < (op == SpvOpName ? 2u : wc); j++) {
            if (op == SpvOpCapability || (op == SpvOpMemberDecorate && j >= 2) ||
                (op == SpvOpExtInst && j == 4) ||
                (op == SpvOpConstant && j >= 3) ||
                (op == SpvOpDecorate && j >= 2 && (p[2] == SpvDecorationLocation ||
                 p[2] == SpvDecorationBinding || p[2] == SpvDecorationDescriptorSet || p[2] == SpvDecorationArrayStride))) continue;
            if (op == SpvOpExtInst && (!p[j] || p[j] >= bound)) goto done;
            if (p[j] >= bound || !ids[p[j]].role) continue;
            struct fout_id v = ids[p[j]];
            if ((op == SpvOpVariable && j == 2) || (op == SpvOpName && j == 1) ||
                (op == SpvOpEntryPoint && j >= 5 && v.role == FOUT_VARIABLE) ||
                (op == SpvOpDecorate && j == 1 && p[2] == SpvDecorationLocation)) continue;
            if ((op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain) && wc == 5 &&
                ids[p[2]].role == FOUT_COMPONENT && (j == 2 || j == 3)) continue;
            if (op != SpvOpStore || wc != 3 || j != 1 || p[2] >= bound) goto done;
            if (v.target) {
                if (ids[p[2]].value_type != types.value[FOUT_FLOAT][v.shape]) goto done;
                written |= 1u << v.root_location;
                stores++;
            }
        }
        i += wc;
    }
    if (written != changed) goto done;
    // Two integer kinds, each at most one scalar, vec4 and two pointers (4 words each).
    uint32_t *out = malloc((n + 32 + 4 * stores) * sizeof *out);
    if (!out) goto done;
    memcpy(out, w, 5 * sizeof *out);
    size_t at = 5;
    uint32_t next = bound;
    for (size_t i = 5; i < n;) {
        const uint32_t *p = w + i;
        unsigned wc = p[0] >> 16, op = p[0] & 65535;
        if (i == functions) at += fout_declarations(out + at, &next, &types, ids, variables);
        if (op == SpvOpVariable && ids[p[2]].target) {
            i += wc;
            continue;
        }
        if (op == SpvOpStore && wc == 3 && p[1] < bound && ids[p[1]].target) {
            struct fout_id v = ids[p[1]];
            uint32_t cast[] = {4u << 16 | SpvOpBitcast, types.value[v.target][v.shape], next++, p[2]};
            memcpy(out + at, cast, sizeof cast);
            at += 4;
            memcpy(out + at, p, wc * sizeof *p);
            out[at + 2] = cast[2];
        } else {
            memcpy(out + at, p, wc * sizeof *p);
            if ((op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain) && ids[p[2]].target)
                out[at + 1] = types.pointer[ids[p[2]].target][FOUT_SCALAR];
        }
        at += wc;
        i += wc;
    }
    out[3] = next;
    struct s2a_frag_outputs check;
    if (s2a_libpack_spv_frag_interface((uint8_t *)out, at * sizeof *out, &check) ||
        check.components != base->components || check.uint_locations != (base->uint_locations | u) ||
        check.sint_locations != (base->sint_locations | s)) {
        free(out);
        goto done;
    }
    free(*bytes);
    *bytes = (uint8_t *)out;
    *len = at * sizeof *out;
done:
    free(ids);
}
#endif
