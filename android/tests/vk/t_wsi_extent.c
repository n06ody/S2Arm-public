// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Real headless swapchains/presents under validation. The surface facts below
// model fixed/undefined extents and orientation changes; they do not prove
// Android compositor orientation. Invalid requests are intercepted strictly,
// never made acceptable by relaxing real-driver requirements.
#include "nvn_backend.h"
#include "vk_device.h"
#include "nvn_plat_vk.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static nvn_gpu_err error;
static unsigned cases, failures, creates, presented, window_queries;
static VkExtent2D current, minimum, maximum, window, last_extent;
static VkSurfaceTransformFlagBitsKHR transform, last_transform;
static VkSurfaceTransformFlagsKHR supported;
static int suboptimal;
static nvn_gpu_view source, srgb_source;
static struct s2a_vk_device device;
static VkFormat probe_format;
static VkImage probe_images[64];
static int probe_pixels, probe_crop, probe_upscale;
static unsigned pixel_cases, pixel_bad;
static int probe_single_pass;
static const char *probe_closed;
static int closed_core, closed_dq;
static _Atomic unsigned closed_pools, closed_writes, closed_reads;
static _Atomic VkQueryPool closed_pool[32];
static unsigned single_pass_expected;
static unsigned linear_cases, linear_bad, rgbx_cases, rgbx_bad, rgbx_alpha_bad;
static unsigned rgbx_fallback_cases, rgbx_fallback_bad;
enum { RGBX_BASE = 4, RGBX_SLICE, RGBX_NO_SAMPLE };
static unsigned char legacy_pixels[96 * 64 * 4];
extern uint64_t s2a_vk_wsi_single_pass_hits(void);
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "fixture failure line %d: %s (%s)\n", __LINE__, #x, error.why); exit(2); } } while (0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))

const char *const *nvn_plat_vk_instance_exts(uint32_t *n) {
    static const char *const exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
    *n = 2; return exts;
}
VkResult nvn_plat_vk_surface_create(VkInstance i, void *native, VkSurfaceKHR *out) {
    (void)native; *out = VK_NULL_HANDLE;
    PFN_vkCreateHeadlessSurfaceEXT create = (PFN_vkCreateHeadlessSurfaceEXT)vkGetInstanceProcAddr(i, "vkCreateHeadlessSurfaceEXT");
    if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkHeadlessSurfaceCreateInfoEXT ci = {0}; ci.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
    return create(i, &ci, NULL, out);
}
int nvn_plat_window_size(void *native, uint32_t *w, uint32_t *h) {
    (void)native; window_queries++;
    if (!window.width || !window.height) return 0;
    *w = window.width; *h = window.height; return 1;
}
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_gputime_closed")) { REQUIRE(dflt == 0); return probe_closed && strcmp(probe_closed, "off") != 0; }
    if (probe_closed && !strcmp(name, "nvk_dq")) return closed_dq;
    if (!strcmp(name, "nvk_pipe_cache")) return 0;
    if (!strcmp(name, "nvk_upscale")) return probe_upscale;
    if (!strcmp(name, "nvk_wsi_single_pass")) {
        REQUIRE(dflt == 0);
        return probe_single_pass && probe_pixels;
    }
    return dflt;
}
void nvn_plat_log(int level, const char *cls, const char *text) {
    (void)level; fprintf(stderr, "[%s] %s\n", cls ? cls : "", text ? text : "");
}
static void done(void *u, const nvn_gpu_done *d) { (void)u; (void)d; }

