// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Use the same replay-pool fixture and real buffer resolver as the dispatch gate.
#define main dispatch_fixture_main
#define rp_sub_serial dispatch_fixture_serial
#define rp_sub_fence dispatch_fixture_fence
#define rp_fence_done dispatch_fixture_done
#define rp_xfer_cmd dispatch_fixture_xfer
#define nvn_plat_flag dispatch_fixture_flag
#define __wrap_vkGetDeviceProcAddr dispatch_fixture_get_proc
#include "t_replay_dispatch_barrier.c"
#undef main
#undef rp_sub_serial
#undef rp_sub_fence
#undef rp_fence_done
#undef rp_xfer_cmd
#undef nvn_plat_flag
#undef __wrap_vkGetDeviceProcAddr

#include <pthread.h>

static uint64_t serial = 1, submit_fence = 1;
static nvn_gpu_cmd pre;
static VkSemaphore hold_submit;
static VkFence held_fence;
static uint64_t hold_value = 1;
static unsigned pre_writes, main_writes;
static int land_override;
static int basic_robustness, hide_sized_bind, hide_sized_entry;
static int force_clear_order;
static int owner_override = -1;

int nvn_plat_flag(const char *name, int fallback) {
    if (land_override && !strcmp(name, "nvk_land_readback")) return 1;
    if (owner_override >= 0 && !strcmp(name, "nvk_buf_range_owner")) return owner_override;
    return dispatch_fixture_flag(name, fallback);
}

uint64_t rp_sub_serial(void) { return serial; }
uint64_t rp_sub_fence(void) { return submit_fence; }
int rp_fence_done(uint64_t fence) { return nvn_gpu_fence_done() >= fence; }
nvn_gpu_cmd rp_xfer_cmd(uint64_t *last) {
    if (*last == serial || !pre) {
        main_writes++;
        return active;
    }
    *last = serial;
    pre_writes++;
    return pre;
}

extern __typeof__(vkQueueSubmit) __real_vkQueueSubmit;
extern __typeof__(vkQueueSubmit) __wrap_vkQueueSubmit;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *submits, VkFence fence) {
    if (!hold_submit) return __real_vkQueueSubmit(q, n, submits, fence);
    if (n != 1 || submits->pNext || submits->waitSemaphoreCount || submits->signalSemaphoreCount)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkTimelineSemaphoreSubmitInfo timeline = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &hold_value,
    };
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = *submits;
    submit.pNext = &timeline;
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &hold_submit;
    submit.pWaitDstStageMask = &stage;
    const VkResult rc = __real_vkQueueSubmit(q, 1, &submit, fence);
    hold_submit = VK_NULL_HANDLE;
    held_fence = fence;
    return rc;
}

extern __typeof__(vkGetPhysicalDeviceFeatures2) __real_vkGetPhysicalDeviceFeatures2;
extern __typeof__(vkGetPhysicalDeviceFeatures2) __wrap_vkGetPhysicalDeviceFeatures2;
VKAPI_ATTR void VKAPI_CALL __wrap_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice d, VkPhysicalDeviceFeatures2 *features) {
    __real_vkGetPhysicalDeviceFeatures2(d, features);
    for (VkBaseOutStructure *p = features->pNext; p; p = p->pNext) {
        if (basic_robustness && p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT)
            ((VkPhysicalDeviceRobustness2FeaturesEXT *)p)->robustBufferAccess2 = VK_FALSE;
        if (hide_sized_bind && p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT)
            ((VkPhysicalDeviceExtendedDynamicStateFeaturesEXT *)p)->extendedDynamicState = VK_FALSE;
    }
}

extern __typeof__(vkGetDeviceProcAddr) __wrap_vkGetDeviceProcAddr;
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice dev, const char *name) {
    if (hide_sized_entry && name && !strcmp(name, "vkCmdBindVertexBuffers2EXT")) return NULL;
    return dispatch_fixture_get_proc(dev, name);
}

static void require_bytes(nvn_gpu_buf buf, unsigned n, uint8_t value) {
    const uint8_t *p = nvn_gpu_buf_cpu(buf);
    REQUIRE(p);
    for (unsigned i = 0; i < n; i++) REQUIRE(p[i] == value);
}

static void failed_done(void *user, const nvn_gpu_done *d) {
    *(int *)user = d->status == NVN_GPU_DONE_FAILED;
}

extern void nvn_gpu_vk_test_set_fault(int mode);
extern void nvn_gpu_vk_test_land_gate(VkResult (*gate)(uint64_t));

static nvn_gpu_shader load_shader(const char *path, nvn_gpu_stage stage, const nvn_gpu_layout *layout) {
    FILE *f = fopen(path, "rb");
    REQUIRE(f && !fseek(f, 0, SEEK_END));
    const long bytes = ftell(f);
    REQUIRE(bytes > 0);
    rewind(f);
    void *blob = malloc((size_t)bytes);
    REQUIRE(blob && fread(blob, 1, (size_t)bytes, f) == (size_t)bytes);
    fclose(f);
    const nvn_gpu_shader_src desc = {.kind = NVN_GPU_BLOB_SPIRV, .stage = stage, .entry = "main",
                                    .blob = blob, .bytes = (size_t)bytes, .layout = layout};
    nvn_gpu_shader shader = NULL;
    GPU(nvn_gpu_shader_load(&desc, &shader, &err));
    free(blob);
    return shader;
}

