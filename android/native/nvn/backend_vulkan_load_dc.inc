// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// 只计实际录制的颜色 LOAD。分桶在首笔实际绘制或其他工作后完成，
// 沿用 pass_io 的物理面积和字节口径，不修改渲染通道或录制顺序。
#include <math.h>

enum load_dc_reason {
    LDC_EMPTY, LDC_NON_DRAW, LDC_REOPEN_XFER, LDC_REOPEN_AREA, LDC_REOPEN_LAYOUT, LDC_REOPEN_FEEDBACK,
    LDC_SHAPE_WHOLE, LDC_SHAPE_LAYERS, LDC_SHAPE_SAMPLES, LDC_POSITION, LDC_RASTER_AREA,
    LDC_TESTS, LDC_BLEND, LDC_WRITE_MASK, LDC_DISCARD, LDC_FRAGMENT, LDC_ALIAS,
    LDC_PROVED, LDC_REASON_COUNT
};

enum { LDC_AREA_COUNT = LDC_PROVED - LDC_POSITION + 1 };
enum load_dc_detail {
    LDC_DETAIL_NONE, LDC_POSITION_QUAD, LDC_POSITION_VS, LDC_POSITION_OTHER,
    LDC_RASTER_PADDING, LDC_RASTER_OTHER, LDC_DETAIL_COUNT
};
enum { LDC_QUAD_PARAMS = LDC_REASON_COUNT, LDC_QUAD_PADDING, LDC_QUAD_CONTAINMENT, LDC_QUAD_VIEWPORT,
       LDC_QUAD_REASON_COUNT };
enum load_dc_vb_reason {
    LDC_VB_NOT_REACHED, LDC_VB_STATIC, LDC_VB_SOURCE, LDC_VB_RECIPE, LDC_VB_BINDING,
    LDC_VB_FORMAT, LDC_VB_VERSION, LDC_VB_GEOMETRY, LDC_VB_RENDER_AREA, LDC_VB_COVERED, LDC_VB_COUNT
};
enum load_dc_alias_reason {
    LDC_QALIAS_NOT_REACHED, LDC_QALIAS_STRICT, LDC_QALIAS_DISJOINT, LDC_QALIAS_VB_RANGE,
    LDC_QALIAS_VB_ATTACHMENT, LDC_QALIAS_DESCRIPTOR, LDC_QALIAS_COUNT
};
enum load_dc_quad_raster_reason {
    LDC_QR_NOT_REACHED, LDC_QR_DRAW_MODE, LDC_QR_DISCARD, LDC_QR_POLY, LDC_QR_CULL,
    LDC_QR_SCISSOR, LDC_QR_PADDING, LDC_QR_VIEWPORT, LDC_QR_PASSED, LDC_QR_STATE_UNKNOWN,
    LDC_QR_VB_UNPROVED, LDC_QR_SPAN, LDC_QR_CULL_REJECT, LDC_QR_CULL_SURVIVES, LDC_QR_COUNT
};
enum { LDC_QR_V6P, LDC_QR_PROOF, LDC_QR_PHASES };
enum { LDC_VB_PENDING_MAX = 512 };
enum load_dc_other_shape {
    LDC_OTHER_TOPO_COUNT, LDC_OTHER_INDEXED4, LDC_OTHER_INDEXED6,
    LDC_OTHER_DIRECT6, LDC_OTHER_INDIRECT, LDC_OTHER_SHAPE_COUNT
};
struct load_dc_tally { uint64_t n, bytes; };
enum { LDC_QUAD_SAMPLE_CAP = 8 };
struct load_dc_quad_sample_tally {
    struct load_dc_quad_sample sample;
    struct load_dc_tally tally;
};
struct load_dc_raster_tally {
    struct load_dc_tally tally;
    struct load_dc_raster_sample sample;
    VkRect2D area, requested;
    uint8_t topology;
};
enum load_dc_fs_reason {
    LDC_FS_NOT_REACHED, LDC_FS_FORMAT, LDC_FS_MASK, LDC_FS_DISCARD, LDC_FS_NO_SHADER,
    LDC_FS_SPECIALIZATION, LDC_FS_BLEND_GUARD, LDC_FS_CERTIFICATE, LDC_FS_MISSING, LDC_FS_COMPLETE, LDC_FS_COUNT
};
enum load_dc_fs_legacy { LDC_FS_V6Q_OTHER, LDC_FS_V6Q_MASK, LDC_FS_V6Q_FRAGMENT, LDC_FS_V6Q_PASS, LDC_FS_V6Q_COUNT };
enum load_dc_producer_order {
    LDC_ORDER_UNKNOWN, LDC_ORDER_PRE, LDC_ORDER_CMD_BEFORE, LDC_ORDER_CMD_AFTER, LDC_ORDER_QUEUE_BEFORE,
    LDC_ORDER_HOST_BEFORE, LDC_ORDER_HOST_AFTER, LDC_ORDER_ACCEPTED_AT_DRAW, LDC_ORDER_OTHER_UNSUBMITTED, LDC_ORDER_COUNT
};
enum { LDC_PROOF_ACTUAL, LDC_PROOF_REQUESTED, LDC_PROOF_AREAS };
struct load_dc_requested_tally {
    struct load_dc_tally actual;
    uint64_t requested;
};
struct load_dc_version_tally {
    struct load_dc_tally tally;
    struct load_dc_vb_sample sample;
};
struct load_dc_fs_key {
    struct load_dc_quad_sample shader;
    VkFormat format;
    uint8_t reason, legacy, slot, required, written, mask;
};
struct load_dc_fs_tally {
    struct load_dc_fs_key key;
    struct load_dc_tally tally;
};
static struct {
    struct load_dc_tally physical, bucket[3][LDC_REASON_COUNT];
    struct load_dc_tally area[3][LDC_AREA_COUNT], detail[3][LDC_DETAIL_COUNT], disjoint[3];
    struct load_dc_tally quad[3][LDC_QUAD_REASON_COUNT], quad_disjoint[3];
    struct load_dc_tally vb[3][LDC_VB_COUNT], quad_alias[3][LDC_QALIAS_COUNT];
    struct load_dc_raster_tally raster[3][LDC_QR_PHASES][LDC_QR_COUNT];
    struct {
        struct load_dc_requested_tally parent, reason[LDC_QUAD_REASON_COUNT], vb[LDC_VB_COUNT],
                                       alias[LDC_QALIAS_COUNT], eligible;
    } requested;
    struct load_dc_version_tally versions[LDC_PROOF_AREAS][LDC_VB_PHASE_COUNT][LDC_VBV_COUNT];
    struct load_dc_vb_sample origin_sample[LDC_PROOF_AREAS][LDC_WRITE_KIND_COUNT][LDC_ORDER_COUNT];
    struct load_dc_tally upload_proved[LDC_PROOF_AREAS][8], upload_eligible[LDC_PROOF_AREAS];
    struct load_dc_tally producers[LDC_PROOF_AREAS][LDC_VB_PHASE_COUNT][LDC_VBV_COUNT][LDC_WRITE_KIND_COUNT][LDC_ORDER_COUNT];
    struct load_dc_tally fs[LDC_PROOF_AREAS][LDC_FS_COUNT],
                         fs_legacy[LDC_PROOF_AREAS][LDC_FS_V6Q_COUNT][LDC_FS_COUNT],
                         fs_overflow[LDC_PROOF_AREAS];
    struct load_dc_fs_tally fs_sample[LDC_PROOF_AREAS][LDC_QUAD_SAMPLE_CAP];
    struct load_dc_tally quad_topology[3][2], quad_source[3][LDC_QUAD_VB_UBO + 1], quad_args[3][8];
    struct load_dc_tally other[3][LDC_OTHER_SHAPE_COUNT];
    struct load_dc_tally quad_fault[3][LDC_QFAULT_COUNT], quad_sample_overflow[3];
    struct load_dc_quad_sample_tally quad_sample[3][LDC_QUAD_SAMPLE_CAP];
    uint64_t unknown;
} load_dc_window;

static void load_dc_count(struct load_dc_tally *t, uint64_t bytes) {
    t->n++;
    t->bytes += bytes;
}

// pass_io_record 已持锁。段尾也只在有未归桶的物理遍时取一次这把锁。
// 跨窗口仍在录制的通道连同其物理 LOAD 分母一起计入完成归桶的窗口。
// 只在已开启的诊断聚合里记账，解析和散列在创建 shader 时完成。
static void load_dc_sample_quad_fault(unsigned d, const struct load_dc_quad_sample *sample, uint64_t bytes) {
    load_dc_count(&load_dc_window.quad_fault[d][sample->fault.reason], bytes);
    struct load_dc_quad_sample_tally *entries = load_dc_window.quad_sample[d];
    for (unsigned i = 0; i < LDC_QUAD_SAMPLE_CAP; i++) {
        struct load_dc_quad_sample_tally *entry = &entries[i];
        if (!entry->tally.n) {
            entry->sample = *sample;
        } else if (entry->sample.fault.reason != sample->fault.reason ||
                   entry->sample.fault.word != sample->fault.word ||
                   memcmp(entry->sample.stage_key, sample->stage_key, sizeof sample->stage_key) ||
                   memcmp(entry->sample.module, sample->module, sizeof sample->module)) continue;
        load_dc_count(&entry->tally, bytes);
        return;
    }
    load_dc_count(&load_dc_window.quad_sample_overflow[d], bytes);
}

// 每窗口、绘制档、阶段和原因留一笔实态，所有附件仍全量计数。
static unsigned load_dc_format_mask(VkFormat format) {
#define LDC_FMT(base, suffix) case VK_FORMAT_##base##_##suffix:
#define LDC_FMT8(base) LDC_FMT(base, UNORM) LDC_FMT(base, SNORM) LDC_FMT(base, UINT) LDC_FMT(base, SINT) LDC_FMT(base, SRGB)
#define LDC_FMT16(base) LDC_FMT(base, UNORM) LDC_FMT(base, SNORM) LDC_FMT(base, UINT) LDC_FMT(base, SINT) LDC_FMT(base, SFLOAT)
#define LDC_FMT32(base) LDC_FMT(base, UINT) LDC_FMT(base, SINT) LDC_FMT(base, SFLOAT)
    switch (format) {
    LDC_FMT8(R8) LDC_FMT16(R16) LDC_FMT32(R32)
        return 1;
    LDC_FMT8(R8G8) LDC_FMT16(R16G16) LDC_FMT32(R32G32)
        return 3;
    LDC_FMT8(R8G8B8) LDC_FMT8(B8G8R8) LDC_FMT16(R16G16B16) LDC_FMT32(R32G32B32)
    case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        return 7;
    LDC_FMT8(R8G8B8A8) LDC_FMT8(B8G8R8A8) LDC_FMT16(R16G16B16A16) LDC_FMT32(R32G32B32A32)
    case VK_FORMAT_R4G4B4A4_UNORM_PACK16: case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
    case VK_FORMAT_R5G5B5A1_UNORM_PACK16: case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_SNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2B10G10R10_SINT_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_SNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_SINT_PACK32:
        return 15;
    default:
        return 0;
    }
#undef LDC_FMT32
#undef LDC_FMT16
#undef LDC_FMT8
#undef LDC_FMT
}

static void load_dc_request_count(struct load_dc_requested_tally *t, uint64_t actual, uint64_t requested) {
    load_dc_count(&t->actual, actual);
    t->requested += requested;
}