// Names, declarations and pointer types are checked against NDK 29 headers.
extern __typeof__(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) __real_vkGetPhysicalDeviceSurfaceCapabilitiesKHR;
extern __typeof__(vkCreateSwapchainKHR) __real_vkCreateSwapchainKHR;
extern __typeof__(vkGetSwapchainImagesKHR) __real_vkGetSwapchainImagesKHR;
extern __typeof__(vkQueuePresentKHR) __real_vkQueuePresentKHR;
extern __typeof__(vkCreateQueryPool) __real_vkCreateQueryPool;
extern __typeof__(vkGetDeviceProcAddr) __real_vkGetDeviceProcAddr;
static PFN_vkCmdWriteTimestamp closed_real_stamp;
extern __typeof__(vkGetQueryPoolResults) __real_vkGetQueryPoolResults;
extern __typeof__(vkCreateInstance) __real_vkCreateInstance;
extern __typeof__(vkCreateDevice) __real_vkCreateDevice;
extern __typeof__(vkEnumerateDeviceExtensionProperties) __real_vkEnumerateDeviceExtensionProperties;

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateInstance(const VkInstanceCreateInfo *ci,
        const VkAllocationCallbacks *a, VkInstance *out) {
    if (probe_closed) REQUIRE(ci->pApplicationInfo->apiVersion == VK_API_VERSION_1_1);
    return __real_vkCreateInstance(ci, a, out);
}
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateDevice(VkPhysicalDevice p, const VkDeviceCreateInfo *ci,
        const VkAllocationCallbacks *a, VkDevice *out) {
    if (closed_core) {
        REQUIRE(ci->enabledExtensionCount == 1);
        REQUIRE(!strcmp(ci->ppEnabledExtensionNames[0], VK_KHR_SWAPCHAIN_EXTENSION_NAME));
    }
    return __real_vkCreateDevice(p, ci, a, out);
}
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice p,
        const char *layer, uint32_t *count, VkExtensionProperties *out) {
    if (!closed_core || layer) return __real_vkEnumerateDeviceExtensionProperties(p, layer, count, out);
    uint32_t n = 0;
    VkResult r = __real_vkEnumerateDeviceExtensionProperties(p, NULL, &n, NULL);
    if (r != VK_SUCCESS) return r;
    VkExtensionProperties *props = calloc(n, sizeof *props);
    REQUIRE(props);
    r = __real_vkEnumerateDeviceExtensionProperties(p, NULL, &n, props);
    if (r == VK_SUCCESS) {
        uint32_t i = 0;
        while (i < n && strcmp(props[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) i++;
        REQUIRE(i < n);
        if (out && *count == 0) r = VK_INCOMPLETE;
        else {
            if (out) *out = props[i];
            *count = 1;
        }
    }
    free(props);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo *ci,
        const VkAllocationCallbacks *a, VkQueryPool *out) {
    VkResult r = __real_vkCreateQueryPool(d, ci, a, out);
    // Distinct from guest reports, the old 502-slot probe and the EASU timer.
    if (r == VK_SUCCESS && probe_closed && ci->queryType == VK_QUERY_TYPE_TIMESTAMP && ci->queryCount == 515) {
        const unsigned i = atomic_fetch_add(&closed_pools, 1);
        REQUIRE(i < 32);
        atomic_store(&closed_pool[i], *out);
    }
    return r;
}
static int is_closed_pool(VkQueryPool q) {
    unsigned count = atomic_load(&closed_pools);
    for (unsigned i = 0; i < count; i++)
        if (atomic_load(&closed_pool[i]) == q) return 1;
    return 0;
}
static VKAPI_ATTR void VKAPI_CALL count_closed_stamp(VkCommandBuffer c, VkPipelineStageFlagBits stage,
        VkQueryPool q, uint32_t slot) {
    if (is_closed_pool(q)) atomic_fetch_add(&closed_writes, 1);
    closed_real_stamp(c, stage, q, slot);
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice d, const char *name) {
    PFN_vkVoidFunction fn = __real_vkGetDeviceProcAddr(d, name);
    if (probe_closed && fn && !strcmp(name, "vkCmdWriteTimestamp")) {
        closed_real_stamp = (PFN_vkCmdWriteTimestamp)fn;
        return (PFN_vkVoidFunction)count_closed_stamp;
    }
    return fn;
}
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetQueryPoolResults(VkDevice d, VkQueryPool q, uint32_t first,
        uint32_t count, size_t bytes, void *data, VkDeviceSize stride, VkQueryResultFlags flags) {
    if (is_closed_pool(q)) {
        atomic_fetch_add(&closed_reads, 1);
        REQUIRE(!(flags & VK_QUERY_RESULT_WAIT_BIT));
        if (!strcmp(probe_closed, "missing") && first == 0) return VK_NOT_READY;
    }
    return __real_vkGetQueryPoolResults(d, q, first, count, bytes, data, stride, flags);
}
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
        VkPhysicalDevice p, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR *c) {
    VkResult r = __real_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(p, s, c);
    if (r != VK_SUCCESS) return r;
    // Every nonzero modeled size is inside the real headless surface limits.
    REQUIRE(c->minImageExtent.width <= 64 && c->minImageExtent.height <= 64);
    REQUIRE(c->maxImageExtent.width >= 4096 && c->maxImageExtent.height >= 4096);
    REQUIRE(c->supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
    if (probe_pixels) REQUIRE(c->supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    c->currentExtent = current; c->minImageExtent = minimum; c->maxImageExtent = maximum;
    c->currentTransform = transform; c->supportedTransforms = supported;
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR *c,
        const VkAllocationCallbacks *a, VkSwapchainKHR *s) {
    creates++; last_extent = c->imageExtent; last_transform = c->preTransform;
    if (!c->imageExtent.width || !c->imageExtent.height ||
        c->imageExtent.width < minimum.width || c->imageExtent.width > maximum.width ||
        c->imageExtent.height < minimum.height || c->imageExtent.height > maximum.height ||
        !(supported & c->preTransform) ||
        (c->preTransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR && !probe_pixels)) {
        *s = VK_NULL_HANDLE; return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!probe_pixels) return __real_vkCreateSwapchainKHR(d, c, a, s);
    // Headless exposes IDENTITY only. Observe the application's chosen preTransform above,
    // then hand the real driver an identity swapchain so we can read the pre-rotated pixels.
    VkSwapchainCreateInfoKHR headless = *c;
    headless.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    headless.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    probe_format = c->imageFormat;
    return __real_vkCreateSwapchainKHR(d, &headless, a, s);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetSwapchainImagesKHR(VkDevice d, VkSwapchainKHR s, uint32_t *n, VkImage *images) {
    VkResult r = __real_vkGetSwapchainImagesKHR(d, s, n, images);
    if (probe_pixels && r == VK_SUCCESS && images) {
        REQUIRE(*n <= sizeof probe_images / sizeof probe_images[0]);
        memcpy(probe_images, images, *n * sizeof *images);
    }
    return r;
}

static void check_linear_parity(const unsigned char *data, size_t bytes) {
    REQUIRE(bytes == sizeof legacy_pixels);
    if (!probe_single_pass) {
        memcpy(legacy_pixels, data, bytes);
        return;
    }
    unsigned bad = 0, exact = 0;
    for (size_t i = 0; i < bytes; i += 4) {
        unsigned mismatch = 0;
        for (size_t channel = 0; channel < 4; channel++)
            mismatch |= abs((int)data[i + channel] - legacy_pixels[i + channel]) > 1;
        bad += mismatch;
        exact += memcmp(data + i, legacy_pixels + i, 4) == 0;
    }
    linear_cases++;
    linear_bad += bad;
    printf("wsi-linear transform=0x%x exact=%u/%zu bad=%u\n", (unsigned)transform, exact, bytes / 4, bad);
}

static void check_rgbx_parity(const unsigned char *data, size_t bytes) {
    REQUIRE(bytes == sizeof legacy_pixels);
    if (!probe_single_pass) {
        memcpy(legacy_pixels, data, bytes);
        return;
    }
    unsigned bad = 0, rgb_bad = 0, alpha_bad = 0, nonopaque = 0;
    for (size_t i = 0; i < bytes; i += 4) {
        bad += memcmp(data + i, legacy_pixels + i, 4) != 0;
        rgb_bad += memcmp(data + i, legacy_pixels + i, 3) != 0;
        alpha_bad += data[i + 3] != legacy_pixels[i + 3];
        nonopaque += legacy_pixels[i + 3] != 255;
    }
    REQUIRE(nonopaque > 0);   // 原始 X 字节不能全是 0xFF，否则错用 A=ONE 的采样视图也会通过。
    if (probe_crop == RGBX_NO_SAMPLE) {
        rgbx_fallback_cases++;
        rgbx_fallback_bad += bad;
    } else {
        rgbx_cases++;
        rgbx_bad += bad;
        rgbx_alpha_bad += alpha_bad;
    }
    printf("wsi-rgbx subresource=%s transform=0x%x exact=%u/%zu rgb_bad=%u alpha_bad=%u nonopaque=%u\n",
           probe_crop == RGBX_BASE ? "base" : probe_crop == RGBX_SLICE ? "mip1-layer1" : "no-sampled-usage",
           (unsigned)transform, (unsigned)(bytes / 4) - bad,
           bytes / 4, rgb_bad, alpha_bad, nonopaque);
}

static void read_rotated_pixels(VkQueue q, VkImage image) {
    VkDevice d = device.device;
    const VkDeviceSize bytes = (VkDeviceSize)last_extent.width * last_extent.height * 4;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer buf;
    REQUIRE(vkCreateBuffer(d, &bi, NULL, &buf) == VK_SUCCESS);
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(d, buf, &req);
    const uint32_t type = s2a_vk_memory_type(&device, req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, NULL);
    REQUIRE(type != UINT32_MAX);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                               .allocationSize = req.size, .memoryTypeIndex = type};
    VkDeviceMemory mem;
    REQUIRE(vkAllocateMemory(d, &ai, NULL, &mem) == VK_SUCCESS);
    REQUIRE(vkBindBufferMemory(d, buf, mem, 0) == VK_SUCCESS);
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                 .queueFamilyIndex = device.queue_family};
    VkCommandPool pool;
    REQUIRE(vkCreateCommandPool(d, &pi, NULL, &pool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cb;
    REQUIRE(vkAllocateCommandBuffers(d, &ci, &cb) == VK_SUCCESS);
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    REQUIRE(vkBeginCommandBuffer(cb, &begin) == VK_SUCCESS);
    VkImageMemoryBarrier bar = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &bar);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .imageExtent = {last_extent.width, last_extent.height, 1}};
    vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
    bar.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; bar.dstAccessMask = 0;
    bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; bar.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &bar);
    REQUIRE(vkEndCommandBuffer(cb) == VK_SUCCESS);
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    REQUIRE(vkCreateFence(d, &fi, NULL, &fence) == VK_SUCCESS);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    REQUIRE(vkQueueSubmit(q, 1, &si, fence) == VK_SUCCESS);
    REQUIRE(vkWaitForFences(d, 1, &fence, VK_TRUE, 5000000000ull) == VK_SUCCESS);
    void *mapped = NULL;
    REQUIRE(vkMapMemory(d, mem, 0, bytes, 0, &mapped) == VK_SUCCESS);
    const unsigned char *data = mapped;
    if (probe_crop == 3) {
        check_linear_parity(data, (size_t)bytes);
    } else if (probe_crop >= RGBX_BASE) {
        check_rgbx_parity(data, (size_t)bytes);
    } else {
        const unsigned char rgb[5][4] = {{255,0,0,64}, {0,255,0,128}, {0,0,255,192}, {255,255,0,255}, {0,0,0,255}};
        const int bgra = probe_format == VK_FORMAT_B8G8R8A8_UNORM;
        REQUIRE(bgra || probe_format == VK_FORMAT_R8G8B8A8_UNORM);
        unsigned bad = 0;
        for (uint32_t y = 0; y < last_extent.height; y++) for (uint32_t x = 0; x < last_extent.width; x++) {
            uint32_t u = x, v = y;
            if (transform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR) { u = y; v = 63 - x; }
            if (transform == VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR) { u = 95 - x; v = 63 - y; }
            if (transform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR) { u = 95 - y; v = x; }
            unsigned quadrant = (u >= 48) + 2 * (v >= 32);
            if (probe_crop == 1) quadrant = u >= 8 && u < 80 && v >= 4 && v < 52 ? (u >= 44) + 2 * (v < 28) : 4;
            const unsigned char *p = data + 4 * (y * last_extent.width + x);
            const unsigned char *want = rgb[quadrant];
            if (probe_crop == 2) bad += abs((int)p[0] - 64) > 1 || abs((int)p[1] - 64) > 1 || abs((int)p[2] - 64) > 1 || p[3] != 255;
            else bad += p[0] != want[bgra ? 2 : 0] || p[1] != want[1] || p[2] != want[bgra ? 0 : 2] || p[3] != want[3];
        }
        pixel_cases++; pixel_bad += bad;
        printf("wsi-pixels transform=0x%x crop=%d good=%u/%u bad=%u\n", (unsigned)transform, probe_crop,
               last_extent.width * last_extent.height - bad, last_extent.width * last_extent.height, bad);
    }
    vkUnmapMemory(d, mem);
    vkDestroyFence(d, fence, NULL);
    vkDestroyCommandPool(d, pool, NULL);
    vkDestroyBuffer(d, buf, NULL);
    vkFreeMemory(d, mem, NULL);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *p) {
    if (probe_pixels) {
        if (probe_single_pass && !probe_upscale && probe_crop != RGBX_NO_SAMPLE) single_pass_expected++;
        read_rotated_pixels(q, probe_images[p->pImageIndices[0]]);
    }
    VkResult r = __real_vkQueuePresentKHR(q, p);
    if (r == VK_SUCCESS) { presented++; if (suboptimal) return VK_SUBOPTIMAL_KHR; }
    return r;
}
_Static_assert(__builtin_types_compatible_p(__typeof__(&__wrap_vkGetPhysicalDeviceSurfaceCapabilitiesKHR), PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR), "NDK caps signature");
_Static_assert(__builtin_types_compatible_p(__typeof__(&__wrap_vkCreateSwapchainKHR), PFN_vkCreateSwapchainKHR), "NDK swapchain signature");
_Static_assert(__builtin_types_compatible_p(__typeof__(&__wrap_vkQueuePresentKHR), PFN_vkQueuePresentKHR), "NDK present signature");

static void reset(int undefined) {
    current = undefined ? (VkExtent2D){UINT32_MAX, UINT32_MAX} : (VkExtent2D){320, 180};
    minimum = (VkExtent2D){64, 64}; maximum = (VkExtent2D){4096, 4096};
    window = (VkExtent2D){320, 180}; transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    supported = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR; suboptimal = 1;
}
static nvn_gpu_surface attach(uint32_t w, uint32_t h) {
    nvn_gpu_surface s = NULL; unsigned before = creates;
    GPU(nvn_gpu_surface_attach((void *)1, &s, &error));
    REQUIRE(s && creates == before + 1 && last_extent.width == w && last_extent.height == h);
    REQUIRE(last_transform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
    return s;
}
static void result(const char *name, unsigned bad, unsigned frames, unsigned rebuild) {
    cases++; failures += !!bad;
    printf("wsi-extent case=%s bad=%u frames=%u rebuilt=%u\n", name, !!bad, frames, rebuild);
}
// Expect an effective-size/transform change within 31 SUBOPTIMAL frames. A
// stable surface must remain usable for 40 frames (crosses two capability polls).
static void frames(const char *name, nvn_gpu_surface s, int stale, uint32_t w, uint32_t h) {
    unsigned count = 0, outdated = 0, rebuilt = 0, before = creates;
    uint64_t gen = nvn_gpu_surface_gen(s);
    for (; count < (stale ? 31u : 40u); count++) {
        nvn_gpu_drawable drawable = {0};
        nvn_gpu_rc r = nvn_gpu_drawable_acquire(s, 5000000000ull, NULL, &drawable, &error);
        if (r.code == NVN_GPU_E_OUTDATED) { outdated = 1; break; }
        GPU(r);
        nvn_gpu_present_desc p = {0}; p.src = source; p.filter = 1;
        GPU(nvn_gpu_present(s, &drawable, &p, count + 1, NULL, NULL, &error));
    }
    unsigned bad = outdated != (unsigned)stale || creates != before;
    if (outdated && stale) {
        GPU(nvn_gpu_surface_rebuild(s, &error)); rebuilt++;
        nvn_gpu_drawable drawable = {0};
        GPU(nvn_gpu_drawable_acquire(s, 5000000000ull, NULL, &drawable, &error));
        bad |= drawable.w != w || drawable.h != h || drawable.gen != gen + 1 ||
               creates != before + 1 || last_transform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        nvn_gpu_drawable_release(s, &drawable);
    }
    GPU(nvn_gpu_surface_detach(s, 5000000000ull, &error));
    result(name, bad, count, rebuilt);
}
static void reject(const char *name, int code, const char *why) {
    nvn_gpu_surface s = NULL; unsigned before = creates;
    memset(&error, 0, sizeof error);
    nvn_gpu_rc r = nvn_gpu_surface_attach((void *)1, &s, &error);
    unsigned bad = r.code != code || s != NULL || creates != before || (why && !strstr(error.why, why));
    printf("wsi-extent reject=%s expected_rc=%d actual_rc=%d creates=%u why=%s\n", name, code, r.code, creates - before, error.why);
    if (s) GPU(nvn_gpu_surface_detach(s, 5000000000ull, &error));
    result(name, bad, 0, 0);
}
static void zero_then_restore(int undefined) {
    reset(undefined); nvn_gpu_surface s = attach(320, 180);
    uint64_t gen = nvn_gpu_surface_gen(s); unsigned before = creates, rebuilt = 0;
    if (undefined) window.width = 0;
    else current = minimum = maximum = (VkExtent2D){0, 0};
    nvn_gpu_rc r = nvn_gpu_surface_rebuild(s, &error);
    unsigned bad = r.code != NVN_GPU_E_OUTDATED || creates != before || nvn_gpu_surface_gen(s) != gen;
    printf("wsi-extent zero-rebuild undefined=%d rc=%d creates=%u gen=%llu expected_gen=%llu\n", undefined, r.code, creates - before,
           (unsigned long long)nvn_gpu_surface_gen(s), (unsigned long long)gen);
    if (nvn_gpu_surface_gen(s) == gen) {
        reset(undefined);
        if (undefined) window = (VkExtent2D){180, 320};
        else current = (VkExtent2D){180, 320};
        GPU(nvn_gpu_surface_rebuild(s, &error)); rebuilt++;
        nvn_gpu_drawable drawable = {0};
        GPU(nvn_gpu_drawable_acquire(s, 5000000000ull, NULL, &drawable, &error));
        bad |= drawable.w != 180 || drawable.h != 320 || drawable.gen != gen + 1;
        nvn_gpu_present_desc p = {0}; p.src = source; p.filter = 1;
        GPU(nvn_gpu_present(s, &drawable, &p, 1, NULL, NULL, &error));
    }
    GPU(nvn_gpu_surface_detach(s, 5000000000ull, &error));
    result(undefined ? "zero-window-restore" : "zero-restore", bad, 0, rebuilt);
}

extern uint64_t s2a_vk_easu_hits(void);
static unsigned rotated_rebuild(nvn_gpu_surface s) {
    const uint64_t gen = nvn_gpu_surface_gen(s);
    nvn_gpu_drawable dr;
    GPU(nvn_gpu_drawable_acquire(s, 5000000000ull, NULL, &dr, &error));
    const nvn_gpu_present_desc pd = {.src = source};
    transform = supported = VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR;
    suboptimal = 1;
    probe_pixels = 0;   // 这一帧仍属于旧交换链，只借真实 present 报次优
    GPU(nvn_gpu_present(s, &dr, &pd, 1, NULL, NULL, &error));
    probe_pixels = 1;
    nvn_gpu_rc r = nvn_gpu_drawable_acquire(s, 5000000000ull, NULL, &dr, &error);
    if (r.code != NVN_GPU_E_OUTDATED) {
        if (nvn_gpu_ok(r)) nvn_gpu_drawable_release(s, &dr);
        return 1;
    }
    GPU(nvn_gpu_surface_rebuild(s, &error));
    suboptimal = 0;
    unsigned bad = last_transform != transform || last_extent.width != 64 || last_extent.height != 96 ||
                   nvn_gpu_surface_gen(s) != gen + 1;
    GPU(nvn_gpu_drawable_acquire(s, 5000000000ull, NULL, &dr, &error));
    probe_crop = 0;
    bad |= dr.w != 96 || dr.h != 64;
    GPU(nvn_gpu_present(s, &dr, &pd, 1, NULL, NULL, &error));
    probe_crop = 2;
    const nvn_gpu_present_desc srgb = {.src = srgb_source, .filter = 1};
    for (probe_upscale = 0; probe_upscale < 2; probe_upscale++) {
        GPU(nvn_gpu_drawable_acquire(s, 5000000000ull, NULL, &dr, &error));
        const uint64_t hits = s2a_vk_easu_hits();
        GPU(nvn_gpu_present(s, &dr, &srgb, 1, NULL, NULL, &error));
        bad |= s2a_vk_easu_hits() - hits != (unsigned)probe_upscale;
    }
    probe_upscale = 0;
    printf("wsi-rotated-rebuild gen=%llu->%llu extent=%ux%u bad=%u\n", (unsigned long long)gen,
           (unsigned long long)nvn_gpu_surface_gen(s), last_extent.width, last_extent.height, !!bad);
    return bad;
}

static void linear_parity(nvn_gpu_surface s) {
    const nvn_gpu_present_desc pd = {.src = source, .crop = {4, 9, 55, 48}, .dst = {6, 8, 79, 43},
                                     .filter = 1, .flip_y = 1};
    probe_crop = 3;
    // 同一交换链用旧 blit 和单遍各呈现一次，逐像素比较，包括非整数缩放和非满 Alpha。
    for (probe_single_pass = 0; probe_single_pass <= 1; probe_single_pass++) {
        nvn_gpu_drawable dr;
        GPU(nvn_gpu_drawable_acquire(s, 5000000000ull, NULL, &dr, &error));
        GPU(nvn_gpu_present(s, &dr, &pd, 1, NULL, NULL, &error));
    }
    probe_single_pass = 1;
}

static void rotated_case(VkSurfaceTransformFlagBitsKHR orientation, int undefined) {
    reset(undefined);
    current = undefined ? current : (VkExtent2D){96, 64};
    window = (VkExtent2D){96, 64};
    supported = transform = orientation;
    suboptimal = 0;
    probe_pixels = 1;
    nvn_gpu_surface s = NULL;
    memset(&error, 0, sizeof error);
    nvn_gpu_rc r = nvn_gpu_surface_attach((void *)1, &s, &error);
    const int swapped = orientation == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR || orientation == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR;
    unsigned bad = !nvn_gpu_ok(r) || !s;
    if (!bad) {
        bad |= last_extent.width != (swapped ? 64u : 96u) || last_extent.height != (swapped ? 96u : 64u) || last_transform != orientation;
        if (!bad) for (probe_crop = 0; probe_crop < 2; probe_crop++) {
            nvn_gpu_drawable dr = {0};
            GPU(nvn_gpu_drawable_acquire(s, 5000000000ull, NULL, &dr, &error));
            bad |= dr.w != 96 || dr.h != 64;
            nvn_gpu_present_desc pd = {.src = source};
            if (probe_crop) {
                memcpy(pd.crop, (int32_t[]){8, 8, 48, 48}, sizeof pd.crop);
                memcpy(pd.dst, (int32_t[]){8, 4, 72, 48}, sizeof pd.dst);
                pd.flip_y = 1;
            }
            GPU(nvn_gpu_present(s, &dr, &pd, 1, NULL, NULL, &error));
        }
        if (!bad && probe_single_pass) linear_parity(s);
        if (!bad && orientation == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR) bad |= rotated_rebuild(s);
        GPU(nvn_gpu_surface_detach(s, 5000000000ull, &error));
    }
    printf("wsi-transform transform=0x%x undefined=%d rc=%d bad=%u why=%s\n", (unsigned)orientation, undefined, r.code, !!bad, error.why);
    probe_pixels = 0;
    result("pretransform", bad, 0, 0);
}

static int rgbx_suite(void) {
    enum { side = 64 };
    nvn_gpu_tex_desc desc = {0};
    desc.d.target = NVN_TEXTURE_TARGET_2D;
    desc.d.format = NVN_FORMAT_RGBX8;
    desc.d.width = desc.d.height = side;
    desc.d.depth = desc.d.levels = 1;
    desc.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_RENDER | NVN_GPU_TEX_CPU_UPLOAD;
    nvn_gpu_tex tex[3] = {0};
    nvn_gpu_view view[3] = {0};
    GPU(nvn_gpu_tex_create(&desc, &tex[0], &error));
    GPU(nvn_gpu_view_create(tex[0], NULL, &view[0], &error));
    desc.d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    desc.d.width = desc.d.height = 2 * side;
    desc.d.depth = desc.d.levels = 2;
    const view_t slice = {.set_target = 1, .target = NVN_TEXTURE_TARGET_2D,
                         .set_levels = 1, .base_level = 1, .nlevels = 1,
                         .set_layers = 1, .min_layer = 1, .nlayers = 1};
    GPU(nvn_gpu_tex_create(&desc, &tex[1], &error));
    GPU(nvn_gpu_view_create(tex[1], &slice, &view[1], &error));
    desc.d.target = NVN_TEXTURE_TARGET_2D;
    desc.d.width = desc.d.height = side;
    desc.d.depth = desc.d.levels = 1;
    desc.usage &= ~NVN_GPU_TEX_SAMPLED;
    GPU(nvn_gpu_tex_create(&desc, &tex[2], &error));
    GPU(nvn_gpu_view_create(tex[2], NULL, &view[2], &error));

    unsigned char pixels[side * side * 4];
    const unsigned char quadrants[4][4] = {{255,0,0,64}, {0,255,0,128}, {0,0,255,192}, {255,255,0,255}};
    for (unsigned y = 0; y < side; y++) for (unsigned x = 0; x < side; x++)
        memcpy(pixels + 4 * (y * side + x), quadrants[(x >= side / 2) + 2 * (y >= side / 2)], 4);
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &error));
    for (unsigned i = 0; i < 3; i++)
        nvn_gpu_tex_upload(cmd, tex[i], i == 1, i == 1, NULL, pixels, side * 4, sizeof pixels);
    GPU(nvn_gpu_cmd_commit(cmd, 1, done, NULL, &error));
    GPU(nvn_gpu_fence_wait(1, 5000000000ull, &error));

    const uint64_t before = s2a_vk_wsi_single_pass_hits();
    const VkSurfaceTransformFlagBitsKHR orientations[] = {
        VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR,
        VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR, VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR,
    };
    for (unsigned r = 0; r < sizeof orientations / sizeof orientations[0]; r++) {
        reset(0);
        current = window = (VkExtent2D){96, 64};
        transform = supported = orientations[r];
        suboptimal = 0;
        probe_pixels = 1;
        nvn_gpu_surface surface = NULL;
        GPU(nvn_gpu_surface_attach((void *)1, &surface, &error));
        for (unsigned i = 0; i < 3; i++) {
            const nvn_gpu_present_desc pd = {.src = view[i], .crop = {4, 9, 55, 48}, .dst = {6, 8, 79, 43},
                                             .filter = 1, .flip_y = 1};
            probe_crop = RGBX_BASE + (int)i;
            for (probe_single_pass = 0; probe_single_pass < 2; probe_single_pass++) {
                nvn_gpu_drawable dr;
                GPU(nvn_gpu_drawable_acquire(surface, 5000000000ull, NULL, &dr, &error));
                GPU(nvn_gpu_present(surface, &dr, &pd, 1, NULL, NULL, &error));
            }
        }
        GPU(nvn_gpu_surface_detach(surface, 5000000000ull, &error));
    }
    for (unsigned i = 0; i < 3; i++) {
        nvn_gpu_view_release(view[i]); nvn_gpu_tex_release(tex[i]);
    }
    GPU(nvn_gpu_close(5000000000ull, &error)); REQUIRE(!s2a_vk_device_destroy(&device, 1));
    const uint64_t hits = s2a_vk_wsi_single_pass_hits() - before;
    printf("wsi-rgbx cases=%u bad=%u alpha_bad=%u expected_hits=%u actual_hits=%llu\n",
           rgbx_cases, rgbx_bad, rgbx_alpha_bad, single_pass_expected, (unsigned long long)hits);
    printf("wsi-rgbx fallback cases=%u bad=%u\n", rgbx_fallback_cases, rgbx_fallback_bad);
    return rgbx_cases != 8 || rgbx_bad || single_pass_expected != 8 || hits != single_pass_expected ||
           rgbx_fallback_cases != 4 || rgbx_fallback_bad;
}

