// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 计算存储写变体。不能证明每个写址均可标记的绑定保留原回写范围。
#pragma once
#include <stdlib.h>
#include <string.h>
#include "nvn_backend.h"
#include "nvn_refl.h"
#include "../direct/spirv_result.h"
#include "../../../graphics/third_party/spirv_cross/GLSL.std.450.h"

enum {
    DP_MAX_BINDINGS = 256,
    DP_PAGE_SHIFT = 12,
    DP_PAGE_BYTES = 1 << DP_PAGE_SHIFT,
    DP_MAX_PAGES = 65536,
    DP_MIN_BYTES = 256 * 1024,
    DP_BINDING_WORDS = 4,  // first word, exclusive limit, page bias in words, bitmap word offset
};

struct dp_spv_id {
    const uint32_t *def;
    uint32_t set, binding, stride, ent;
    bool zero_offset, glsl;
};

struct dp_spv_site {
    uint32_t ent, index;  // ent is layout index + 1
};

struct dp_spv {
    struct dp_spv_id *ids;
    unsigned original_bound, bound;
    uint32_t ui, boolean, void_type, block, array, block_ptr, uint_ptr, fn_type, buffer, mark;
    uint32_t zero, one, two, three, five, ten, mask, scope, subgroup_scope, yes, storage;
    bool subgroup, have_group, have_vote;
    uint32_t config[DP_MAX_BINDINGS];
    uint32_t *out;
};

static const uint32_t *dp_def(const struct dp_spv *s, uint32_t id, SpvOp op, unsigned min) {
    const uint32_t *d = id < s->original_bound ? s->ids[id].def : NULL;
    return d && (d[0] & 65535u) == (unsigned)op && d[0] >> 16 >= min ? d : NULL;
}

static uint32_t dp_type(const struct dp_spv *s, uint32_t id) {
    const uint32_t *d = id < s->original_bound ? s->ids[id].def : NULL;
    return d && s2a_spv_result_word(d[0] & 65535u) == 2 ? d[1] : 0;
}

static uint32_t dp_writer(const uint32_t *p) {
    switch (p[0] & 65535u) {
    case SpvOpStore:
    case SpvOpCopyMemory:
    case SpvOpCopyMemorySized:
    case SpvOpAtomicStore:
    case SpvOpAtomicFlagClear:
        return p[0] >> 16 > 1 ? p[1] : 0;
    case SpvOpAtomicExchange:
    case SpvOpAtomicCompareExchange:
    case SpvOpAtomicCompareExchangeWeak:
    case SpvOpAtomicIIncrement:
    case SpvOpAtomicIDecrement:
    case SpvOpAtomicIAdd:
    case SpvOpAtomicISub:
    case SpvOpAtomicSMin:
    case SpvOpAtomicUMin:
    case SpvOpAtomicSMax:
    case SpvOpAtomicUMax:
    case SpvOpAtomicAnd:
    case SpvOpAtomicOr:
    case SpvOpAtomicXor:
    case SpvOpAtomicFlagTestAndSet:
    case SpvOpAtomicFMinEXT:
    case SpvOpAtomicFMaxEXT:
    case SpvOpAtomicFAddEXT:
        return p[0] >> 16 > 3 ? p[3] : 0;
    default:
        return 0;
    }
}