enum fetch_arm {
    FETCH_DIRECT, FETCH_INDEXED, FETCH_INSTANCE, FETCH_ZERO, FETCH_INDIRECT,
    FETCH_SIZED_INDIRECT, FETCH_SIZED_U32, FETCH_SIZED_FALLBACK,
};
extern void nvn_gpu_set_vbuf_range(nvn_gpu_cmd, uint32_t, nvn_gpu_buf, uint64_t, uint64_t) __attribute__((weak));

static void set_sized_stream(nvn_gpu_cmd c, nvn_gpu_buf b, uint64_t size) {
    if (nvn_gpu_set_vbuf_range) nvn_gpu_set_vbuf_range(c, 1, b, 0, size);
    else nvn_gpu_set_vbuf(c, 1, b, 0);
}
static void run_vertex_fetch(const struct s2a_vk_device *dev, const char *vert, const char *frag, enum fetch_arm arm) {
    const nvn_gpu_open_desc open = {.host_device = (void *)dev};
    GPU(nvn_gpu_open(&open, &err));
    const int sized = arm >= FETCH_SIZED_INDIRECT;
    const int u32 = arm == FETCH_SIZED_U32;
    const int indexed = arm == FETCH_INDEXED || u32;
    const int shifted = arm == FETCH_INSTANCE || arm == FETCH_ZERO || sized;
    const float vertices[8][4] = {
        [4] = {-1, -1, 0, 1}, [5] = {3, -1, 0, 1}, [6] = {-1, 3, 0, 1},
    };
    uint8_t contents[sizeof vertices];
    memcpy(contents, vertices, sizeof contents);
    if (indexed && !u32) {
        const uint16_t indices[] = {7, 8, 9};
        memcpy(contents + 112, indices, sizeof indices);
    }
    if (shifted) {
        float shifts[8][4] = {{0}};
        const unsigned first = sized ? 0 : arm == FETCH_ZERO ? 0 : 3;
        const unsigned last = sized ? 3 : arm == FETCH_ZERO ? 0 : 4;
        for (unsigned i = 0; i < 8; ++i) if (i < first || i > last) shifts[i][0] = 100.0f;
        memcpy(contents, shifts, sizeof shifts);
    }
    nvn_gpu_buf mirror, rb, positions = NULL, indirect = NULL, index = NULL;
    GPU(nvn_gpu_buf_create(sizeof contents, NVN_GPU_MEM_SHARED, contents, &mirror, &err));
    REQUIRE(nvn_gpu_buf_mirror_track(mirror, NULL, NULL));
    if (shifted) GPU(nvn_gpu_buf_create(sizeof vertices, NVN_GPU_MEM_SHARED, vertices, &positions, &err));
    if (u32) {
        const uint32_t indices[] = {4, 5, 6};
        GPU(nvn_gpu_buf_create(sizeof indices, NVN_GPU_MEM_SHARED, indices, &index, &err));
    }
    if (arm == FETCH_ZERO || arm == FETCH_INDIRECT || (sized && !u32)) {
        const VkDrawIndirectCommand cmd = {.vertexCount = 3, .instanceCount = 1, .firstVertex = 4};
        GPU(nvn_gpu_buf_create(sizeof cmd, NVN_GPU_MEM_SHARED, &cmd, &indirect, &err));
    }
    GPU(nvn_gpu_buf_create(64, NVN_GPU_MEM_SHARED, NULL, &rb, &err));
    const nvn_gpu_tex_desc image = {.d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8,
                                        .width = 4, .height = 4, .depth = 1, .levels = 1},
                                   .usage = NVN_GPU_TEX_RENDER};
    nvn_gpu_tex tex;
    nvn_gpu_view view;
    GPU(nvn_gpu_tex_create(&image, &tex, &err));
    GPU(nvn_gpu_view_create(tex, NULL, &view, &err));
    nvn_gpu_shader vs = load_shader(vert, NVN_GPU_SH_VS, NULL);
    nvn_gpu_shader fs = load_shader(frag, NVN_GPU_SH_FS, NULL);
    nvn_gpu_pipe_desc pipe_desc = {.cfmt = {NVN_FORMAT_RGBA8}, .samples = 1,
                                  .prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .origin_ll = 1};
    pipe_desc.st[NVN_GPU_SH_VS].sh = vs;
    pipe_desc.st[NVN_GPU_SH_FS].sh = fs;
    pipe_desc.attr[0].fmt = NVN_FORMAT_RGBA32F;
    pipe_desc.stream[0].stride = sizeof vertices[0];
    if (shifted) {
        if (arm == FETCH_INSTANCE) REQUIRE(dev->vertex_divisor_enabled);
        pipe_desc.attr[1].fmt = NVN_FORMAT_RGBA32F;
        pipe_desc.attr[1].stream = 1;
        pipe_desc.stream[1].stride = arm == FETCH_ZERO ? 0 : sizeof vertices[0];
        pipe_desc.stream[1].divisor = sized ? 0 : arm == FETCH_ZERO ? 1 : 2;
    }
    pipe_desc.chmask.mask = 0xf;
    pipe_desc.poly.mode = NVN_POLYGON_MODE_FILL;
    pipe_desc.color.logic_op = 3;
    nvn_gpu_pipe pipe;
    GPU(nvn_gpu_pipe_get(&pipe_desc, NVN_GPU_PIPE_SYNC, &pipe, &err));
    nvn_gpu_cmd c;
    GPU(nvn_gpu_cmd_begin(NULL, &c, &err));
    if (sized) set_sized_stream(c, mirror, 112);
    else nvn_gpu_set_vbuf(c, 1, mirror, 0);  // inactive in the direct and indexed arms
    const nvn_gpu_pass_desc pass = {.ncolor = 1, .w = 4, .h = 4, .layers = 1,
                                   .color = {{.view = view, .load = NVN_GPU_LOAD_CLEAR,
                                              .store = NVN_GPU_STORE_STORE}}};
    nvn_gpu_dyn dyn = {.origin_ll = 1, .nvp = 1, .has_sc = 1,
                       .vp = {{0, 0, 4, 4, 0, 1}}, .sc = {0, 0, 4, 4}};
    if (sized) dyn.sc[2] = 2;
    const nvn_gpu_draw_args draw = {
        .prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .first = indexed || indirect ? 0 : 4, .count = 3,
        .instances = arm == FETCH_INSTANCE ? 3 : 1, .base_instance = arm == FETCH_INSTANCE ? 3 : 0,
        .ibuf = u32 ? index : indexed ? mirror : NULL, .ioff = u32 ? 0 : 112, .itype = u32 ? 2 : 1,
        .base_vertex = u32 ? 0 : -3,
        .vertex_min = 4, .vertex_max = 6, .vertex_range_known = (uint8_t)(indexed && !u32),
        .ind = indirect,
    };
    nvn_gpu_pass_begin(c, &pass);
    nvn_gpu_set_pipe(c, pipe);
    nvn_gpu_set_dyn(c, &dyn);
    nvn_gpu_set_vbuf(c, 0, positions ? positions : mirror, 0);
    nvn_gpu_draw(c, &draw);
    if (sized) {
        // Draw into separate halves so replaying both records with the final
        // size also fails. Only the second draw must get zero shift for vertices 4..6.
        set_sized_stream(c, mirror, 64);
        dyn.sc[0] = 2;
        nvn_gpu_set_dyn(c, &dyn);
        nvn_gpu_draw(c, &draw);
    }
    nvn_gpu_pass_end(c);
    nvn_gpu_copy_tex_buf(c, tex, 0, 0, NULL, rb, 0, 16, 64);
    const uint8_t poison[16] = {0x53};
    const unsigned live = sized || arm == FETCH_ZERO ? 0 : arm == FETCH_INSTANCE ? 48 : 64;
    const unsigned gap = sized ? 112 : arm == FETCH_ZERO ? 16 : live - 16;
    uint64_t bytes = sizeof poison;
    const nvn_gpu_upload_route disjoint = nvn_gpu_buf_mirror_upload(mirror, gap, poison, &bytes, 0);
    REQUIRE(bytes == sizeof poison);
    const uint8_t outside = nvn_gpu_buf_cpu(mirror)[gap];
    bytes = sizeof poison;
    REQUIRE(nvn_gpu_buf_mirror_upload(mirror, live, poison, &bytes, 0) == NVN_GPU_UPLOAD_MAIN);
    REQUIRE(bytes == sizeof poison && !memcmp(nvn_gpu_buf_cpu(mirror) + live, contents + live, sizeof poison));
    if (indexed && !u32) {
        bytes = 2;
        REQUIRE(nvn_gpu_buf_mirror_upload(mirror, 116, poison, &bytes, 0) == NVN_GPU_UPLOAD_MAIN);
        REQUIRE(nvn_gpu_buf_cpu(mirror)[116] == contents[116]);
        bytes = 2;
        REQUIRE(nvn_gpu_buf_mirror_upload(mirror, 118, poison, &bytes, 0) == NVN_GPU_UPLOAD_DIRECT);
    }
    GPU(nvn_gpu_cmd_commit(c, 1, done, NULL, &err));
    GPU(nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &err));
    const uint8_t green[4] = {0, 255, 0, 255};
    const uint8_t *pixels = nvn_gpu_buf_cpu(rb);
    const uint8_t black[4] = {0};
    for (unsigned i = 0; i < 16; ++i) {
        const uint8_t *expected = hide_sized_bind || (sized && i % 4 < 2) ? black : green;
        REQUIRE(!memcmp(pixels + 4 * i, expected, sizeof green) &&
                "sized bind must rebind on size alone and fetch zero beyond the stream");
    }
    if (arm == FETCH_DIRECT) {
        // 预热配方的五位流号可以编码 16。合法上界仍应建成管线。
        pipe_desc.attr[0].stream = 15;
        pipe_desc.stream[15].stride = sizeof vertices[0];
        GPU(nvn_gpu_pipe_get(&pipe_desc, NVN_GPU_PIPE_SYNC, &pipe, &err));
        REQUIRE(pipe);
        pipe_desc.attr[0].stream = 16;
        REQUIRE(nvn_gpu_pipe_get(&pipe_desc, NVN_GPU_PIPE_SYNC, &pipe, &err).code == NVN_GPU_E_ARG &&
                !pipe && strstr(err.why, "顶点流 16 越界"));
        puts("RESULT: PASS（五位流号 16 返回 E_ARG，流 15 正常建管线）");
    }
    if (arm == FETCH_INDIRECT || hide_sized_bind) {
        REQUIRE(disjoint == NVN_GPU_UPLOAD_MAIN && outside == contents[gap] &&
                "unknown indirect vertex fetches must protect the backing");
    } else {
        REQUIRE(disjoint == NVN_GPU_UPLOAD_DIRECT && outside == 0x53 &&
                "draw must only protect active vertex fetches");
    }
    nvn_gpu_buf_release(mirror, NULL, NULL);
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_buf_release(positions, NULL, NULL);
    nvn_gpu_buf_release(indirect, NULL, NULL);
    nvn_gpu_buf_release(index, NULL, NULL);
    nvn_gpu_view_release(view);
    nvn_gpu_tex_release(tex);
    nvn_gpu_shader_release(vs);
    nvn_gpu_shader_release(fs);
    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    static const char *const names[] = {
        "直接顶点", "负 baseVertex 索引", "实例除数与非零 firstInstance", "间接零步长", "间接范围未知",
        "间接有限流", "U32 有限流", "无范围绑定能力退回整尾",
    };
    printf("RESULT: PASS（%s：实际 16 像素和消费区间上传路线均正确）\n", names[arm]);
}