// Empty compute module: the fixture checks the real dispatch boundary, not shader output.
static const uint32_t closed_compute[] = {
    0x07230203, 0x00010000, 0, 5, 0,
    0x00020011, 1,
    0x0003000e, 0, 1,
    0x0005000f, 5, 3, 0x6e69616d, 0,
    0x00060010, 3, 17, 1, 1, 1,
    0x00020013, 1,
    0x00030021, 2, 1,
    0x00050036, 1, 3, 0, 2,
    0x000200f8, 4,
    0x000100fd,
    0x00010038,
};

static nvn_gpu_shader closed_load_shader(const char *variable, nvn_gpu_stage stage, int precompiled) {
    const char *path = getenv(variable);
    REQUIRE(path != NULL);
    FILE *file = fopen(path, "rb");
    REQUIRE(file != NULL && fseek(file, 0, SEEK_END) == 0);
    const long size = ftell(file);
    REQUIRE(size > 0 && fseek(file, 0, SEEK_SET) == 0);
    void *bytes = malloc((size_t)size);
    REQUIRE(bytes && fread(bytes, 1, (size_t)size, file) == (size_t)size);
    fclose(file);
    nvn_gpu_shader_src shader = {.stage = stage, .kind = NVN_GPU_BLOB_SPIRV, .entry = "main",
        .blob = bytes, .bytes = (size_t)size, .precompiled = precompiled, .key = {1, 2, 3, 4, 5, 6, 7, 8}};
    nvn_gpu_shader sh = NULL;
    GPU(nvn_gpu_shader_load(&shader, &sh, &error));
    free(bytes);
    return sh;
}

