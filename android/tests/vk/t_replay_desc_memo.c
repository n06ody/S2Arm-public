// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main zero_attr_fixture_main
#define rp_view_by_id_decl fixture_view_by_id_decl
#define rp_samp_for_tex fixture_samp_for_tex
#include "t_replay_zero_attr.c"
#undef rp_samp_for_tex
#undef rp_view_by_id_decl
#undef main

extern void nvn_gpu_vk_test_desc_force_collision(void);
extern void nvn_gpu_vk_test_desc_counts(uint64_t out[3]);
extern void nvn_gpu_vk_test_diag_timing(int on, uint64_t draw_log_ns);
static nvn_gpu_view views[2];
static nvn_gpu_samp nearest;

nvn_gpu_view rp_view_by_id_decl(int id, uint8_t dtt, uint8_t cls, int elem, nvn_gpu_cmd cmd, tex_t *out) {
    REQUIRE(cmd == active && !elem && id >= 1 && id <= 2 && !dtt && !cls && !out);
    return views[id - 1];
}
nvn_gpu_samp rp_samp_for_tex(int sid, int tid) {
    REQUIRE(sid == 1 && tid >= 1 && tid <= 2);
    return nearest;
}
uint8_t rp_target_select_colors(const p_set_rt *rt, uint8_t wanted) {
    return rt->n && rt->color[0] ? wanted & 1 : 0;
}

static nvn_gpu_tex make_image(unsigned w, unsigned h, uint32_t usage, nvn_gpu_view *view) {
    const nvn_gpu_tex_desc desc = {
        .d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8, .width = w, .height = h, .depth = 1, .levels = 1},
        .usage = usage,
    };
    nvn_gpu_tex image = NULL;
    GPU(nvn_gpu_tex_create(&desc, &image, &err));
    GPU(nvn_gpu_view_create(image, NULL, view, &err));
    return image;
}

