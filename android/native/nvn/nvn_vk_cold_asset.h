// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "direct/sha256.h"
#include "nvn_backend.h"
#include "nvn_refl.h"

enum { COLD_ASSET_V1_HEADER = 184, COLD_ASSET_V2_HEADER = 264, COLD_ASSET_MAX = 16 * 1024 * 1024 };
struct nvk_cold_recipe {
    uint32_t fragment_ent, first_word, stride_words, count;
    uint32_t prefix_ent, prefix_byte, prefix_mask;
};
struct nvk_cold_asset {
    const uint8_t *variant, *variant_sha, *proof_sha;
    size_t variant_size;
    struct nvk_cold_recipe recipe;
};

static inline uint32_t cold_asset_u32(const uint8_t *s) {
    return (uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16 | (uint32_t)s[3] << 24;
}

static inline void cold_asset_digest(const void *buf, size_t bytes, uint8_t out[32]) {
    s2a_sha256 hash;
    s2a_sha256_init(&hash);
    s2a_sha256_update(&hash, buf, bytes);
    s2a_sha256_final(&hash, out);
}

static inline int cold_asset_binding(const nvn_gpu_layout *layout, uint32_t set, uint32_t binding,
                                     uint8_t cls, uint8_t kind, uint32_t *ent) {
    int found = 0;
    for (uint32_t i = 0; i < layout->nent; i++) {
        const nvn_gpu_layout_ent *item = &layout->ent[i];
        if (item->set != set || item->binding != binding) continue;
        if (found || item->cls != cls || item->src_kind != kind || item->count != 1 ||
            item->access != NVN_GPU_ACC_R) return 0;
        *ent = i;
        found = 1;
    }
    return found;
}

static inline int cold_asset_v1_recipe(const uint8_t *data, const nvn_gpu_layout *layout,
                                       struct nvk_cold_recipe *out) {
    const uint32_t first = cold_asset_u32(data + 120);
    const uint32_t stride = cold_asset_u32(data + 124);
    const uint32_t count = cold_asset_u32(data + 128);
    const uint32_t prefix_set = cold_asset_u32(data + 132);
    const uint32_t prefix_binding = cold_asset_u32(data + 136);
    const uint32_t prefix_byte = cold_asset_u32(data + 140);
    const uint32_t prefix_mask = cold_asset_u32(data + 144);
    if (!count || count > 65536 || !stride || first >= stride || cold_asset_u32(data + 148) ||
        (uint64_t)first + (uint64_t)(count - 1) * stride + prefix_mask / 4 >= UINT32_MAX) return 0;

    struct nvk_cold_recipe recipe = {.first_word = first, .stride_words = stride, .count = count};
    if (!cold_asset_binding(layout, cold_asset_u32(data + 112), cold_asset_u32(data + 116),
                            NVN_GPU_RES_SSBO, NVN_RB_SBUFP, &recipe.fragment_ent)) return 0;
    if (prefix_mask) {
        if (prefix_mask > 255 || (prefix_mask & (prefix_mask + 1)) || (prefix_byte & 3) ||
            !cold_asset_binding(layout, prefix_set, prefix_binding, NVN_GPU_RES_UBO,
                                NVN_RB_DRV0, &recipe.prefix_ent)) return 0;
        recipe.prefix_byte = prefix_byte;
        recipe.prefix_mask = prefix_mask;
    } else if (prefix_set || prefix_binding || prefix_byte) {
        return 0;
    }
    *out = recipe;
    return 1;
}

static inline int cold_asset_v2_slot(const nvn_gpu_layout *layout, const uint8_t *data,
                                    uint8_t cls, uint8_t kind, uint32_t *ent) {
    return cold_asset_binding(layout, cold_asset_u32(data), cold_asset_u32(data + 4), cls, kind, ent) &&
           layout->ent[*ent].src_reg == cold_asset_u32(data + 8) &&
           (layout->ent[*ent].stages & (1u << NVN_GPU_SH_FS));
}

static inline int cold_asset_v2_recipe(const uint8_t *data, const nvn_gpu_layout *layout,
                                       struct nvk_cold_recipe *out) {
    // 编译器给出 S2ACOLD2 的闭区间和字节域。用宽算术校验独占末端，再换算成现有归约的字域。
    const uint32_t min = cold_asset_u32(data + 124);
    const uint32_t max = cold_asset_u32(data + 128);
    const uint32_t stride = cold_asset_u32(data + 132);
    const uint32_t field = cold_asset_u32(data + 136);
    const uint32_t byte = cold_asset_u32(data + 156);
    const uint32_t mask = cold_asset_u32(data + 160);
    const uint32_t width = cold_asset_u32(data + 164);
    const uint64_t last = (uint64_t)max * stride + field + mask;
    const uint64_t end = (last & ~UINT64_C(3)) + 4;
    static const uint8_t zero[32] = {0};
    if (min > max || max >= 65536 || !stride || ((stride | field) & 3) ||
        (max && field >= stride) || mask > 255 || (mask & (mask + 1)) ||
        end != cold_asset_u32(data + 140) ||
        !memcmp(data + 168, zero, 32) || !memcmp(data + 200, zero, 32)) return 0;

    struct nvk_cold_recipe recipe = {
        .first_word = (uint32_t)(((uint64_t)min * stride + field) / 4),
        .stride_words = stride / 4, .count = max - min + 1,
    };
    if (!cold_asset_v2_slot(layout, data + 112, NVN_GPU_RES_SSBO, NVN_RB_SBUFP, &recipe.fragment_ent))
        return 0;
    if (width == 32) {
        // 图形回放给片元 DRV0 绑定 0xA00 字节，槽 0 的原始 u32 在此范围内。
        if ((byte & 3) || byte > 0xA00 - 4 || cold_asset_u32(data + 152) ||
            !cold_asset_v2_slot(layout, data + 144, NVN_GPU_RES_UBO, NVN_RB_DRV0, &recipe.prefix_ent)) return 0;
        recipe.prefix_byte = byte;
        recipe.prefix_mask = mask;
    } else if (memcmp(data + 144, zero, 24)) {
        return 0;
    }
    *out = recipe;
    return 1;
}

static inline int nvk_cold_asset_parse(const uint8_t *data, size_t size, const uint8_t identity[32],
                                      const uint8_t original_sha[32], const nvn_gpu_layout *layout,
                                      struct nvk_cold_asset *out) {
    *out = (struct nvk_cold_asset){0};
    if (!data || size < 8 || size > COLD_ASSET_MAX || !layout || !layout->ent) return 0;
    size_t header;
    if (!memcmp(data, "S2ACOLD1", 8)) header = COLD_ASSET_V1_HEADER;
    else if (!memcmp(data, "S2ACOLD2", 8)) header = COLD_ASSET_V2_HEADER;
    else return 0;
    if (size <= header || cold_asset_u32(data + 8) != size - header ||
        ((size - header) & 3) || cold_asset_u32(data + 12) ||
        memcmp(data + 16, identity, 32) || memcmp(data + 48, original_sha, 32)) return 0;

    uint8_t sha[32];
    cold_asset_digest(data + header, size - header, sha);
    if (memcmp(sha, data + 80, 32)) return 0;
    // 两版都把头、证明字段和完整变体绑定在同一条摘要下。
    s2a_sha256 hash;
    s2a_sha256_init(&hash);
    s2a_sha256_update(&hash, data, header - 32);
    s2a_sha256_update(&hash, data + header, size - header);
    s2a_sha256_final(&hash, sha);
    if (memcmp(sha, data + header - 32, 32)) return 0;
    if (!(header == COLD_ASSET_V1_HEADER ? cold_asset_v1_recipe(data, layout, &out->recipe)
                                        : cold_asset_v2_recipe(data, layout, &out->recipe))) return 0;
    out->variant = data + header;
    out->variant_size = size - header;
    out->variant_sha = data + 80;
    if (header == COLD_ASSET_V2_HEADER) out->proof_sha = data + 200;
    return 1;
}