static int closed_suite(void) {
    nvn_gpu_tex depth = NULL;
    nvn_gpu_view depth_view = NULL;
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D; td.d.format = NVN_FORMAT_DEPTH32F;
    td.d.width = td.d.height = 64; td.d.depth = td.d.levels = 1; td.usage = NVN_GPU_TEX_RENDER;
    GPU(nvn_gpu_tex_create(&td, &depth, &error));
    GPU(nvn_gpu_view_create(depth, NULL, &depth_view, &error));
    nvn_gpu_buf buf = NULL, copy_buf = NULL;
    GPU(nvn_gpu_buf_create(64, NVN_GPU_MEM_SHARED, NULL, &buf, &error));
    GPU(nvn_gpu_buf_create(64, NVN_GPU_MEM_SHARED, NULL, &copy_buf, &error));
    nvn_gpu_tex copy_tex[2] = {0};
    nvn_gpu_view copy_view[2] = {0};
    td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = td.d.height = 4;
    for (unsigned i = 0; i < 2; i++) {
        GPU(nvn_gpu_tex_create(&td, &copy_tex[i], &error));
        GPU(nvn_gpu_view_create(copy_tex[i], NULL, &copy_view[i], &error));
    }
    nvn_gpu_shader sh = NULL;
    nvn_gpu_shader_src shader = {.stage = NVN_GPU_SH_CS, .kind = NVN_GPU_BLOB_SPIRV,
        .entry = "main", .blob = closed_compute, .bytes = sizeof closed_compute};
    GPU(nvn_gpu_shader_load(&shader, &sh, &error));
    nvn_gpu_pipe pipe = NULL;
    const nvn_gpu_stage_desc stage = {.sh = sh};
    GPU(nvn_gpu_cpipe_get(&stage, NVN_GPU_PIPE_SYNC, &pipe, &error));
    nvn_gpu_shader vs = closed_load_shader("S2A_TEST_CLOSED_VS", NVN_GPU_SH_VS, 0);
    nvn_gpu_shader fs = closed_load_shader("S2A_TEST_CLOSED_FS", NVN_GPU_SH_FS, closed_core);
    nvn_gpu_pipe_desc pd = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .samples = 1,
        .cfmt = {NVN_FORMAT_RGBA8}, .dfmt = NVN_FORMAT_DEPTH32F, .chmask.mask = 15,
        .poly.mode = NVN_POLYGON_MODE_FILL};
    pd.st[NVN_GPU_SH_VS].sh = vs;
    pd.st[NVN_GPU_SH_FS].sh = fs;
    nvn_gpu_pipe graphics = NULL;
    GPU(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &graphics, &error));
    reset(0);
    nvn_gpu_surface surface = attach(320, 180);
    for (uint64_t frame = 1; frame <= 4; frame++) {
        nvn_gpu_cmd c = NULL;
        GPU(nvn_gpu_cmd_begin(NULL, &c, &error));
        if (frame == 1) nvn_gpu_clear_view(c, depth_view, (const float[]){0.5f, 0, 0, 0}, NULL, 0);
        nvn_gpu_fill_buf(c, buf, 0, 64, (uint32_t)frame);
        nvn_gpu_copy_buf(c, buf, 0, copy_buf, 0, 64);
        nvn_gpu_copy_buf_tex(c, copy_buf, 0, 16, 64, copy_tex[0], 0, 0, NULL);
        nvn_gpu_copy_tex(c, copy_tex[0], 0, 0, NULL, copy_tex[1], 0, 0, NULL);
        const NVNcopyRegion region = {0, 0, 0, 4, 4, 1};
        nvn_gpu_blit(c, copy_view[1], &region, copy_view[0], &region, 0);
        nvn_gpu_copy_tex_buf(c, copy_tex[0], 0, 0, NULL, copy_buf, 0, 16, 64);
        nvn_gpu_set_pipe(c, pipe);
        nvn_gpu_dispatch(c, pipe, 1, 1, 1, NULL, 0);
        nvn_gpu_pass_desc d = {.ncolor = 1, .h = 64, .layers = 1,
            .area_x = 1, .area_y = 2, .area_w = 30, .area_h = 29};
        d.color[0] = (nvn_gpu_att){.view = source, .load = NVN_GPU_LOAD_LOAD, .store = NVN_GPU_STORE_STORE};
        d.depth = (nvn_gpu_att){.view = depth_view, .load = NVN_GPU_LOAD_LOAD, .store = NVN_GPU_STORE_STORE};
        unsigned passes = !strcmp(probe_closed, "cap") && frame == 1 ? 260 : 7;
        for (unsigned i = 0; i < passes; i++) {
            d.w = 48 + i % 7;
            nvn_gpu_pass_begin(c, &d);
            const nvn_gpu_clear clear = {.color = 0, .value.f = {1, 0, 0, 1}, .color_mask = 15,
                .x = 1, .y = 2, .w = 30, .h = 29};
            if (closed_dq) nvn_gpu_clear_rect(c, &clear);
            nvn_gpu_set_pipe(c, graphics);
            const nvn_gpu_dyn dyn = {.has_sc = 1, .sc = {1, 2, 30, 29}};
            nvn_gpu_set_dyn(c, &dyn);
            const nvn_gpu_draw_args draw = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
            nvn_gpu_draw(c, &draw);
            nvn_vk_pass_end_tagged(c, i & 1 ? "base-instance-copy" : "ordered-mirror-xfer");
        }
        GPU(nvn_gpu_cmd_commit(c, frame + 1, done, NULL, &error));
        GPU(nvn_gpu_fence_wait(frame + 1, 5000000000ull, &error));
        for (unsigned j = 0; j < 16; j++) {
            REQUIRE(((const uint32_t *)nvn_gpu_buf_cpu(buf))[j] == frame);
            REQUIRE(((const uint32_t *)nvn_gpu_buf_cpu(copy_buf))[j] == frame);
        }
        nvn_gpu_drawable drawable = {0};
        GPU(nvn_gpu_drawable_acquire(surface, 5000000000ull, NULL, &drawable, &error));
        const nvn_gpu_present_desc present = {.src = source, .filter = 1};
        probe_upscale = frame == 2;
        GPU(nvn_gpu_present(surface, &drawable, &present, frame, NULL, NULL, &error));
    }
    GPU(nvn_gpu_surface_detach(surface, 5000000000ull, &error));
    nvn_gpu_buf_release(buf, NULL, NULL);
    nvn_gpu_buf_release(copy_buf, NULL, NULL);
    for (unsigned i = 0; i < 2; i++) {
        nvn_gpu_view_release(copy_view[i]);
        nvn_gpu_tex_release(copy_tex[i]);
    }
    nvn_gpu_shader_release(fs);
    nvn_gpu_shader_release(vs);
    nvn_gpu_view_release(depth_view);
    nvn_gpu_tex_release(depth);
    nvn_gpu_shader_release(sh);
    GPU(nvn_gpu_close(5000000000ull, &error));
    REQUIRE(!s2a_vk_device_destroy(&device, 1));
    printf("gpu-closed fixture=%s core11=%d dq=%d frames=4 buffer_words=128 pools=%u writes=%u reads=%u\n",
        probe_closed, closed_core, closed_dq, atomic_load(&closed_pools), atomic_load(&closed_writes), atomic_load(&closed_reads));
    return 0;
}