static void run_descriptor_ranges(const struct s2a_vk_device *dev, const char *shader_path) {
    REQUIRE(dev->core_features.robustBufferAccess);
    const nvn_gpu_open_desc open = {.host_device = (void *)dev};
    GPU(nvn_gpu_open(&open, &err));
    // Test with the real device alignment. Keep the deliberately OOB word within the backing.
    const VkPhysicalDeviceLimits *limits = &dev->properties.limits;
    uint64_t stride = 4096;
    if (stride < limits->minUniformBufferOffsetAlignment) stride = limits->minUniformBufferOffsetAlignment;
    if (stride < limits->minStorageBufferOffsetAlignment) stride = limits->minStorageBufferOffsetAlignment;
    if (stride < limits->minTexelBufferOffsetAlignment) stride = limits->minTexelBufferOffsetAlignment;
    const uint64_t oob = stride + 1024;
    const uint32_t input = basic_robustness ? 18 : 17;
    const uint32_t texel = 23, poison = 0x53535353u;
    uint8_t *initial = calloc(3, (size_t)stride);
    REQUIRE(initial);
    memcpy(initial, &input, sizeof input);
    memcpy(initial + 2 * stride, &texel, sizeof texel);
    nvn_gpu_buf mirror;
    GPU(nvn_gpu_buf_create(3 * stride, NVN_GPU_MEM_SHARED, initial, &mirror, &err));
    free(initial);
    REQUIRE(nvn_gpu_buf_mirror_track(mirror, NULL, NULL));
    nvn_gpu_view view;
    GPU(nvn_gpu_view_create_buf(mirror, 2 * stride, sizeof texel, NVN_FORMAT_R32UI, &view, &err));

    const nvn_gpu_layout_ent entries[] = {
        {.cls = NVN_GPU_RES_UBO, .access = NVN_GPU_ACC_R, .binding = 0, .count = 1, .stages = 1u << NVN_GPU_SH_CS},
        {.cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_W, .binding = 1, .count = 1, .stages = 1u << NVN_GPU_SH_CS},
        {.cls = NVN_GPU_RES_TBUF, .access = NVN_GPU_ACC_R, .binding = 2, .count = 1, .stages = 1u << NVN_GPU_SH_CS},
    };
    const nvn_gpu_layout layout = {.ent = entries, .nent = 3};
    nvn_gpu_shader shader = load_shader(shader_path, NVN_GPU_SH_CS, &layout);
    const nvn_gpu_stage_desc stage = {.sh = shader};
    nvn_gpu_pipe pipe;
    GPU(nvn_gpu_cpipe_get(&stage, NVN_GPU_PIPE_SYNC, &pipe, &err));
    nvn_gpu_cmd c;
    GPU(nvn_gpu_cmd_begin(NULL, &c, &err));
    nvn_gpu_set_pipe(c, pipe);
    const nvn_gpu_binding binds[] = {
        {.ent = 0, .cls = NVN_GPU_RES_UBO, .u.b = {.buf = mirror, .len = 4}},
        {.ent = 1, .cls = NVN_GPU_RES_SSBO, .u.b = {.buf = mirror, .off = stride, .len = 4}},
        {.ent = 2, .cls = NVN_GPU_RES_TBUF, .u.view = view},
    };
    nvn_gpu_bind(c, NVN_GPU_SH_CS, binds, 3);
    nvn_gpu_dispatch(c, pipe, 1, 1, 1, NULL, 0);
    const uint64_t protected_offsets[] = {0, stride, 2 * stride};
    for (unsigned i = 0; i < 3; i++) {
        uint64_t bytes = sizeof poison;
        REQUIRE(nvn_gpu_buf_mirror_upload(mirror, protected_offsets[i], &poison, &bytes, 0) == NVN_GPU_UPLOAD_MAIN);
        REQUIRE(bytes == sizeof poison);
    }
    if (!basic_robustness) {
        VkPhysicalDeviceRobustness2PropertiesEXT bounds = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT,
        };
        VkPhysicalDeviceProperties2 properties = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &bounds,
        };
        vkGetPhysicalDeviceProperties2(dev->physical, &properties);
        const uint64_t aligns[] = {bounds.robustUniformBufferAccessSizeAlignment,
                                   bounds.robustStorageBufferAccessSizeAlignment};
        for (unsigned i = 0; i < 2; i++) {
            if (aligns[i] <= 4) continue;
            const uint64_t padding = protected_offsets[i] + 4;
            uint64_t one = 1;
            REQUIRE(nvn_gpu_buf_mirror_upload(mirror, padding, &poison, &one, 0) == NVN_GPU_UPLOAD_MAIN);
            REQUIRE(one == 1);
        }
    }
    uint64_t bytes = sizeof poison;
    const nvn_gpu_upload_route route = nvn_gpu_buf_mirror_upload(mirror, oob, &poison, &bytes, 0);
    REQUIRE(bytes == sizeof poison);
    REQUIRE(route == (basic_robustness ? NVN_GPU_UPLOAD_MAIN : NVN_GPU_UPLOAD_DIRECT) &&
            "descriptor-disjoint upload must be direct only with precise robustness");
    GPU(nvn_gpu_cmd_commit(c, 1, done, NULL, &err));
    GPU(nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &err));
    uint32_t output, sentinel;
    memcpy(&output, nvn_gpu_buf_cpu(mirror) + stride, sizeof output);
    memcpy(&sentinel, nvn_gpu_buf_cpu(mirror) + oob, sizeof sentinel);
    REQUIRE(output == input + texel && sentinel == (basic_robustness ? 0u : poison));
    nvn_gpu_view_release(view);
    nvn_gpu_shader_release(shader);
    nvn_gpu_buf_release(mirror, NULL, NULL);
    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    printf("RESULT: PASS（%s：UBO/SSBO/TBUF 交叠有序，实派发输出正确）\n",
           basic_robustness ? "基础稳健访问保全镜像" : "Robustness2 直写相邻区间且丢弃越界写");
}

