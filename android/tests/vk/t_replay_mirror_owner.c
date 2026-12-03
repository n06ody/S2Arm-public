// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Use the same replay-pool fixture and real buffer resolver as the dispatch gate.
#define main dispatch_fixture_main
#define rp_sub_serial dispatch_fixture_serial
#define rp_sub_fence dispatch_fixture_fence
#define rp_fence_done dispatch_fixture_done
#define rp_xfer_cmd dispatch_fixture_xfer
#include "t_replay_dispatch_barrier.c"
#undef main
#undef rp_sub_serial
#undef rp_sub_fence
#undef rp_fence_done
#undef rp_xfer_cmd

static uint64_t serial = 1, submit_fence = 1;
static nvn_gpu_cmd pre;
static VkSemaphore hold_submit;
static VkFence held_fence;
static uint64_t hold_value = 1;
static unsigned pre_writes, main_writes;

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

static void require_bytes(nvn_gpu_buf buf, unsigned n, uint8_t value) {
    const uint8_t *p = nvn_gpu_buf_cpu(buf);
    REQUIRE(p);
    for (unsigned i = 0; i < n; i++) REQUIRE(p[i] == value);
}

static void failed_done(void *user, const nvn_gpu_done *d) {
    *(int *)user = d->status == NVN_GPU_DONE_FAILED;
}

extern void nvn_gpu_vk_test_set_fault(int mode);

int main(void) {
    struct s2a_vk_device dev;
    char why[256];
    REQUIRE(!s2a_vk_device_create(&dev, why, sizeof why));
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
