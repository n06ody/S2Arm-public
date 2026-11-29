// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once

#include "../../../graphics/third_party/spirv_cross/spirv.h"
#include "../../../graphics/third_party/spirv_cross/GLSL.std.450.h"

// 只读诊断证书。未知指令或值保守拒绝；任何证书都不参与渲染决策。
enum load_dc_quad_source { LDC_QUAD_UNKNOWN, LDC_QUAD_STATIC, LDC_QUAD_VB, LDC_QUAD_UBO, LDC_QUAD_VB_UBO };
enum { LDC_QUAD_STRIP = 1, LDC_QUAD_FAN = 2 };
struct load_dc_quad {
    float x0, y0, x1, y1;  // 已验证的 NDC 矩形
    uint32_t position[4][4];
    uint8_t ref[4][4];  // 0 常量，1..64 来自 location * 4 + component + 1
    uint16_t read_locations;
    uint8_t corners[4], topology, source, vb_recipe;
};
enum load_dc_quad_fault_reason {
    LDC_QFAULT_NOT_RUN, LDC_QFAULT_HEADER, LDC_QFAULT_ALLOC, LDC_QFAULT_ENTRY, LDC_QFAULT_INSTRUCTION,
    LDC_QFAULT_FUNCTIONS, LDC_QFAULT_BLOCKS, LDC_QFAULT_FEATURE, LDC_QFAULT_ACCESS_CHAIN,
    LDC_QFAULT_LOAD, LDC_QFAULT_SOURCE, LDC_QFAULT_UNWRITTEN, LDC_QFAULT_STORE, LDC_QFAULT_POSITION,
    LDC_QFAULT_OPCODE, LDC_QFAULT_VALUE, LDC_QFAULT_COUNT
};
struct load_dc_quad_fault {
    uint32_t word, detail;
    uint16_t opcode, words, storage;
    uint8_t reason;
};
enum ldc_layout_check {
    LDC_LAYOUT_NO_SCAN, LDC_LAYOUT_UNSUPPORTED, LDC_LAYOUT_DISCARD, LDC_LAYOUT_NO_COVERAGE, LDC_LAYOUT_CHECKED
};
struct load_dc_shader {
    struct load_dc_quad quad;
    struct load_dc_quad_fault quad_fault;
    uint32_t color_writes;  // 每槽四位，所有已证明的正常出口均写入这些分量。
    uint8_t triangle, writes_rgba, discard, external, readonly_layout, layout_check;
};

struct load_dc_spv_id {
    const uint32_t *decl;
    uint32_t builtin, member, point_size, location, component, set, binding;
    uint8_t block;
};

struct load_dc_spv {
    struct load_dc_spv_id *id;
    const uint32_t *words, *body, *end;
    struct load_dc_quad_fault *quad_fault;
    uint32_t bound, glsl450, entry_id;
    uint8_t discard, external, unsupported, fs_flow;
};

static SpvOp ldc_op(const uint32_t *w) { return (SpvOp)(w[0] & 0xffffu); }

static void ldc_note_fault(const struct load_dc_spv *s, enum load_dc_quad_fault_reason reason,
                            const uint32_t *w, uint16_t storage, uint32_t detail) {
    struct load_dc_quad_fault *f = s->quad_fault;
    if (!f || f->reason) return;
    *f = (struct load_dc_quad_fault){.reason = (uint8_t)reason, .storage = storage, .detail = detail};
    if (w && w < s->end) {
        f->word = (uint32_t)(w - s->words);
        f->opcode = (uint16_t)ldc_op(w);
        f->words = (uint16_t)(w[0] >> 16);
    }
}

static const uint32_t *ldc_decl(const struct load_dc_spv *s, uint32_t id, SpvOp op) {
    const uint32_t *w = id < s->bound ? s->id[id].decl : NULL;
    return w && ldc_op(w) == op ? w : NULL;
}

static int ldc_local_storage(uint32_t storage) {
    return storage == SpvStorageClassInput || storage == SpvStorageClassOutput ||
        storage == SpvStorageClassFunction || storage == SpvStorageClassPrivate;
}

// 两种证书都只接受单入口；顶点证书及旧片元证书还要求单直线块。
static int ldc_scan(struct load_dc_spv *s, const uint32_t *w, const char *entry, SpvExecutionModel stage) {
    uint32_t target = 0, function = 0;
    unsigned entries = 0;
    for (; w < s->end; w += w[0] >> 16) {
        const uint32_t n = w[0] >> 16;
        if (!n || (size_t)(s->end - w) < n) {
            ldc_note_fault(s, LDC_QFAULT_INSTRUCTION, w, UINT16_MAX, 0);
            return 0;
        }
        const SpvOp op = ldc_op(w);
        switch (op) {
        case SpvOpExtInstImport:
            if (n == 6 && w[1] < s->bound && !memcmp(w + 2, "GLSL.std.450", sizeof "GLSL.std.450"))
                s->glsl450 = w[1];
            break;
        case SpvOpEntryPoint:
            if (++entries != 1 || n < 4 || w[1] != (uint32_t)stage ||
                !memchr(w + 3, 0, (n - 3) * sizeof *w) || strcmp((const char *)(w + 3), entry)) {
                ldc_note_fault(s, LDC_QFAULT_ENTRY, w, UINT16_MAX, entries);
                return 0;
            }
            if (!w[2] || w[2] >= s->bound) return 0;
            target = s->entry_id = w[2];
            break;
        case SpvOpDecorate:
            if (n == 3 && w[1] < s->bound && w[2] == SpvDecorationBlock) s->id[w[1]].block = 1;
            if (n == 4 && w[1] < s->bound) {
                struct load_dc_spv_id *id = &s->id[w[1]];
                if (w[2] == SpvDecorationBuiltIn) {
                    id->builtin = w[3] + 1;
                    if (w[3] == SpvBuiltInSampleMask) {
                        s->unsupported = 1;
                        ldc_note_fault(s, LDC_QFAULT_FEATURE, w, UINT16_MAX, w[3]);
                    }
                }
                if (w[2] == SpvDecorationLocation) id->location = w[3] + 1;
                if (w[2] == SpvDecorationDescriptorSet) id->set = w[3] + 1;
                if (w[2] == SpvDecorationBinding) id->binding = w[3] + 1;
                if (w[2] == SpvDecorationComponent || w[2] == SpvDecorationIndex) id->component |= w[3];
            }
            break;
        case SpvOpMemberDecorate:
            if (n == 5 && w[1] < s->bound && w[3] == SpvDecorationBuiltIn) {
                if (w[4] == SpvBuiltInPosition) s->id[w[1]].member = w[2] + 1;
                if (w[4] == SpvBuiltInPointSize) s->id[w[1]].point_size = w[2] + 1;
                if (w[4] == SpvBuiltInSampleMask) {
                    s->unsupported = 1;
                    ldc_note_fault(s, LDC_QFAULT_FEATURE, w, UINT16_MAX, w[4]);
                }
            }
            break;
        case SpvOpGroupDecorate: case SpvOpGroupMemberDecorate: case SpvOpUndef:
        case SpvOpSpecConstant: case SpvOpSpecConstantOp: case SpvOpSpecConstantComposite:
        case SpvOpSpecConstantTrue: case SpvOpSpecConstantFalse:
            s->unsupported = 1;
            ldc_note_fault(s, LDC_QFAULT_FEATURE, w, UINT16_MAX, 0);
            break;
        case SpvOpExecutionMode:
            if (stage == SpvExecutionModelVertex || (n >= 3 &&
                w[2] != SpvExecutionModeOriginUpperLeft && w[2] != SpvExecutionModeEarlyFragmentTests)) {
                s->unsupported = 1;
                ldc_note_fault(s, LDC_QFAULT_FEATURE, w, UINT16_MAX, n >= 3 ? w[2] : 0);
            }
            break;
        case SpvOpCapability:
            if (n == 2 && (w[1] == SpvCapabilityClipDistance || w[1] == SpvCapabilityCullDistance ||
                          w[1] == SpvCapabilityPhysicalStorageBufferAddresses)) {
                s->unsupported = 1;
                ldc_note_fault(s, LDC_QFAULT_FEATURE, w, UINT16_MAX, w[1]);
            }
            break;
        case SpvOpExecutionModeId:
            s->unsupported = 1;
            ldc_note_fault(s, LDC_QFAULT_FEATURE, w, UINT16_MAX, n >= 3 ? w[2] : 0);
            break;
        case SpvOpKill: case SpvOpTerminateInvocation: case SpvOpDemoteToHelperInvocation:
            s->discard = 1;
            ldc_note_fault(s, LDC_QFAULT_FEATURE, w, UINT16_MAX, 0);
            break;
        case SpvOpTypePointer: case SpvOpTypeVector: case SpvOpTypeFloat: case SpvOpTypeInt:
        case SpvOpTypeStruct: case SpvOpTypeImage: case SpvOpTypeSampledImage: case SpvOpTypeMatrix:
        case SpvOpTypeArray:
            if (n >= 3 && w[1] < s->bound) s->id[w[1]].decl = w;
            break;
        case SpvOpTypeBool: case SpvOpTypeSampler:
            if (n == 2 && w[1] < s->bound) s->id[w[1]].decl = w;
            break;
        case SpvOpConstant:
            if (n == 4 && w[2] < s->bound) s->id[w[2]].decl = w;
            break;
        case SpvOpVariable:
            if (n < 4 || w[2] >= s->bound) {
                ldc_note_fault(s, LDC_QFAULT_INSTRUCTION, w, UINT16_MAX, 0);
                return 0;
            }
            s->id[w[2]].decl = w;
            if (!ldc_local_storage(w[3])) s->external = 1;
            break;
        case SpvOpFunction:
            if (n != 5 || function) {
                ldc_note_fault(s, function ? LDC_QFAULT_FUNCTIONS : LDC_QFAULT_INSTRUCTION, w, UINT16_MAX, 0);
                return 0;
            }
            function = w[2];
            break;
        case SpvOpFunctionEnd:
            if (s->fs_flow) function = 0;
            break;
        case SpvOpLabel:
            if (function == target) {
                if (!s->body) s->body = w + n;
                else if (!s->fs_flow) {
                    s->unsupported = 1;
                    ldc_note_fault(s, LDC_QFAULT_BLOCKS, w, UINT16_MAX, 0);
                }
            }
            break;
        default:
            break;
        }
    }
    if (target && s->body && function == (s->fs_flow ? 0 : target)) return 1;
    ldc_note_fault(s, LDC_QFAULT_ENTRY, NULL, UINT16_MAX, 0);
    return 0;
}