int main(void) {
    probe_closed = getenv("S2A_TEST_GPU_CLOSED");
    closed_core = getenv("S2A_TEST_GPU_CLOSED_CORE") != NULL;
    closed_dq = getenv("S2A_TEST_GPU_CLOSED_DQ") != NULL;
    probe_single_pass = getenv("S2A_TEST_WSI_SINGLE_PASS") != NULL;
    const unsigned expect_linear = probe_single_pass ? 4 : 0;
    const uint64_t single_pass_before = s2a_vk_wsi_single_pass_hits();
    char why[256] = {0};
    REQUIRE(!s2a_vk_device_create(&device, why, sizeof why));
    nvn_gpu_open_desc desc = {0}; desc.host_device = &device; desc.app_label = "wsi-extent-test";
    GPU(nvn_gpu_open(&desc, &error));
    if (getenv("S2A_TEST_WSI_RGBX")) return rgbx_suite();
    nvn_gpu_tex_desc td = {0}; td.d.target = NVN_TEXTURE_TARGET_2D; td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = 64; td.d.height = 64; td.d.depth = 1; td.d.levels = 1;
    td.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_RENDER | NVN_GPU_TEX_CPU_UPLOAD;
    nvn_gpu_tex tex = NULL; GPU(nvn_gpu_tex_create(&td, &tex, &error));
    GPU(nvn_gpu_view_create(tex, NULL, &source, &error));
    td.d.format = NVN_FORMAT_RGBA8_SRGB;
    nvn_gpu_tex srgb_tex = NULL; GPU(nvn_gpu_tex_create(&td, &srgb_tex, &error));
    GPU(nvn_gpu_view_create(srgb_tex, NULL, &srgb_source, &error));
    unsigned char pixels[64 * 64 * 4];
    const unsigned char quadrants[4][4] = {{255,0,0,64}, {0,255,0,128}, {0,0,255,192}, {255,255,0,255}};
    for (unsigned y = 0; y < 64; y++) for (unsigned x = 0; x < 64; x++)
        memcpy(pixels + 4 * (y * 64 + x), quadrants[(x >= 32) + 2 * (y >= 32)], 4);
    nvn_gpu_cmd cmd = NULL; GPU(nvn_gpu_cmd_begin(NULL, &cmd, &error));
    nvn_gpu_tex_upload(cmd, tex, 0, 0, NULL, pixels, 64 * 4, sizeof pixels);
    unsigned char srgb_pixels[64 * 64 * 4];
    for (unsigned i = 0; i < sizeof srgb_pixels; i += 4)
        memcpy(srgb_pixels + i, (const unsigned char[]){64,64,64,255}, 4);
    nvn_gpu_tex_upload(cmd, srgb_tex, 0, 0, NULL, srgb_pixels, 64 * 4, sizeof srgb_pixels);
    GPU(nvn_gpu_cmd_commit(cmd, 1, done, NULL, &error));
    GPU(nvn_gpu_fence_wait(1, 5000000000ull, &error));

    if (probe_closed) return closed_suite();

    reset(0); window = (VkExtent2D){640, 360}; unsigned queries = window_queries;
    nvn_gpu_surface s = attach(320, 180); window = (VkExtent2D){800, 450};
    frames("fixed-ignores-window", s, 0, 320, 180); REQUIRE(window_queries == queries);
    reset(1); s = attach(320, 180); frames("undefined-stable", s, 0, 320, 180);
    reset(1); s = attach(320, 180); window = (VkExtent2D){180, 320};
    frames("undefined-resize", s, 1, 180, 320);
    reset(1); maximum = (VkExtent2D){256, 256}; window = (VkExtent2D){640, 360};
    s = attach(256, 256); window = (VkExtent2D){800, 450}; frames("clamped-stable", s, 0, 256, 256);
    reset(1); maximum = (VkExtent2D){256, 256}; window = (VkExtent2D){640, 360};
    s = attach(256, 256); window = (VkExtent2D){180, 320}; frames("clamped-resize", s, 1, 180, 256);
    reset(0); s = attach(320, 180); current = (VkExtent2D){180, 320}; frames("fixed-resize", s, 1, 180, 320);
    reset(0); transform = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR; supported |= transform;
    s = attach(320, 180); frames("rotation-90-stable", s, 0, 320, 180);
    reset(0); s = attach(320, 180); transform = VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR; supported |= transform;
    current = (VkExtent2D){180, 320}; frames("rotation-270-change", s, 1, 180, 320);
    reset(0); current = minimum = maximum = (VkExtent2D){0, 0}; reject("zero-extent", NVN_GPU_E_REVOKED, NULL);
    reset(1); window.width = 0; reject("zero-window", NVN_GPU_E_REVOKED, NULL);
    reset(0); transform = VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR; supported = transform;
    reject("mirror", NVN_GPU_E_UNSUPPORTED, "preTransform");
    reset(0); transform = VK_SURFACE_TRANSFORM_INHERIT_BIT_KHR; supported = transform;
    reject("inherit", NVN_GPU_E_UNSUPPORTED, "preTransform");
    reset(0); transform = (VkSurfaceTransformFlagBitsKHR)(VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR);
    supported |= transform; reject("multiple-transform-bits", NVN_GPU_E_UNSUPPORTED, "preTransform");
    zero_then_restore(0); zero_then_restore(1);
    rotated_case(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, 0);
    rotated_case(VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR, 0);
    rotated_case(VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR, 0);
    rotated_case(VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR, 1);
    nvn_gpu_view_release(source); nvn_gpu_tex_release(tex);
    nvn_gpu_view_release(srgb_source); nvn_gpu_tex_release(srgb_tex);
    GPU(nvn_gpu_close(5000000000ull, &error)); REQUIRE(!s2a_vk_device_destroy(&device, 1));
    printf("wsi-extent cases=%u failures=%u real_presents=%u\n", cases, failures, presented);
    printf("wsi-pixels cases=%u bad=%u\n", pixel_cases, pixel_bad);
    const uint64_t single_pass_after = s2a_vk_wsi_single_pass_hits();
    const uint64_t hits = single_pass_after - single_pass_before;
    printf("wsi-single-pass expected=%u actual=%llu\n", single_pass_expected, (unsigned long long)hits);
    printf("wsi-linear cases=%u bad=%u\n", linear_cases, linear_bad);
    return failures || pixel_bad || pixel_cases != 11 || hits != single_pass_expected ||
           linear_bad || linear_cases != expect_linear ? 1 : 0;
}
