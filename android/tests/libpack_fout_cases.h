// Minimal original fragment shader, two MRT outputs. Loc0 is scalar, loc1 is a
// vector. Exercise the public pack -> program -> decoded FS path, including the
// identity of refused/off modules. No device capabilities are inferred from this test.
#include "../../graphics/third_party/spirv_cross/spirv.h"
#include "../../graphics/third_party/spirv_cross/GLSL.std.450.h"
enum fout_case { FOUT_NORMAL, FOUT_RELAXED, FOUT_READ, FOUT_CALL, FOUT_HALF, FOUT_VEC3, FOUT_DYNAMIC,
                 FOUT_LARGE, FOUT_TOO_LARGE, FOUT_TOO_MANY_IDS, FOUT_EARLY, FOUT_BAD_EARLY,
                 FOUT_UNKNOWN_MODE, FOUT_NAME, FOUT_BAD_NAME, FOUT_EXT, FOUT_EXT_POINTER, FOUT_PACKED_UINT };

static size_t fout_fragment(uint32_t *spv, enum fout_case mode) {
    size_t at = 0;
    const uint32_t header[] = {SpvMagicNumber, 0x00010300, 0, mode == FOUT_TOO_MANY_IDS ? 16385 : 100, 0};
    const uint32_t vec_out = GLSLstd450NMin;
    wr(spv, header, sizeof header, &at);
#define INST(op, ...) do { const uint32_t args[] = {__VA_ARGS__}; \
    wr32(spv, ((1u + sizeof args / sizeof *args) << 16) | SpvOp##op, &at); \
    wr(spv, args, sizeof args, &at); } while (0)
    INST(Capability, SpvCapabilityShader);
    if (mode == FOUT_EXT || mode == FOUT_EXT_POINTER)
        INST(ExtInstImport, 70, 0x4c534c47, 0x6474732e, 0x3035342e, 0); // "GLSL.std.450"
    if (mode == FOUT_HALF) {
        INST(Capability, SpvCapabilityFloat16);
        INST(Capability, SpvCapabilityStorageInputOutput16);
    }
    INST(MemoryModel, SpvAddressingModelLogical, SpvMemoryModelGLSL450);
    INST(EntryPoint, SpvExecutionModelFragment, 30, 0x6e69616d, 0, 36, vec_out);
    INST(ExecutionMode, 30, SpvExecutionModeOriginUpperLeft);
    if (mode == FOUT_EARLY) INST(ExecutionMode, 30, SpvExecutionModeEarlyFragmentTests);
    if (mode == FOUT_BAD_EARLY) INST(ExecutionMode, 30, SpvExecutionModeEarlyFragmentTests, 0);
    if (mode == FOUT_UNKNOWN_MODE) INST(ExecutionMode, 30, UINT32_MAX);
    if (mode == FOUT_NAME) INST(Name, 30, 0x656d616e, 'O');  // "nameO": last word equals the vector output ID.
    if (mode == FOUT_BAD_NAME) INST(Name, 30, 0, 'O');  // Invalid trailing word after the string's end.
    INST(Decorate, 36, SpvDecorationLocation, 0);
    INST(Decorate, vec_out, SpvDecorationLocation, 1);
    if (mode == FOUT_RELAXED) INST(Decorate, vec_out, SpvDecorationRelaxedPrecision);
    INST(TypeVoid, 1);
    INST(TypeFunction, 2, 1);
    INST(TypeFloat, 3, 32);
    unsigned elem = 3, width = mode == FOUT_VEC3 ? 3 : 4;
    if (mode == FOUT_HALF) { INST(TypeFloat, 7, 16); elem = 7; }
    if (mode == FOUT_PACKED_UINT) { INST(TypeInt, 7, 32, 0); elem = 7; }
    INST(TypeVector, 4, elem, width);
    INST(TypePointer, 8, SpvStorageClassOutput, 3);
    INST(TypePointer, 9, SpvStorageClassOutput, 4);
    INST(Variable, 8, 36, SpvStorageClassOutput);
    INST(Variable, 9, vec_out, SpvStorageClassOutput);
    INST(Constant, 3, 10, 0x3e000000u);
    INST(Constant, elem, 11, elem == 7 ? 0x3800 : 0x3f000000);
    if (width == 3) { INST(ConstantComposite, 4, 12, 11, 11, 11); }
    else { INST(ConstantComposite, 4, 12, 11, 11, 11, 11); }
    if (mode == FOUT_CALL) INST(TypeFunction, 15, 1, 9);
    if (mode == FOUT_DYNAMIC) { INST(TypeInt, 16, 32, 0); INST(Constant, 16, 18, 1); }
    INST(Function, 1, 30, 0, 2);
    INST(Label, 31);
    INST(Store, 36, 10);
    if (mode == FOUT_EXT || mode == FOUT_EXT_POINTER) {
        // A numeric collision at the instruction number is harmless. The same
        // ID in an argument is a real pointer use and must be refused.
        INST(ExtInst, 4, 40, 70, GLSLstd450NMin, 12, mode == FOUT_EXT_POINTER ? vec_out : 12);
        INST(Store, vec_out, 40);
    } else {
        INST(Store, vec_out, 12);
    }
    if (mode == FOUT_READ) INST(Load, 4, 41, vec_out);
    // Vulkan 1.1 disallows Output pointer arguments. Deliberately invalid input:
    // the adapter must leave it untouched for the existing rejection path.
    if (mode == FOUT_CALL) INST(FunctionCall, 1, 42, 43, vec_out);
    if (mode == FOUT_DYNAMIC) {
        INST(CopyObject, 16, 44, 18);
        INST(AccessChain, 8, 45, vec_out, 44);
        INST(Store, 45, 10);
    }
    if (mode == FOUT_LARGE || mode == FOUT_TOO_LARGE) {
        size_t bytes = 128 * 1024 + (mode == FOUT_TOO_LARGE ? sizeof *spv : 0);
        while (at < bytes - 2 * sizeof *spv) wr32(spv, 1u << 16 | SpvOpNop, &at);
    }
    wr32(spv, 1u << 16 | SpvOpReturn, &at);
    wr32(spv, 1u << 16 | SpvOpFunctionEnd, &at);
    if (mode == FOUT_CALL) {
        INST(Function, 1, 43, 0, 15);
        INST(FunctionParameter, 9, 46);
        INST(Label, 47);
        wr32(spv, 1u << 16 | SpvOpReturn, &at);
        wr32(spv, 1u << 16 | SpvOpFunctionEnd, &at);
    }
#undef INST
    return at;
}

