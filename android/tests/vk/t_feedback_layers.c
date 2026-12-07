// SPDX-License-Identifier: Apache-2.0
// Exercise both production feedback decisions with attachment and sampled view metadata.
#include "../../native/nvn/backend_vulkan.c"

// 阶段级已绑定图 Bloom：bind_stage_img_mask 按阶段记，feedback_prepare 按阶段快拒。
// 正对照：VS 绑 A、FS 绑 B，附件是 A → VS 扫描、FS 跳过；负对照：同一阶段绑两张图，两张都得记进来。
static int test_stage_mask(void) {
    struct nvn_gpu_tex_s ta = {.aspect=VK_IMAGE_ASPECT_COLOR_BIT, .image=(VkImage)(uintptr_t)0x100};
    struct nvn_gpu_tex_s tb = {.aspect=VK_IMAGE_ASPECT_COLOR_BIT, .image=(VkImage)(uintptr_t)0x200};
    struct nvn_gpu_view_s va = {.tex=&ta, .aspect=ta.aspect, .levels=1, .layers=1};
    struct nvn_gpu_view_s vb = {.tex=&tb, .aspect=tb.aspect, .levels=1, .layers=1};
    nvn_gpu_binding ba = {.ent=0, .cls=NVN_GPU_RES_TEX, .u.view=&va};
    nvn_gpu_binding bb = {.ent=0, .cls=NVN_GPU_RES_TEX, .u.view=&vb};
    const uint64_t bita = nvn_vk_att_img_bit((uintptr_t)ta.image);
    const uint64_t bitb = nvn_vk_att_img_bit((uintptr_t)tb.image);
    const uint64_t ma = bind_stage_img_mask(&ba, 1), mb = bind_stage_img_mask(&bb, 1);
    if (ma != bita || mb != bitb) {
        fprintf(stderr, "FAIL stage bind mask: a=%#llx b=%#llx expect %#llx/%#llx\n",
                (unsigned long long)ma, (unsigned long long)mb,
                (unsigned long long)bita, (unsigned long long)bitb);
        return 1;
    }
    nvn_gpu_binding both[2] = {ba, bb};
    if (bind_stage_img_mask(both, 2) != (bita | bitb)) {
        fprintf(stderr, "FAIL stage bind mask multi: %#llx expect %#llx\n",
                (unsigned long long)bind_stage_img_mask(both, 2), (unsigned long long)(bita | bitb));
        return 1;
    }
    static struct nvn_gpu_cmd_s cmd;
    cmd.stage_img_mask[NVN_GPU_SH_VS] = ma;
    cmd.stage_img_mask[NVN_GPU_SH_FS] = mb;
    cmd.att_img_mask = bita;
    if (!feedback_stage_may_attach(&cmd, NVN_GPU_SH_VS) || feedback_stage_may_attach(&cmd, NVN_GPU_SH_FS)) {
        fprintf(stderr, "FAIL stage may-attach: vs=%d fs=%d\n",
                feedback_stage_may_attach(&cmd, NVN_GPU_SH_VS), feedback_stage_may_attach(&cmd, NVN_GPU_SH_FS));
        return 1;
    }
    printf("feedback stage bloom: mask hit/miss ok\n");
    return 0;
}