enum { LDC_INPUT_VB = 1, LDC_INPUT_UBO = 2, LDC_INPUT_UNKNOWN = 4, LDC_REF_UNRESOLVED = UINT8_MAX };
struct load_dc_value {
    uint32_t lane[8], unknown;
    uint8_t ref[8];
    uint8_t n, step, input;
};

static uint32_t ldc_first_unknown(uint32_t a, uint32_t b) {
    return a && (!b || a < b) ? a : b;
}

static void ldc_dependency(struct load_dc_value *out, const struct load_dc_value *in) {
    out->input |= in->input;
    out->unknown = ldc_first_unknown(out->unknown, in->unknown);
}

static void ldc_arithmetic_dependency(struct load_dc_value *out, const struct load_dc_value *in) {
    ldc_dependency(out, in);
    if (in->input) memset(out->ref, LDC_REF_UNRESOLVED, sizeof out->ref);
}

static int ldc_append(struct load_dc_value *out, const struct load_dc_value *in) {
    if (!in->n || out->n + in->n > sizeof out->lane / sizeof out->lane[0]) return 0;
    memcpy(out->lane + out->n, in->lane, in->n * sizeof in->lane[0]);
    memcpy(out->ref + out->n, in->ref, in->n);
    out->n += in->n;
    ldc_dependency(out, in);
    return 1;
}

static int ldc_pick(struct load_dc_value *out, const struct load_dc_value *in, uint32_t index) {
    const unsigned step = in->step ? in->step : 1;
    if (index >= in->n / step) return 0;
    memcpy(out->lane, in->lane + index * step, step * sizeof in->lane[0]);
    out->n = (uint8_t)step;
    memcpy(out->ref, in->ref + index * step, step);
    ldc_dependency(out, in);
    return 1;
}