static pthread_mutex_t land_test_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t land_test_cv = PTHREAD_COND_INITIALIZER;
static int land_paused, land_resume;
static uint64_t land_key, land_id;

void rp_test_pool_gone(void) {}
void rp_test_land_copy(void *dst, const void *src, size_t bytes) {
    pthread_mutex_lock(&land_test_mu);
    land_paused = 1;
    pthread_cond_broadcast(&land_test_cv);
    while (!land_resume) pthread_cond_wait(&land_test_cv, &land_test_mu);
    pthread_mutex_unlock(&land_test_mu);
    memcpy(dst, src, bytes);
}

int rp_pass_tex_clear_xfer(nvn_gpu_cmd c, const struct rp_tex_clear_access *access) {
    // Inject the ordering result of a clear overlapping this whole upload.
    return force_clear_order && access->addr == (uintptr_t)guest && access->len == sizeof guest;
}

static void land_done(void *user, const nvn_gpu_done *d) {
    REQUIRE(d->status == NVN_GPU_DONE_OK);
    rp_buf_gpu_write_land(land_key, land_id, 1);
}

static void run_landing_upload(const struct s2a_vk_device *dev, int overlap, int clear) {
    const nvn_gpu_open_desc open = {.host_device = (void *)dev};
    GPU(nvn_gpu_open(&open, &err));
    untracked = 1;
    const uint64_t base = (uintptr_t)guest;
    nvn_gpu_buf mirror, old, result;
    GPU(nvn_gpu_buf_create(16, NVN_GPU_MEM_SHARED, NULL, &old, &err));
    GPU(nvn_gpu_buf_create(sizeof guest, NVN_GPU_MEM_SHARED, NULL, &result, &err));
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    memset(guest, 0x41, sizeof guest);
    REQUIRE(rp_buf_resolve(active, base, sizeof guest, &mirror, NULL));
    nvn_gpu_fill_buf(active, mirror, 256, 16, UINT32_C(0x53535353));
    land_id = rp_buf_gpu_write_note(base + 256, 16, &land_key);
    REQUIRE(land_id);
    GPU(nvn_gpu_cmd_commit(active, 1, land_done, NULL, &err));
    pthread_mutex_lock(&land_test_mu);
    while (!land_paused) pthread_cond_wait(&land_test_cv, &land_test_mu);
    pthread_mutex_unlock(&land_test_mu);
    REQUIRE(!rp_fence_done(1) && guest[256] == 0x41);

    serial = 2;
    submit_fence = 3;
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    GPU(nvn_gpu_cmd_begin(NULL, &pre, &err));
    if (overlap) nvn_gpu_copy_buf(active, mirror, 0, old, 0, 16);
    memset(guest, 0x72, 256);
    memset(guest + 272, 0x72, sizeof guest - 272);
    force_clear_order = clear;
    nvn_gpu_buf again;
    REQUIRE(rp_buf_resolve(active, base, sizeof guest, &again, NULL) && again == mirror);
    const unsigned main_count = main_writes, pre_count = pre_writes;
    nvn_gpu_copy_buf(active, mirror, 0, result, 0, sizeof guest);
    GPU(nvn_gpu_cmd_commit(pre, 2, done, NULL, &err));
    GPU(nvn_gpu_cmd_commit(active, 3, done, NULL, &err));
    active = pre = NULL;
    pthread_mutex_lock(&land_test_mu);
    land_resume = 1;
    pthread_cond_broadcast(&land_test_cv);
    pthread_mutex_unlock(&land_test_mu);
    GPU(nvn_gpu_fence_wait(3, S2A_TEST_FENCE_NS, &err));
    if (overlap) require_bytes(old, 16, 0x41);
    const uint8_t *p = nvn_gpu_buf_cpu(result);
    for (unsigned i = 0; i < sizeof guest; i++) {
        const uint8_t expect = i >= 256 && i < 272 ? 0x53 : 0x72;
        REQUIRE(p[i] == expect && guest[i] == expect);
    }
    REQUIRE(main_count == (clear ? 2u : (unsigned)overlap) &&
            "landing alone must stage disjoint writes in PRE and preserve MAIN for conflicts");
    REQUIRE(pre_count == (clear ? 0u : 2u));
    nvn_gpu_buf_release(old, NULL, NULL);
    nvn_gpu_buf_release(result, NULL, NULL);
    rp_buf_reset();
    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    printf("RESULT: PASS（暂停落地，PRE %u，MAIN %u，真实 GPU 读回及落地正确）\n", pre_count, main_count);
}