static uint64_t load_dc_requested_bytes(const struct load_dc_pass *p, uint64_t actual) {
    const uint64_t pixels = (uint64_t)p->area.extent.width * p->area.extent.height;
    // 请求区旁证只来自物理单层单采样缩区，按真实附件每像素字节折回。
    return pixels ? actual / pixels * p->requested_area.extent.width * p->requested_area.extent.height : 0;
}

static enum load_dc_producer_order load_dc_version_order(const struct load_dc_vb_sample *s) {
    const struct load_dc_vb_event *p = &s->producer;
    if (!p->kind) return LDC_ORDER_UNKNOWN;
    if (p->order.part == LDC_PART_HOST)
        return p->epoch > s->epoch ? LDC_ORDER_HOST_AFTER : LDC_ORDER_HOST_BEFORE;
    if (p->order.cmd && p->order.cmd == s->consumer.cmd)
        return p->epoch > s->epoch ? LDC_ORDER_CMD_AFTER : LDC_ORDER_CMD_BEFORE;
    if (p->order.part == LDC_PART_PRE && s->consumer.part == LDC_PART_MAIN && p->order.replay &&
        p->order.replay == s->consumer.replay && p->order.segment == s->consumer.segment) return LDC_ORDER_PRE;
    if (p->fence && s->fence && p->fence < s->fence) return LDC_ORDER_QUEUE_BEFORE;
    if (p->fence && s->phase == LDC_VB_DRAW) return LDC_ORDER_ACCEPTED_AT_DRAW;
    return p->order.cmd && !p->fence ? LDC_ORDER_OTHER_UNSUBMITTED : LDC_ORDER_UNKNOWN;
}

static void load_dc_merge_version(const struct load_dc_pass *p, unsigned area, uint64_t bytes) {
    const struct load_dc_vb_sample *s = &p->vb_sample;
    if (!s->phase) return;
    struct load_dc_version_tally *t = &load_dc_window.versions[area][s->phase][s->reason];
    if (!t->tally.n) t->sample = *s;
    load_dc_count(&t->tally, bytes);
    const unsigned order = load_dc_version_order(s);
    load_dc_count(&load_dc_window.producers[area][s->phase][s->reason][s->producer.kind][order], bytes);
    struct load_dc_vb_sample *origin = &load_dc_window.origin_sample[area][s->producer.kind][order];
    if (!origin->phase) *origin = *s;
}

static void load_dc_merge_fs(const struct load_dc_pass *p, unsigned area, unsigned slot, uint64_t bytes) {
    const uint8_t reason = p->fs_reason[slot];
    if (reason == LDC_FS_NOT_REACHED) return;
    load_dc_count(&load_dc_window.fs[area][reason], bytes);
    load_dc_count(&load_dc_window.fs_legacy[area][p->fs_legacy[slot]][reason], bytes);
    const struct load_dc_fs_key key = {.shader = p->fragment_sample, .format = p->format[slot],
        .reason = reason, .legacy = p->fs_legacy[slot], .slot = (uint8_t)slot,
        .required = (uint8_t)load_dc_format_mask(p->format[slot]),
        .written = (p->fs_writes >> (slot * 4)) & 15u, .mask = (p->color_mask >> (slot * 4)) & 15u};
    for (unsigned i = 0; i < LDC_QUAD_SAMPLE_CAP; i++) {
        struct load_dc_fs_tally *e = &load_dc_window.fs_sample[area][i];
        if (!e->tally.n) e->key = key;
        else if (e->key.format != key.format || e->key.reason != key.reason || e->key.legacy != key.legacy || e->key.slot != key.slot ||
                 e->key.required != key.required || e->key.written != key.written || e->key.mask != key.mask ||
                 memcmp(e->key.shader.stage_key, key.shader.stage_key, sizeof key.shader.stage_key) ||
                 memcmp(e->key.shader.module, key.shader.module, sizeof key.shader.module)) continue;
        load_dc_count(&e->tally, bytes);
        return;
    }
    load_dc_count(&load_dc_window.fs_overflow[area], bytes);
}

enum {
    LDC_DRAW_RECHECK_BINDINGS = 1u << 0,
    LDC_DRAW_RECHECK_VERTEX_VERSION = 1u << 1,
    LDC_DRAW_RECHECK_UPLOAD_SUBMIT = 1u << 2,
};
struct load_dc_first_draw_result {
    VkRect2D area;
    uint8_t color_slots, recheck;
};

// 纯证书摘要。调用方要锁定区域、绑定、顶点版本和生产者，再用结果决定是否在开遍前改载入。
static struct load_dc_first_draw_result load_dc_first_draw_proof(const struct load_dc_pass *p) {
    struct load_dc_first_draw_result result = {
        .area = p->quad_requested ? p->requested_area : p->area,
        .recheck = LDC_DRAW_RECHECK_BINDINGS,
    };
    if (p->draws != 1 || p->area_detail != LDC_POSITION_QUAD) return result;
    for (unsigned slots = p->slots; slots; slots &= slots - 1) {
        const unsigned slot = (unsigned)__builtin_ctz(slots);
        if (p->reason[slot] != LDC_SHAPE_WHOLE) continue;
        if (p->quad_reason[slot] == LDC_PROVED || (p->quad_disjoint >> slot & 1u))
            result.color_slots |= 1u << slot;
    }
    if (p->vb_count) result.recheck |= LDC_DRAW_RECHECK_VERTEX_VERSION;
    if (p->vb_upload_orders) result.recheck |= LDC_DRAW_RECHECK_UPLOAD_SUBMIT;
    return result;
}

static void load_dc_merge_upload(const struct load_dc_pass *p, unsigned area, int eligible, uint64_t bytes) {
    if (!p->vb_upload_orders || p->vb_reason != LDC_VB_COVERED) return;
    load_dc_count(&load_dc_window.upload_proved[area][p->vb_upload_orders], bytes);
    if (eligible) load_dc_count(&load_dc_window.upload_eligible[area], bytes);
}

static void load_dc_merge_requested(const struct load_dc_pass *p, unsigned slot, uint64_t actual,
                                     struct load_dc_first_draw_result proof) {
    const uint64_t bytes = load_dc_requested_bytes(p, actual);
    load_dc_request_count(&load_dc_window.requested.parent, actual, bytes);
    load_dc_request_count(&load_dc_window.requested.reason[p->quad_reason[slot]], actual, bytes);
    load_dc_request_count(&load_dc_window.requested.vb[p->vb_reason], actual, bytes);
    load_dc_request_count(&load_dc_window.requested.alias[p->quad_alias_reason[slot]], actual, bytes);
    const int eligible = (proof.color_slots >> slot) & 1u;
    if (eligible) load_dc_request_count(&load_dc_window.requested.eligible, actual, bytes);
    load_dc_merge_upload(p, LDC_PROOF_REQUESTED, eligible, bytes);
    load_dc_merge_version(p, LDC_PROOF_REQUESTED, bytes);
    load_dc_merge_fs(p, LDC_PROOF_REQUESTED, slot, bytes);
}

static void load_dc_merge_raster(const struct load_dc_pass *p, uint64_t bytes) {
    struct load_dc_raster_tally *by_phase[] = {
        &load_dc_window.raster[p->draws][LDC_QR_V6P][p->quad_raster_v6p],
        &load_dc_window.raster[p->draws][LDC_QR_PROOF][p->quad_requested ? LDC_QR_PADDING : p->quad_raster_proof],
    };
    for (unsigned phase = 0; phase < LDC_QR_PHASES; phase++) {
        struct load_dc_raster_tally *r = by_phase[phase];
        if (!r->tally.n) {
            r->sample = p->quad_raster;
            r->area = p->area;
            r->requested = p->requested_area;
            r->topology = p->quad_topology;
        }
        load_dc_count(&r->tally, bytes);
    }
}

static void load_dc_merge_pass(const struct load_dc_pass *p) {
    const struct load_dc_first_draw_result proof = load_dc_first_draw_proof(p);
    for (uint32_t slots = p->slots; slots; slots &= slots - 1) {
        const unsigned i = (unsigned)__builtin_ctz(slots);
        const unsigned reason = p->reason[i];
        const uint64_t bytes = p->bytes[i];
        load_dc_count(&load_dc_window.bucket[p->draws][reason], bytes);
        if (reason == LDC_SHAPE_WHOLE) {
            load_dc_count(&load_dc_window.area[p->draws][p->area_reason[i] - LDC_POSITION], bytes);
            if (p->area_detail) load_dc_count(&load_dc_window.detail[p->draws][p->area_detail], bytes);
            if (p->area_disjoint >> i & 1u) load_dc_count(&load_dc_window.disjoint[p->draws], bytes);
            if (p->area_detail == LDC_POSITION_QUAD) {
                const int requested = p->quad_requested;
                load_dc_count(&load_dc_window.quad[p->draws][requested ? LDC_QUAD_PADDING : p->quad_reason[i]], bytes);
                load_dc_count(&load_dc_window.vb[p->draws][requested ? LDC_VB_NOT_REACHED : p->vb_reason], bytes);
                load_dc_merge_raster(p, bytes);
                load_dc_count(&load_dc_window.quad_alias[p->draws][requested ? LDC_QALIAS_NOT_REACHED : p->quad_alias_reason[i]], bytes);
                if (p->draws == 1) {
                    if (requested) load_dc_merge_requested(p, i, bytes, proof);
                    else {
                        load_dc_merge_upload(p, LDC_PROOF_ACTUAL, (proof.color_slots >> i) & 1u, bytes);
                        load_dc_merge_version(p, LDC_PROOF_ACTUAL, bytes);
                        load_dc_merge_fs(p, LDC_PROOF_ACTUAL, i, bytes);
                    }
                }
                load_dc_count(&load_dc_window.quad_topology[p->draws][p->quad_topology == LDC_QUAD_FAN], bytes);
                load_dc_count(&load_dc_window.quad_source[p->draws][p->quad_source], bytes);
                if (p->quad_source == LDC_QUAD_UNKNOWN) load_dc_sample_quad_fault(p->draws, &p->quad_sample, bytes);
                load_dc_count(&load_dc_window.quad_args[p->draws][p->quad_args], bytes);
                if (!requested && (p->quad_disjoint >> i & 1u)) load_dc_count(&load_dc_window.quad_disjoint[p->draws], bytes);
            } else if (p->area_detail == LDC_POSITION_OTHER) {
                load_dc_count(&load_dc_window.other[p->draws][p->other_shape], bytes);
            }
        }
    }
    load_dc_window.physical.n += p->physical_n;
    load_dc_window.physical.bytes += p->physical_bytes;
    load_dc_window.unknown += p->unknown;
}

static void load_dc_note_version(struct nvn_gpu_cmd_s *c, struct load_dc_pass *p,
        enum load_dc_vb_phase phase, enum load_dc_vb_version reason, const struct load_dc_vb_guard *guard,
        struct load_dc_vb_event producer) {
    if (phase == LDC_VB_SUBMIT && reason != LDC_VBV_GLOBAL && reason != LDC_VBV_UPLOAD_UNSUBMITTED &&
        reason != LDC_VBV_UPLOAD_ORDER && guard && producer.epoch <= guard->epoch)
        producer = (struct load_dc_vb_event){0}; // 老写入不能解释这次撤证。
    p->vb_sample = (struct load_dc_vb_sample){.producer = producer, .consumer = c->load_dc_order,
        .fence = phase == LDC_VB_SUBMIT && reason != LDC_VBV_ABORTED ? c->segment.signal : 0,
        .phase = (uint8_t)phase, .reason = (uint8_t)reason};
    if (guard) {
        p->vb_sample.epoch = guard->epoch;
        p->vb_sample.allocation = guard->buf->access_id;
        p->vb_sample.mem_kind = (uint8_t)guard->buf->mem_kind;
        p->vb_sample.off = guard->off;
        p->vb_sample.end = guard->end;
    }
}