static void fragment_adapt_test(const char *root) {
    const uint8_t keys[6][8] = {
        {1,0x23,0x45,0x67,0x89,0xab,0xcd,0xef}, {0x10,0x32,0x54,0x76,0x98,0xba,0xdc,0xfe},
    };
    const char meta[] = "{\"stage\":\"ps\",\"dm_ctl\":\"1032547698badcfe\",\"bindings\":[]}";
    struct {
        const char *name;
        enum fout_case mode;
        struct s2a_libpack_color_outputs color;
        uint8_t want_uint, want_sint;
    } cases[] = {
        {"default off", FOUT_NORMAL, {255,2,0,0,0}, 0,0},
        {"MRT Float / Uint", FOUT_NORMAL, {255,2,0,0,1}, 2,0},
        {"MRT Sint / Float", FOUT_NORMAL, {255,0,1,0,1}, 0,1},
        {"MRT Uint / Sint", FOUT_NORMAL, {255,1,2,0,1}, 1,2},
        {"inactive attachment", FOUT_NORMAL, {15,2,0,0,1}, 0,0},
        {"unknown active RT", FOUT_NORMAL, {255,2,0,1,1}, 0,0},
        {"overlapping signedness", FOUT_NORMAL, {255,2,2,0,1}, 0,0},
        {"relaxed precision", FOUT_RELAXED, {255,2,0,0,1}, 0,0},
        {"read output", FOUT_READ, {255,2,0,0,1}, 0,0},
        {"output function argument", FOUT_CALL, {255,2,0,0,1}, 0,0},
        {"16-bit output", FOUT_HALF, {255,2,0,0,1}, 0,0},
        {"vec3 output", FOUT_VEC3, {255,2,0,0,1}, 0,0},
        {"dynamic component", FOUT_DYNAMIC, {255,2,0,0,1}, 0,0},
        {"128 KiB module adapts", FOUT_LARGE, {255,2,0,0,1}, 2,0},
        {"above 128 KiB declines adaptation", FOUT_TOO_LARGE, {255,2,0,0,1}, 0,0},
        {"ID bound above 16384 declines adaptation", FOUT_TOO_MANY_IDS, {255,2,0,0,1}, 0,0},
        {"EarlyFragmentTests adapts", FOUT_EARLY, {255,2,0,0,1}, 2,0},
        {"malformed EarlyFragmentTests declines adaptation", FOUT_BAD_EARLY, {255,2,0,0,1}, 0,0},
        {"unknown execution mode declines adaptation", FOUT_UNKNOWN_MODE, {255,2,0,0,1}, 0,0},
        {"OpName literal matching output ID adapts", FOUT_NAME, {255,2,0,0,1}, 2,0},
        {"OpName with a trailing word after NUL declines adaptation", FOUT_BAD_NAME, {255,2,0,0,1}, 0,0},
        {"OpExtInst instruction number matching output ID adapts", FOUT_EXT, {255,2,0,0,1}, 2,0},
        {"OpExtInst argument using output pointer declines adaptation", FOUT_EXT_POINTER, {255,2,0,0,1}, 0,0},
        {"exact packed Uint variant precedes adaptation", FOUT_PACKED_UINT, {255,2,0,0,1}, 2,0},
    };
    snprintf(g_dir, sizeof g_dir, "%s/fout-adapt", root);
    if (mkdir(g_dir, 0700)) { CHECK(0, "make fragment adapt fixture"); return; }
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        uint32_t spv[32769], packed[160];
        uint8_t variant[1024];
        size_t variant_bytes = 0, packed_bytes = 0;
        const int has_variant = cases[i].mode == FOUT_PACKED_UINT;
        if (has_variant) {
            const uint8_t masks[] = {2, 0, 0, 0};
            packed_bytes = fout_fragment(packed, FOUT_PACKED_UINT);
            wr(variant, "S2AVFO1\0", 8, &variant_bytes);
            wr32(variant, 1, &variant_bytes);
            wr(variant, masks, sizeof masks, &variant_bytes);
            wr32(variant, sizeof meta - 1, &variant_bytes);
            wr32(variant, packed_bytes, &variant_bytes);
            wr(variant, meta, sizeof meta - 1, &variant_bytes);
            wr(variant, packed, packed_bytes, &variant_bytes);
        }
        size_t sizes[] = {strlen(VS_JSON), sizeof libpack_vert_spv, sizeof meta - 1,
                          fout_fragment(spv, has_variant ? FOUT_NORMAL : cases[i].mode), variant_bytes};
        const uint8_t *data[] = {(const uint8_t *)VS_JSON, (const uint8_t *)libpack_vert_spv,
                                 (const uint8_t *)meta, (const uint8_t *)spv, variant};
        struct trec rec[] = {{.key=0x0123456789abcdef,.kind=1}, {.key=0x0123456789abcdef,.kind=52},
                             {.key=0x1032547698badcfe,.kind=1}, {.key=0x1032547698badcfe,.kind=52},
                             {.key=0x1032547698badcfe,.kind=125}};
        unsigned count = has_variant ? 5 : 4;
        for (unsigned k = 0; k < count; k++) rec[k].len = sizes[k];
        struct s2a_libpack *pack = NULL;
        if (mk_pack(rec, count, data, sizes, 1) || s2a_libpack_open(&pack, g_dir) != 1) {
            CHECK(0, cases[i].name);
            continue;
        }
        struct s2a_libpack_gfx gfx = {.color_outputs = &cases[i].color};
        uint8_t *json = NULL;
        size_t size = 0;
        char why[192] = "";
        struct fd_program parsed = {0};
        int rc = s2a_libpack_program_v1(pack, keys, 3, &gfx, 1, "h", "c", &json, &size, why, sizeof why);
        int decoded = rc == S2A_LIBPACK_HIT && !nvn_vk_program_parse_graphics(json, size, &parsed, why, sizeof why);
        CHECK(decoded, cases[i].name);
        if (decoded) {
            const uint8_t *actual = parsed.stage[1].spirv;
            size_t len = parsed.stage[1].spirv_bytes;
            struct s2a_frag_outputs outputs;
            CHECK(!s2a_libpack_spv_frag_interface(actual, len, &outputs) &&
                  outputs.uint_locations == cases[i].want_uint && outputs.sint_locations == cases[i].want_sint,
                  cases[i].name);
            if (!(cases[i].want_uint | cases[i].want_sint))
                CHECK(len == sizes[3] && !memcmp(spv, actual, len), cases[i].name);
            if (has_variant)
                CHECK(len == packed_bytes && !memcmp(packed, actual, len), cases[i].name);
            if (cases[i].mode == FOUT_EARLY) {
                const uint32_t *words = (const uint32_t *)actual;
                unsigned found = 0;
                for (size_t j = 5; j < len / sizeof *words;) {
                    unsigned wc = words[j] >> 16;
                    if (!wc || wc > len / sizeof *words - j) break;
                    found += words[j] == (3u << 16 | SpvOpExecutionMode) &&
                             words[j + 1] == 30 && words[j + 2] == SpvExecutionModeEarlyFragmentTests;
                    j += wc;
                }
                CHECK(found == 1, "adaptation preserves EarlyFragmentTests on the original entry point");
            }
            nvn_vk_program_free(&parsed);
        }
        free(json);
        s2a_libpack_close(pack);
    }
    char path[sizeof g_dir + 16];
    snprintf(path, sizeof path, "%s/lib.idx", g_dir); unlink(path);
    snprintf(path, sizeof path, "%s/lib.000.pak", g_dir); unlink(path);
    rmdir(g_dir);
    snprintf(g_dir, sizeof g_dir, "%s", root);
}