static struct dp_spv_site dp_site(const struct dp_spv *s, uint32_t ptr, bool *unknown) {
    // The direct compiler lowers buffers to a block containing a scalar array.
    // Follow pointer copies, including copies of the final element pointer.
    unsigned fuel = s->original_bound;
    const uint32_t *chain = NULL, *p;
    bool flat = true;
    while (fuel-- && ptr < s->original_bound && (p = s->ids[ptr].def)) {
        switch (p[0] & 65535u) {
        case SpvOpVariable: {
            uint32_t slot = s->ids[ptr].ent;
            if (!slot || p[0] >> 16 < 4 || !flat || !chain || chain[0] >> 16 != 6)
                return (struct dp_spv_site){slot, 0};
            const uint32_t *member = dp_def(s, chain[4], SpvOpConstant, 4);
            const uint32_t *bp = dp_def(s, p[1], SpvOpTypePointer, 4);
            const uint32_t *block = bp ? dp_def(s, bp[3], SpvOpTypeStruct, 3) : NULL;
            if (!member || member[0] >> 16 != 4 || member[3] ||
                !block || block[0] >> 16 != 3 || !s->ids[bp[3]].zero_offset ||
                block[2] >= s->original_bound || s->ids[block[2]].stride != 4)
                return (struct dp_spv_site){slot, 0};
            const uint32_t *index = dp_def(s, dp_type(s, chain[5]), SpvOpTypeInt, 4);
            const uint32_t *ep = dp_def(s, chain[1], SpvOpTypePointer, 4);
            const uint32_t *elem = ep ? dp_def(s, ep[3], SpvOpTypeInt, 4) : NULL;
            if (!elem && ep) elem = dp_def(s, ep[3], SpvOpTypeFloat, 3);
            return (struct dp_spv_site){slot, index && index[2] == 32 && elem && elem[2] == 32 ? chain[5] : 0};
        }
        case SpvOpAccessChain:
        case SpvOpInBoundsAccessChain:
        case SpvOpPtrAccessChain:
        case SpvOpInBoundsPtrAccessChain:
        case SpvOpCopyObject: {
            const unsigned op = p[0] & 65535u;
            if (op != SpvOpCopyObject) {
                // Keep following an unsupported shape to identify the affected binding.
                flat = flat && !chain && (op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain);
                chain = p;
            }
            ptr = p[0] >> 16 >= 4 ? p[3] : 0;
            break;
        }
        default:
            *unknown = true;
            return (struct dp_spv_site){0};
        }
    }
    *unknown = true;
    return (struct dp_spv_site){0};
}

#define DP_EMIT(s, op, ...) do { \
    const uint32_t dp_operands[] = {__VA_ARGS__}; \
    *(s)->out++ = ((1u + sizeof dp_operands / sizeof *dp_operands) << 16) | (op); \
    memcpy((s)->out, dp_operands, sizeof dp_operands); \
    (s)->out += sizeof dp_operands / sizeof *dp_operands; \
} while (0)

static void dp_globals(struct dp_spv *s, uint32_t n, uint32_t atomic_scope) {
    uint32_t *types[] = {&s->ui, &s->boolean, &s->void_type};
    for (uint32_t i = 0; i < 3; ++i) {
        if (*types[i]) continue;
        *types[i] = s->bound++;
        if (i == 0) DP_EMIT(s, SpvOpTypeInt, s->ui, 32, 0);
        if (i == 1) DP_EMIT(s, SpvOpTypeBool, s->boolean);
        if (i == 2) DP_EMIT(s, SpvOpTypeVoid, s->void_type);
    }
    DP_EMIT(s, SpvOpTypeRuntimeArray, s->array, s->ui);
    DP_EMIT(s, SpvOpTypeStruct, s->block, s->array);
    DP_EMIT(s, SpvOpTypePointer, s->block_ptr, s->storage, s->block);
    if (!s->uint_ptr) {
        s->uint_ptr = s->bound++;
        DP_EMIT(s, SpvOpTypePointer, s->uint_ptr, s->storage, s->ui);
    }
    if (!s->fn_type) {
        s->fn_type = s->bound++;
        DP_EMIT(s, SpvOpTypeFunction, s->fn_type, s->void_type, s->ui, s->ui, s->boolean);
    }
    uint32_t *constants[] = {&s->zero, &s->one, &s->two, &s->three, &s->five, &s->ten,
                             &s->mask, &s->scope, &s->subgroup_scope};
    const uint32_t values[] = {0, 1, 2, 3, 5, DP_PAGE_SHIFT - 2, 31, atomic_scope, SpvScopeSubgroup};
    for (uint32_t i = 0; i < sizeof values / sizeof *values; ++i) {
        *constants[i] = s->bound++;
        DP_EMIT(s, SpvOpConstant, s->ui, *constants[i], values[i]);
    }
    s->yes = s->bound++;
    DP_EMIT(s, SpvOpConstantTrue, s->boolean, s->yes);
    for (uint32_t i = 0; i < n; ++i) if (s->config[i]) {
        s->config[i] = s->bound++;
        DP_EMIT(s, SpvOpConstant, s->ui, s->config[i], i * DP_BINDING_WORDS);
    }
    DP_EMIT(s, SpvOpVariable, s->block_ptr, s->buffer, s->storage);
}