static VkResult allow_staging(uint64_t signal) { return VK_SUCCESS; }

static void readback_done(void *user, const nvn_gpu_done *d) {
    const uint64_t off = *(const uint64_t *)user;
    REQUIRE(d->status == NVN_GPU_DONE_OK && d->readback && d->readback_bytes == 16 && off == 0);
    for (unsigned i = 0; i < 16; ++i) REQUIRE(d->readback[off + i] == 0x67);
}

static void run_land_policy(const struct s2a_vk_device *dev, int staging) {
    land_override = staging;
    const nvn_gpu_open_desc open = {.host_device = (void *)dev};
    GPU(nvn_gpu_open(&open, &err));
    nvn_gpu_vk_test_land_gate(allow_staging);  // lavapipe may expose only cached visible mappings
    nvn_gpu_buf mirror;
    GPU(nvn_gpu_buf_create(64, NVN_GPU_MEM_SHARED, NULL, &mirror, &err));
    nvn_gpu_cmd c;
    GPU(nvn_gpu_cmd_begin(NULL, &c, &err));
    nvn_gpu_fill_buf(c, mirror, 8, 16, UINT32_C(0x67676767));
    nvn_gpu_readback_span span = {.src = mirror, .offset = 8, .bytes = 16, .readback_offset = UINT64_MAX};
    REQUIRE(nvn_gpu_readback_record(c, &span, 1) == (staging ? 16u : 0u) &&
            "default must land from the mirror; explicit 1 stages from the first segment");
    REQUIRE(span.readback_offset == (staging ? 0 : UINT64_MAX));
    GPU(nvn_gpu_cmd_commit(c, 1, staging ? readback_done : done, &span.readback_offset, &err));
    GPU(nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &err));
    if (!staging) {
        const uint8_t *mapped = nvn_gpu_buf_cpu(mirror);
        for (unsigned i = 8; i < 24; ++i) REQUIRE(mapped[i] == 0x67);
    }
    nvn_gpu_buf_release(mirror, NULL, NULL);
    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    printf("RESULT: PASS（%s：首段回写 16 个正确字节）\n", staging ? "显式 1 暂存" : "默认直读镜像");
}