int main(void) {
    static const struct {
        const char *name;
        uint32_t pass_layers, attachment, sample, sample_count, mip;
        int volume, sample3d, overlap;
    } cases[] = {
        {"interior layer", 4,0,2,1,0, 0,0,1},
        {"past end",       4,0,4,1,0, 0,0,0},
        {"below start",    2,3,1,2,0, 0,0,0},
        {"spans start",    2,3,2,2,0, 0,0,1},
        {"one equal",      1,2,2,1,0, 0,0,1},
        {"one distinct",   1,2,3,1,0, 0,0,0},
        {"different mip",  4,0,2,1,1, 0,0,0},
        {"3D slice",       3,2,4,1,0, 1,0,1},
        {"3D past end",    3,2,5,1,0, 1,0,0},
        {"3D whole mip",   1,3,0,1,0, 1,1,1},
        {"3D other mip",   1,3,0,1,1, 1,1,0},
    };
    static struct nvn_gpu_cmd_s cmd;
    int errors = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct nvn_gpu_tex_s tex = {.aspect=VK_IMAGE_ASPECT_COLOR_BIT, .image=(VkImage)(uintptr_t)1,
            .target=cases[i].volume ? NVN_TEXTURE_TARGET_3D : NVN_TEXTURE_TARGET_2D_ARRAY, .depth=8};
        struct nvn_gpu_view_s att = {.tex=&tex, .base_layer=cases[i].volume ? 0 : cases[i].attachment,
            .att_layer=cases[i].attachment, .levels=1, .layers=cases[i].pass_layers};
        struct nvn_gpu_view_s view = {.tex=&tex, .aspect=tex.aspect, .base_layer=cases[i].sample,
            .layers=cases[i].sample_count, .base_level=cases[i].mip, .levels=1,
            .type=cases[i].sample3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D_ARRAY};
        cmd.pass_layers = cases[i].pass_layers;
        cmd.pass_desc.ncolor = 1;
        cmd.pass_desc.color[0].view = &att;
        cmd.att_img_mask = nvn_vk_att_img_bit((uintptr_t)tex.image);   // 非空附件必须在掩码里（无假阴性）
        cmd.feedback_read_on = 1;
        uint16_t read_mask = 0;
        int skipped = 0;
        int attached = feedback_attached(&cmd, &view);
        int ok = feedback_add(&cmd, &view, 0, 0, &read_mask, 0, &skipped);
        if (!ok || skipped || attached != cases[i].overlap || read_mask != cases[i].overlap) {
            fprintf(stderr, "FAIL %s: attached=%d read_mask=%u expected=%d\n", cases[i].name,
                    attached, read_mask, cases[i].overlap);
            errors++;
        }
    }
    {   // 空附件掩码：没有附件，任何绑定都不重叠；feedback_add 直接拒绝，不产生只读位 / 免拷
        static struct nvn_gpu_cmd_s empty;
        struct nvn_gpu_tex_s tex = {.aspect=VK_IMAGE_ASPECT_COLOR_BIT, .image=(VkImage)(uintptr_t)0x100};
        struct nvn_gpu_view_s view = {.tex=&tex};
        uint16_t read_mask = 0;
        int skipped = 0;
        int ok = feedback_add(&empty, &view, 0, 0, &read_mask, 0, &skipped);
        if (!ok || read_mask || skipped) {
            fprintf(stderr, "FAIL empty mask: ok=%d read_mask=%u skipped=%d\n", ok, read_mask, skipped);
            errors++;
        }
    }
    {   // 不同 image：掩码只含附件图，采样视图是另一张图 → 过滤器直接判不重叠（无假阴性）
        static struct nvn_gpu_cmd_s other;
        struct nvn_gpu_tex_s att_tex = {.image=(VkImage)(uintptr_t)1}, view_tex = {.image=(VkImage)(uintptr_t)0x200};
        struct nvn_gpu_view_s att = {.tex=&att_tex, .levels=1, .layers=1};
        struct nvn_gpu_view_s view = {.tex=&view_tex, .aspect=VK_IMAGE_ASPECT_COLOR_BIT, .levels=1, .layers=1};
        other.att_img_mask = nvn_vk_att_img_bit((uintptr_t)att_tex.image);
        other.pass_layers = 1;
        other.pass_desc.ncolor = 1;
        other.pass_desc.color[0].view = &att;
        uint16_t read_mask = 0;
        int skipped = 0;
        int attached = feedback_attached(&other, &view);
        int ok = feedback_add(&other, &view, 0, 0, &read_mask, 0, &skipped);
        if (!ok || attached || read_mask || skipped) {
            fprintf(stderr, "FAIL different image: ok=%d attached=%d read_mask=%u skipped=%d\n",
                    ok, attached, read_mask, skipped);
            errors++;
        }
    }
    errors += test_stage_mask();
    printf("feedback layer ranges: %zu cases, %d failures\n", sizeof cases / sizeof cases[0], errors);
    return errors != 0;
}

void nvn_plat_log(int level, const char *category, const char *message) {
    (void)level; (void)category; (void)message;
}