static void dp_helper(struct dp_spv *s) {
    uint32_t cfg = s->bound++, index = s->bound++, wrote = s->bound++, entry = s->bound++;
    uint32_t first_ptr = s->bound++, first = s->bound++, li = s->bound++, limit_ptr = s->bound++, limit = s->bound++;
    uint32_t below = s->bound++, within = s->bound++, in_range = s->bound++, active = s->bound++;
    uint32_t body = s->bound++, done = s->bound++, offset_index = s->bound++, offset_ptr = s->bound++;
    uint32_t bi = s->bound++, bp = s->bound++, bias = s->bound++, delta = s->bound++, adjusted = s->bound++;
    uint32_t offset = s->bound++, page = s->bound++, word = s->bound++, bit = s->bound++;
    uint32_t addr = s->bound++, ptr = s->bound++, mask = s->bound++, prev = s->bound++;
    DP_EMIT(s, SpvOpFunction, s->void_type, s->mark, SpvFunctionControlMaskNone, s->fn_type);
    DP_EMIT(s, SpvOpFunctionParameter, s->ui, cfg);
    DP_EMIT(s, SpvOpFunctionParameter, s->ui, index);
    DP_EMIT(s, SpvOpFunctionParameter, s->boolean, wrote);
    DP_EMIT(s, SpvOpLabel, entry);
    DP_EMIT(s, SpvOpAccessChain, s->uint_ptr, first_ptr, s->buffer, s->zero, cfg);
    DP_EMIT(s, SpvOpLoad, s->ui, first, first_ptr);
    DP_EMIT(s, SpvOpIAdd, s->ui, li, cfg, s->one);
    DP_EMIT(s, SpvOpAccessChain, s->uint_ptr, limit_ptr, s->buffer, s->zero, li);
    DP_EMIT(s, SpvOpLoad, s->ui, limit, limit_ptr);
    DP_EMIT(s, SpvOpUGreaterThanEqual, s->boolean, within, index, first);
    DP_EMIT(s, SpvOpULessThan, s->boolean, below, index, limit);
    DP_EMIT(s, SpvOpLogicalAnd, s->boolean, in_range, within, below);
    DP_EMIT(s, SpvOpLogicalAnd, s->boolean, active, in_range, wrote);
    DP_EMIT(s, SpvOpSelectionMerge, done, SpvSelectionControlMaskNone);
    DP_EMIT(s, SpvOpBranchConditional, active, body, done);
    DP_EMIT(s, SpvOpLabel, body);
    DP_EMIT(s, SpvOpIAdd, s->ui, bi, cfg, s->two);
    DP_EMIT(s, SpvOpAccessChain, s->uint_ptr, bp, s->buffer, s->zero, bi);
    DP_EMIT(s, SpvOpLoad, s->ui, bias, bp);
    DP_EMIT(s, SpvOpISub, s->ui, delta, index, first);
    DP_EMIT(s, SpvOpIAdd, s->ui, adjusted, delta, bias);
    DP_EMIT(s, SpvOpIAdd, s->ui, offset_index, cfg, s->three);
    DP_EMIT(s, SpvOpAccessChain, s->uint_ptr, offset_ptr, s->buffer, s->zero, offset_index);
    DP_EMIT(s, SpvOpLoad, s->ui, offset, offset_ptr);
    DP_EMIT(s, SpvOpShiftRightLogical, s->ui, page, adjusted, s->ten);
    DP_EMIT(s, SpvOpShiftRightLogical, s->ui, word, page, s->five);
    DP_EMIT(s, SpvOpBitwiseAnd, s->ui, bit, page, s->mask);
    DP_EMIT(s, SpvOpIAdd, s->ui, addr, offset, word);
    DP_EMIT(s, SpvOpAccessChain, s->uint_ptr, ptr, s->buffer, s->zero, addr);
    DP_EMIT(s, SpvOpShiftLeftLogical, s->ui, mask, s->one, bit);
    uint32_t atomic_done = done;
    if (s->subgroup) {
        uint32_t same_word = s->bound++, same_bit = s->bound++, same = s->bound++;
        uint32_t elected = s->bound++, distinct = s->bound++, emit = s->bound++, atomic = s->bound++;
        atomic_done = s->bound++;
        // 同一动态写点上活跃 lane 若全落同一位，只由一 lane 原子置位。
        // 混合页的 lane 各自置位。先投票并选 lane，再分支，避免在分支里重新选举。
        DP_EMIT(s, SpvOpGroupNonUniformAllEqual, s->boolean, same_word, s->subgroup_scope, addr);
        DP_EMIT(s, SpvOpGroupNonUniformAllEqual, s->boolean, same_bit, s->subgroup_scope, bit);
        DP_EMIT(s, SpvOpGroupNonUniformElect, s->boolean, elected, s->subgroup_scope);
        DP_EMIT(s, SpvOpLogicalAnd, s->boolean, same, same_word, same_bit);
        DP_EMIT(s, SpvOpLogicalNot, s->boolean, distinct, same);
        DP_EMIT(s, SpvOpLogicalOr, s->boolean, emit, distinct, elected);
        DP_EMIT(s, SpvOpSelectionMerge, atomic_done, SpvSelectionControlMaskNone);
        DP_EMIT(s, SpvOpBranchConditional, emit, atomic, atomic_done);
        DP_EMIT(s, SpvOpLabel, atomic);
    }
    // 多个 invocation 可能碰同一字，Relaxed AtomicOr 合并置位。
    DP_EMIT(s, SpvOpAtomicOr, s->ui, prev, ptr, s->scope, s->zero, mask);
    DP_EMIT(s, SpvOpBranch, atomic_done);
    if (s->subgroup) {
        DP_EMIT(s, SpvOpLabel, atomic_done);
        DP_EMIT(s, SpvOpBranch, done);
    }
    DP_EMIT(s, SpvOpLabel, done);
    *s->out++ = (1u << 16) | SpvOpReturn;
    *s->out++ = (1u << 16) | SpvOpFunctionEnd;
}

