// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include <stdio.h>
#include <stdlib.h>
#include "nvn_vk_cold_asset.h"

static uint8_t original[32] = {2}, identity[32] = {1};
static nvn_gpu_layout_ent entries[] = {
    {.set = 1, .binding = 5, .src_reg = 3, .cls = NVN_GPU_RES_SSBO, .src_kind = NVN_RB_SBUFP,
     .count = 1, .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_FS},
    {.set = 0, .binding = 4, .cls = NVN_GPU_RES_UBO, .src_kind = NVN_RB_DRV0,
     .count = 1, .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_FS},
};
static const nvn_gpu_layout layout = {.ent = entries, .nent = 2};
static unsigned checks, failures;

static void expect(int condition, const char *message) {
    checks++;
    if (!condition) { failures++; fprintf(stderr, "FAIL %s\n", message); }
}

static void word(uint8_t *data, uint32_t n) {
    for (unsigned i = 0; i < 4; i++) data[i] = (uint8_t)(n >> (8 * i));
}

static void seal(uint8_t *data, size_t header, size_t payload) {
    cold_asset_digest(data + header, payload, data + 80);
    s2a_sha256 hash;
    s2a_sha256_init(&hash);
    s2a_sha256_update(&hash, data, header - 32);
    s2a_sha256_update(&hash, data + header, payload);
    s2a_sha256_final(&hash, data + header - 32);
}

static void fixture(uint8_t *data, const char *magic, size_t header, const uint32_t *fields, size_t count) {
    memset(data, 0, header + 4);
    memcpy(data, magic, 8);
    word(data + 8, 4);
    memcpy(data + 16, identity, 32);
    memcpy(data + 48, original, 32);
    for (size_t i = 0; i < count; i++) word(data + 112 + i * 4, fields[i]);
    if (header == 264) { data[168] = 3; data[200] = 4; }
    word(data + header, 0x07230203u);
    seal(data, header, 4);
}

int main(void) {
    const uint32_t v1[] = {1, 5, 5, 8, 5, 0, 4, 16, 63, 0};
    const uint32_t v2[] = {1, 5, 3, 2, 4, 32, 20, 212, 0, 4, 0, 16, 63, 32};
    uint8_t old[188], data[268];
    struct nvk_cold_asset a;
    fixture(old, "S2ACOLD1", 184, v1, sizeof v1 / sizeof v1[0]);
    expect(nvk_cold_asset_parse(old, sizeof old, identity, original, &layout, &a) &&
           a.recipe.first_word == 5 && a.recipe.count == 5, "legacy S2ACOLD1 still loads");
    fixture(data, "S2ACOLD2", 264, v2, sizeof v2 / sizeof v2[0]);
    expect(nvk_cold_asset_parse(data, sizeof data, identity, original, &layout, &a) &&
           a.variant == data + 264 && a.variant_size == 4 && a.recipe.fragment_ent == 0 &&
           a.recipe.first_word == 21 && a.recipe.stride_words == 8 && a.recipe.count == 3 &&
           a.recipe.prefix_ent == 1 && a.recipe.prefix_byte == 16 && a.recipe.prefix_mask == 63,
           "compiled S2ACOLD2 resolves reflected slots and an inclusive nonzero range");

    expect(!nvk_cold_asset_parse(data, sizeof data, original, original, &layout, &a), "wrong identity");
    expect(!nvk_cold_asset_parse(data, sizeof data, identity, identity, &layout, &a), "wrong original digest");
    expect(!nvk_cold_asset_parse(data, sizeof data - 1, identity, original, &layout, &a), "truncated variant");
    for (size_t offset = 168; offset <= 264; offset += 32) {
        data[offset] ^= 1;
        expect(!nvk_cold_asset_parse(data, sizeof data, identity, original, &layout, &a), "changed digest or variant");
        data[offset] ^= 1;
    }
    static const struct { unsigned field; uint32_t value; const char *message; } bad[] = {
        {2, 4, "wrong storage slot"}, {3, 5, "inverted interval"}, {4, 65536, "record cap"},
        {5, 0, "zero stride"}, {5, 30, "unaligned stride"}, {5, 0xfffffffcu, "address overflow"},
        {6, 21, "unaligned field"}, {6, 32, "field outside record"}, {7, 208, "last word excluded"},
        {9, 5, "missing prefix binding"}, {10, 1, "wrong prefix slot"}, {11, 17, "unaligned prefix"},
        {11, 0xfffffffcu, "prefix outside DRV0"}, {12, 62, "noncontiguous mask"}, {13, 16, "narrow prefix"},
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        uint8_t *field = data + 112 + 4 * bad[i].field;
        word(field, bad[i].value);
        seal(data, 264, 4);
        expect(!nvk_cold_asset_parse(data, sizeof data, identity, original, &layout, &a), bad[i].message);
        word(field, v2[bad[i].field]);
    }
    seal(data, 264, 4);
    entries[0].count = 2;
    expect(!nvk_cold_asset_parse(data, sizeof data, identity, original, &layout, &a), "storage descriptor array");
    entries[0].count = 1;
    entries[1].count = 2;
    expect(!nvk_cold_asset_parse(data, sizeof data, identity, original, &layout, &a), "prefix descriptor array");
    entries[1].count = 1;
    entries[1].src_kind = NVN_RB_CBUF;
    expect(!nvk_cold_asset_parse(data, sizeof data, identity, original, &layout, &a), "guest UBO masquerading as DRV0");

    const uint32_t static_prefix[] = {1, 5, 3, 0, 0, 4, 20, 24, 0, 0, 0, 0, 0, 0};
    fixture(data, "S2ACOLD2", 264, static_prefix, sizeof static_prefix / sizeof static_prefix[0]);
    expect(nvk_cold_asset_parse(data, sizeof data, identity, original, &layout, &a) &&
           a.recipe.first_word == 5 && a.recipe.count == 1 && !a.recipe.prefix_mask,
           "single static word includes folded offset and no DRV0");
    printf("cold asset contract: %u/%u checks\n", checks - failures, checks);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
