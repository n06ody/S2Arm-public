// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once

#include "../../../graphics/third_party/spirv_cross/spirv.h"

// 只读诊断证书。未知指令或值保守拒绝；任何证书都不参与渲染决策。
enum load_dc_quad_source { LDC_QUAD_UNKNOWN, LDC_QUAD_STATIC, LDC_QUAD_VB, LDC_QUAD_UBO, LDC_QUAD_VB_UBO };
enum { LDC_QUAD_STRIP = 1, LDC_QUAD_FAN = 2 };
struct load_dc_quad {
    float x0, y0, x1, y1;  // 已验证的 NDC 矩形
    uint8_t topology, source, reads_vertex_input;
};
struct load_dc_shader {
    struct load_dc_quad quad;
    uint8_t triangle, writes_rgba, discard, external, readonly_layout;
};

struct load_dc_spv_id {
    const uint32_t *decl;
    uint32_t builtin, member, location, component, set, binding;
    uint8_t block;
};

struct load_dc_spv {
    struct load_dc_spv_id *id;
    const uint32_t *body, *end;
    uint32_t bound;
    uint8_t discard, external, unsupported;
};

static SpvOp ldc_op(const uint32_t *w) { return (SpvOp)(w[0] & 0xffffu); }

static const uint32_t *ldc_decl(const struct load_dc_spv *s, uint32_t id, SpvOp op) {
    const uint32_t *w = id < s->bound ? s->id[id].decl : NULL;
    return w && ldc_op(w) == op ? w : NULL;
}

static int ldc_local_storage(uint32_t storage) {
    return storage == SpvStorageClassInput || storage == SpvStorageClassOutput ||
        storage == SpvStorageClassFunction || storage == SpvStorageClassPrivate;
}