static float ldc_float(uint32_t bits) {
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static int ldc_float_exact(uint32_t *out, double v) {
    // 精确可表示的正常值不依赖驱动舍入、收缩或 denorm 模式。
    if (!isfinite(v) || fabs(v) > FLT_MAX || (v && fabs(v) < FLT_MIN)) return 0;
    const float f = (float)v;
    if ((double)f != v) return 0;
    memcpy(out, &f, sizeof f);
    return 1;
}

static int ldc_float_op(struct load_dc_value *out, const struct load_dc_value *a,
                        const struct load_dc_value *b, SpvOp op) {
    const int scalar = op == SpvOpVectorTimesScalar;
    if (!a->n || (scalar ? b->n != 1 : b->n != a->n) || a->step || b->step) return 0;
    out->n = a->n;
    ldc_arithmetic_dependency(out, a);
    ldc_arithmetic_dependency(out, b);
    if (out->input) return 1;
    for (unsigned i = 0; i < a->n; i++) {
        const double x = ldc_float(a->lane[i]), y = ldc_float(b->lane[scalar ? 0 : i]);
        if (!isfinite(x) || !isfinite(y) || (x && fabs(x) < FLT_MIN) || (y && fabs(y) < FLT_MIN)) return 0;
        const double v = op == SpvOpFAdd ? x + y : op == SpvOpFSub ? x - y : x * y;
        if (!ldc_float_exact(&out->lane[i], v)) return 0;
    }
    return 1;
}

struct load_dc_pointer {
    uint32_t base, index, type;
    uint8_t indexed, component;  // 0 整值；分量编号从 1 计。
};

static uint32_t ldc_pointer_type(const struct load_dc_spv *s, const uint32_t *var) {
    const uint32_t *ptr = var ? ldc_decl(s, var[1], SpvOpTypePointer) : NULL;
    return ptr && (ptr[0] >> 16) == 4 ? ptr[3] : 0;
}

static int ldc_position_pointer(const struct load_dc_spv *s, struct load_dc_pointer ptr, const uint32_t *var) {
    const uint32_t type = ldc_pointer_type(s, var);
    if (type >= s->bound) return 0;
    return ptr.indexed ? s->id[type].member && ptr.index == s->id[type].member - 1 :
        s->id[ptr.base].builtin == SpvBuiltInPosition + 1;
}

static int ldc_position_f32(const struct load_dc_spv *s, uint32_t type) {
    const uint32_t *f = ldc_decl(s, type, SpvOpTypeFloat);
    return f && f[0] >> 16 == 3 && f[2] == 32;
}

static int ldc_position_vec4(const struct load_dc_spv *s, uint32_t type) {
    const uint32_t *v = ldc_decl(s, type, SpvOpTypeVector);
    return v && v[0] >> 16 == 4 && v[3] == 4 && ldc_position_f32(s, v[2]);
}

static int ldc_position_component(const struct load_dc_spv *s, uint32_t result_pointer,
                                  struct load_dc_pointer ptr, uint32_t component) {
    const uint32_t *var = ldc_decl(s, ptr.base, SpvOpVariable);
    const uint32_t *result = ldc_decl(s, result_pointer, SpvOpTypePointer);
    if (!var || var[3] != SpvStorageClassOutput || !ldc_position_pointer(s, ptr, var) ||
        !result || result[0] >> 16 != 4 || result[2] != SpvStorageClassOutput ||
        !ldc_position_f32(s, result[3]) || component >= 4) return 0;
    uint32_t type = ldc_pointer_type(s, var);
    if (ptr.indexed) {
        const uint32_t *block = ldc_decl(s, type, SpvOpTypeStruct);
        if (!block || ptr.index >= (block[0] >> 16) - 2) return 0;
        type = block[ptr.index + 2];
    }
    return ldc_position_vec4(s, type);
}

// 只沿着固定输入、场景输出或只读 Uniform Block 的有界类型路径。
static int ldc_quad_data_path(const struct load_dc_spv *s, const struct load_dc_value *v,
                              const uint32_t *w, struct load_dc_pointer *p) {
    const uint32_t *var = ldc_decl(s, p->base, SpvOpVariable);
    if (!var) return 0;
    const uint32_t storage = var[3], n = w[0] >> 16;
    const uint32_t root = ldc_pointer_type(s, var);
    if (storage == SpvStorageClassUniform) {
        if (!ldc_decl(s, root, SpvOpTypeStruct) || !s->id[root].block) return 0;
    } else if ((storage != SpvStorageClassInput && storage != SpvStorageClassOutput) ||
               !s->id[p->base].location || s->id[p->base].builtin || n != 5 || p->indexed ||
               !ldc_decl(s, root, SpvOpTypeVector)) return 0;
    const uint32_t *result = ldc_decl(s, w[1], SpvOpTypePointer);
    if (!result || result[0] >> 16 != 4 || result[2] != storage || (p->indexed && !p->type)) return 0;
    uint32_t type = p->indexed ? p->type : root;
    for (unsigned i = 4; i < n; i++) {
        if (w[i] >= s->bound || v[w[i]].n != 1 || v[w[i]].input || type >= s->bound || !s->id[type].decl) return 0;
        const uint32_t index = v[w[i]].lane[0];
        const uint32_t *t = s->id[type].decl;
        const uint32_t len = t[0] >> 16;
        switch (ldc_op(t)) {
        case SpvOpTypeStruct:
            if (index >= len - 2) return 0;
            type = t[2 + index];
            break;
        case SpvOpTypeVector: case SpvOpTypeMatrix:
            if (len != 4 || index >= t[3]) return 0;
            type = t[2];
            break;
        case SpvOpTypeArray:
            if (len != 4 || t[3] >= s->bound || v[t[3]].n != 1 || v[t[3]].input || index >= v[t[3]].lane[0]) return 0;
            type = t[2];
            break;
        default:
            return 0;
        }
    }
    if (type != result[3]) return 0;
    p->type = type;
    p->indexed = 1;
    return 1;
}

struct load_dc_position_lanes {
    uint32_t unknown[4];
    uint8_t written, input[4];
};

static int ldc_point_size_pointer(const struct load_dc_spv *s, struct load_dc_pointer ptr, uint32_t type) {
    if (ptr.component) return 0;
    if (!ptr.indexed)
        return s->id[ptr.base].builtin == SpvBuiltInPointSize + 1 && ldc_position_f32(s, type);
    const uint32_t *block = ldc_decl(s, type, SpvOpTypeStruct);
    return block && s->id[type].block && ptr.index < (block[0] >> 16) - 2 &&
        s->id[type].point_size == ptr.index + 1 && ldc_position_f32(s, block[ptr.index + 2]);
}

static int ldc_vertex_store(const struct load_dc_spv *s, struct load_dc_value *v,
                            struct load_dc_pointer ptr, uint32_t from, struct load_dc_value *position,
                            struct load_dc_position_lanes *lanes) {
    const uint32_t *decl = ldc_decl(s, ptr.base, SpvOpVariable);
    if (!decl || !v[from].n) return 0;
    if (decl[3] == SpvStorageClassFunction && !ptr.indexed) {
        v[ptr.base] = v[from];
        return 1;
    }
    if (decl[3] != SpvStorageClassOutput) return 0;
    const uint32_t type = ldc_pointer_type(s, decl);
    if (type >= s->bound) return 0;
    // 仅供无后级几何阶段的填充三角形证书。其余 BuiltIn 仍拒绝。
    if (lanes && ldc_point_size_pointer(s, ptr, type)) return v[from].n == 1 && !v[from].step;
    if (!ldc_position_pointer(s, ptr, decl))
        return (!ptr.indexed || (lanes && ptr.type)) &&
            !s->id[ptr.base].builtin && s->id[ptr.base].location;
    if (ptr.component) {
        if (!lanes || v[from].n != 1 || v[from].step) return 0;
        const unsigned i = ptr.component - 1;
        position->lane[i] = v[from].lane[0];
        position->ref[i] = v[from].ref[0];
        lanes->unknown[i] = v[from].unknown;
        lanes->input[i] = v[from].input;
        lanes->written |= (uint8_t)(1u << i);
        position->n = lanes->written == 15 ? 4 : 0;
        position->input = lanes->input[0] | lanes->input[1] | lanes->input[2] | lanes->input[3];
        position->unknown = 0;
        for (unsigned j = 0; j < 4; j++)
            position->unknown = ldc_first_unknown(position->unknown, lanes->unknown[j]);
        return 1;
    }
    if (v[from].n != 4 || v[from].step) return 0;
    *position = v[from];
    if (lanes) {
        lanes->written = 15;
        memset(lanes->input, v[from].input, sizeof lanes->input);
        for (unsigned i = 0; i < 4; i++) lanes->unknown[i] = v[from].unknown;
    }
    return 1;
}

static uint8_t ldc_value_width(const struct load_dc_spv *s, uint32_t type) {
    const uint32_t *vec = ldc_decl(s, type, SpvOpTypeVector);
    if (vec) return vec[3] > 0 && vec[3] <= 4 ? (uint8_t)vec[3] : 0;
    return ldc_decl(s, type, SpvOpTypeFloat) || ldc_decl(s, type, SpvOpTypeInt) ||
        ldc_decl(s, type, SpvOpTypeMatrix) || ldc_decl(s, type, SpvOpTypeBool) ? 1 : 0;
}

static int ldc_vertex_input(const struct load_dc_spv *s, struct load_dc_pointer p, const uint32_t *var,
                            uint32_t type, struct load_dc_value *out, uint16_t *read_locations) {
    uint8_t input = 0;
    if (var[3] == SpvStorageClassInput && s->id[p.base].location &&
        s->id[p.base].location <= 16 && !s->id[p.base].builtin)
        input = LDC_INPUT_VB;
    else if (var[3] == SpvStorageClassUniform) {
        const uint32_t block = ldc_pointer_type(s, var);
        if (ldc_decl(s, block, SpvOpTypeStruct) && s->id[block].block) input = LDC_INPUT_UBO;
    }
    if (!input || (p.type && p.type != type)) return 0;
    out->input = input;
    out->n = ldc_value_width(s, type);
    if (!out->n) return 0;
    memset(out->ref, LDC_REF_UNRESOLVED, sizeof out->ref);
    if (input == LDC_INPUT_VB) {
        const struct load_dc_spv_id *id = &s->id[p.base];
        uint64_t component = (uint64_t)id->component + (p.indexed ? p.index : 0);
        const uint32_t *vec = ldc_decl(s, type, SpvOpTypeVector);
        const uint32_t scalar = vec ? vec[2] : type;
        const uint32_t *integer = ldc_decl(s, scalar, SpvOpTypeInt);
        if (component + out->n > 4 || (p.indexed && !p.type) ||
            (!ldc_position_f32(s, scalar) && (!integer || integer[2] != 32))) return 0;
        *read_locations |= (uint16_t)(1u << (id->location - 1));
        if (ldc_position_f32(s, scalar))
            for (unsigned lane = 0; lane < out->n; lane++)
                out->ref[lane] = (uint8_t)((id->location - 1) * 4 + component + lane + 1);
    }
    return 1;
}

// 仅接受舍入或是否融合都不影响结果的 FP32 乘加。
static int ldc_quad_fma(struct load_dc_value *out, const struct load_dc_value *a,
                        const struct load_dc_value *b, const struct load_dc_value *c) {
    if (a->n != 1 || b->n != 1 || c->n != 1 || a->step || b->step || c->step) return 0;
    out->n = 1;
    ldc_arithmetic_dependency(out, a);
    ldc_arithmetic_dependency(out, b);
    ldc_arithmetic_dependency(out, c);
    if (out->input) return 1;
    const double x = ldc_float(a->lane[0]), y = ldc_float(b->lane[0]), z = ldc_float(c->lane[0]);
    if (!isfinite(x) || !isfinite(y) || !isfinite(z) ||
        (x && fabs(x) < FLT_MIN) || (y && fabs(y) < FLT_MIN) || (z && fabs(z) < FLT_MIN)) return 0;
    const double product = x * y, sum = product + z;
    uint32_t exact_product;
    const double larger = fabs(product) >= fabs(z) ? product : z;
    const double smaller = fabs(product) >= fabs(z) ? z : product;
    return ldc_float_exact(&exact_product, product) && (sum - larger) == smaller &&
        ldc_float_exact(&out->lane[0], sum);
}

// Core arithmetic, comparison and bit operations have only SSA results.
static int ldc_pure_result(SpvOp op) {
    return (op >= SpvOpConvertFToU && op <= SpvOpQuantizeToF16) ||
        (op >= SpvOpSNegate && op <= SpvOpDot) ||
        (op >= SpvOpAny && op <= SpvOpFUnordGreaterThanEqual) ||
        (op >= SpvOpShiftRightLogical && op <= SpvOpBitCount);
}

static uint16_t ldc_vertex_storage(const struct load_dc_spv *s, struct load_dc_pointer p) {
    const uint32_t *var = ldc_decl(s, p.base, SpvOpVariable);
    return var && var[3] < UINT16_MAX ? (uint16_t)var[3] : UINT16_MAX;
}

static int ldc_vertex(const struct load_dc_spv *s, const uint32_t *w, uint32_t vertex,
                      struct load_dc_value *v, struct load_dc_pointer *ptr, struct load_dc_value *position,
                      uint16_t *read_locations) {
    const int quad = read_locations != NULL;
    struct load_dc_position_lanes lanes = {0};
    enum load_dc_quad_fault_reason fault = LDC_QFAULT_POSITION;
    uint16_t storage = UINT16_MAX;
    uint32_t detail = 0;
    memset(v, 0, s->bound * sizeof *v);
    memset(ptr, 0, s->bound * sizeof *ptr);
    for (; w < s->end; w += w[0] >> 16) {
        const unsigned n = w[0] >> 16;
        const SpvOp op = ldc_op(w);
        fault = LDC_QFAULT_VALUE;
        storage = UINT16_MAX;
        detail = 0;
        if (op == SpvOpStore) {
            fault = LDC_QFAULT_STORE;
            if (quad && n >= 2 && w[1] < s->bound) storage = ldc_vertex_storage(s, ptr[w[1]]);
            if (n != 3 || w[1] >= s->bound || w[2] >= s->bound ||
                !ldc_vertex_store(s, v, ptr[w[1]], w[2], position, quad ? &lanes : NULL)) goto rejected;
            continue;
        }
        if (op == SpvOpReturn) {
            if (position->n == 4) {
                if (position->unknown) {
                    const uint32_t *unknown = s->words + position->unknown;
                    ldc_note_fault(s, LDC_QFAULT_OPCODE, unknown, UINT16_MAX,
                                   ldc_op(unknown) == SpvOpExtInst ? unknown[4] : 0);
                    return 0;
                }
                return 1;
            }
            fault = LDC_QFAULT_POSITION;
            storage = SpvStorageClassOutput;
            detail = lanes.written;
            goto rejected;
        }
        if (op == SpvOpConstant || op == SpvOpConstantComposite || op == SpvOpVariable ||
            (quad && (op == SpvOpConstantTrue || op == SpvOpConstantFalse)) || w >= s->body) {
            if (op == SpvOpLine || op == SpvOpNoLine || op == SpvOpNop) continue;
            if (n < 3 || w[2] >= s->bound) goto rejected;
            struct load_dc_value *out = &v[w[2]];
            const uint32_t a = n > 3 ? w[3] : 0, b = n > 4 ? w[4] : 0;
            switch (op) {
            case SpvOpVariable:
                ptr[w[2]].base = w[2];
                if (n == 5 && a == SpvStorageClassFunction && b < s->bound) *out = v[b];
                break;
            case SpvOpConstant: {
                const uint32_t *type = ldc_decl(s, w[1], SpvOpTypeFloat);
                if (!type) type = ldc_decl(s, w[1], SpvOpTypeInt);
                if (type && type[2] == 32 && n == 4) *out = (struct load_dc_value){.lane = {a}, .n = 1};
                break;
            }
            case SpvOpConstantTrue: case SpvOpConstantFalse:
                if (!quad || n != 3 || !ldc_decl(s, w[1], SpvOpTypeBool)) goto rejected;
                *out = (struct load_dc_value){.lane = {op == SpvOpConstantTrue}, .n = 1};
                break;
            case SpvOpConstantComposite: case SpvOpCompositeConstruct:
                for (unsigned i = 3; i < n; i++)
                    if (w[i] >= s->bound || !ldc_append(out, &v[w[i]])) goto rejected;
                if (!ldc_decl(s, w[1], SpvOpTypeVector) && a < s->bound)
                    out->step = v[a].n;
                break;
            case SpvOpAccessChain: case SpvOpInBoundsAccessChain: {
                fault = LDC_QFAULT_ACCESS_CHAIN;
                if (quad && a < s->bound) storage = ldc_vertex_storage(s, ptr[a]);
                if (n < 5 || a >= s->bound || b >= s->bound || !ptr[a].base ||
                    ptr[a].component || v[b].n != 1 || v[b].input) goto rejected;
                const uint32_t index = v[b].lane[0];
                struct load_dc_pointer p = ptr[a];
                if (quad && ldc_quad_data_path(s, v, w, &p)) {
                    p.index = index; // 输入向量分量；Uniform 类型链只用于来源分类。
                } else if (quad && n == 6 && !p.indexed && w[5] < s->bound && v[w[5]].n == 1 && !v[w[5]].input) {
                    p.index = index;
                    p.indexed = 1;
                    const uint32_t component = v[w[5]].lane[0];
                    if (!ldc_position_component(s, w[1], p, component)) goto rejected;
                    p.component = (uint8_t)(component + 1);
                } else if (quad && n == 5 && ldc_position_component(s, w[1], p, index)) {
                    p.component = (uint8_t)(index + 1);
                } else if (n == 5 && !p.indexed) {
                    const uint32_t *var = ldc_decl(s, p.base, SpvOpVariable);
                    if (quad && var && (var[3] == SpvStorageClassUniform ||
                        (s->id[p.base].location && !s->id[p.base].builtin))) goto rejected;
                    p.index = index;
                    p.indexed = 1;
                } else goto rejected;
                ptr[w[2]] = p;
                break;
            }
            case SpvOpLoad: {
                fault = LDC_QFAULT_LOAD;
                if (quad && a < s->bound) storage = ldc_vertex_storage(s, ptr[a]);
                if (n != 4 || a >= s->bound || !ptr[a].base) goto rejected;
                const struct load_dc_pointer p = ptr[a];
                const uint32_t *var = ldc_decl(s, p.base, SpvOpVariable);
                if (!var) goto rejected;
                if (!p.indexed && var[3] == SpvStorageClassInput &&
                    s->id[p.base].builtin == SpvBuiltInVertexIndex + 1) {
                    *out = (struct load_dc_value){.lane = {vertex}, .n = 1};
                } else if (quad && var[3] == SpvStorageClassOutput && ldc_position_pointer(s, p, var)) {
                    fault = LDC_QFAULT_UNWRITTEN;
                    detail = p.component;
                    if (p.component) {
                        const unsigned i = p.component - 1;
                        if (!(lanes.written & (1u << i))) goto rejected;
                        *out = (struct load_dc_value){.lane = {position->lane[i]}, .ref = {position->ref[i]},
                            .n = 1, .input = lanes.input[i], .unknown = lanes.unknown[i]};
                    } else {
                        if (position->n != 4) goto rejected;
                        *out = *position;
                    }
                } else if (var[3] != SpvStorageClassFunction) {
                    fault = LDC_QFAULT_SOURCE;
                    detail = s->id[p.base].builtin;
                    if (!quad || !ldc_vertex_input(s, p, var, w[1], out, read_locations)) goto rejected;
                } else if (!p.indexed) *out = v[p.base];
                else if (!ldc_pick(out, &v[p.base], p.index)) goto rejected;
                break;
            }
            case SpvOpCompositeExtract:
                if (n != 5 || a >= s->bound || !ldc_pick(out, &v[a], b)) goto rejected;
                break;
            case SpvOpConvertSToF: case SpvOpConvertUToF:
                if (n != 4 || a >= s->bound || v[a].n != 1) goto rejected;
                out->n = 1;
                ldc_arithmetic_dependency(out, &v[a]);
                if (!out->input && (v[a].lane[0] > INT32_MAX || !ldc_float_exact(&out->lane[0], v[a].lane[0]))) goto rejected;
                break;
            case SpvOpBitcast: {
                const uint32_t *integer = ldc_decl(s, w[1], SpvOpTypeInt);
                if (!quad || n != 4 || a >= s->bound || v[a].n != 1 || v[a].step ||
                    ((!integer || integer[2] != 32) && !ldc_position_f32(s, w[1]))) goto rejected;
                *out = v[a];
                break;
            }
            case SpvOpCopyObject:
                if (!quad || n != 4 || a >= s->bound || !v[a].n || ptr[a].base) goto rejected;
                *out = v[a];
                break;
            case SpvOpIEqual: case SpvOpINotEqual:
                if (!quad || n != 5 || a >= s->bound || b >= s->bound || !ldc_decl(s, w[1], SpvOpTypeBool) ||
                    v[a].n != 1 || v[b].n != 1 || v[a].step || v[b].step) goto rejected;
                out->n = 1;
                ldc_arithmetic_dependency(out, &v[a]);
                ldc_arithmetic_dependency(out, &v[b]);
                if (!out->input) out->lane[0] = (v[a].lane[0] == v[b].lane[0]) == (op == SpvOpIEqual);
                break;
            case SpvOpSelect: {
                if (!quad || n != 6 || a >= s->bound || b >= s->bound || w[5] >= s->bound ||
                    v[a].n != 1 || v[a].step || !v[b].n || v[b].n != v[w[5]].n || v[b].step || v[w[5]].step) goto rejected;
                if (!v[a].input) {
                    *out = v[v[a].lane[0] ? b : w[5]];
                } else {
                    out->n = v[b].n;
                    ldc_arithmetic_dependency(out, &v[a]);
                    ldc_arithmetic_dependency(out, &v[b]);
                    ldc_arithmetic_dependency(out, &v[w[5]]);
                }
                break;
            }
            case SpvOpShiftLeftLogical: case SpvOpShiftRightLogical: case SpvOpShiftRightArithmetic: case SpvOpBitwiseAnd:
                if (n != 5 || a >= s->bound || b >= s->bound || v[a].n != 1 || v[b].n != 1 ||
                    (!quad && (op == SpvOpShiftRightLogical || op == SpvOpShiftRightArithmetic))) goto rejected;
                out->n = 1;
                ldc_arithmetic_dependency(out, &v[a]);
                ldc_arithmetic_dependency(out, &v[b]);
                if (!out->input) {
                    const uint32_t x = v[a].lane[0], y = v[b].lane[0];
                    if (op != SpvOpBitwiseAnd && (y >= 32 || (op == SpvOpShiftRightArithmetic && x > INT32_MAX))) goto rejected;
                    out->lane[0] = op == SpvOpBitwiseAnd ? x & y : op == SpvOpShiftLeftLogical ? x << y : x >> y;
                }
                break;
            case SpvOpVectorShuffle:
                if (!quad || n < 6 || n > 9 || a >= s->bound || b >= s->bound || !v[a].n || !v[b].n) goto rejected;
                for (unsigned j = 5; j < n; j++) {
                    const uint32_t lane = w[j];
                    if (lane >= (unsigned)v[a].n + v[b].n) goto rejected;
                    const struct load_dc_value *in = lane < v[a].n ? &v[a] : &v[b];
                    const unsigned index = lane < v[a].n ? lane : lane - v[a].n;
                    ldc_dependency(out, in);
                    out->ref[out->n] = in->ref[index];
                    out->lane[out->n++] = in->lane[index];
                }
                break;
            case SpvOpMatrixTimesVector:
                if (!quad || n != 5 || a >= s->bound || b >= s->bound ||
                    !(v[a].input | v[b].input) || !v[a].n || !v[b].n) goto rejected;
                ldc_arithmetic_dependency(out, &v[a]);
                ldc_arithmetic_dependency(out, &v[b]);
                out->n = ldc_value_width(s, w[1]);
                if (!out->n) goto rejected;
                break;
            case SpvOpExtInst:
                fault = LDC_QFAULT_OPCODE;
                detail = b;
                if (!quad || !s->glsl450 || a != s->glsl450 || b != GLSLstd450Fma) goto rejected;
                fault = LDC_QFAULT_VALUE;
                if (n != 8 || !ldc_position_f32(s, w[1]) || w[5] >= s->bound || w[6] >= s->bound || w[7] >= s->bound ||
                    !ldc_quad_fma(out, &v[w[5]], &v[w[6]], &v[w[7]])) goto rejected;
                break;
            case SpvOpFAdd: case SpvOpFSub: case SpvOpFMul: case SpvOpVectorTimesScalar:
                if (n != 5 || a >= s->bound || b >= s->bound || !ldc_float_op(out, &v[a], &v[b], op)) goto rejected;
                break;
            default:
                fault = LDC_QFAULT_OPCODE;
                if (!quad || !ldc_pure_result(op) || !(out->n = ldc_value_width(s, w[1]))) goto rejected;
                out->unknown = (uint32_t)(w - s->words);
                out->input = LDC_INPUT_UNKNOWN;
                memset(out->ref, LDC_REF_UNRESOLVED, sizeof out->ref);
                for (unsigned j = 3; j < n && w[j] < s->bound; j++)
                    ldc_dependency(out, &v[w[j]]);
                break;
            }
        }
    }
    fault = LDC_QFAULT_POSITION;
rejected:
    if (quad) ldc_note_fault(s, fault, w, storage, detail);
    return 0;
}

static uint8_t ldc_triangle(const struct load_dc_spv *s, const uint32_t *start) {
    struct load_dc_value *v = calloc(s->bound, sizeof *v);
    struct load_dc_pointer *ptr = calloc(s->bound, sizeof *ptr);
    unsigned corners = 0;
    if (v && ptr) for (uint32_t i = 0; i < 3; i++) {
        struct load_dc_value p = {0};
        if (!ldc_vertex(s, start, i, v, ptr, &p, NULL) || ldc_float(p.lane[2]) != 0.0f || ldc_float(p.lane[3]) != 1.0f)
            break;
        const float x = ldc_float(p.lane[0]), y = ldc_float(p.lane[1]);
        if (x == -1.0f && y == -1.0f) corners |= 1;
        if (x == 3.0f && y == -1.0f) corners |= 2;
        if (x == -1.0f && y == 3.0f) corners |= 4;
    }
    free(v);
    free(ptr);
    return corners == 7;
}

static int ldc_quad_ndc(const struct load_dc_value *p, float *x, float *y) {
    const float w = ldc_float(p->lane[3]), z = ldc_float(p->lane[2]);
    const float cx = ldc_float(p->lane[0]), cy = ldc_float(p->lane[1]);
    if (!isfinite(w) || w < FLT_MIN || !(z >= 0 && z <= w) ||
        !(cx >= -w && cx <= w && cy >= -w && cy <= w)) return 0;
    *x = (float)((double)cx / w);
    *y = (float)((double)cy / w);
    // 保留完全在裁剪体内且透视除法精确的矩形，避免共享边因裁剪或舍入而改写。
    return (!*x || fabsf(*x) >= FLT_MIN) && (!*y || fabsf(*y) >= FLT_MIN) &&
        (double)*x * w == cx && (double)*y * w == cy;
}

static struct load_dc_quad ldc_quad_geometry(struct load_dc_quad quad, const struct load_dc_value p[4]) {
    quad.x0 = quad.y0 = 1;
    quad.x1 = quad.y1 = -1;
    float x[4], y[4];
    for (unsigned i = 0; i < 4; i++) {
        if (!ldc_quad_ndc(&p[i], &x[i], &y[i])) return quad;
        quad.x0 = fminf(quad.x0, x[i]); quad.x1 = fmaxf(quad.x1, x[i]);
        quad.y0 = fminf(quad.y0, y[i]); quad.y1 = fmaxf(quad.y1, y[i]);
    }
    if (!(quad.x0 < quad.x1 && quad.y0 < quad.y1)) return quad;
    unsigned corners[4], mask = 0;
    for (unsigned i = 0; i < 4; i++) {
        if ((x[i] != quad.x0 && x[i] != quad.x1) || (y[i] != quad.y0 && y[i] != quad.y1)) return quad;
        corners[i] = (x[i] == quad.x1) | ((unsigned)(y[i] == quad.y1) << 1);
        mask |= 1u << corners[i];
    }
    if (mask != 15) return quad;
    for (unsigned i = 0; i < 4; i++) quad.corners[i] = (uint8_t)corners[i];
    // strip 的共享边是 1–2，fan 的共享边是 0–2；矩形内部对角必须翻转两个坐标位。
    if ((corners[1] ^ corners[2]) == 3) quad.topology |= LDC_QUAD_STRIP;
    if ((corners[0] ^ corners[2]) == 3) quad.topology |= LDC_QUAD_FAN;
    return quad;
}

static struct load_dc_quad ldc_quad(const struct load_dc_spv *s, const uint32_t *start) {
    struct load_dc_value *v = calloc(s->bound, sizeof *v);
    struct load_dc_pointer *ptr = calloc(s->bound, sizeof *ptr);
    struct load_dc_value p[4] = {0};
    unsigned inputs = 0, n = 0;
    struct load_dc_quad quad = {0};
    if (!v || !ptr) ldc_note_fault(s, LDC_QFAULT_ALLOC, NULL, UINT16_MAX, 0);
    if (v && ptr) for (; n < 4; n++) {
        if (!ldc_vertex(s, start, n, v, ptr, &p[n], &quad.read_locations)) break;
        inputs |= p[n].input;
    }
    free(v);
    free(ptr);
    if (n != 4) return (struct load_dc_quad){0};
    if (!inputs) {
        quad.source = LDC_QUAD_STATIC;
        return ldc_quad_geometry(quad, p);
    }
    quad.source = inputs == LDC_INPUT_VB ? LDC_QUAD_VB :
        inputs == LDC_INPUT_UBO ? LDC_QUAD_UBO : LDC_QUAD_VB_UBO;
    if (quad.source == LDC_QUAD_VB) {
        quad.vb_recipe = 1;
        for (unsigned i = 0; i < 4; i++) for (unsigned lane = 0; lane < 4; lane++) {
            quad.position[i][lane] = p[i].lane[lane];
            quad.ref[i][lane] = p[i].ref[lane];
            if (p[i].ref[lane] == LDC_REF_UNRESOLVED) quad.vb_recipe = 0;
        }
    }
    return quad;
}

static const uint32_t *ldc_fragment_vec4(const struct load_dc_spv *s, const uint32_t *var) {
    const uint32_t *vec = ldc_decl(s, ldc_pointer_type(s, var), SpvOpTypeVector);
    if (!vec || vec[0] >> 16 != 4 || vec[3] != 4) return NULL;
    const uint32_t *scalar = ldc_decl(s, vec[2], SpvOpTypeFloat);
    if (!scalar) scalar = ldc_decl(s, vec[2], SpvOpTypeInt);
    return scalar && scalar[2] == 32 ? vec : NULL;
}

// 只收直接指向 Output vec4 的常量分量指针。返回编码为 1..4 的分量。
static unsigned ldc_fragment_lane(const struct load_dc_spv *s, const uint32_t *w) {
    if (w[0] >> 16 != 5) return 0;
    const uint32_t *var = ldc_decl(s, w[3], SpvOpVariable);
    const uint32_t *vec = ldc_fragment_vec4(s, var);
    const uint32_t *ptr = ldc_decl(s, w[1], SpvOpTypePointer);
    const uint32_t *idx = ldc_decl(s, w[4], SpvOpConstant);
    if (!var || var[3] != SpvStorageClassOutput || !vec || !ptr ||
        ptr[0] >> 16 != 4 || ptr[2] != SpvStorageClassOutput || ptr[3] != vec[2] ||
        !idx || idx[0] >> 16 != 4 || idx[3] >= 4) return 0;
    const uint32_t *type = ldc_decl(s, idx[1], SpvOpTypeInt);
    return type && type[0] >> 16 == 4 && type[2] == 32 ? idx[3] + 1 : 0;
}

struct ldc_fs_node {
    const uint32_t *body, *terminator;
    uint32_t owner, first_label, writes;
    uint8_t state;
};

static int ldc_fs_function(const struct load_dc_spv *s, struct ldc_fs_node *nodes,
                           uint32_t function, unsigned depth, uint32_t *writes);

static int ldc_fs_local_pointer(const struct load_dc_spv *s, const uint32_t *decl) {
    if (!decl) return 0;
    switch (ldc_op(decl)) {
    case SpvOpFunctionParameter: case SpvOpAccessChain: case SpvOpInBoundsAccessChain:
    case SpvOpVariable:
        break;
    default:
        return 0;
    }
    const uint32_t *ptr = ldc_decl(s, decl[1], SpvOpTypePointer);
    return ptr && ptr[0] >> 16 == 4 &&
        (ptr[2] == SpvStorageClassPrivate || ptr[2] == SpvStorageClassFunction);
}

static int ldc_fs_pure_ext(const struct load_dc_spv *s, const uint32_t *w) {
    if (w[0] >> 16 < 5 || !s->glsl450 || w[3] != s->glsl450) return 0;
    switch (w[4]) {
    case GLSLstd450RoundEven: case GLSLstd450Trunc: case GLSLstd450FAbs:
    case GLSLstd450Sqrt: case GLSLstd450InverseSqrt: case GLSLstd450Fma:
    case GLSLstd450FMin: case GLSLstd450FMax: case GLSLstd450FClamp:
    case GLSLstd450NMin: case GLSLstd450NMax: case GLSLstd450NClamp:
    case GLSLstd450SMin: case GLSLstd450SMax: case GLSLstd450SClamp:
    case GLSLstd450UMin: case GLSLstd450UMax: case GLSLstd450UClamp:
        return 1;
    default:
        return 0;
    }
}

// 直线证书和 CFG 证书共享完全相同的输出槽/分量判定。
static int ldc_fs_writes(const struct load_dc_spv *s, const uint32_t *start, const uint32_t *end,
                         struct ldc_fs_node *nodes, unsigned depth, uint32_t *writes, uint8_t *legacy_rgba) {
    uint32_t lanes = 0;
    uint8_t whole = 0;
    int legacy = 1;
    for (const uint32_t *w = start; w < end; w += w[0] >> 16) {
        const unsigned n = w[0] >> 16;
        enum load_dc_quad_fault_reason fault = LDC_QFAULT_OPCODE;
        switch (ldc_op(w)) {
        case SpvOpStore: {
            fault = LDC_QFAULT_STORE;
            if (n != 3 || w[1] >= s->bound) break;
            uint32_t base = w[1];
            const uint32_t *ptr = s->id[base].decl;
            if (nodes && ldc_fs_local_pointer(s, ptr)) continue;
            unsigned lane = 0;
            if (ptr && (ldc_op(ptr) == SpvOpAccessChain || ldc_op(ptr) == SpvOpInBoundsAccessChain)) {
                lane = ldc_fragment_lane(s, ptr);
                if (!lane) break;
                base = ptr[3];
                legacy = 0;
            }
            const uint32_t *var = ldc_decl(s, base, SpvOpVariable);
            if (!var) break;
            if (var[3] == SpvStorageClassFunction) continue;
            const struct load_dc_spv_id *id = &s->id[base];
            if (var[3] != SpvStorageClassOutput || id->builtin || id->component ||
                !id->location || id->location > 8) break;
            if (ldc_fragment_vec4(s, var)) {
                const unsigned slot = id->location - 1;
                lanes |= (lane ? 1u << (lane - 1) : 15u) << (slot * 4);
                if (!lane) whole |= 1u << slot;
            }
            continue;
        }
        case SpvOpAccessChain: case SpvOpInBoundsAccessChain: {
            fault = LDC_QFAULT_ACCESS_CHAIN;
            if (n < 5 || w[2] >= s->bound) break;
            const uint32_t *result = ldc_decl(s, w[1], SpvOpTypePointer);
            if (!result || result[0] >> 16 != 4) break;
            if (result[2] == SpvStorageClassOutput) {
                if (!ldc_fragment_lane(s, w)) break;
                s->id[w[2]].decl = w;
            }
            continue;
        }
        case SpvOpReturn:
            if (nodes) break;
            *legacy_rgba = legacy ? whole : 0;
            *writes = lanes;
            return 1;
        case SpvOpNop: case SpvOpLine: case SpvOpNoLine: case SpvOpVariable: case SpvOpLoad:
        case SpvOpCompositeConstruct: case SpvOpCompositeExtract: case SpvOpVectorShuffle:
        case SpvOpCopyObject: case SpvOpSelect: case SpvOpConvertSToF: case SpvOpConvertUToF:
        case SpvOpFAdd: case SpvOpFSub: case SpvOpFMul: case SpvOpFDiv: case SpvOpVectorTimesScalar:
        case SpvOpImageSampleImplicitLod: case SpvOpImageSampleExplicitLod: case SpvOpSampledImage:
            continue;
        case SpvOpExtInst:
            if (nodes && ldc_fs_pure_ext(s, w)) continue;
            break;
        case SpvOpFunctionCall: {
            uint32_t callee = 0;
            if (!nodes || n < 4) break;
            if (!ldc_fs_function(s, nodes, w[3], depth + 1, &callee)) {
                fault = LDC_QFAULT_FUNCTIONS;
                break;
            }
            lanes |= callee;
            continue;
        }
        case SpvOpSelectionMerge: case SpvOpPhi: case SpvOpIsNan: case SpvOpIsInf:
        case SpvOpBitcast: case SpvOpBitwiseAnd: case SpvOpBitwiseOr: case SpvOpBitwiseXor:
        case SpvOpShiftLeftLogical: case SpvOpShiftRightLogical: case SpvOpShiftRightArithmetic:
        case SpvOpConvertFToS: case SpvOpConvertFToU: case SpvOpFNegate: case SpvOpFMod:
        case SpvOpFOrdEqual: case SpvOpFOrdNotEqual: case SpvOpFOrdLessThan: case SpvOpFOrdGreaterThan:
        case SpvOpFOrdLessThanEqual: case SpvOpFOrdGreaterThanEqual:
        case SpvOpIAdd: case SpvOpISub: case SpvOpIMul: case SpvOpSDiv: case SpvOpUDiv:
        case SpvOpIEqual: case SpvOpINotEqual: case SpvOpLogicalAnd: case SpvOpLogicalOr: case SpvOpLogicalNot:
        case SpvOpImage: case SpvOpImageFetch: case SpvOpImageSampleDrefImplicitLod:
        case SpvOpImageSampleDrefExplicitLod:
            if (nodes) continue;
            break;
        default:
            break;
        }
        ldc_note_fault(s, fault, w, UINT16_MAX, ldc_op(w) == SpvOpExtInst && n >= 5 ? w[4] : 0);
        return 0;
    }
    if (!nodes) {
        ldc_note_fault(s, LDC_QFAULT_UNWRITTEN, NULL, UINT16_MAX, 0);
        return 0;
    }
    *writes = lanes;
    return 1;
}

static int ldc_fs_map(const struct load_dc_spv *s, struct ldc_fs_node *nodes) {
    uint32_t function = 0;
    struct ldc_fs_node *block = NULL;
    for (const uint32_t *w = s->words + 5; w < s->end; w += w[0] >> 16) {
        const uint32_t n = w[0] >> 16;
        switch (ldc_op(w)) {
        case SpvOpFunction:
            if (n != 5 || function || !w[2] || w[2] >= s->bound || nodes[w[2]].owner) goto invalid;
            function = w[2];
            nodes[function].owner = function;
            break;
        case SpvOpFunctionParameter:
            if (n != 3 || !function || block || w[2] >= s->bound) goto invalid;
            s->id[w[2]].decl = w;
            break;
        case SpvOpFunctionEnd:
            if (!block || !block->terminator) goto invalid;
            block = NULL;
            function = 0;
            break;
        case SpvOpLabel:
            if (n != 2 || !function || !w[1] || w[1] >= s->bound || nodes[w[1]].owner ||
                (block && !block->terminator)) goto invalid;
            if (!block) nodes[function].first_label = w[1];
            block = &nodes[w[1]];
            block->owner = function;
            block->body = w + n;
            break;
        case SpvOpAccessChain: case SpvOpInBoundsAccessChain:
            if (n < 5 || !block || block->terminator || w[2] >= s->bound) goto invalid;
            s->id[w[2]].decl = w;
            break;
        case SpvOpBranch: case SpvOpBranchConditional: case SpvOpSwitch:
        case SpvOpReturn: case SpvOpReturnValue: case SpvOpUnreachable:
            if (!block || block->terminator) goto invalid;
            block->terminator = w;
            break;
        default:
            if (block && block->terminator) goto invalid;
            break;
        }
        continue;
    invalid:
        ldc_note_fault(s, LDC_QFAULT_INSTRUCTION, w, UINT16_MAX, 0);
        return 0;
    }
    return !function;
}

// 当前块的写入，加上所有后继路径的交集。每个调用先证明被调函数的正常出口。
// 灰节点、未证明的终止指令和超出分析深度的路径均使整个证书失效。
static int ldc_fs_block(const struct load_dc_spv *s, struct ldc_fs_node *nodes, uint32_t function,
                        uint32_t label, unsigned depth, uint32_t *writes) {
    if (!label || label >= s->bound || depth > 256) return 0;
    struct ldc_fs_node *block = &nodes[label];
    if (block->owner != function || !block->body || !block->terminator || block->state == 1) return 0;
    if (block->state == 2) {
        *writes = block->writes;
        return 1;
    }
    block->state = 1;
    uint32_t local, a = 0, b = 0;
    const uint32_t *w = block->terminator;
    if (!ldc_fs_writes(s, block->body, w, nodes, depth, &local, NULL)) return 0;
    const uint32_t n = w[0] >> 16;
    switch (ldc_op(w)) {
    case SpvOpBranch:
        if (n != 2 || !ldc_fs_block(s, nodes, function, w[1], depth + 1, &a)) goto invalid;
        b = a;
        break;
    case SpvOpBranchConditional:
        if ((n != 4 && n != 6) || !ldc_fs_block(s, nodes, function, w[2], depth + 1, &a) ||
            !ldc_fs_block(s, nodes, function, w[3], depth + 1, &b)) goto invalid;
        break;
    case SpvOpReturn:
        if (n != 1) goto invalid;
        break;
    case SpvOpReturnValue:
        if (n != 2) goto invalid;
        break;
    default:
        goto invalid;
    }
    block->state = 2;
    *writes = block->writes = local | (a & b);
    return 1;
invalid:
    ldc_note_fault(s, LDC_QFAULT_BLOCKS, w, UINT16_MAX, 0);
    return 0;
}

static int ldc_fs_function(const struct load_dc_spv *s, struct ldc_fs_node *nodes,
                           uint32_t function, unsigned depth, uint32_t *writes) {
    if (!function || function >= s->bound || nodes[function].owner != function) return 0;
    return ldc_fs_block(s, nodes, function, nodes[function].first_label, depth, writes);
}

static uint32_t ldc_fragment_flow(const struct load_dc_spv *s) {
    struct ldc_fs_node *nodes = calloc(s->bound, sizeof *nodes);
    if (!nodes) {
        ldc_note_fault(s, LDC_QFAULT_ALLOC, NULL, UINT16_MAX, 0);
        return 0;
    }
    uint32_t writes = 0;
    if (!ldc_fs_map(s, nodes) || !ldc_fs_function(s, nodes, s->entry_id, 0, &writes) || !writes)
        ldc_note_fault(s, LDC_QFAULT_UNWRITTEN, NULL, UINT16_MAX, 0);
    free(nodes);
    return writes;
}

// 反事实证书只认显式单描述符的只读资源。用 SPIR-V 声明与同阶段反射逐项对齐。
static int ldc_readonly_class(const struct load_dc_spv *s, const uint32_t *var) {
    const uint32_t type = ldc_pointer_type(s, var);
    if (var[3] == SpvStorageClassUniform) {
        if (ldc_decl(s, type, SpvOpTypeStruct) && s->id[type].block) return NVN_GPU_RES_UBO;
        return -1;
    }
    if (var[3] != SpvStorageClassUniformConstant) return -1;
    if (ldc_decl(s, type, SpvOpTypeSampler)) return NVN_GPU_RES_SAMP;
    const uint32_t *combined = ldc_decl(s, type, SpvOpTypeSampledImage);
    if (combined && combined[0] >> 16 != 3) return -1;
    const uint32_t *image = ldc_decl(s, combined ? combined[2] : type, SpvOpTypeImage);
    if (!image || image[0] >> 16 != 9 || image[3] > SpvDimCube || image[7] != 1) return -1;
    return combined ? NVN_GPU_RES_TEX_SAMP : NVN_GPU_RES_TEX;
}

static int ldc_readonly_layout(const struct load_dc_spv *s, const nvn_gpu_layout *layout) {
    const unsigned nent = layout ? layout->nent : 0;
    unsigned resources = 0;
    for (uint32_t i = 1; i < s->bound; i++) {
        const uint32_t *var = ldc_decl(s, i, SpvOpVariable);
        if (!var || ldc_local_storage(var[3])) continue;
        const int cls = ldc_readonly_class(s, var);
        const struct load_dc_spv_id *id = &s->id[i];
        if (cls < 0 || !id->set || !id->binding || ++resources > nent) return 0;
        unsigned matches = 0;
        for (uint32_t j = 0; j < nent; j++) {
            const nvn_gpu_layout_ent *e = &layout->ent[j];
            if (e->set != id->set - 1 || e->binding != id->binding - 1) continue;
            if (e->cls != cls || e->access != NVN_GPU_ACC_R || e->count > 1) return 0;
            matches++;
        }
        if (matches != 1) return 0;
    }
    return resources == nent;
}

static struct load_dc_shader ldc_spv_certify_mode(const uint32_t *words, size_t bytes, const char *entry,
        SpvExecutionModel stage, const nvn_gpu_layout *layout, int fs_flow) {
    struct load_dc_shader result = {0};
    struct load_dc_spv s = {.words = words, .fs_flow = fs_flow};
    s.quad_fault = &result.quad_fault;
    if (!words || bytes < 5 * sizeof *words || bytes % sizeof *words || words[0] != SpvMagicNumber ||
        !words[3] || words[3] > 65536) {
        ldc_note_fault(&s, LDC_QFAULT_HEADER, NULL, UINT16_MAX, 0);
        return result;
    }
    s.bound = words[3];
    s.end = words + bytes / sizeof *words;
    s.id = calloc(s.bound, sizeof *s.id);
    if (!s.id) ldc_note_fault(&s, LDC_QFAULT_ALLOC, NULL, UINT16_MAX, 0);
    if (s.id && ldc_scan(&s, words + 5, entry, stage)) {
        result.discard = s.discard;
        result.external = s.external;
        result.layout_check = s.unsupported ? LDC_LAYOUT_UNSUPPORTED :
                              s.discard ? LDC_LAYOUT_DISCARD : LDC_LAYOUT_NO_COVERAGE;
        if (!s.unsupported && !s.discard) {
            if (stage == SpvExecutionModelVertex) {
                if (!s.external) result.triangle = ldc_triangle(&s, words + 5);
                result.quad = ldc_quad(&s, words + 5);
            }
            if (stage == SpvExecutionModelFragment) {
                if (fs_flow) result.color_writes = ldc_fragment_flow(&s);
                else ldc_fs_writes(&s, s.body, s.end, NULL, 0, &result.color_writes, &result.writes_rgba);
            }
            if (result.triangle || result.quad.topology || result.quad.vb_recipe || result.color_writes) {
                result.layout_check = LDC_LAYOUT_CHECKED;
                result.readonly_layout = ldc_readonly_layout(&s, layout);
            }
        }
    }
    free(s.id);
    return result;
}

static struct load_dc_shader ldc_spv_certify(const uint32_t *words, size_t bytes, const char *entry,
        SpvExecutionModel stage, const nvn_gpu_layout *layout, int extended_proof) {
    struct load_dc_shader result = ldc_spv_certify_mode(words, bytes, entry, stage, layout, 0);
    if (extended_proof && stage == SpvExecutionModelFragment && !result.color_writes && !result.discard)
        result = ldc_spv_certify_mode(words, bytes, entry, stage, layout, 1);
    return result;
}