static void load_dc_revoke_vb(struct load_dc_pass *p) {
    p->vb_reason = LDC_VB_VERSION;
    p->quad_raster_proof = LDC_QR_VB_UNPROVED;
    p->quad_disjoint = 0;
    for (unsigned slots = p->slots; slots; slots &= slots - 1) {
        const unsigned i = (unsigned)__builtin_ctz(slots);
        p->quad_reason[i] = LDC_POSITION;
        p->quad_alias_reason[i] = LDC_QALIAS_NOT_REACHED;
        p->fs_reason[i] = LDC_FS_NOT_REACHED;
    }
}

static void load_dc_merge_locked(struct nvn_gpu_cmd_s *c) {
    struct load_dc_pass *p = &c->load_dc;
    if (p->vb_count && p->vb_reason == LDC_VB_COVERED && (!p->quad_requested || p->draws == 1)) {
        enum load_dc_vb_version failure = LDC_VBV_QUEUE_FULL;
        if (c->load_dc_pending_n == c->load_dc_pending_cap && c->load_dc_pending_cap < LDC_VB_PENDING_MAX) {
            const unsigned cap = c->load_dc_pending_cap ? c->load_dc_pending_cap * 2u : 8u;
            struct load_dc_pass *pending = realloc(c->load_dc_pending, cap * sizeof *pending);
            if (pending) {
                c->load_dc_pending = pending;
                c->load_dc_pending_cap = cap;
            } else failure = LDC_VBV_QUEUE_OOM;
        }
        if (c->load_dc_pending_n < c->load_dc_pending_cap) {
            c->load_dc_pending[c->load_dc_pending_n++] = *p;
            p->vb_count = 0; // 把借用句柄的所有权交给待审段。
        } else {
            load_dc_note_version(c, p, LDC_VB_CLOSE, failure, &p->vb[0], (struct load_dc_vb_event){0});
            load_dc_revoke_vb(p);
            load_dc_merge_pass(p);
        }
    } else {
        load_dc_merge_pass(p);
    }
    load_dc_vb_drop_pass(p);
    c->load_dc.slots = c->load_dc.physical_n = c->load_dc.unknown = 0;
    c->load_dc.physical_bytes = 0;
}

static void load_dc_flush(struct nvn_gpu_cmd_s *c) {
    if (!c->load_dc.slots) return;
    pthread_mutex_lock(&pass_io_mu);
    load_dc_merge_locked(c);
    pthread_mutex_unlock(&pass_io_mu);
}

static void load_dc_finish_vb(struct nvn_gpu_cmd_s *c, int submitted) {
    if (!c->load_dc_pending_n) return;
    pthread_mutex_lock(&pass_io_mu);
    pthread_mutex_lock(&load_dc_vb_mu);
    for (unsigned i = 0; i < c->load_dc_pending_n; i++) {
        struct load_dc_pass *p = &c->load_dc_pending[i];
        struct load_dc_vb_event producer = {0};
        enum load_dc_vb_version reason = submitted ? LDC_VBV_OK : LDC_VBV_ABORTED;
        unsigned j = 0;
        while (reason == LDC_VBV_OK && j < p->vb_count) {
            producer = (struct load_dc_vb_event){0};
            reason = p->vb[j].upload ? load_dc_vb_upload_check(c, &p->vb[j], &producer) :
                                       load_dc_vb_check(&p->vb[j], &producer);
            if (reason == LDC_VBV_OK) j++;
        }
        if (reason != LDC_VBV_OK) {
            load_dc_note_version(c, p, LDC_VB_SUBMIT, reason, &p->vb[j], producer);
            load_dc_revoke_vb(p);
        }
        load_dc_merge_pass(p);
        load_dc_vb_drop_pass_locked(p);
    }
    pthread_mutex_unlock(&load_dc_vb_mu);
    pthread_mutex_unlock(&pass_io_mu);
    c->load_dc_pending_n = 0;
}

static void load_dc_quad_line(const char *draws, const char *key, const char *name, struct load_dc_tally t) {
    char line[192];
    snprintf(line, sizeof line, "vk-load-dc-quad draws=%s %s=%s count=%llu bytes=%llu",
             draws, key, name, (unsigned long long)t.n, (unsigned long long)t.bytes);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
}

static void load_dc_hex(char *out, const uint8_t *data, size_t n) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hex[data[i] >> 4];
        out[2 * i + 1] = hex[data[i] & 15u];
    }
    out[2 * n] = 0;
}