int main(int argc, char **argv) {
    const int collide = argc == 4 && !strcmp(argv[3], "collision");
    if (argc != 3 && !collide) return 2;
    dq = atoi(argv[2]);
    const char *dir = argv[1];
    struct s2a_vk_device dev;
    char why[256];
    if (s2a_vk_device_create(&dev, why, sizeof why)) { fprintf(stderr, "%s\n", why); return 2; }
    printf("device: %s (%s)\n", dev.properties.deviceName, dev.driver_name);
    nvn_gpu_open_desc open = {.host_device = &dev, .app_label = "real-replay-desc-memo"};
    GPU(nvn_gpu_open(&open, &err));
    nvn_gpu_vk_test_diag_timing(1, 0);
    if (collide) nvn_gpu_vk_test_desc_force_collision();
    const nvn_gpu_layout_ent ents[] = {
        {.cls = NVN_GPU_RES_UBO, .set = 0, .binding = 0, .count = 1, .src_kind = NVN_RB_CBUF, .src_reg2 = UINT16_MAX},
        {.cls = NVN_GPU_RES_TEX_SAMP, .set = 0, .binding = 1, .count = 1, .src_kind = NVN_RB_TEX, .src_reg2 = UINT16_MAX},
        {.cls = NVN_GPU_RES_UBO, .set = 1, .binding = 0, .count = 1, .src_kind = NVN_RB_CBUF, .src_reg = 1, .src_reg2 = UINT16_MAX},
    };
    const nvn_gpu_layout layout = {.ent = ents, .nent = sizeof ents / sizeof ents[0]};
    prog.sh[0] = shader(dir, "fullscreen.vert", NVN_GPU_SH_VS, NULL);
    prog.sh[1] = shader(dir, "replay_desc_memo.frag", NVN_GPU_SH_FS, &layout);
    memcpy(prog.ent[1], ents, sizeof ents);
    prog.nent[1] = layout.nent;
    prog.color_out_mask = 15;
    nvn_gpu_tex target_image = make_image(64, 64, NVN_GPU_TEX_RENDER, &target_view);
    nvn_gpu_tex tex[2];
    for (unsigned i = 0; i < 2; i++)
        tex[i] = make_image(1, 1, NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD, &views[i]);
    samp_par sp = {0};
    GPU(nvn_gpu_samp_create(&sp, &nearest, &err));
    nvn_gpu_buf rb = buffer(64 * 64 * 4, NULL);
    target_tex.d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8,
                                  .width = 64, .height = 64, .depth = 1, .levels = 1};
    target_tex.serial = 1;
    target.n = 1;
    target.color[0] = &target_tex;
    rp_state_reset();
    rp_draw_reset();
    nvn_unimpl_reset();
    rp_S.color.logic_op = NVN_LOGIC_OP_COPY;
    rp_S.chmask.mask = 15;
    rp_S.poly.mode = NVN_POLYGON_MODE_FILL;
    rp_R.has_sc = 1;
    const float cb[2][4] = {{0, 1, 0, 0}, {0, 0, 1, 0}};
    memcpy(guest, cb[0], sizeof cb[0]);
    memcpy(guest + 256, cb[1], sizeof cb[1]);
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    serial++;
    const uint8_t red[4] = {255, 0, 0, 255}, black[4] = {0, 0, 0, 255};
    nvn_gpu_tex_upload(active, tex[0], 0, 0, NULL, red, 4, 4);
    nvn_gpu_tex_upload(active, tex[1], 0, 0, NULL, black, 4, 4);
    pass(active, 1);
    const p_draw draw = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
    uint64_t base[3], count[3];
    nvn_gpu_vk_test_desc_counts(base);
    // Set 0 hits on A/B/A. Set 1 changes range on the third draw and must
    // still write its descriptor. The last draw changes only dynamic offsets.
    const int ids[] = {1, 2, 1, 1};
    const unsigned offsets[] = {0, 256, 256, 0};
    for (unsigned i = 0; i < 4; i++) {
        rp_R.sc = (p_scissor){.x = (int)i * 16, .w = 16, .h = 64};
        rp_S.ubo[1][0] = (p_bind_buf){.addr = (uintptr_t)(guest + offsets[i]), .size = 16};
        rp_S.ubo[1][1] = (p_bind_buf){.addr = (uintptr_t)(guest + offsets[i]), .size = i < 2 ? 16 : 32};
        rp_S.tex[1][0] = (1u << 20) | (uint32_t)ids[i];
        rp_args_dirty[1] = 1;
        rp_draw(active, &draw, NULL, &draw);
    }
    nvn_gpu_vk_test_desc_counts(count);
    for (unsigned i = 0; i < 3; i++) count[i] -= base[i];
    REQUIRE(emitted == 4 && nvn_unimpl_kinds() == 0);
    rp_pass_flush(active);
    // The recorded references keep both source views and their sampler alive.
    for (unsigned i = 0; i < 2; i++) {
        nvn_gpu_view_release(views[i]);
        nvn_gpu_tex_release(tex[i]);
    }
    nvn_gpu_samp_release(nearest);
    nvn_gpu_copy_tex_buf(active, target_image, 0, 0, NULL, rb, 0, 64 * 4, 64 * 64 * 4);
    GPU(nvn_gpu_cmd_commit(active, 1, done, NULL, &err));
    GPU(nvn_gpu_fence_wait(1, 5000000000ull, &err));
    const uint8_t expected[4][4] = {{255, 255, 0, 255}, {0, 0, 255, 255}, {255, 0, 255, 255}, {255, 255, 0, 255}};
    const uint8_t *pixels = nvn_gpu_buf_cpu(rb);
    unsigned wrong[4] = {0};
    for (unsigned y = 0; y < 64; y++) for (unsigned x = 0; x < 64; x++)
        wrong[x / 16] += memcmp(pixels + (y * 64 + x) * 4, expected[x / 16], 4) != 0;
    const unsigned want = 6;
    printf("desc memo dq=%d collision=%d built=%llu expected=%u written=%llu hits=%llu pixels-wrong=%u/%u/%u/%u\n",
           dq, collide, (unsigned long long)count[0], want, (unsigned long long)count[1], (unsigned long long)count[2],
           wrong[0], wrong[1], wrong[2], wrong[3]);
    rp_draw_reset();
    rp_buf_reset();
    nvn_gpu_shader_release(prog.sh[0]);
    nvn_gpu_shader_release(prog.sh[1]);
    nvn_gpu_view_release(target_view);
    nvn_gpu_tex_release(target_image);
    nvn_gpu_buf_release(rb, NULL, NULL);
    GPU(nvn_gpu_close(5000000000ull, &err));
    REQUIRE(!s2a_vk_device_destroy(&dev, 1));
    return count[0] != want || count[1] != 6 || count[2] != 1 || wrong[0] || wrong[1] || wrong[2] || wrong[3];
}
