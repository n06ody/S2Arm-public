// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Host-only Vulkan observation. The comparator normalizes opaque handles per case.
#define HANDLE(h) ((void *)(uintptr_t)(h))
#define TRACE(...) do { if (watching && real_case_name) { \
    flockfile(stdout); printf("LDC_TRACE %s ", real_case_name); printf(__VA_ARGS__); \
    putchar('\n'); funlockfile(stdout); } } while (0)

extern __typeof__(vkCmdEndRenderPass) __real_vkCmdEndRenderPass;
VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdEndRenderPass(VkCommandBuffer cb) {
    TRACE("end cb=%p", HANDLE(cb));
    __real_vkCmdEndRenderPass(cb);
}

extern __typeof__(vkCmdBindDescriptorSets) __real_vkCmdBindDescriptorSets;
VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint point,
        VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet *sets,
        uint32_t offsets, const uint32_t *dynamic) {
    TRACE("bind cb=%p layout=%p point=%d first=%u count=%u offsets=%u",
          HANDLE(cb), HANDLE(layout), (int)point, first, count, offsets);
    for (uint32_t i = 0; i < count; ++i) TRACE("set idx=%u set=%p", i, HANDLE(sets[i]));
    for (uint32_t i = 0; i < offsets; ++i) TRACE("dynamic idx=%u val=%u", i, dynamic[i]);
    __real_vkCmdBindDescriptorSets(cb, point, layout, first, count, sets, offsets, dynamic);
}

extern __typeof__(vkCmdPipelineBarrier) __real_vkCmdPipelineBarrier;
VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdPipelineBarrier(VkCommandBuffer cb,
        VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags flags,
        uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b,
        uint32_t ni, const VkImageMemoryBarrier *im) {
    TRACE("barrier cb=%p src=%u dst=%u flags=%u counts=%u,%u,%u", HANDLE(cb), src, dst, flags, nm, nb, ni);
    for (uint32_t i = 0; i < nm; ++i) TRACE("memory access=%u,%u", m[i].srcAccessMask, m[i].dstAccessMask);
    for (uint32_t i = 0; i < nb; ++i) TRACE("buffer buf=%p access=%u,%u offset=%llu size=%llu queue=%u,%u",
        HANDLE(b[i].buffer), b[i].srcAccessMask, b[i].dstAccessMask,
        (unsigned long long)b[i].offset, (unsigned long long)b[i].size, b[i].srcQueueFamilyIndex, b[i].dstQueueFamilyIndex);
    for (uint32_t i = 0; i < ni; ++i) {
        VkImageSubresourceRange r = im[i].subresourceRange;
        TRACE("image img=%p access=%u,%u layout=%d,%d sub=%u,%u,%u,%u,%u queue=%u,%u",
              HANDLE(im[i].image), im[i].srcAccessMask, im[i].dstAccessMask, im[i].oldLayout, im[i].newLayout,
              r.aspectMask, r.baseMipLevel, r.levelCount, r.baseArrayLayer, r.layerCount,
              im[i].srcQueueFamilyIndex, im[i].dstQueueFamilyIndex);
    }
    __real_vkCmdPipelineBarrier(cb, src, dst, flags, nm, m, nb, b, ni, im);
}

extern __typeof__(vkQueueSubmit) __real_vkQueueSubmit;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *si, VkFence fence) {
    for (uint32_t i = 0; i < count; ++i) {
        TRACE("submit buffers=%u waits=%u signals=%u", si[i].commandBufferCount, si[i].waitSemaphoreCount, si[i].signalSemaphoreCount);
        for (uint32_t j = 0; j < si[i].commandBufferCount; ++j) TRACE("submit-cb cb=%p", HANDLE(si[i].pCommandBuffers[j]));
    }
    return __real_vkQueueSubmit(queue, count, si, fence);
}