// 仅接受单入口、单直线块；前端宣告写了某槽不能代替真正的全分量写入。
static int ldc_scan(struct load_dc_spv *s, const uint32_t *w, const char *entry, SpvExecutionModel stage) {
    uint32_t target = 0, function = 0;
    unsigned entries = 0;
    for (; w < s->end; w += w[0] >> 16) {
        const uint32_t n = w[0] >> 16;
        if (!n || (size_t)(s->end - w) < n) return 0;
        const SpvOp op = ldc_op(w);
        switch (op) {
        case SpvOpEntryPoint:
            if (++entries != 1 || n < 4 || w[1] != (uint32_t)stage ||
                !memchr(w + 3, 0, (n - 3) * sizeof *w) || strcmp((const char *)(w + 3), entry)) return 0;
            target = w[2];
            break;
        case SpvOpDecorate:
            if (n == 3 && w[1] < s->bound && w[2] == SpvDecorationBlock) s->id[w[1]].block = 1;
            if (n == 4 && w[1] < s->bound) {
                struct load_dc_spv_id *id = &s->id[w[1]];
                if (w[2] == SpvDecorationBuiltIn) {
                    id->builtin = w[3] + 1;
                    if (w[3] == SpvBuiltInSampleMask) s->unsupported = 1;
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
                if (w[4] == SpvBuiltInSampleMask) s->unsupported = 1;
            }
            break;
        case SpvOpGroupDecorate: case SpvOpGroupMemberDecorate: case SpvOpUndef:
        case SpvOpSpecConstant: case SpvOpSpecConstantOp: case SpvOpSpecConstantComposite:
        case SpvOpSpecConstantTrue: case SpvOpSpecConstantFalse:
            s->unsupported = 1;
            break;
        case SpvOpExecutionMode:
            if (stage == SpvExecutionModelVertex || (n >= 3 &&
                w[2] != SpvExecutionModeOriginUpperLeft && w[2] != SpvExecutionModeEarlyFragmentTests))
                s->unsupported = 1;
            break;
        case SpvOpCapability:
            if (n == 2 && (w[1] == SpvCapabilityClipDistance || w[1] == SpvCapabilityCullDistance ||
                          w[1] == SpvCapabilityPhysicalStorageBufferAddresses))
                s->unsupported = 1;
            break;
        case SpvOpExecutionModeId:
            s->unsupported = 1;
            break;
        case SpvOpKill: case SpvOpTerminateInvocation: case SpvOpDemoteToHelperInvocation:
            s->discard = 1;
            break;
        case SpvOpTypePointer: case SpvOpTypeVector: case SpvOpTypeFloat: case SpvOpTypeInt:
        case SpvOpTypeStruct: case SpvOpTypeImage: case SpvOpTypeSampledImage: case SpvOpTypeMatrix:
            if (n >= 3 && w[1] < s->bound) s->id[w[1]].decl = w;
            break;
        case SpvOpTypeSampler:
            if (n == 2 && w[1] < s->bound) s->id[w[1]].decl = w;
            break;
        case SpvOpVariable:
            if (n < 4 || w[2] >= s->bound) return 0;
            s->id[w[2]].decl = w;
            if (!ldc_local_storage(w[3])) s->external = 1;
            break;
        case SpvOpFunction:
            if (n != 5 || function) return 0;
            function = w[2];
            break;
        case SpvOpLabel:
            if (function == target) {
                if (s->body) s->unsupported = 1;
                else s->body = w + n;
            }
            break;
        default:
            break;
        }
    }
    return target && s->body && function == target;
}

enum { LDC_INPUT_VB = 1, LDC_INPUT_UBO = 2 };
struct load_dc_value {
    uint32_t lane[8];
    uint8_t n, step, input; // input 只跟踪位置值的外部来源，有位时不能取数值证书。
};

static int ldc_append(struct load_dc_value *out, const struct load_dc_value *in) {
    if (!in->n || out->n + in->n > sizeof out->lane / sizeof out->lane[0]) return 0;
    memcpy(out->lane + out->n, in->lane, in->n * sizeof in->lane[0]);
    out->n += in->n;
    out->input |= in->input;
    return 1;
}

static int ldc_pick(struct load_dc_value *out, const struct load_dc_value *in, uint32_t index) {
    const unsigned step = in->step ? in->step : 1;
    if (index >= in->n / step) return 0;
    memcpy(out->lane, in->lane + index * step, step * sizeof in->lane[0]);
    out->n = (uint8_t)step;
    out->input = in->input;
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
    out->input = a->input | b->input;
    if (out->input) return 1;
    for (unsigned i = 0; i < a->n; i++) {
        const double x = ldc_float(a->lane[i]), y = ldc_float(b->lane[scalar ? 0 : i]);
        if (!isfinite(x) || !isfinite(y) || (x && fabs(x) < FLT_MIN) || (y && fabs(y) < FLT_MIN)) return 0;
        const double v = op == SpvOpFAdd ? x + y : op == SpvOpFSub ? x - y : x * y;
        if (!ldc_float_exact(&out->lane[i], v)) return 0;
    }
    return 1;
}

struct load_dc_pointer { uint32_t base, index; uint8_t indexed; };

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

static int ldc_vertex_store(const struct load_dc_spv *s, struct load_dc_value *v,
                            struct load_dc_pointer ptr, uint32_t from, struct load_dc_value *position) {
    const uint32_t *decl = ldc_decl(s, ptr.base, SpvOpVariable);
    if (!decl || !v[from].n) return 0;
    if (decl[3] == SpvStorageClassFunction && !ptr.indexed) {
        v[ptr.base] = v[from];
        return 1;
    }
    if (decl[3] != SpvStorageClassOutput) return 0;
    if (ldc_pointer_type(s, decl) >= s->bound) return 0;
    if (!ldc_position_pointer(s, ptr, decl))
        return !ptr.indexed && !s->id[ptr.base].builtin && s->id[ptr.base].location;
    if (v[from].n != 4 || v[from].step) return 0;
    *position = v[from];
    return 1;
}

static uint8_t ldc_value_width(const struct load_dc_spv *s, uint32_t type) {
    const uint32_t *vec = ldc_decl(s, type, SpvOpTypeVector);
    if (vec) return vec[3] > 0 && vec[3] <= 4 ? (uint8_t)vec[3] : 0;
    return ldc_decl(s, type, SpvOpTypeFloat) || ldc_decl(s, type, SpvOpTypeInt) ||
        ldc_decl(s, type, SpvOpTypeMatrix) ? 1 : 0;
}

static int ldc_vertex_input(const struct load_dc_spv *s, struct load_dc_pointer p, const uint32_t *var,
                            uint32_t type, struct load_dc_value *out) {
    uint8_t input = 0;
    if (var[3] == SpvStorageClassInput && s->id[p.base].location)
        input = LDC_INPUT_VB;
    else if (var[3] == SpvStorageClassUniform) {
        const uint32_t block = ldc_pointer_type(s, var);
        if (ldc_decl(s, block, SpvOpTypeStruct) && s->id[block].block) input = LDC_INPUT_UBO;
    }
    if (!input) return 0;
    out->input = input;
    out->n = ldc_value_width(s, type);
    return out->n != 0;
}

static int ldc_vertex(const struct load_dc_spv *s, const uint32_t *w, uint32_t vertex,
                      struct load_dc_value *v, struct load_dc_pointer *ptr, struct load_dc_value *position,
                      uint8_t *quad_inputs) {
    const int quad = quad_inputs != NULL;
    memset(v, 0, s->bound * sizeof *v);
    memset(ptr, 0, s->bound * sizeof *ptr);
    for (; w < s->end; w += w[0] >> 16) {
        const unsigned n = w[0] >> 16;
        const SpvOp op = ldc_op(w);
        if (op == SpvOpStore) {
            if (n != 3 || w[1] >= s->bound || w[2] >= s->bound ||
                !ldc_vertex_store(s, v, ptr[w[1]], w[2], position)) return 0;
            continue;
        }
        if (op == SpvOpReturn) return position->n == 4;
        if (op == SpvOpConstant || op == SpvOpConstantComposite || op == SpvOpVariable ||
            w >= s->body) {
            if (op == SpvOpLine || op == SpvOpNoLine || op == SpvOpNop) continue;
            if (n < 3 || w[2] >= s->bound) return 0;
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
            case SpvOpConstantComposite: case SpvOpCompositeConstruct:
                for (unsigned i = 3; i < n; i++)
                    if (w[i] >= s->bound || !ldc_append(out, &v[w[i]])) return 0;
                if (!ldc_decl(s, w[1], SpvOpTypeVector) && a < s->bound)
                    out->step = v[a].n;
                break;
            case SpvOpAccessChain: case SpvOpInBoundsAccessChain:
                if (n != 5 || a >= s->bound || b >= s->bound || ptr[a].indexed || v[b].n != 1 || v[b].input) return 0;
                ptr[w[2]] = (struct load_dc_pointer){ptr[a].base, v[b].lane[0], 1};
                break;
            case SpvOpLoad: {
                if (n != 4 || a >= s->bound || !ptr[a].base) return 0;
                const struct load_dc_pointer p = ptr[a];
                const uint32_t *var = ldc_decl(s, p.base, SpvOpVariable);
                if (!var) return 0;
                if (!p.indexed && var[3] == SpvStorageClassInput &&
                    s->id[p.base].builtin == SpvBuiltInVertexIndex + 1) {
                    *out = (struct load_dc_value){.lane = {vertex}, .n = 1};
                } else if (quad && var[3] == SpvStorageClassOutput && ldc_position_pointer(s, p, var)) {
                    if (position->n != 4) return 0;  // 只认本 invocation 已经写过的 Position
                    *out = *position;
                } else if (var[3] != SpvStorageClassFunction) {
                    if (!quad || !ldc_vertex_input(s, p, var, w[1], out)) return 0;
                    *quad_inputs |= out->input;
                } else if (!p.indexed) *out = v[p.base];
                else if (!ldc_pick(out, &v[p.base], p.index)) return 0;
                break;
            }
            case SpvOpCompositeExtract:
                if (n != 5 || a >= s->bound || !ldc_pick(out, &v[a], b)) return 0;
                break;
            case SpvOpConvertSToF: case SpvOpConvertUToF:
                if (n != 4 || a >= s->bound || v[a].n != 1) return 0;
                out->n = 1;
                out->input = v[a].input;
                if (!out->input && (v[a].lane[0] > INT32_MAX || !ldc_float_exact(&out->lane[0], v[a].lane[0]))) return 0;
                break;
            case SpvOpBitcast:
                if (!quad || n != 4 || a >= s->bound || v[a].n != 1 ||
                    !ldc_decl(s, w[1], SpvOpTypeInt) || s->id[w[1]].decl[2] != 32) return 0;
                *out = v[a];
                break;
            case SpvOpShiftLeftLogical: case SpvOpShiftRightLogical: case SpvOpShiftRightArithmetic: case SpvOpBitwiseAnd:
                if (n != 5 || a >= s->bound || b >= s->bound || v[a].n != 1 || v[b].n != 1 ||
                    (!quad && (op == SpvOpShiftRightLogical || op == SpvOpShiftRightArithmetic))) return 0;
                out->n = 1;
                out->input = v[a].input | v[b].input;
                if (!out->input) {
                    const uint32_t x = v[a].lane[0], y = v[b].lane[0];
                    if (op != SpvOpBitwiseAnd && (y >= 32 || (op == SpvOpShiftRightArithmetic && x > INT32_MAX))) return 0;
                    out->lane[0] = op == SpvOpBitwiseAnd ? x & y : op == SpvOpShiftLeftLogical ? x << y : x >> y;
                }
                break;
            case SpvOpVectorShuffle:
                if (!quad || n < 6 || n > 9 || a >= s->bound || b >= s->bound || !v[a].n || !v[b].n) return 0;
                out->input = v[a].input | v[b].input;
                for (unsigned j = 5; j < n; j++) {
                    const uint32_t lane = w[j];
                    if (lane >= (unsigned)v[a].n + v[b].n) return 0;
                    out->lane[out->n++] = lane < v[a].n ? v[a].lane[lane] : v[b].lane[lane - v[a].n];
                }
                break;
            case SpvOpMatrixTimesVector:
                if (!quad || n != 5 || a >= s->bound || b >= s->bound ||
                    !(v[a].input | v[b].input) || !v[a].n || !v[b].n) return 0;
                out->input = v[a].input | v[b].input;
                out->n = ldc_value_width(s, w[1]);
                if (!out->n) return 0;
                break;
            case SpvOpFAdd: case SpvOpFSub: case SpvOpFMul: case SpvOpVectorTimesScalar:
                if (n != 5 || a >= s->bound || b >= s->bound || !ldc_float_op(out, &v[a], &v[b], op)) return 0;
                break;
            default:
                return 0;
            }
        }
    }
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

static struct load_dc_quad ldc_quad(const struct load_dc_spv *s, const uint32_t *start) {
    struct load_dc_value *v = calloc(s->bound, sizeof *v);
    struct load_dc_pointer *ptr = calloc(s->bound, sizeof *ptr);
    struct load_dc_value p[4] = {0};
    unsigned inputs = 0, n = 0;
    uint8_t read_inputs = 0;
    if (v && ptr) for (; n < 4; n++) {
        if (!ldc_vertex(s, start, n, v, ptr, &p[n], &read_inputs)) break;
        inputs |= p[n].input;
    }
    free(v);
    free(ptr);
    if (n != 4) return (struct load_dc_quad){0};
    if (inputs)
        return (struct load_dc_quad){.source = inputs == LDC_INPUT_VB ? LDC_QUAD_VB :
            inputs == LDC_INPUT_UBO ? LDC_QUAD_UBO : LDC_QUAD_VB_UBO};
    struct load_dc_quad quad = {.source = LDC_QUAD_STATIC, .reads_vertex_input = !!(read_inputs & LDC_INPUT_VB),
                                .x0 = 1, .y0 = 1, .x1 = -1, .y1 = -1};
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
    // strip 的共享边是 1–2，fan 的共享边是 0–2；矩形内部对角必须翻转两个坐标位。
    if ((corners[1] ^ corners[2]) == 3) quad.topology |= LDC_QUAD_STRIP;
    if ((corners[0] ^ corners[2]) == 3) quad.topology |= LDC_QUAD_FAN;
    return quad;
}

static uint8_t ldc_fragment(const struct load_dc_spv *s) {
    unsigned mask = 0;
    for (const uint32_t *w = s->body; w < s->end; w += w[0] >> 16) {
        const unsigned n = w[0] >> 16;
        switch (ldc_op(w)) {
        case SpvOpStore: {
            if (n != 3 || w[1] >= s->bound) return 0;
            const struct load_dc_spv_id *id = &s->id[w[1]];
            const uint32_t *var = ldc_decl(s, w[1], SpvOpVariable);
            if (!var) return 0;
            if (var[3] == SpvStorageClassFunction) break;
            if (var[3] != SpvStorageClassOutput || id->builtin || id->component ||
                !id->location || id->location > 8) return 0;
            const uint32_t *vec = ldc_decl(s, ldc_pointer_type(s, var), SpvOpTypeVector);
            const uint32_t *scalar = vec ? ldc_decl(s, vec[2], SpvOpTypeFloat) : NULL;
            if (vec && !scalar) scalar = ldc_decl(s, vec[2], SpvOpTypeInt);
            if (vec && (vec[0] >> 16) == 4 && vec[3] == 4 && scalar && scalar[2] == 32)
                mask |= 1u << (id->location - 1);
            break;
        }
        case SpvOpReturn:
            return (uint8_t)mask;
        case SpvOpNop: case SpvOpLine: case SpvOpNoLine: case SpvOpVariable:
        case SpvOpLoad: case SpvOpAccessChain: case SpvOpInBoundsAccessChain:
        case SpvOpCompositeConstruct: case SpvOpCompositeExtract: case SpvOpVectorShuffle:
        case SpvOpCopyObject: case SpvOpSelect: case SpvOpConvertSToF: case SpvOpConvertUToF:
        case SpvOpFAdd: case SpvOpFSub: case SpvOpFMul: case SpvOpFDiv: case SpvOpVectorTimesScalar:
        case SpvOpImageSampleImplicitLod: case SpvOpImageSampleExplicitLod: case SpvOpSampledImage:
            break;
        default:
            return 0;
        }
    }
    return 0;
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

static struct load_dc_shader ldc_spv_certify(const uint32_t *words, size_t bytes, const char *entry,
                                              SpvExecutionModel stage, const nvn_gpu_layout *layout) {
    struct load_dc_shader result = {0};
    if (bytes < 5 * sizeof *words || bytes % sizeof *words || words[0] != SpvMagicNumber ||
        !words[3] || words[3] > 65536) return result;
    struct load_dc_spv s = {.bound = words[3], .end = words + bytes / sizeof *words};
    s.id = calloc(s.bound, sizeof *s.id);
    if (s.id && ldc_scan(&s, words + 5, entry, stage)) {
        result.discard = s.discard;
        result.external = s.external;
        if (!s.unsupported && !s.discard) {
            if (stage == SpvExecutionModelVertex) {
                if (!s.external) result.triangle = ldc_triangle(&s, words + 5);
                result.quad = ldc_quad(&s, words + 5);
            }
            if (stage == SpvExecutionModelFragment) result.writes_rgba = ldc_fragment(&s);
            if (result.triangle || result.quad.topology || result.writes_rgba) result.readonly_layout = ldc_readonly_layout(&s, layout);
        }
    }
    free(s.id);
    return result;
}