static void load_dc_report_quad_fault(unsigned d, const char *draws) {
    const struct load_dc_tally parent = load_dc_window.quad_source[d][LDC_QUAD_UNKNOWN];
    if (!parent.n) return;
    static const char *const names[LDC_QFAULT_COUNT] = {
        "not_run", "module_header", "allocation", "entry", "instruction",
        "multiple_functions", "multiple_blocks", "feature", "access_chain",
        "load", "unsupported_source", "unwritten_position", "store", "position",
        "unsupported_opcode", "value",
    };
    struct load_dc_tally total = {0}, sampled = {0};
    char line[384];
    for (unsigned i = 0; i < LDC_QFAULT_COUNT; i++) {
        const struct load_dc_tally t = load_dc_window.quad_fault[d][i];
        if (!t.n) continue;
        total.n += t.n;
        total.bytes += t.bytes;
        snprintf(line, sizeof line, "vk-load-dc-quad-unknown draws=%s reason=%s count=%llu bytes=%llu",
                 draws, names[i], (unsigned long long)t.n, (unsigned long long)t.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    }
    for (unsigned i = 0; i < LDC_QUAD_SAMPLE_CAP; i++) {
        const struct load_dc_quad_sample_tally *entry = &load_dc_window.quad_sample[d][i];
        const struct load_dc_tally t = entry->tally;
        if (!t.n) continue;
        const struct load_dc_quad_sample *sample = &entry->sample;
        const struct load_dc_quad_fault f = sample->fault;
        char stage_key[2 * sizeof sample->stage_key + 1], module[2 * sizeof sample->module + 1];
        load_dc_hex(stage_key, sample->stage_key, sizeof sample->stage_key);
        load_dc_hex(module, sample->module, sizeof sample->module);
        snprintf(line, sizeof line, "vk-load-dc-quad-unknown draws=%s sample_reason=%s opcode=%u words=%u storage_class=%u "
                 "word_offset=%u detail=%u stage_key=%s module=%s count=%llu bytes=%llu",
                 draws, names[f.reason], f.opcode, f.words, f.storage, f.word, f.detail, stage_key, module,
                 (unsigned long long)t.n, (unsigned long long)t.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        sampled.n += t.n;
        sampled.bytes += t.bytes;
    }
    const struct load_dc_tally overflow = load_dc_window.quad_sample_overflow[d];
    snprintf(line, sizeof line, "vk-load-dc-quad-unknown draws=%s parent=%llu/%llu bucketed=%llu/%llu sampled=%llu/%llu overflow=%llu/%llu",
             draws, (unsigned long long)parent.n, (unsigned long long)parent.bytes,
             (unsigned long long)total.n, (unsigned long long)total.bytes,
             (unsigned long long)sampled.n, (unsigned long long)sampled.bytes,
             (unsigned long long)overflow.n, (unsigned long long)overflow.bytes);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
}

static void load_dc_report_quad_layer(const char *draws, const char *layer, struct load_dc_tally parent,
                                      const struct load_dc_tally *buckets, const char *const *names, unsigned count) {
    char line[192];
    struct load_dc_tally total = {0};
    for (unsigned i = 0; i < count; i++) {
        const struct load_dc_tally t = buckets[i];
        if (!t.n) continue;
        snprintf(line, sizeof line, "vk-load-dc-quad-%s draws=%s reason=%s count=%llu bytes=%llu",
                 layer, draws, names[i], (unsigned long long)t.n, (unsigned long long)t.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        total.n += t.n;
        total.bytes += t.bytes;
    }
    snprintf(line, sizeof line, "vk-load-dc-quad-%s draws=%s parent=%llu/%llu bucketed=%llu/%llu",
             layer, draws, (unsigned long long)parent.n, (unsigned long long)parent.bytes,
             (unsigned long long)total.n, (unsigned long long)total.bytes);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
}

static void load_dc_report_quad_raster(unsigned d, const char *draws, struct load_dc_tally parent) {
    static const char *const phases[LDC_QR_PHASES] = {"v6p", "proof"};
    static const char *const reasons[LDC_QR_COUNT] = {
        "not_reached", "draw_mode", "rast_discard", "poly_mode", "cull", "scissor",
        "scissor_padding", "viewport", "passed", "state_unknown", "vb_unproved",
        "quad_span", "cull_reject", "cull_survives"
    };
    struct load_dc_tally totals[LDC_QR_PHASES] = {0};
    char line[512];
    for (unsigned phase = 0; phase < LDC_QR_PHASES; phase++) {
        for (unsigned i = 0; i < LDC_QR_COUNT; i++) {
            const struct load_dc_raster_tally *r = &load_dc_window.raster[d][phase][i];
            const struct load_dc_tally t = r->tally;
            if (!t.n) continue;
            totals[phase].n += t.n;
            totals[phase].bytes += t.bytes;
            snprintf(line, sizeof line, "vk-load-dc-quad-raster draws=%s phase=%s reason=%s count=%llu bytes=%llu",
                     draws, phases[phase], reasons[i], (unsigned long long)t.n, (unsigned long long)t.bytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
            if (i == LDC_QR_NOT_REACHED || i == LDC_QR_PASSED) continue;
            const struct load_dc_raster_sample *s = &r->sample;
            char stage_key[2 * sizeof s->stage_key + 1];
            load_dc_hex(stage_key, s->stage_key, sizeof s->stage_key);
            snprintf(line, sizeof line, "vk-load-dc-quad-raster-sample draws=%s phase=%s reason=%s "
                     "topology=%s stage_key=%s eds1=%u eds2=%u known=%u draw_mode=%u discard=%u polygon=%u cull=%u front=%u "
                     "area=%d,%d,%u,%u requested=%d,%d,%u,%u sc=%d,%d,%u,%u vp=%.9g,%.9g,%.9g,%.9g depth=%.9g,%.9g",
                     draws, phases[phase], reasons[i], r->topology == LDC_QUAD_FAN ? "fan" : "strip", stage_key,
                     s->eds1, s->eds2, s->known, s->draw_mode, s->discard, (unsigned)s->polygon, (unsigned)s->cull, (unsigned)s->front,
                     r->area.offset.x, r->area.offset.y, r->area.extent.width, r->area.extent.height,
                     r->requested.offset.x, r->requested.offset.y, r->requested.extent.width, r->requested.extent.height,
                     s->sc.offset.x, s->sc.offset.y, s->sc.extent.width, s->sc.extent.height,
                     s->vp.x, s->vp.y, s->vp.width, s->vp.height, s->vp.minDepth, s->vp.maxDepth);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        }
    }
    snprintf(line, sizeof line, "vk-load-dc-quad-raster draws=%s parent=%llu/%llu v6p=%llu/%llu proof=%llu/%llu",
             draws, (unsigned long long)parent.n, (unsigned long long)parent.bytes,
             (unsigned long long)totals[LDC_QR_V6P].n, (unsigned long long)totals[LDC_QR_V6P].bytes,
             (unsigned long long)totals[LDC_QR_PROOF].n, (unsigned long long)totals[LDC_QR_PROOF].bytes);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
}

static const char *load_dc_quad_reason_name(unsigned reason, const char *const *names) {
    switch (reason) {
    case LDC_QUAD_PARAMS: return "params";
    case LDC_QUAD_PADDING: return "raster_scissor_padding";
    case LDC_QUAD_CONTAINMENT: return "scissor_containment";
    case LDC_QUAD_VIEWPORT: return "viewport";
    default: return names[reason];
    }
}

static const char *const load_dc_vb_names[LDC_VB_COUNT] = {
    "not_reached", "static", "source", "recipe", "binding", "format", "version", "geometry", "render_area", "covered"
};
static const char *const load_dc_alias_names[LDC_QALIAS_COUNT] = {
    "not_reached", "strict", "disjoint", "vb_range", "vb_attachment", "descriptor_or_attachment"
};

static struct load_dc_requested_tally load_dc_report_requested_rows(const char *suffix,
        const struct load_dc_requested_tally *rows, unsigned count, const char *const *names) {
    struct load_dc_requested_tally total = {0};
    for (unsigned i = 0; i < count; i++) {
        const struct load_dc_requested_tally *t = &rows[i];
        if (!t->actual.n) continue;
        char line[256];
        const char *reason = *suffix ? names[i] : load_dc_quad_reason_name(i, names);
        snprintf(line, sizeof line, "vk-load-dc-quad-requested%s draws=1 reason=%s count=%llu actual_bytes=%llu requested_bytes=%llu",
                 suffix, reason, (unsigned long long)t->actual.n,
                 (unsigned long long)t->actual.bytes, (unsigned long long)t->requested);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        total.actual.n += t->actual.n;
        total.actual.bytes += t->actual.bytes;
        total.requested += t->requested;
    }
    return total;
}

static void load_dc_report_requested(const char *const *names) {
    const struct load_dc_requested_tally parent = load_dc_window.requested.parent;
    if (!parent.actual.n) return;
    const struct load_dc_requested_tally eligible = load_dc_window.requested.eligible;
    const struct load_dc_requested_tally total = load_dc_report_requested_rows(
        "", load_dc_window.requested.reason, LDC_QUAD_REASON_COUNT, names);
    const struct load_dc_requested_tally vb = load_dc_report_requested_rows(
        "-vb", load_dc_window.requested.vb, LDC_VB_COUNT, load_dc_vb_names);
    const struct load_dc_requested_tally alias = load_dc_report_requested_rows(
        "-alias", load_dc_window.requested.alias, LDC_QALIAS_COUNT, load_dc_alias_names);
    char line[512];
    snprintf(line, sizeof line, "vk-load-dc-quad-requested draws=1 actual=%llu/%llu requested=%llu/%llu "
             "actual_bucketed=%llu/%llu requested_bucketed=%llu/%llu vb=%llu/%llu alias=%llu/%llu eligible=%llu/%llu",
             (unsigned long long)parent.actual.n, (unsigned long long)parent.actual.bytes,
             (unsigned long long)parent.actual.n, (unsigned long long)parent.requested,
             (unsigned long long)total.actual.n, (unsigned long long)total.actual.bytes,
             (unsigned long long)total.actual.n, (unsigned long long)total.requested,
             (unsigned long long)vb.actual.n, (unsigned long long)vb.requested,
             (unsigned long long)alias.actual.n, (unsigned long long)alias.requested,
             (unsigned long long)eligible.actual.n, (unsigned long long)eligible.requested);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
}

static void load_dc_report_versions(unsigned area, const char *area_name) {
    static const char *const phases[LDC_VB_PHASE_COUNT] = {"none", "draw", "pass_close", "submit"};
    static const char *const reasons[LDC_VBV_COUNT] = {
        "ok", "unmapped", "cpu_exposed", "unpublished", "range_gap", "pending_write", "pending_lost",
        "global_writer", "newer_epoch", "queue_full", "queue_oom", "aborted", "upload_order", "upload_range",
        "upload_changed", "upload_unsubmitted"
    };
    static const char *const writers[LDC_WRITE_KIND_COUNT] = {
        "none", "host_init", "host_begin", "host_publish", "host_blocked", "cpu_upload",
        "gpu_transfer", "compute", "graphics", "unknown"
    };
    static const char *const order[LDC_ORDER_COUNT] = {
        "unknown", "pre_before_main", "same_cmd_record_before", "same_cmd_record_after",
        "earlier_submit", "host_before_draw", "host_after_draw", "accepted_at_draw", "other_unsubmitted"
    };
    static const char *const parts[] = {"other", "pre", "main", "host"};
    struct load_dc_tally total = {0}, producer = {0};
    char line[600];
    for (unsigned phase = LDC_VB_DRAW; phase < LDC_VB_PHASE_COUNT; phase++) {
        for (unsigned reason = 1; reason < LDC_VBV_COUNT; reason++) {
            const struct load_dc_version_tally *t = &load_dc_window.versions[area][phase][reason];
            const struct load_dc_tally n = t->tally;
            if (!n.n) continue;
            total.n += n.n;
            total.bytes += n.bytes;
            snprintf(line, sizeof line, "vk-load-dc-quad-vb-version area=%s phase=%s reason=%s count=%llu bytes=%llu",
                     area_name, phases[phase], reasons[reason], (unsigned long long)n.n, (unsigned long long)n.bytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
            const struct load_dc_vb_sample *s = &t->sample;
            const struct load_dc_vb_event *p = &s->producer;
            snprintf(line, sizeof line, "vk-load-dc-quad-vb-version-sample area=%s phase=%s reason=%s allocation=%llu mem=%u "
                     "consumer=%s/%llu/%llu/%llu epoch=%llu fence=%llu range=%llu:%llu "
                     "producer=%s writer_part=%s writer=%llu/%llu/%llu writer_epoch=%llu writer_fence=%llu writer_range=%llu:%llu order=%s",
                     area_name, phases[phase], reasons[reason], (unsigned long long)s->allocation, s->mem_kind, parts[s->consumer.part],
                     (unsigned long long)s->consumer.replay, (unsigned long long)s->consumer.segment, (unsigned long long)s->consumer.cmd,
                     (unsigned long long)s->epoch, (unsigned long long)s->fence, (unsigned long long)s->off, (unsigned long long)s->end,
                     writers[p->kind], parts[p->order.part], (unsigned long long)p->order.replay, (unsigned long long)p->order.segment,
                     (unsigned long long)p->order.cmd, (unsigned long long)p->epoch, (unsigned long long)p->fence,
                     (unsigned long long)p->off, (unsigned long long)p->end, order[load_dc_version_order(s)]);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        }
        for (unsigned reason = 1; reason < LDC_VBV_COUNT; reason++) {
            if (!load_dc_window.versions[area][phase][reason].tally.n) continue;
            for (unsigned kind = 0; kind < LDC_WRITE_KIND_COUNT; kind++) for (unsigned relation = 0; relation < LDC_ORDER_COUNT; relation++) {
                const struct load_dc_tally n = load_dc_window.producers[area][phase][reason][kind][relation];
                if (!n.n) continue;
                producer.n += n.n;
                producer.bytes += n.bytes;
                snprintf(line, sizeof line, "vk-load-dc-quad-vb-version-producer area=%s phase=%s reason=%s producer=%s order=%s count=%llu bytes=%llu",
                         area_name, phases[phase], reasons[reason], writers[kind], order[relation],
                         (unsigned long long)n.n, (unsigned long long)n.bytes);
                nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
            }
        }
    }
    for (unsigned kind = 0; kind < LDC_WRITE_KIND_COUNT; kind++) {
        for (unsigned relation = 0; relation < LDC_ORDER_COUNT; relation++) {
            const struct load_dc_vb_sample *s = &load_dc_window.origin_sample[area][kind][relation];
            if (!s->phase) continue;
            const struct load_dc_vb_event *p = &s->producer;
            snprintf(line, sizeof line, "vk-load-dc-quad-vb-origin-sample area=%s phase=%s reason=%s producer=%s order=%s "
                     "allocation=%llu mem=%u consumer=%s/%llu/%llu/%llu epoch=%llu fence=%llu range=%llu:%llu "
                     "writer=%s/%llu/%llu/%llu writer_epoch=%llu writer_fence=%llu writer_range=%llu:%llu",
                     area_name, phases[s->phase], reasons[s->reason], writers[kind], order[relation],
                     (unsigned long long)s->allocation, s->mem_kind, parts[s->consumer.part], (unsigned long long)s->consumer.replay,
                     (unsigned long long)s->consumer.segment, (unsigned long long)s->consumer.cmd, (unsigned long long)s->epoch,
                     (unsigned long long)s->fence, (unsigned long long)s->off, (unsigned long long)s->end, parts[p->order.part], (unsigned long long)p->order.replay,
                     (unsigned long long)p->order.segment, (unsigned long long)p->order.cmd, (unsigned long long)p->epoch,
                     (unsigned long long)p->fence, (unsigned long long)p->off, (unsigned long long)p->end);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        }
    }
    struct load_dc_tally upload = {0};
    for (unsigned i = 1; i < 8; i++) {
        const struct load_dc_tally t = load_dc_window.upload_proved[area][i];
        if (!t.n) continue;
        snprintf(line, sizeof line, "vk-load-dc-quad-vb-upload area=%s source_mask=0x%x count=%llu bytes=%llu",
                 area_name, i, (unsigned long long)t.n, (unsigned long long)t.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        upload.n += t.n;
        upload.bytes += t.bytes;
    }
    if (upload.n) {
        const struct load_dc_tally eligible = load_dc_window.upload_eligible[area];
        snprintf(line, sizeof line, "vk-load-dc-quad-vb-upload area=%s covered=%llu/%llu eligible=%llu/%llu",
                 area_name, (unsigned long long)upload.n, (unsigned long long)upload.bytes,
                 (unsigned long long)eligible.n, (unsigned long long)eligible.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    }
    if (total.n) {
        snprintf(line, sizeof line, "vk-load-dc-quad-vb-version area=%s bucketed=%llu/%llu producer_bucketed=%llu/%llu",
                 area_name, (unsigned long long)total.n, (unsigned long long)total.bytes,
                 (unsigned long long)producer.n, (unsigned long long)producer.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    }
}

static void load_dc_report_fs(unsigned area, const char *area_name) {
    static const char *const reasons[LDC_FS_COUNT] = {
        "not_reached", "format", "write_mask", "discard", "no_shader", "specialization",
        "blend_guard", "certificate", "missing_components", "complete"
    };
    static const char *const legacy[LDC_FS_V6Q_COUNT] = {"other", "write_mask", "fragment", "pass"};
    static const char *const faults[LDC_QFAULT_COUNT] = {
        "none", "header", "alloc", "entry", "instruction", "multiple_functions", "multiple_blocks",
        "feature", "access_chain", "load", "unsupported_source", "unwritten", "store",
        "position", "unsupported_opcode", "value"
    };
    struct load_dc_tally total = {0}, old = {0}, sampled = {0};
    char line[512];
    for (unsigned i = 1; i < LDC_FS_COUNT; i++) {
        const struct load_dc_tally t = load_dc_window.fs[area][i];
        if (!t.n) continue;
        total.n += t.n;
        total.bytes += t.bytes;
        snprintf(line, sizeof line, "vk-load-dc-quad-fs area=%s reason=%s count=%llu bytes=%llu",
                 area_name, reasons[i], (unsigned long long)t.n, (unsigned long long)t.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    }
    if (!total.n) return;
    for (unsigned i = 0; i < LDC_FS_V6Q_COUNT; i++) for (unsigned reason = 1; reason < LDC_FS_COUNT; reason++) {
        const struct load_dc_tally t = load_dc_window.fs_legacy[area][i][reason];
        if (!t.n) continue;
        old.n += t.n;
        old.bytes += t.bytes;
        snprintf(line, sizeof line, "vk-load-dc-quad-fs-transition area=%s v6q=%s reason=%s count=%llu bytes=%llu",
                 area_name, legacy[i], reasons[reason], (unsigned long long)t.n, (unsigned long long)t.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    }
    for (unsigned i = 0; i < LDC_QUAD_SAMPLE_CAP; i++) {
        const struct load_dc_fs_tally *e = &load_dc_window.fs_sample[area][i];
        if (!e->tally.n) continue;
        sampled.n += e->tally.n;
        sampled.bytes += e->tally.bytes;
        const struct load_dc_fs_key *k = &e->key;
        const struct load_dc_quad_fault f = k->shader.fault;
        char stage_key[2 * sizeof k->shader.stage_key + 1], module[2 * sizeof k->shader.module + 1];
        load_dc_hex(stage_key, k->shader.stage_key, sizeof k->shader.stage_key);
        load_dc_hex(module, k->shader.module, sizeof k->shader.module);
        snprintf(line, sizeof line, "vk-load-dc-quad-fs-sample area=%s reason=%s format=%u slot=%u required=0x%x written=0x%x mask=0x%x "
                 "fault=%s opcode=%u word_offset=%u v6q=%s stage_key=%s module=%s count=%llu bytes=%llu",
                 area_name, reasons[k->reason], (unsigned)k->format, k->slot, k->required, k->written, k->mask,
                 faults[f.reason], f.opcode, f.word, legacy[k->legacy], stage_key, module, (unsigned long long)e->tally.n,
                 (unsigned long long)e->tally.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    }
    const struct load_dc_tally overflow = load_dc_window.fs_overflow[area];
    snprintf(line, sizeof line, "vk-load-dc-quad-fs area=%s bucketed=%llu/%llu v6q_bucketed=%llu/%llu sampled=%llu/%llu overflow=%llu/%llu",
             area_name, (unsigned long long)total.n, (unsigned long long)total.bytes, (unsigned long long)old.n,
             (unsigned long long)old.bytes, (unsigned long long)sampled.n, (unsigned long long)sampled.bytes,
             (unsigned long long)overflow.n, (unsigned long long)overflow.bytes);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
}

static void load_dc_report_position(unsigned d, const char *draws, const char *const *names) {
    const struct load_dc_tally parent = load_dc_window.detail[d][LDC_POSITION_QUAD];
    const struct load_dc_tally other = load_dc_window.detail[d][LDC_POSITION_OTHER];
    char line[256];
    if (parent.n) {
        struct load_dc_tally total = {0};
        for (unsigned r = LDC_POSITION; r < LDC_QUAD_REASON_COUNT; r++) {
            const struct load_dc_tally t = load_dc_window.quad[d][r];
            if (!t.n) continue;
            const char *reason = load_dc_quad_reason_name(r, names);
            load_dc_quad_line(draws, "reason", reason, t);
            total.n += t.n;
            total.bytes += t.bytes;
        }
        static const char *const source[] = {"unknown", "vertex_index_or_constant", "vb", "ubo", "vb_ubo"};
        for (unsigned i = 0; i <= LDC_QUAD_VB_UBO; i++)
            if (load_dc_window.quad_source[d][i].n) load_dc_quad_line(draws, "source", source[i], load_dc_window.quad_source[d][i]);
        for (unsigned i = 0; i < 2; i++)
            if (load_dc_window.quad_topology[d][i].n)
                load_dc_quad_line(draws, "topology", i ? "fan" : "strip", load_dc_window.quad_topology[d][i]);
        for (unsigned i = 0; i < 8; i++) {
            const struct load_dc_tally args = load_dc_window.quad_args[d][i];
            if (!args.n) continue;
            snprintf(line, sizeof line, "vk-load-dc-quad draws=%s first=%s base_instance=%s instances=%s count=%llu bytes=%llu",
                     draws, i & 1u ? "nonzero" : "0", i & 2u ? "nonzero" : "0", i & 4u ? "2+" : "1",
                     (unsigned long long)args.n, (unsigned long long)args.bytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        }
        const struct load_dc_tally alias = load_dc_window.quad_disjoint[d];
        const struct load_dc_tally proved = load_dc_window.quad[d][LDC_PROVED];
        snprintf(line, sizeof line, "vk-load-dc-quad draws=%s parent=%llu/%llu bucketed=%llu/%llu alias_disjoint=%llu/%llu eligible=%llu/%llu",
                 draws, (unsigned long long)parent.n, (unsigned long long)parent.bytes,
                 (unsigned long long)total.n, (unsigned long long)total.bytes,
                 (unsigned long long)alias.n, (unsigned long long)alias.bytes,
                 (unsigned long long)(proved.n + alias.n), (unsigned long long)(proved.bytes + alias.bytes));
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        load_dc_report_quad_fault(d, draws);
        load_dc_report_quad_raster(d, draws, parent);
        load_dc_report_quad_layer(draws, "vb", parent, load_dc_window.vb[d], load_dc_vb_names, LDC_VB_COUNT);
        load_dc_report_quad_layer(draws, "alias", parent, load_dc_window.quad_alias[d], load_dc_alias_names, LDC_QALIAS_COUNT);
    }
    if (other.n) {
        static const char *const shape[] = {"other_topo_or_count", "indexed_4", "indexed_6", "nonindexed_6", "indirect"};
        struct load_dc_tally total = {0};
        for (unsigned i = 0; i < LDC_OTHER_SHAPE_COUNT; i++) {
            const struct load_dc_tally t = load_dc_window.other[d][i];
            if (!t.n) continue;
            snprintf(line, sizeof line, "vk-load-dc-other draws=%s shape=%s count=%llu bytes=%llu",
                     draws, shape[i], (unsigned long long)t.n, (unsigned long long)t.bytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
            total.n += t.n;
            total.bytes += t.bytes;
        }
        snprintf(line, sizeof line, "vk-load-dc-other draws=%s parent=%llu/%llu bucketed=%llu/%llu",
                 draws, (unsigned long long)other.n, (unsigned long long)other.bytes,
                 (unsigned long long)total.n, (unsigned long long)total.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    }
}

static void load_dc_report_locked(void) {
    static const char *const names[LDC_REASON_COUNT] = {
        "empty", "non_draw", "reopen_xfer", "reopen_area", "reopen_layout", "reopen_feedback",
        "pass_shape_whole", "pass_shape_layers", "pass_shape_samples", "position", "raster_area", "tests",
        "blend", "write_mask", "discard", "fragment", "alias", "proved",
    };
    if (!load_dc_window.physical.n) return;
    char line[256];
    uint64_t n = 0, bytes = 0;
    for (unsigned d = 0; d < 3; d++) for (unsigned r = 0; r < LDC_REASON_COUNT; r++) {
        const struct load_dc_tally b = load_dc_window.bucket[d][r];
        if (!b.n) continue;
        snprintf(line, sizeof line, "vk-load-dc draws=%s reason=%s count=%llu bytes=%llu",
                 d == 2 ? "2+" : d ? "1" : "0", names[r], (unsigned long long)b.n, (unsigned long long)b.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        n += b.n;
        bytes += b.bytes;
    }
    // 子桶按最终笔数从同一槽位归桶，单独对账，不重复计入物理 LOAD。
    static const char *const details[LDC_DETAIL_COUNT] = {
        [LDC_POSITION_QUAD] = "position_quad", [LDC_POSITION_VS] = "position_vs",
        [LDC_POSITION_OTHER] = "position_other", [LDC_RASTER_PADDING] = "raster_scissor_padding",
        [LDC_RASTER_OTHER] = "raster_other",
    };
    struct load_dc_tally proved = {0};
    int any_whole = 0;
    for (unsigned d = 1; d <= 2; d++) {
        const struct load_dc_tally whole = load_dc_window.bucket[d][LDC_SHAPE_WHOLE];
        if (!whole.n) continue;
        any_whole = 1;
        const char *draws = d == 1 ? "1" : "2+";
        struct load_dc_tally total = {0};
        for (unsigned r = LDC_POSITION; r <= LDC_PROVED; r++) {
            const struct load_dc_tally t = load_dc_window.area[d][r - LDC_POSITION];
            if (!t.n) continue;
            snprintf(line, sizeof line, "vk-load-dc-area draws=%s reason=area_%s count=%llu bytes=%llu",
                     draws, names[r], (unsigned long long)t.n, (unsigned long long)t.bytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
            total.n += t.n;
            total.bytes += t.bytes;
            if (r == LDC_PROVED) { proved.n += t.n; proved.bytes += t.bytes; }
        }
        for (unsigned r = 1; r < LDC_DETAIL_COUNT; r++) {
            const struct load_dc_tally t = load_dc_window.detail[d][r];
            if (!t.n) continue;
            snprintf(line, sizeof line, "vk-load-dc-area draws=%s detail=%s count=%llu bytes=%llu",
                     draws, details[r], (unsigned long long)t.n, (unsigned long long)t.bytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        }
        const struct load_dc_tally disjoint = load_dc_window.disjoint[d];
        snprintf(line, sizeof line, "vk-load-dc-area draws=%s whole=%llu/%llu bucketed=%llu/%llu alias_disjoint=%llu/%llu",
                 draws, (unsigned long long)whole.n, (unsigned long long)whole.bytes,
                 (unsigned long long)total.n, (unsigned long long)total.bytes,
                 (unsigned long long)disjoint.n, (unsigned long long)disjoint.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
        load_dc_report_position(d, draws, names);
    }
    if (any_whole) {
        snprintf(line, sizeof line, "vk-load-dc area_proved count=%llu bytes=%llu",
                 (unsigned long long)proved.n, (unsigned long long)proved.bytes);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    }
    load_dc_report_requested(names);
    load_dc_report_versions(LDC_PROOF_ACTUAL, "actual");
    load_dc_report_versions(LDC_PROOF_REQUESTED, "requested");
    load_dc_report_fs(LDC_PROOF_ACTUAL, "actual");
    load_dc_report_fs(LDC_PROOF_REQUESTED, "requested");
    snprintf(line, sizeof line,
             "vk-load-dc physical=%llu/%llu bucketed=%llu/%llu unknown_formats=%llu",
             (unsigned long long)load_dc_window.physical.n, (unsigned long long)load_dc_window.physical.bytes,
             (unsigned long long)n, (unsigned long long)bytes, (unsigned long long)load_dc_window.unknown);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "pass", line);
    memset(&load_dc_window, 0, sizeof load_dc_window);
}

static enum load_dc_reason load_dc_origin(enum pass_io_reason reason) {
    switch (reason) {
    case PASS_IO_DRAW: return LDC_EMPTY;
    case PASS_IO_XFER: return LDC_REOPEN_XFER;
    case PASS_IO_AREA_REOPEN: return LDC_REOPEN_AREA;
    case PASS_IO_LAYOUT_REOPEN: return LDC_REOPEN_LAYOUT;
    case PASS_IO_FEEDBACK_COPY:
    case PASS_IO_FEEDBACK_READ: return LDC_REOPEN_FEEDBACK;
    default: return LDC_NON_DRAW;
    }
}

static void load_dc_other(struct nvn_gpu_cmd_s *c) {
    if (c->load_dc.draws) return;
    for (unsigned slots = c->load_dc.slots; slots; slots &= slots - 1) {
        unsigned i = (unsigned)__builtin_ctz(slots);
        if (c->load_dc.reason[i] == LDC_EMPTY) c->load_dc.reason[i] = LDC_NON_DRAW;
    }
}

static void load_dc_unknown_draw(struct nvn_gpu_cmd_s *c) {
    if (c->load_dc.draws) {
        c->load_dc.draws = 2;
        return;
    }
    c->load_dc.draws = 1;
    for (unsigned slots = c->load_dc.slots; slots; slots &= slots - 1) {
        unsigned i = (unsigned)__builtin_ctz(slots);
        if (c->load_dc.reason[i] == LDC_EMPTY) c->load_dc.reason[i] = LDC_POSITION;
    }
}

static enum load_dc_reason load_dc_shape(const struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p) {
    const VkRect2D area = c->load_dc.area;
    // 先分层与采样，再分缩区。缩区候选只复核单层单采样遍。
    if (c->pass_layers != 1) return LDC_SHAPE_LAYERS;
    if (c->pass_samples != 1 || p->actual_samples != 1) return LDC_SHAPE_SAMPLES;
    if (area.offset.x || area.offset.y || area.extent.width != c->pass_w || area.extent.height != c->pass_h)
        return LDC_SHAPE_WHOLE;
    return LDC_PROVED;   // 形状通过；首笔覆盖和附件写入仍要独立证明
}

// 首笔必须覆盖实际 renderArea。向外对齐出的边缘也属于 loadOp 的作用范围。
static int load_dc_scissor_covers(VkRect2D area, VkRect2D sc) {
    return area.extent.width && area.extent.height && sc.offset.x <= area.offset.x && sc.offset.y <= area.offset.y &&
        (int64_t)sc.offset.x + sc.extent.width >= (int64_t)area.offset.x + area.extent.width &&
        (int64_t)sc.offset.y + sc.extent.height >= (int64_t)area.offset.y + area.extent.height;
}

static int load_dc_viewport_covers(VkRect2D area, VkViewport vp) {
    if (!isfinite(vp.x) || !isfinite(vp.y) || !isfinite(vp.width) || !isfinite(vp.height) || vp.width <= 0.0f)
        return 0;
    const double other_y = (double)vp.y + vp.height;
    const double top = vp.height < 0.0f ? other_y : vp.y;
    const double bottom = vp.height < 0.0f ? vp.y : other_y;
    return vp.x <= area.offset.x && (double)vp.x + vp.width >= (int64_t)area.offset.x + area.extent.width &&
        top <= area.offset.y && bottom >= (int64_t)area.offset.y + area.extent.height;
}

static enum load_dc_reason load_dc_fragment_tests(const nvn_gpu_pipe_desc *k) {
    if ((k->dfmt && (k->ds.dt || k->depth_bounds_enable)) || (k->sfmt && k->ds.st) || k->ms.a2c || k->disabled_samples)
        return LDC_TESTS;
    return LDC_PROVED;
}

static enum load_dc_reason load_dc_raster_tests(const struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p,
        VkRect2D sc, VkViewport vp, int draw_mode, int partial, uint8_t *detail) {
    const nvn_gpu_pipe_desc *k = &p->key;
    if (draw_mode || k->rast_discard || k->poly.mode != NVN_POLYGON_MODE_FILL || k->poly.cull != NVN_FACE_NONE) {
        *detail = LDC_RASTER_OTHER;
        return LDC_RASTER_AREA;
    }
    if (partial) {
        if (!load_dc_scissor_covers(c->load_dc.area, sc)) {
            *detail = load_dc_scissor_covers(c->load_dc.requested_area, sc) ? LDC_RASTER_PADDING : LDC_RASTER_OTHER;
            return LDC_RASTER_AREA;
        }
        if (!load_dc_viewport_covers(c->load_dc.area, vp)) {
            *detail = LDC_RASTER_OTHER;
            return LDC_RASTER_AREA;
        }
    } else if (sc.offset.x || sc.offset.y || sc.extent.width != c->pass_w || sc.extent.height != c->pass_h ||
               vp.x != 0.0f || vp.width != (float)c->pass_w ||
               !((vp.y == 0.0f && vp.height == (float)c->pass_h) ||
                 (vp.y == (float)c->pass_h && vp.height == -(float)c->pass_h))) return LDC_RASTER_AREA;
    return load_dc_fragment_tests(k);
}

static enum load_dc_reason load_dc_draw_reason(const struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p,
        const nvn_gpu_draw_args *a, VkRect2D sc, VkViewport vp, int draw_mode, int partial, uint8_t *detail) {
    const nvn_gpu_pipe_desc *k = &p->key;
    const struct load_dc_shader *vs = k->st[NVN_GPU_SH_VS].sh ? &k->st[NVN_GPU_SH_VS].sh->load_dc : NULL;
    if (a->ind || a->cnt || a->ibuf || a->first || a->count != 3 || a->instances > 1 || a->base_instance ||
        a->prim != NVN_DRAW_PRIMITIVE_TRIANGLES) {
        *detail = !a->ind && !a->cnt && !a->ibuf && a->count == 4 &&
            (a->prim == NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP || a->prim == NVN_DRAW_PRIMITIVE_TRIANGLE_FAN) ?
            LDC_POSITION_QUAD : LDC_POSITION_OTHER;
        return LDC_POSITION;
    }
    if (!vs || !vs->triangle || k->st[NVN_GPU_SH_GS].sh || k->st[NVN_GPU_SH_TES].sh ||
        k->st[NVN_GPU_SH_TCS].sh || k->st[NVN_GPU_SH_VS].nspec || k->vp_swizzle) {
        *detail = LDC_POSITION_VS;
        return LDC_POSITION;
    }
    return load_dc_raster_tests(c, p, sc, vp, draw_mode, partial, detail);
}

static int load_dc_dense_tex(const struct nvn_gpu_tex_s *t) {
    return t && t->image && t->memory && t->mem_size && !t->sparse_address_bytes && !t->nwrite_regions &&
        !(t->create_flags & (VK_IMAGE_CREATE_ALIAS_BIT | VK_IMAGE_CREATE_SPARSE_BINDING_BIT));
}

static enum load_dc_disjoint_reason load_dc_memory_check(const struct nvn_gpu_cmd_s *c, VkImage image, VkDeviceMemory memory) {
    if (!memory) return LDD_RESOURCE;
    for (uint32_t i = 0; i < c->pass_natt; i++) {
        const struct nvn_gpu_tex_s *t = c->pass_tex[i];
        if (image == t->image) return LDD_SAME_IMAGE;
        if (memory == t->memory) return LDD_SAME_MEMORY;
    }
    return LDD_OK;
}

static enum load_dc_disjoint_reason load_dc_binding_check(const struct nvn_gpu_cmd_s *c, const nvn_gpu_binding *b) {
    if (b->cls == NVN_GPU_RES_SAMP) return b->u.samp ? LDD_OK : LDD_BINDING;
    if (b->cls == NVN_GPU_RES_UBO) {
        const struct nvn_gpu_buf_s *buf = b->u.b.buf;
        if (!buf || !buf->buffer || !buf->allocation_bytes || b->u.b.off > buf->bytes ||
            !b->u.b.len || b->u.b.len > buf->bytes - b->u.b.off) return LDD_BINDING;
        return load_dc_memory_check(c, VK_NULL_HANDLE, buf->memory);
    }
    if (b->cls != NVN_GPU_RES_TEX && b->cls != NVN_GPU_RES_TEX_SAMP) return LDD_BINDING_CLASS;
    if (b->cls == NVN_GPU_RES_TEX_SAMP && !b->u.ts.samp) return LDD_BINDING;
    const struct nvn_gpu_tex_s *t = bind_tex_of(b);
    return load_dc_dense_tex(t) ? load_dc_memory_check(c, t->image, t->memory) : LDD_RESOURCE;
}

// 只读反事实：布局证书与已经发出的显式绑定都必须完整。整池和数组留待独立证明。
static enum load_dc_disjoint_reason load_dc_disjoint_check(const struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p) {
    if (!c->pass_natt || c->pool_active || c->load_dc.aliases || c->feedback ||
        c->feedback_read_mask || c->feedback_loop_mask || c->feedback_loop_sampled || c->pass_desc.fb_fetch)
        return LDD_PASS;
    for (uint32_t i = 0; i < c->pass_natt; i++) {
        const struct nvn_gpu_tex_s *t = c->pass_tex[i];
        if (!load_dc_dense_tex(t)) return LDD_RESOURCE;
        for (uint32_t j = 0; j < i; j++) {
            if (t->image == c->pass_tex[j]->image) return LDD_SAME_IMAGE;
            if (t->memory == c->pass_tex[j]->memory) return LDD_SAME_MEMORY;
        }
    }
    for (unsigned st = NVN_GPU_SH_VS; st <= NVN_GPU_SH_FS; st++) {
        if (!p->stage_nent[st]) continue;
        const struct nvn_gpu_shader_s *shader = p->key.st[st].sh;
        if (!shader) return LDD_NO_SCAN;
        if (!shader->load_dc.readonly_layout) {
            switch (shader->load_dc.layout_check) {
            case LDC_LAYOUT_CHECKED: return LDD_LAYOUT;
            case LDC_LAYOUT_UNSUPPORTED: return LDD_UNSUPPORTED;
            case LDC_LAYOUT_DISCARD: return LDD_DISCARD;
            case LDC_LAYOUT_NO_COVERAGE: return st == NVN_GPU_SH_VS ? LDD_VS_SHAPE : LDD_FS_WRITE;
            default: return LDD_NO_SCAN;
            }
        }
        for (uint32_t i = 0; i < p->stage_nent[st]; i++) {
            const nvn_gpu_layout_ent *e = &p->stage_ents[st][i];
            const nvn_gpu_binding *bound = NULL;
            for (uint32_t j = 0; j < c->nbinds[st]; j++) {
                const nvn_gpu_binding *b = &c->binds[st][j].b;
                if (b->ent != i) continue;
                if (bound || b->elem || b->cls != e->cls) return LDD_BINDING;
                bound = b;
            }
            if (!bound) return LDD_BINDING;
            enum load_dc_disjoint_reason reason = load_dc_binding_check(c, bound);
            if (reason != LDD_OK) return reason;
        }
    }
    return LDD_OK;
}

// 顶点落在裁剪体内。只证明可精确落在整数 framebuffer 边界的范围，像素中心离外边至少半个像素。
static int load_dc_quad_span(float origin, float size, float lo, float hi, int32_t start, uint32_t extent) {
    if (!isfinite(origin) || !isfinite(size) || !extent || size == 0.0f) return 0;
    const double scale = (double)size * 0.5, translate = (double)origin + scale;
    const double offset_a = lo * scale, offset_b = hi * scale;
    const double a = translate + offset_a, b = translate + offset_b;
    uint32_t exact;
    if (!ldc_float_exact(&exact, scale) || !ldc_float_exact(&exact, translate) ||
        !ldc_float_exact(&exact, offset_a) || !ldc_float_exact(&exact, offset_b) ||
        !ldc_float_exact(&exact, a) || !ldc_float_exact(&exact, b) ||
        a != floor(a) || b != floor(b)) return 0;
    return fmin(a, b) <= start && fmax(a, b) >= (int64_t)start + extent;
}

struct load_dc_vertex_binding {
    nvn_gpu_buf buf;
    uint64_t off, end;
    uint32_t stride, element_bytes;
    VkFormat format;
};

static int load_dc_vertex_binding(const struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p,
                                  unsigned location, struct load_dc_vertex_binding *out) {
    const va_st a = p->key.attr[location];
    nvn_fmt_info info;
    if (a.stream >= 16 || !a.fmt || !nvn_fmt_info_of(nvn_vattr_fmt_canon(a.fmt), &info) || !info.bytes) return 0;
    const vs_st stream = p->key.stream[a.stream];
    const nvn_gpu_buf b = c->vbuf[a.stream].buf;
    const uint32_t stride = stream.divisor ? 0 : stream.stride; // first=baseInstance=0, one instance
    const VkFormat fmt = vk_vertex_format(a.fmt);
    if (!b || !b->buffer || !b->memory || !b->allocation_bytes || fmt == VK_FORMAT_UNDEFINED ||
        !(c->es.vb_ok >> a.stream & 1u) || c->es.vb[a.stream] != b->buffer ||
        c->es.vboff[a.stream] != c->vbuf[a.stream].off) return 0;
    if ((p->dynamic_mask & PIPE_VERTEX_STRIDE) &&
        (!(c->es.stride_ok >> a.stream & 1u) || c->es.stride[a.stream] != stream.stride)) return 0;
    if (p->dynamic_mask & PIPE_VERTEX_INPUT) {
        if (!c->es.input_ok) return 0;
        unsigned i = 0;
        for (; i < c->es.vi_na && c->es.vi_a[i].location != location; i++) {}
        if (i == c->es.vi_na || c->es.vi_a[i].binding != a.stream ||
            c->es.vi_a[i].format != fmt || c->es.vi_a[i].offset != a.offset) return 0;
        i = 0;
        for (; i < c->es.vi_nb && c->es.vi_b[i].binding != a.stream; i++) {}
        if (i == c->es.vi_nb || c->es.vi_b[i].stride != stream.stride ||
            c->es.vi_b[i].inputRate != (stream.divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX) ||
            c->es.vi_b[i].divisor != (stream.divisor ? stream.divisor : 1u)) return 0;
    }
    const uint64_t bound = c->vbuf[a.stream].diag_bytes, base = c->vbuf[a.stream].off;
    const uint64_t end = (uint64_t)a.offset + 3ull * stride + info.bytes;
    if (base > b->bytes || end > bound || end > b->bytes - base) return 0;
    *out = (struct load_dc_vertex_binding){b, base + a.offset, base + end, stride, info.bytes, fmt};
    return 1;
}

static unsigned load_dc_vertex_float_components(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R32_SFLOAT: return 1;
    case VK_FORMAT_R32G32_SFLOAT: return 2;
    case VK_FORMAT_R32G32B32_SFLOAT: return 3;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 4;
    default: return 0;
    }
}

static enum load_dc_vb_reason load_dc_vertex_positions(struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p,
                                                       struct load_dc_quad *quad) {
    struct load_dc_value vertices[4] = {0};
    uint16_t positions = 0;
    for (unsigned i = 0; i < 4; i++) for (unsigned lane = 0; lane < 4; lane++) {
        vertices[i].lane[lane] = quad->position[i][lane];
        const unsigned ref = quad->ref[i][lane];
        if (ref) positions |= (uint16_t)(1u << ((ref - 1) / 4));
    }
    enum load_dc_vb_reason reason = LDC_VB_GEOMETRY;
    struct load_dc_pass *d = &c->load_dc;
    pthread_mutex_lock(&load_dc_vb_mu);
    for (unsigned mask = positions; mask; mask &= mask - 1) {
        const unsigned location = (unsigned)__builtin_ctz(mask);
        struct load_dc_vertex_binding b;
        if (!load_dc_vertex_binding(c, p, location, &b)) { reason = LDC_VB_BINDING; break; }
        const unsigned components = load_dc_vertex_float_components(b.format);
        if (!components || components * sizeof(uint32_t) != b.element_bytes) { reason = LDC_VB_FORMAT; break; }
        struct load_dc_vb_guard guard = {.buf = b.buf, .off = b.off, .end = b.end, .epoch = load_dc_vb_epoch};
        struct load_dc_vb_event producer = {0};
        const uint8_t *position_bytes = b.buf->mapped ? b.buf->mapped + b.off : NULL;
        enum load_dc_vb_version version = load_dc_vb_check(&guard, &producer);
        unsigned upload_order = 0;
        if (version == LDC_VBV_PENDING && g.load_dc_extended_proof &&
            !((b.off | b.stride | b.element_bytes) & 3u))
            version = load_dc_vb_upload_read(c, &guard, &producer, &position_bytes, &upload_order);
        if (version != LDC_VBV_OK) {
            load_dc_note_version(c, d, LDC_VB_DRAW, version, &guard, producer);
            reason = LDC_VB_VERSION;
            break;
        }
        d->vb[d->vb_count++] = guard;
        if (upload_order) d->vb_upload_orders |= 1u << (upload_order - 1);
        for (unsigned i = 0; i < 4; i++) {
            uint32_t bits[4] = {0, 0, 0, 0x3f800000u};
            memcpy(bits, position_bytes + (uint64_t)i * b.stride, b.element_bytes);
            for (unsigned lane = 0; lane < 4; lane++) {
                const unsigned ref = quad->ref[i][lane];
                if (ref && (ref - 1) / 4 == location) vertices[i].lane[lane] = bits[(ref - 1) % 4];
            }
        }
    }
    pthread_mutex_unlock(&load_dc_vb_mu);
    if (reason == LDC_VB_GEOMETRY) {
        *quad = ldc_quad_geometry(*quad, vertices);
        if (quad->topology & d->quad_topology) reason = LDC_VB_COVERED;
    }
    if (reason != LDC_VB_COVERED) load_dc_vb_drop_pass(d);
    return reason;
}

static enum load_dc_alias_reason load_dc_vertex_disjoint(const struct nvn_gpu_cmd_s *c,
                                                          const struct nvn_gpu_pipe_s *p, unsigned locations) {
    for (; locations; locations &= locations - 1) {
        struct load_dc_vertex_binding b;
        if (!load_dc_vertex_binding(c, p, (unsigned)__builtin_ctz(locations), &b)) return LDC_QALIAS_VB_RANGE;
        // Buffer allocations are owned, bound at offset zero and never imported.
        // If an attachment names the same allocation, its exact image footprint is unproved.
        if (load_dc_memory_check(c, VK_NULL_HANDLE, b.buf->memory) != LDD_OK) return LDC_QALIAS_VB_ATTACHMENT;
    }
    return LDC_QALIAS_DISJOINT;
}

static enum load_dc_quad_raster_reason load_dc_quad_raster_first(const struct load_dc_pass *d,
        VkRect2D sc, VkViewport vp, int draw_mode, int discard, int fill, VkCullModeFlags reject_cull) {
    if (draw_mode) return LDC_QR_DRAW_MODE;
    if (discard) return LDC_QR_DISCARD;
    if (!fill) return LDC_QR_POLY;
    if (reject_cull) return LDC_QR_CULL;
    if (!load_dc_scissor_covers(d->area, sc))
        return load_dc_scissor_covers(d->requested_area, sc) ? LDC_QR_PADDING : LDC_QR_SCISSOR;
    return load_dc_viewport_covers(d->area, vp) ? LDC_QR_PASSED : LDC_QR_VIEWPORT;
}

static struct load_dc_raster_sample load_dc_quad_raster_state(const struct nvn_gpu_cmd_s *c,
        const struct nvn_gpu_pipe_s *p, const nvn_gpu_draw_args *a, VkRect2D sc, VkViewport vp, int draw_mode) {
    const nvn_gpu_pipe_desc *k = &p->key;
    struct load_dc_raster_sample s = {
        .sc = sc, .vp = vp, .draw_mode = (uint8_t)draw_mode, .discard = k->rast_discard,
        .polygon = pipe_polygon(k->poly), .cull = pipe_cull(k->poly), .front = pipe_front(k->poly, k->origin_ll),
        .eds1 = !!(p->dynamic_mask & PIPE_EDS1), .eds2 = !!(p->dynamic_mask & PIPE_EDS2)
    };
    memcpy(s.stage_key, k->st[NVN_GPU_SH_VS].sh->src_key, sizeof s.stage_key);
    VkPrimitiveTopology topology = vk_topology(k->prim);
    const uint32_t seen = c->es.ext_ok ? c->es.ext.mask : 0;
    const uint32_t eds1 = DQ_EDS_CULL | DQ_EDS_FRONT | DQ_EDS_TOPOLOGY;
    const int known1 = !s.eds1 || (seen & eds1) == eds1;
    const int known2 = !s.eds2 || (seen & DQ_EDS_DISCARD);
    if (s.eds1 && known1) {
        s.cull = c->es.ext.cull;
        s.front = c->es.ext.front;
        topology = c->es.ext.topology;
    }
    if (s.eds2 && known2) s.discard = c->es.ext.discard;
    s.known = known1 && known2 && topology == vk_topology(a->prim);
    return s;
}

// 四角已经映射到整数 framebuffer 边界。矩形的正缩放不改绕序，负 viewport 高度翻转一次。
static int load_dc_triangle_survives(const struct load_dc_raster_sample *s, int a, int b, int c) {
    const int ab_x = (b & 1) - (a & 1), ab_y = (b >> 1) - (a >> 1);
    const int ac_x = (c & 1) - (a & 1), ac_y = (c >> 1) - (a >> 1);
    const int cross = ab_x * ac_y - ab_y * ac_x;
    if (!cross) return 0;
    const int ccw = (cross < 0) != (s->vp.height < 0.0f);
    const int front = ccw == (s->front == VK_FRONT_FACE_COUNTER_CLOCKWISE);
    return !(s->cull & (front ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT));
}

static unsigned load_dc_quad_draw(struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p,
        const nvn_gpu_draw_args *a, VkRect2D sc, VkViewport vp, int draw_mode) {
    struct load_dc_pass *d = &c->load_dc;
    const nvn_gpu_pipe_desc *k = &p->key;
    const struct nvn_gpu_shader_s *vs = k->st[NVN_GPU_SH_VS].sh;
    d->quad_topology = a->prim == NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP ? LDC_QUAD_STRIP : LDC_QUAD_FAN;
    d->quad_source = vs ? vs->load_dc.quad.source : LDC_QUAD_UNKNOWN;
    if (d->quad_source == LDC_QUAD_UNKNOWN) {
        d->quad_sample.fault.storage = UINT16_MAX;
        if (vs) {
            d->quad_sample.fault = vs->load_dc.quad_fault;
            if (!d->quad_sample.fault.reason) d->quad_sample.fault.storage = UINT16_MAX;
            memcpy(d->quad_sample.stage_key, vs->src_key, sizeof d->quad_sample.stage_key);
            memcpy(d->quad_sample.module, vs->spirv_digest, sizeof d->quad_sample.module);
        }
    }
    d->quad_args = (a->first != 0) | ((a->base_instance != 0) << 1) | ((a->instances > 1) << 2);
    if (d->quad_args) return LDC_QUAD_PARAMS;
    if (!vs || k->st[NVN_GPU_SH_GS].sh || k->st[NVN_GPU_SH_TES].sh ||
        k->st[NVN_GPU_SH_TCS].sh || k->st[NVN_GPU_SH_VS].nspec || k->vp_swizzle) return LDC_POSITION;
    struct load_dc_quad quad = vs->load_dc.quad;
    if (quad.source == LDC_QUAD_STATIC) {
        d->vb_reason = LDC_VB_STATIC;
        if (!(quad.topology & d->quad_topology)) return LDC_POSITION;
    } else if (quad.source != LDC_QUAD_VB) {
        d->vb_reason = LDC_VB_SOURCE;
        return LDC_POSITION;
    } else if (!quad.vb_recipe) {
        d->vb_reason = LDC_VB_RECIPE;
        return LDC_POSITION;
    }
    VkRect2D area = d->area;
    const int fill = k->poly.mode == NVN_POLYGON_MODE_FILL;
    d->quad_raster_v6p = load_dc_quad_raster_first(d, sc, vp, draw_mode, k->rast_discard, fill, k->poly.cull);
    d->quad_raster = load_dc_quad_raster_state(c, p, a, sc, vp, draw_mode);
    const struct load_dc_raster_sample *s = &d->quad_raster;
    if (!s->known) {
        d->quad_raster_proof = LDC_QR_STATE_UNKNOWN;
        return LDC_RASTER_AREA;
    }
    const enum load_dc_quad_raster_reason raster = load_dc_quad_raster_first(d, sc, vp, draw_mode,
        s->discard, fill, s->cull == VK_CULL_MODE_FRONT_AND_BACK);
    if (raster == LDC_QR_PADDING && d->draws == 1) {
        d->quad_requested = 1;
        area = d->requested_area;
        // 矩形必须同时全覆盖且包住实际绘制。这里只收等于请求区的有效 scissor。
        if (area.offset.x < 0 || area.offset.y < 0 ||
            (uint64_t)area.offset.x + area.extent.width > c->pass_w ||
            (uint64_t)area.offset.y + area.extent.height > c->pass_h ||
            sc.offset.x != area.offset.x || sc.offset.y != area.offset.y ||
            sc.extent.width != area.extent.width || sc.extent.height != area.extent.height) return LDC_QUAD_CONTAINMENT;
        if (!load_dc_viewport_covers(area, vp)) return LDC_QUAD_VIEWPORT;
    } else if (raster != LDC_QR_PASSED) {
        d->quad_raster_proof = raster == LDC_QR_CULL ? LDC_QR_CULL_REJECT : raster;
        return raster == LDC_QR_PADDING ? LDC_QUAD_PADDING : LDC_RASTER_AREA;
    }
    if (quad.source == LDC_QUAD_VB) {
        d->vb_reason = load_dc_vertex_positions(c, p, &quad);
        if (d->vb_reason != LDC_VB_COVERED) {
            d->quad_raster_proof = LDC_QR_VB_UNPROVED;
            return LDC_POSITION;
        }
    }
    if (!load_dc_quad_span(vp.x, vp.width, quad.x0, quad.x1, area.offset.x, area.extent.width) ||
        !load_dc_quad_span(vp.y, vp.height, quad.y0, quad.y1, area.offset.y, area.extent.height)) {
        d->quad_raster_proof = LDC_QR_SPAN;
        if (quad.source == LDC_QUAD_VB) d->vb_reason = LDC_VB_RENDER_AREA;
        load_dc_vb_drop_pass(d);
        return LDC_RASTER_AREA;
    }
    d->quad_raster_proof = LDC_QR_PASSED;
    if (s->cull) {
        const uint8_t *v = quad.corners;
        const int second_survives = d->quad_topology == LDC_QUAD_STRIP ?
            load_dc_triangle_survives(s, v[1], v[3], v[2]) : load_dc_triangle_survives(s, v[0], v[2], v[3]);
        if (!load_dc_triangle_survives(s, v[0], v[1], v[2]) || !second_survives) {
            d->quad_raster_proof = LDC_QR_CULL_REJECT;
            return LDC_RASTER_AREA;
        }
        d->quad_raster_proof = LDC_QR_CULL_SURVIVES;
    }
    return load_dc_fragment_tests(k);
}

static enum load_dc_other_shape load_dc_other_shape(const nvn_gpu_draw_args *a) {
    if (a->ind || a->cnt) return LDC_OTHER_INDIRECT;
    if (a->ibuf && a->count == 4) return LDC_OTHER_INDEXED4;
    if (a->ibuf && a->count == 6) return LDC_OTHER_INDEXED6;
    if (!a->ibuf && a->count == 6) return LDC_OTHER_DIRECT6;
    return LDC_OTHER_TOPO_COUNT;
}

static unsigned load_dc_slot_reason(struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p,
                                    const struct load_dc_shader *fs, unsigned slot, unsigned common, int quad) {
    if (common != LDC_PROVED) return common;
    const nvn_gpu_pipe_desc *k = &p->key;
    if ((k->color.blend_en >> slot & 1u) || k->color.logic_op != NVN_LOGIC_OP_COPY) return LDC_BLEND;
    struct load_dc_pass *d = &c->load_dc;
    const unsigned required = load_dc_format_mask(d->format[slot]);
    const unsigned mask = (k->chmask.mask >> (4 * slot)) & 15u;
    const unsigned written = fs ? (fs->color_writes >> (4 * slot)) & 15u : 0;
    const int blend_guard = g.float_blend_nan_guard && k->color.blend_en;
    if (quad) d->fs_legacy[slot] = mask != 15u ? LDC_FS_V6Q_MASK : fs && fs->discard ? LDC_FS_V6Q_OTHER :
        !fs || !(fs->writes_rgba >> slot & 1u) || k->st[NVN_GPU_SH_FS].nspec || blend_guard ? LDC_FS_V6Q_FRAGMENT : LDC_FS_V6Q_PASS;
    const enum load_dc_fs_reason reason = !required ? LDC_FS_FORMAT :
        (mask & required) != required ? LDC_FS_MASK :
        !fs ? LDC_FS_NO_SHADER : fs->discard ? LDC_FS_DISCARD :
        k->st[NVN_GPU_SH_FS].nspec ? LDC_FS_SPECIALIZATION : blend_guard ? LDC_FS_BLEND_GUARD :
        fs->quad_fault.reason ? LDC_FS_CERTIFICATE :
        (written & required) != required ? LDC_FS_MISSING : LDC_FS_COMPLETE;
    if (quad) d->fs_reason[slot] = (uint8_t)reason;
    if (reason == LDC_FS_MASK) return LDC_WRITE_MASK;
    if (reason == LDC_FS_DISCARD) return LDC_DISCARD;
    if (reason != LDC_FS_COMPLETE) return LDC_FRAGMENT;
    // 未有精确绑定范围证据时不能用「暂未触发反馈回退」证明别名安全。
    if (fs->external || p->stage_nent[NVN_GPU_SH_FS] || p->stage_nent[NVN_GPU_SH_VS] ||
        (c->load_dc.aliases >> slot & 1u) || c->feedback || c->feedback_read_mask ||
        c->feedback_loop_mask || c->pass_desc.fb_fetch) return LDC_ALIAS;
    return LDC_PROVED;
}

static void load_dc_draw(struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *p, const nvn_gpu_draw_args *a,
                         VkRect2D sc, VkViewport vp, int draw_mode, int multiple_commands) {
    struct load_dc_pass *d = &c->load_dc;
    if (!d->slots) return;
    if (d->draws) {
        d->draws = 2;
        return;
    }
    d->draws = multiple_commands ? 2 : 1;
    const enum load_dc_reason shape = load_dc_shape(c, p);
    const int partial = shape == LDC_SHAPE_WHOLE;
    const enum load_dc_reason common = partial || shape == LDC_PROVED ?
        load_dc_draw_reason(c, p, a, sc, vp, draw_mode, partial, &d->area_detail) : shape;
    const nvn_gpu_pipe_desc *k = &p->key;
    const struct load_dc_shader *fs = k->st[NVN_GPU_SH_FS].sh ? &k->st[NVN_GPU_SH_FS].sh->load_dc : NULL;
    const int quad = partial && d->area_detail == LDC_POSITION_QUAD;
    const unsigned quad_common = quad ? load_dc_quad_draw(c, p, a, sc, vp, draw_mode) : LDC_POSITION;
    const struct nvn_gpu_shader_s *vs = k->st[NVN_GPU_SH_VS].sh;
    const unsigned vertex_locations = quad && vs ? vs->load_dc.quad.read_locations : 0;
    if (quad && quad_common == LDC_PROVED) {
        d->color_mask = k->chmask.mask;
        if (fs) {
            const struct nvn_gpu_shader_s *shader = k->st[NVN_GPU_SH_FS].sh;
            d->fs_writes = fs->color_writes;
            d->fragment_sample.fault = fs->quad_fault;
            memcpy(d->fragment_sample.stage_key, shader->src_key, sizeof d->fragment_sample.stage_key);
            memcpy(d->fragment_sample.module, shader->spirv_digest, sizeof d->fragment_sample.module);
        }
    }
    if (partial && d->area_detail == LDC_POSITION_OTHER) d->other_shape = load_dc_other_shape(a);
    int disjoint = -1;
    enum load_dc_alias_reason quad_alias = LDC_QALIAS_NOT_REACHED;
    for (unsigned slots = d->slots; slots; slots &= slots - 1) {
        const unsigned i = (unsigned)__builtin_ctz(slots);
        if (d->reason[i] != LDC_EMPTY) continue;
        unsigned r = load_dc_slot_reason(c, p, fs, i, common, 0);
        if (partial) {
            d->area_reason[i] = (uint8_t)r;
            if (r == LDC_ALIAS && fs->readonly_layout) {
                if (disjoint < 0) disjoint = (load_dc_disjoint_check(c, p) == LDD_OK);
                if (disjoint) d->area_disjoint |= (uint8_t)(1u << i);
            }
            if (quad) {
                unsigned qr = load_dc_slot_reason(c, p, fs, i, quad_common, 1);
                if (qr == LDC_PROVED && (vertex_locations || vs->load_dc.external)) qr = LDC_ALIAS;
                d->quad_reason[i] = (uint8_t)qr;
                if (qr == LDC_PROVED) {
                    d->quad_alias_reason[i] = LDC_QALIAS_STRICT;
                } else if (qr == LDC_ALIAS) {
                    if (quad_alias == LDC_QALIAS_NOT_REACHED) {
                        quad_alias = load_dc_vertex_disjoint(c, p, vertex_locations);
                        if (quad_alias == LDC_QALIAS_DISJOINT) {
                            if (disjoint < 0) disjoint = fs->readonly_layout && vs->load_dc.readonly_layout &&
                                (load_dc_disjoint_check(c, p) == LDD_OK);
                            if (!disjoint) quad_alias = LDC_QALIAS_DESCRIPTOR;
                        }
                    }
                    d->quad_alias_reason[i] = (uint8_t)quad_alias;
                    if (quad_alias == LDC_QALIAS_DISJOINT) d->quad_disjoint |= (uint8_t)(1u << i);
                }
            }
            r = LDC_SHAPE_WHOLE;
        }
        d->reason[i] = (uint8_t)r;
    }
}