static bool dp_candidate(const nvn_gpu_layout_ent *e) {
    return e->cls == NVN_GPU_RES_SSBO && e->src_kind != NVN_RB_SPILL && (e->access & NVN_GPU_ACC_W);
}

static uint32_t *dp_rewrite(const uint32_t *code, size_t words, const nvn_gpu_layout_ent *ents,
                            uint32_t n, uint32_t new_set, bool subgroup, uint8_t *covered,
                            size_t *new_words) {
    *new_words = words;
    if (n > DP_MAX_BINDINGS || words < 5 || words > (1u << 20) ||
        code[0] != SpvMagicNumber || !code[3] || code[3] > 65536)
        return NULL;
    struct dp_spv s = {.original_bound = code[3], .bound = code[3]};
    s.subgroup = subgroup && code[1] >= 0x00010300u;
    s.storage = code[1] >= 0x00010300u ? SpvStorageClassStorageBuffer : SpvStorageClassUniform;
    uint32_t atomic_scope = SpvScopeDevice;
    const uint32_t *end = code + words, *globals = NULL, *annotations = NULL;
    uint32_t *rewritten = NULL;
    s.ids = calloc(s.bound, sizeof *s.ids);
    if (!s.ids) return NULL;
    for (const uint32_t *p = code + 5; p < end; p += p[0] >> 16) {
        unsigned op = p[0] & 65535u, len = p[0] >> 16;
        if (!len || len > (size_t)(end - p)) goto finish;
        const unsigned result = s2a_spv_result_word(op);
        if (result && result < len && p[result] < s.bound) s.ids[p[result]].def = p;
        switch (op) {
        case SpvOpCapability:
            if (len != 2) goto finish;
            switch (p[1]) {
            case SpvCapabilityGroupNonUniform: s.have_group = true; break;
            case SpvCapabilityGroupNonUniformVote: s.have_vote = true; break;
            case SpvCapabilityVariablePointers:
            case SpvCapabilityVariablePointersStorageBuffer:
            case SpvCapabilityPhysicalStorageBufferAddresses:
            case SpvCapabilityUntypedPointersKHR:
            case SpvCapabilityCooperativeMatrixNV:
            case SpvCapabilityCooperativeMatrixKHR:
            case SpvCapabilityCooperativeVectorTrainingNV:
            case SpvCapabilityRawAccessChainsNV:
            case SpvCapabilityTensorsARM:
            case SpvCapabilityFunctionPointersINTEL:
                goto finish;
            }
            break;
        case SpvOpExtInstImport:
            if (len >= 6 && p[1] < s.bound && !memcmp(p + 2, "GLSL.std.450", sizeof "GLSL.std.450"))
                s.ids[p[1]].glsl = true;
            break;
        case SpvOpExtInst:
            if (len < 5 || p[3] >= s.bound || !s.ids[p[3]].glsl) goto finish;
            if (p[4] == GLSLstd450Modf || p[4] == GLSLstd450Frexp) {
                const uint32_t *t = len == 7 ? dp_def(&s, dp_type(&s, p[6]), SpvOpTypePointer, 4) : NULL;
                if (!t || (t[2] != SpvStorageClassFunction && t[2] != SpvStorageClassPrivate)) goto finish;
            }
            break;
        case SpvOpCooperativeMatrixStoreNV:
        case SpvOpCooperativeMatrixStoreKHR:
        case SpvOpCooperativeMatrixStoreTensorNV:
        case SpvOpTensorWriteARM:
        case SpvOpSubgroupBlockWriteINTEL:
        case SpvOpMaskedScatterINTEL:
            goto finish;
        case SpvOpEntryPoint:
            if (len < 4 || p[1] != SpvExecutionModelGLCompute || len == UINT16_MAX) goto finish;
            break;
        case SpvOpMemoryModel:
            if (len != 3 || p[1] != SpvAddressingModelLogical) goto finish;
            if (p[2] == SpvMemoryModelVulkan) atomic_scope = SpvScopeQueueFamily;
            else if (p[2] != SpvMemoryModelGLSL450) goto finish;
            break;
        case SpvOpGroupDecorate:
        case SpvOpGroupMemberDecorate:
        case SpvOpDecorateId:
            goto finish;
        case SpvOpDecorate:
            if (len != 4 || p[1] >= s.bound) break;
            if (p[2] == SpvDecorationDescriptorSet) {
                if (p[3] >= new_set) goto finish;
                s.ids[p[1]].set = p[3] + 1;
            }
            if (p[2] == SpvDecorationBinding) s.ids[p[1]].binding = p[3] + 1;
            if (p[2] == SpvDecorationArrayStride) s.ids[p[1]].stride = p[3];
            break;
        case SpvOpMemberDecorate:
            if (len == 5 && p[1] < s.bound && !p[2] && p[3] == SpvDecorationOffset && !p[4])
                s.ids[p[1]].zero_offset = true;
            break;
        case SpvOpTypeInt:
            if (len == 4 && p[2] == 32 && !p[3]) s.ui = p[1];
            break;
        case SpvOpTypeBool:
            if (len == 2) s.boolean = p[1];
            break;
        case SpvOpTypeVoid:
            if (len == 2) s.void_type = p[1];
            break;
        case SpvOpFunction:
            if (!globals) globals = p;
            break;
        }
        if (!annotations && op >= SpvOpTypeVoid && op <= SpvOpTypeForwardPointer) annotations = p;
    }
    if (!globals || !annotations) goto finish;
    for (uint32_t i = 1; i < s.bound; ++i) {
        const uint32_t *p = s.ids[i].def;
        if (!p) continue;
        unsigned op = p[0] & 65535u, len = p[0] >> 16;
        if (op == SpvOpTypePointer && len == 4 && s.ui && p[2] == s.storage && p[3] == s.ui)
            s.uint_ptr = i;
        if (op == SpvOpTypeFunction && len == 6 && p[2] == s.void_type &&
            p[3] == s.ui && p[4] == s.ui && p[5] == s.boolean)
            s.fn_type = i;
        if (op != SpvOpVariable || !s.ids[i].set || !s.ids[i].binding) continue;
        for (uint32_t e = 0; e < n; ++e)
            if (dp_candidate(&ents[e]) && ents[e].set + 1u == s.ids[i].set &&
                ents[e].binding + 1u == s.ids[i].binding)
                s.ids[i].ent = e + 1;
    }

    // One pass determines complete write coverage per binding, including rejected write bounds.
    uint8_t unsupported[DP_MAX_BINDINGS] = {0};
    size_t sites = 0, entries = 0;
    for (const uint32_t *p = code + 5; p < end; p += p[0] >> 16) {
        const unsigned op = p[0] & 65535u;
        if (op == SpvOpEntryPoint) entries++;
        const uint32_t ptr = dp_writer(p);
        if (!ptr) continue;
        const uint32_t *type = dp_def(&s, dp_type(&s, ptr), SpvOpTypePointer, 4);
        if (!type) goto finish;
        if (type[2] != SpvStorageClassUniform && type[2] != SpvStorageClassStorageBuffer) continue;
        bool unknown = false;
        struct dp_spv_site site = dp_site(&s, ptr, &unknown);
        if (unknown) goto finish;
        if (!site.ent) continue;
        unsigned e = site.ent - 1;
        if (!site.index || ents[e].count != 1 || op == SpvOpCopyMemorySized ||
            op == SpvOpAtomicFlagClear || op == SpvOpAtomicFlagTestAndSet ||
            op == SpvOpAtomicCompareExchangeWeak || (op == SpvOpAtomicCompareExchange && p[0] >> 16 != 9))
            unsupported[e] = 1;
        else {
            s.config[e] = 1;
            sites++;
        }
    }
    bool any = false;
    for (uint32_t i = 0; i < n; ++i) {
        if (unsupported[i]) s.config[i] = 0;
        any |= !!s.config[i];
    }
    if (!any) goto finish;

    s.array = s.bound++;
    s.block = s.bound++;
    s.block_ptr = s.bound++;
    s.buffer = s.bound++;
    s.mark = s.bound++;
    rewritten = malloc((words + entries + 512 + 4 * n + 16 * sites) * sizeof *rewritten);
    if (!rewritten) goto finish;
    memcpy(rewritten, code, 5 * sizeof *code);
    s.out = rewritten + 5;
    if (s.subgroup && !s.have_group) DP_EMIT(&s, SpvOpCapability, SpvCapabilityGroupNonUniform);
    if (s.subgroup && !s.have_vote) DP_EMIT(&s, SpvOpCapability, SpvCapabilityGroupNonUniformVote);
    for (const uint32_t *p = code + 5; p < end; p += p[0] >> 16) {
        unsigned op = p[0] & 65535u, len = p[0] >> 16;
        if (p == annotations) {
            DP_EMIT(&s, SpvOpDecorate, s.array, SpvDecorationArrayStride, 4);
            DP_EMIT(&s, SpvOpMemberDecorate, s.block, 0, SpvDecorationOffset, 0);
            DP_EMIT(&s, SpvOpDecorate, s.block,
                    s.storage == SpvStorageClassUniform ? SpvDecorationBufferBlock : SpvDecorationBlock);
            DP_EMIT(&s, SpvOpDecorate, s.buffer, SpvDecorationDescriptorSet, new_set);
            DP_EMIT(&s, SpvOpDecorate, s.buffer, SpvDecorationBinding, 0);
        }
        if (p == globals) dp_globals(&s, n, atomic_scope);
        memcpy(s.out, p, len * sizeof *p);
        if (op == SpvOpEntryPoint && code[1] >= 0x00010400u) {
            *s.out += 1u << 16;
            s.out[len++] = s.buffer;
        }
        s.out += len;
        uint32_t ptr = dp_writer(p);
        if (!ptr) continue;
        // ID lookup is bounded by the original module, even after allocating new IDs.
        bool unused = false;
        if (!dp_type(&s, ptr)) continue;
        struct dp_spv_site site = dp_site(&s, ptr, &unused);
        if (!site.ent || !s.config[site.ent - 1]) continue;
        uint32_t index = site.index, wrote = s.yes;
        if (dp_type(&s, index) != s.ui) {
            index = s.bound++;
            DP_EMIT(&s, SpvOpBitcast, s.ui, index, site.index);
        }
        if (op == SpvOpAtomicCompareExchange) {
            wrote = s.bound++;
            DP_EMIT(&s, SpvOpIEqual, s.boolean, wrote, p[2], p[8]);
        }
        uint32_t call = s.bound++;
        DP_EMIT(&s, SpvOpFunctionCall, s.void_type, call, s.mark, s.config[site.ent - 1], index, wrote);
    }
    dp_helper(&s);
    rewritten[3] = s.bound;
    *new_words = (size_t)(s.out - rewritten);
    for (uint32_t i = 0; i < n; ++i) covered[i] = s.config[i] != 0;
finish:
    free(s.ids);
    return rewritten;
}
#undef DP_EMIT