static void check_legacy_replay(nvn_gpu_buf mirror, nvn_gpu_buf old_out, nvn_gpu_buf new_out) {
    nvn_gpu_copy_buf(active, mirror, 0, new_out, 0, 256);
    GPU(nvn_gpu_cmd_commit(pre, 2, done, NULL, &err));
    GPU(nvn_gpu_cmd_commit(active, 3, done, NULL, &err));
    pre = NULL;
    GPU(nvn_gpu_fence_wait(3, S2A_TEST_FENCE_NS, &err));
    require_bytes(old_out, 16, 0x41);
    require_bytes(new_out, 256, 0x72);

    const uint64_t base = (uintptr_t)guest;
    serial = 3;
    submit_fence = 4;
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    memset(guest, 0x83, sizeof guest);
    nvn_gpu_buf again;
    REQUIRE(rp_buf_resolve(active, base, sizeof guest, &again, NULL) && again == mirror);
    REQUIRE(pre_writes == 1 && main_writes == 0 && "completed fence must allow direct sync");
    require_bytes(mirror, 256, 0x83);
    nvn_gpu_copy_buf(active, mirror, 0, old_out, 0, 16);
    memset(guest, 0x94, sizeof guest);
    rp_write_note(base, sizeof guest);
    REQUIRE(rp_buf_resolve(active, base, sizeof guest, &again, NULL) && again == mirror);
    REQUIRE(pre_writes == 1 && main_writes == 1 && "same-submit page read must order the next sync");
    require_bytes(mirror, 256, 0x83);
    nvn_gpu_copy_buf(active, mirror, 0, new_out, 0, 256);
    GPU(nvn_gpu_cmd_commit(active, 4, done, NULL, &err));
    active = NULL;
    GPU(nvn_gpu_fence_wait(4, S2A_TEST_FENCE_NS, &err));
    require_bytes(old_out, 16, 0x83);
    require_bytes(new_out, 256, 0x94);
}

int main(int argc, char **argv) {
    const int core_default = argc == 2 && !strcmp(argv[1], "core-default");
    const int robust2_off = argc == 2 && !strcmp(argv[1], "robust2-off");
    const int sized_off_default = argc == 2 && !strcmp(argv[1], "sized-off-default");
    hide_sized_entry = argc == 2 && !strcmp(argv[1], "sized-missing-entry-default");
    const int legacy_owner = core_default || robust2_off || sized_off_default || hide_sized_entry;
    hide_sized_bind = sized_off_default || (argc == 4 && !strcmp(argv[1], "sized-fallback"));
    const int descriptor_basic = argc == 3 && !strcmp(argv[1], "descriptor-basic");
    basic_robustness = descriptor_basic || core_default;
    if (descriptor_basic || (hide_sized_bind && !sized_off_default)) owner_override = 1;
    if (robust2_off) owner_override = 0;
    struct s2a_vk_device dev;
    char why[256];
    REQUIRE(!s2a_vk_device_create(&dev, why, sizeof why));
    REQUIRE(dev.core_features.robustBufferAccess);
    REQUIRE(dev.robust_buffer_access2_enabled == !basic_robustness);
    if (hide_sized_bind || hide_sized_entry)
        REQUIRE(!dev.bind_vbuf2_enabled && !dev.bind_vertex_buffers2);
    if (argc > 1 && !legacy_owner) {
        if (argc == 4 && !strcmp(argv[1], "vertex")) run_vertex_fetch(&dev, argv[2], argv[3], FETCH_DIRECT);
        else if (argc == 4 && !strcmp(argv[1], "indexed")) run_vertex_fetch(&dev, argv[2], argv[3], FETCH_INDEXED);
        else if (argc == 4 && !strcmp(argv[1], "instance")) run_vertex_fetch(&dev, argv[2], argv[3], FETCH_INSTANCE);
        else if (argc == 4 && !strcmp(argv[1], "zero")) run_vertex_fetch(&dev, argv[2], argv[3], FETCH_ZERO);
        else if (argc == 4 && !strcmp(argv[1], "indirect")) run_vertex_fetch(&dev, argv[2], argv[3], FETCH_INDIRECT);
        else if (argc == 4 && !strcmp(argv[1], "sized-indirect")) run_vertex_fetch(&dev, argv[2], argv[3], FETCH_SIZED_INDIRECT);
        else if (argc == 4 && !strcmp(argv[1], "sized-u32")) run_vertex_fetch(&dev, argv[2], argv[3], FETCH_SIZED_U32);
        else if (argc == 4 && !strcmp(argv[1], "sized-fallback")) run_vertex_fetch(&dev, argv[2], argv[3], FETCH_SIZED_FALLBACK);
        else if (argc == 2 && !strncmp(argv[1], "landing-", 8)) run_landing_upload(&dev, !strcmp(argv[1], "landing-hit"), !strcmp(argv[1], "landing-clear"));
        else if (argc == 3 && (!strcmp(argv[1], "descriptor") || descriptor_basic)) run_descriptor_ranges(&dev, argv[2]);
        else if (argc == 2 && !strcmp(argv[1], "land")) run_land_policy(&dev, 0);
        else if (argc == 2 && !strcmp(argv[1], "land-stage")) run_land_policy(&dev, 1);
        else REQUIRE(!"unknown test arm");
        REQUIRE(!s2a_vk_device_destroy(&dev, 1));
        return 0;
    }
    REQUIRE(dev.timeline_semaphore_enabled);
    const PFN_vkSignalSemaphoreKHR signal_semaphore =
        (PFN_vkSignalSemaphoreKHR)vkGetDeviceProcAddr(dev.device, "vkSignalSemaphoreKHR");
    REQUIRE(signal_semaphore);
    const VkSemaphoreTypeCreateInfo type = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
    };
    const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
    VkSemaphore gate;
    REQUIRE(vkCreateSemaphore(dev.device, &info, NULL, &gate) == VK_SUCCESS);
    const nvn_gpu_open_desc desc = {.host_device = &dev};
    GPU(nvn_gpu_open(&desc, &err));
    untracked = 1;
    const uint64_t base = (uintptr_t)guest;
    nvn_gpu_buf mirror, again, old_out, middle_out, new_out;
    GPU(nvn_gpu_buf_create(16, NVN_GPU_MEM_SHARED, NULL, &old_out, &err));
    GPU(nvn_gpu_buf_create(16, NVN_GPU_MEM_SHARED, NULL, &middle_out, &err));
    GPU(nvn_gpu_buf_create(256, NVN_GPU_MEM_SHARED, NULL, &new_out, &err));
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    memset(guest, 0x41, sizeof guest);
    REQUIRE(rp_buf_resolve(active, base, sizeof guest, &mirror, NULL));
    nvn_gpu_copy_buf(active, mirror, 0, old_out, 0, 16);
    hold_submit = gate;
    GPU(nvn_gpu_cmd_commit(active, 1, done, NULL, &err));
    const int old_pending = held_fence && vkGetFenceStatus(dev.device, held_fence) == VK_NOT_READY &&
                            !rp_fence_done(1);

    serial = 2;
    submit_fence = 3;
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    GPU(nvn_gpu_cmd_begin(NULL, &pre, &err));
    memset(guest, 0x72, sizeof guest);
    const int resolved = rp_buf_resolve(active, base, sizeof guest, &again, NULL);
    const uint8_t *mapped = nvn_gpu_buf_cpu(mirror);
    const int disjoint_direct = mapped && mapped[128] == 0x72;
    const int overlap_ordered = mapped && mapped[0] == 0x41;
    const int historical_pre = pre_writes == 1 && main_writes == 0;
    const VkSemaphoreSignalInfo release = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = gate, .value = 1,
    };
    REQUIRE(signal_semaphore(dev.device, &release) == VK_SUCCESS);
    REQUIRE(old_pending && resolved && again == mirror);
    REQUIRE(overlap_ordered && "in-flight read must keep old source bytes");
    if (legacy_owner) {
        REQUIRE(!disjoint_direct && "legacy owner must hold the whole mirror while the old fence is pending");
        REQUIRE(historical_pre && mapped[128] == 0x41);
        check_legacy_replay(mirror, old_out, new_out);
        nvn_gpu_buf_release(old_out, NULL, NULL);
        nvn_gpu_buf_release(middle_out, NULL, NULL);
        nvn_gpu_buf_release(new_out, NULL, NULL);
        rp_buf_reset();
        GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
        vkDestroySemaphore(dev.device, gate, NULL);
        REQUIRE(!s2a_vk_device_destroy(&dev, 1));
        printf("RESULT: PASS（%s：旧整镜像栅栏、无冲突直写、同提交页账及三次真实读回正确）\n",
               core_default ? "基础稳健访问自动退旧页账" :
               sized_off_default ? "无范围绑定能力自动退旧页账" : "Robustness2 显式 0 退旧页账");
        return 0;
    }
    REQUIRE(disjoint_direct && "disjoint bytes in the same page must use host memcpy while the old fence is held");
    REQUIRE(historical_pre && "old overlap belongs in PRE, without staging the disjoint bytes");
    nvn_gpu_copy_buf(active, mirror, 128, middle_out, 0, 16);
    memset(guest, 0x83, sizeof guest);
    rp_write_note(base, sizeof guest);
    REQUIRE(rp_buf_resolve(active, base, sizeof guest, &again, NULL));
    REQUIRE(main_writes == 2 && pre_writes == 1);
    REQUIRE(mapped[0] == 0x41 && mapped[128] == 0x72 && mapped[144] == 0x83);
    nvn_gpu_copy_buf(active, mirror, 0, new_out, 0, 256);
    GPU(nvn_gpu_cmd_commit(pre, 2, done, NULL, &err));
    GPU(nvn_gpu_cmd_commit(active, 3, done, NULL, &err));
    active = pre = NULL;
    GPU(nvn_gpu_fence_wait(3, S2A_TEST_FENCE_NS, &err));
    require_bytes(old_out, 16, 0x41);
    require_bytes(middle_out, 16, 0x72);
    require_bytes(new_out, 256, 0x83);

    serial = 3;
    submit_fence = 4;
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    nvn_gpu_copy_buf(active, mirror, 32, middle_out, 0, 16);
    hold_submit = gate;
    hold_value = 2;
    GPU(nvn_gpu_cmd_commit(active, 4, done, NULL, &err));
    const int mid_pending = held_fence && vkGetFenceStatus(dev.device, held_fence) == VK_NOT_READY && !rp_fence_done(4);
    // Mid split keeps the same guest submission serial. Only the real segment fence and order changed.
    submit_fence = 6;
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    GPU(nvn_gpu_cmd_begin(NULL, &pre, &err));
    memset(guest, 0x8a, sizeof guest);
    rp_write_note(base, sizeof guest);
    REQUIRE(rp_buf_resolve(active, base, sizeof guest, &again, NULL));
    const int split_ordered = pre_writes == 2 && main_writes == 2 && mapped[32] == 0x83 && mapped[48] == 0x8a;
    VkSemaphoreSignalInfo release_mid = release;
    release_mid.value = 2;
    REQUIRE(signal_semaphore(dev.device, &release_mid) == VK_SUCCESS);
    REQUIRE(mid_pending && split_ordered);
    nvn_gpu_copy_buf(active, mirror, 0, new_out, 0, 256);
    GPU(nvn_gpu_cmd_commit(pre, 5, done, NULL, &err));
    GPU(nvn_gpu_cmd_commit(active, 6, done, NULL, &err));
    active = pre = NULL;
    GPU(nvn_gpu_fence_wait(6, S2A_TEST_FENCE_NS, &err));
    require_bytes(middle_out, 16, 0x83);
    require_bytes(new_out, 256, 0x8a);

    serial = 4;
    submit_fence = 7;
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    GPU(nvn_gpu_cmd_begin(NULL, &pre, &err));
    nvn_gpu_buf_use(active, mirror);   // unknown GPU-address footprint must protect the entire allocation
    memset(guest, 0x94, sizeof guest);
    REQUIRE(rp_buf_resolve(active, base, sizeof guest, &again, NULL));
    REQUIRE(main_writes == 3 && pre_writes == 2 && mapped[144] == 0x8a);
    nvn_gpu_cmd_abort(active);
    nvn_gpu_cmd_abort(pre);
    pre = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    rp_write_note(base, sizeof guest);
    REQUIRE(rp_buf_resolve(active, base, sizeof guest, &again, NULL));
    REQUIRE(main_writes == 3 && pre_writes == 2);
    require_bytes(mirror, sizeof guest, 0x94);

    int failed = 0;
    nvn_gpu_copy_buf(active, mirror, 0, new_out, 0, 256);
    nvn_gpu_cmd another;
    GPU(nvn_gpu_cmd_begin(NULL, &another, &err));
    nvn_gpu_vk_test_set_fault(1);
    REQUIRE(nvn_gpu_cmd_commit(active, 7, failed_done, &failed, &err).code == NVN_GPU_E_DEVICE);
    REQUIRE(nvn_gpu_fence_wait(7, S2A_TEST_FENCE_NS, &err).code == NVN_GPU_E_FAILED);
    REQUIRE(nvn_gpu_fence_done() == 6 && nvn_gpu_fence_failed() == 7);
    uint64_t upload_bytes = sizeof guest;
    memset(guest, 0xa5, sizeof guest);
    REQUIRE(nvn_gpu_buf_mirror_upload(mirror, 0, guest, &upload_bytes, 0) == NVN_GPU_UPLOAD_MAIN);
    require_bytes(mirror, sizeof guest, 0x94);
    require_bytes(new_out, 256, 0x8a);
    nvn_gpu_cmd_abort(another);
    nvn_gpu_buf_release(old_out, NULL, NULL);
    nvn_gpu_buf_release(middle_out, NULL, NULL);
    nvn_gpu_buf_release(new_out, NULL, NULL);
    rp_buf_reset();
    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    REQUIRE(failed);
    vkDestroySemaphore(dev.device, gate, NULL);
    REQUIRE(!s2a_vk_device_destroy(&dev, 1));
    printf("RESULT: PASS（真实旧栅栏、PRE/MAIN 交叠、同页直写、未知范围、放弃与失败回调均通过）\n");
    return 0;
}
