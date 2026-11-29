// nvn_gpu_* 上屏部分（由 backend_vulkan.c include）：交换链、取图、把源视图贴进取到的图并呈现。
// 不含任何平台调用：窗口 → VkSurfaceKHR 由平台件 nvn_plat_vk_surface_create 给，窗口尺寸由 nvn_plat_window_size 给。
// 呈现用后端自己的内部段：与游戏的段走同一把提交锁，所以在 GPU 上排在此前已提交的段之后；
// 内部段不占时间线上的值，完成后只做资源回收。
#include "nvn_plat_vk.h"
#include "nvn_plat.h"
#include "backend_vulkan_timing.h"

struct nvn_gpu_surface_s {
    void *native;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat format;
    VkColorSpaceKHR color_space;
    VkImage encoded;                         // sRGB 缩放后按位复制到非线性 UNORM 交换链，避免丢掉编码
    VkDeviceMemory encoded_mem;
    VkImage upright;
    VkDeviceMemory upright_mem;
    VkImageView upright_view;
    struct { VkImageView view; VkFramebuffer fb; } *present_targets;
    VkExtent2D extent, logical_extent;
    VkSurfaceTransformFlagBitsKHR pretransform;
    uint32_t nimages;
    VkImage *images;
    VkSemaphore *acquire;   // 每次取图用下一把：一把信号量在被对应的呈现段等掉之前不能再交给取图
    VkSemaphore *rendered;      // 每张图一把：呈现段完成时发，vkQueuePresentKHR 等
    uint32_t acquire_next;
    unsigned char *acquire_pending;             // 每槽一字节：取图发过、还没被呈现段等掉；不受 32 位掩码限制
    uint64_t *acquire_waiter;                   // 每槽：最后一个等这把信号量的呈现段序号（g.wsi_seq）；0 = 没有
    uint64_t gen;                               // 0 = 已撤销
    int outdated;
    int64_t held;                                   // 取了没呈现、留作下次取图结果的那张（没有就是 -1）
    uint32_t held_sem;
    uint64_t presents;
    struct wsi_timing timing;
    uint64_t fbp_t0, fbp_last[3]; uint32_t fbp_frames;   // 反馈快照池 5 秒读数（wsi_fbpool_report）：窗口起点、上次读到的累计值、窗口内帧数
    VkSurfaceTransformFlagBitsKHR built_transform;   // 建链时表面方向；有效尺寸在 extent（见 wsi_suboptimal_stale）
    uint32_t subopt_n;
};

// 反馈快照池读数（缺省常开、只计数）：跟「分时（实际上屏）」同一个 5 秒节拍，紧挨着打一行，正式包 logcat 也能直接看到每帧新建几张快照图。
//   新建 = 每帧还在 vkAllocateMemory 建整图的快照数（池子起作用后稳态应接近 0）；命中 = 从池里取；淘汰 = 超上限销毁。只由上屏线程调用。
static void wsi_fbpool_report(struct nvn_gpu_surface_s *s, uint64_t now) {
    s->fbp_frames++;
    if (!s->fbp_t0) { s->fbp_t0 = now; uint64_t st[5]; nvn_vk_fbpool_stat(st); memcpy(s->fbp_last, st, sizeof s->fbp_last); s->fbp_frames = 0; return; }
    if (now < s->fbp_t0 || now - s->fbp_t0 < 5000000000ull) return;
    uint64_t st[5]; nvn_vk_fbpool_stat(st);
    const double fr = s->fbp_frames ? (double)s->fbp_frames : 1.0;
    char b[256];
    snprintf(b, sizeof b, "反馈快照池（每帧，近 %u 帧）：新建 %.2f 张、池命中 %.2f 张、淘汰 %.2f 张；池里现有 %llu 张 %llu MB（上限 %llu MB）",
             s->fbp_frames, (double)(st[0] - s->fbp_last[0]) / fr, (double)(st[1] - s->fbp_last[1]) / fr, (double)(st[2] - s->fbp_last[2]) / fr,
             (unsigned long long)st[3], (unsigned long long)(st[4] >> 20), (unsigned long long)(g_fbpool_cap >> 20));
    nvn_plat_log(NVN_PLAT_LOG_INFO, "present", b);
    memcpy(s->fbp_last, st, sizeof s->fbp_last); s->fbp_t0 = now; s->fbp_frames = 0;
}

// 建链与次优检查必须用同一套几何：UINT32_MAX 是「由窗口定尺寸」，不能拿哨兵值判 resize。
// 固定 currentExtent 是 consumer 的首选尺寸；Android 的窗口查询可能已是 buffer geometry，不能反过来覆盖它。
static int wsi_quarter_turn(VkSurfaceTransformFlagBitsKHR transform) {
    return transform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR || transform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR;
}

static nvn_gpu_rc wsi_geometry(struct nvn_gpu_surface_s *s, const VkSurfaceCapabilitiesKHR *caps, VkExtent2D *out,
                               VkSurfaceTransformFlagBitsKHR *pretransform, nvn_gpu_err *err) {
    const VkSurfaceTransformFlagBitsKHR current = caps->currentTransform;
    if ((current != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR && current != VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR &&
         !wsi_quarter_turn(current)) || !(caps->supportedTransforms & current))
        return fail(err, NVN_GPU_E_UNSUPPORTED, "surface preTransform 不支持（current=0x%x supported=0x%x）",
                    (unsigned)current, (unsigned)caps->supportedTransforms);
    *pretransform = caps->supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ?
                    VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : current;
    // 已接着的窗口暂时没有绘制面积，不等于 surface 已丢失；保留代际，尺寸恢复后还可 rebuild。
    int unavailable = s->gen ? NVN_GPU_E_OUTDATED : NVN_GPU_E_REVOKED;
    VkExtent2D ext = caps->currentExtent;
    if (ext.width == UINT32_MAX && ext.height == UINT32_MAX) {
        if (!nvn_plat_window_size(s->native, &ext.width, &ext.height) || !ext.width || !ext.height)
            return fail(err, unavailable, "窗口没有尺寸");
    }
    // 0 不是未定义尺寸，也不是无限上限（与 maxImageCount 的 0 不同）。最小化的 surface 可以报 max=(0,0)。
    if (!ext.width || !ext.height || !caps->maxImageExtent.width || !caps->maxImageExtent.height)
        return fail(err, unavailable, "表面没有可建交换链的非零尺寸");
    // Android 的 currentExtent 是窗口方向；90/270 度交换链仍以设备自然方向分配。
    if (wsi_quarter_turn(*pretransform)) ext = (VkExtent2D){ext.height, ext.width};
    if (ext.width < caps->minImageExtent.width) ext.width = caps->minImageExtent.width;
    if (ext.height < caps->minImageExtent.height) ext.height = caps->minImageExtent.height;
    if (ext.width > caps->maxImageExtent.width) ext.width = caps->maxImageExtent.width;
    if (ext.height > caps->maxImageExtent.height) ext.height = caps->maxImageExtent.height;
    *out = ext;
    return rc(NVN_GPU_OK);
}

// 取图 / 呈现回「次优」（VK_SUBOPTIMAL_KHR）时要不要重建交换链。
// 安卓上交换链按不旋转建（preTransform = IDENTITY，由系统的显示引擎去转），横屏时表面的当前方向是转过的，于是**每一次**呈现都回「次优」。
// 原先见「次优」就标过期、下一帧整条重建——重建前还要等在途的段全做完——等于每帧排空一次显卡再建一次交换链
// （真机：一局 7800 帧里「建交换链」7579 次；游戏不等显卡的时候，等待原样出现在呈现里 11–14 毫秒）。
// 「次优」只在表面的方向或尺寸相对建链时真的变了才值得重建；没变就照用。每 30 次「次优」问一次表面（第一次就问）。
static int wsi_suboptimal_stale(struct nvn_gpu_surface_s *s) {
    if (s->subopt_n++ % 30) return 0;
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.phys, s->surface, &caps) != VK_SUCCESS) return 1;
    VkExtent2D ext;
    VkSurfaceTransformFlagBitsKHR pretransform;
    if (!nvn_gpu_ok(wsi_geometry(s, &caps, &ext, &pretransform, NULL))) return 1;
    return caps.currentTransform != s->built_transform || pretransform != s->pretransform ||
           ext.width != s->extent.width || ext.height != s->extent.height;
}
static struct nvn_gpu_surface_s *g_surface;    // 一个后端同时只接一个面

// 取图发过而没被等掉的信号量不能直接销毁（VUID-vkDestroySemaphore-semaphore-05149）：提交一个只等它的空批次把它消费掉
static void wsi_consume_acquired(struct nvn_gpu_surface_s *s) {
    for (uint32_t i = 0; i < s->nimages + 1; i++) {
        if (!s->acquire_pending || !s->acquire || !s->acquire_pending[i] || !s->acquire[i]) continue;
        VkFenceCreateInfo fi; memset(&fi, 0, sizeof fi); fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkFence f = VK_NULL_HANDLE;
        if (vkCreateFence(g.d, &fi, NULL, &f) != VK_SUCCESS) continue;
        VkPipelineStageFlags st = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si; memset(&si, 0, sizeof si);
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; si.waitSemaphoreCount = 1; si.pWaitSemaphores = &s->acquire[i]; si.pWaitDstStageMask = &st;
        pthread_mutex_lock(&g_submit_mu);
        VkResult r = vkQueueSubmit(g.queue, 1, &si, f);
        pthread_mutex_unlock(&g_submit_mu);
        if (r == VK_SUCCESS) s2a_vk_wait_fences(g.d, 1, &f, 2000000000ull);
        vkDestroyFence(g.d, f, NULL);
    }
    if (s->acquire_pending) memset(s->acquire_pending, 0, (size_t)s->nimages + 1);
    // 最后一次呈现对「呈现信号量」的等待要到队列空了才算结束：之后才能销毁那把信号量
    pthread_mutex_lock(&g_submit_mu);
    vkQueueWaitIdle(g.queue);
    pthread_mutex_unlock(&g_submit_mu);
}

static void wsi_destroy_swapchain(struct nvn_gpu_surface_s *s) {
    wsi_consume_acquired(s);
    pthread_mutex_lock(&g_easu_mu);
    easu_fb_clear_locked();   // EASU 的帧缓冲可能引用旧交换链或旧合成图
    pthread_mutex_unlock(&g_easu_mu);
    for (uint32_t i = 0; s->present_targets && i < s->nimages; i++) {
        if (s->present_targets[i].fb) vkDestroyFramebuffer(g.d, s->present_targets[i].fb, NULL);
        if (s->present_targets[i].view) vkDestroyImageView(g.d, s->present_targets[i].view, NULL);
    }
    free(s->present_targets); s->present_targets = NULL;
    if (s->upright_view) vkDestroyImageView(g.d, s->upright_view, NULL);
    if (s->upright) vkDestroyImage(g.d, s->upright, NULL);
    if (s->upright_mem) vkFreeMemory(g.d, s->upright_mem, NULL);
    s->upright_view = VK_NULL_HANDLE; s->upright = VK_NULL_HANDLE; s->upright_mem = VK_NULL_HANDLE;
    // 所有呈现段已排空；独立显存不经过贴图对象的 g_mu（close 调用者已持这把锁）。
    if (s->encoded) vkDestroyImage(g.d, s->encoded, NULL);
    if (s->encoded_mem) vkFreeMemory(g.d, s->encoded_mem, NULL);
    s->encoded = VK_NULL_HANDLE; s->encoded_mem = VK_NULL_HANDLE;
    // 先销毁交换链再销毁信号量：取图发过、还没被呈现段等掉的信号量，要等它所属的交换链没了才算用完
    if (s->swapchain) { vkDestroySwapchainKHR(g.d, s->swapchain, NULL); s->swapchain = VK_NULL_HANDLE; }
    for (uint32_t i = 0; i < s->nimages + 1; i++) if (s->acquire && s->acquire[i]) { vkDestroySemaphore(g.d, s->acquire[i], NULL); s->acquire[i] = VK_NULL_HANDLE; }
    for (uint32_t i = 0; i < s->nimages; i++) if (s->rendered && s->rendered[i]) { vkDestroySemaphore(g.d, s->rendered[i], NULL); s->rendered[i] = VK_NULL_HANDLE; }
    free(s->images); free(s->acquire); free(s->rendered); free(s->acquire_pending); free(s->acquire_waiter);
    s->images = NULL; s->acquire = NULL; s->rendered = NULL; s->acquire_pending = NULL; s->acquire_waiter = NULL;
    s->nimages = 0; s->held = -1; s->acquire_next = 0;
}

// 取图前：这把信号量上一次被哪个呈现段等，那一段的栅栏要先被 worker 等到（g.wsi_done 追上它的序号）才能再交给取图。
// 「轮着用 nimages + 1 把」只保证 GPU 上大概率早做完了，不保证主机已经看到那次等待完成：worker 落后（CPU 忙、
// 前面有慢段）时第 nimages + 2 次取图就会把还挂着等待的信号量交给驱动（VUID-vkAcquireNextImageKHR-semaphore-01779，
// 规范上的未定义行为，不只是校验层的说法）。正常节拍下 worker 早就等完了，这里只是查一次数；落后时有界地等它。
// 0 = 可以用；-1 = 到时限还没等到（按「没有空闲的交换链图」处理，这一帧不取图）。
static int wsi_wait_acquire_free(uint64_t seq, uint64_t timeout_ns) {
    if (!seq) return 0;
    uint64_t deadline = add_sat(now_ns(), timeout_ns);
    int ok = 1;
    pthread_mutex_lock(&g_mu);
    while (g.wsi_done < seq && !g.device_lost && !g.stop) {
        uint64_t now = now_ns();
        if (now >= deadline) { ok = 0; break; }
        struct timespec ts; deadline_after(&ts, deadline - now);
        pthread_cond_timedwait(&g_cv, &g_mu, &ts);
    }
    if (g.wsi_done < seq && (g.device_lost || g.stop)) ok = 0;
    pthread_mutex_unlock(&g_mu);
    return ok ? 0 : -1;
}

// 等内部段与游戏段都执行完：之后销毁交换链 / 信号量才合法。0 = 等到了。
static int wsi_wait_drained(uint64_t timeout_ns) {
    uint64_t deadline = add_sat(now_ns(), timeout_ns);
    int ok = 1;
    pthread_mutex_lock(&g_mu);
    while (g.qhead || g.busy) {
        uint64_t now = now_ns();
        if (now >= deadline) { ok = 0; break; }
        struct timespec ts; deadline_after(&ts, deadline - now);
        pthread_cond_timedwait(&g_cv, &g_mu, &ts);
    }
    pthread_mutex_unlock(&g_mu);
    return ok ? 0 : -1;
}

static void wsi_close_locked(void) {   // nvn_gpu_close 在在途段清空后调（持 g_mu）
    struct nvn_gpu_surface_s *s = g_surface;
    if (!s) return;
    wsi_destroy_swapchain(s);
    if (s->surface) vkDestroySurfaceKHR(g.dev->instance, s->surface, NULL);
    g_surface = NULL;
    free(s);
}

static nvn_gpu_rc wsi_build(struct nvn_gpu_surface_s *s, nvn_gpu_err *err) {
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.phys, s->surface, &caps) != VK_SUCCESS) return fail(err, NVN_GPU_E_REVOKED, "取不到表面能力（窗口已不在）");
    VkSurfaceFormatKHR fmts[64]; uint32_t nf = 64;
    VkResult fr = vkGetPhysicalDeviceSurfaceFormatsKHR(g.phys, s->surface, &nf, fmts);
    if ((fr != VK_SUCCESS && fr != VK_INCOMPLETE) || !nf) return fail(err, NVN_GPU_E_UNSUPPORTED, "表面没有可用格式");
    VkSurfaceFormatKHR pick = fmts[0];
    for (uint32_t i = 0; i < nf; i++) if (fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR && (fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM || fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM)) { pick = fmts[i]; break; }
    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(g.phys, pick.format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) || !(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return fail(err, NVN_GPU_E_UNSUPPORTED, "交换链格式 %d 不能当拷贝目标", (int)pick.format);
    VkExtent2D ext;
    VkSurfaceTransformFlagBitsKHR pretransform;
    nvn_gpu_rc geometry = wsi_geometry(s, &caps, &ext, &pretransform, err);
    if (!nvn_gpu_ok(geometry)) return geometry;
    if (pretransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR &&
        (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ||
         (fp.optimalTilingFeatures & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) !=
         (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)))
        return fail(err, NVN_GPU_E_UNSUPPORTED, "preTransform 的交换链格式 %d 不能采样或当颜色附件", (int)pick.format);
    uint32_t n = caps.minImageCount == UINT32_MAX ? UINT32_MAX : caps.minImageCount + 1; if (n < 3) n = 3;
    { int extra = nvn_plat_flag("nvk_swap_extra", 0); if (extra > 0 && extra <= 4 && n <= UINT32_MAX - (uint32_t)extra) n += (uint32_t)extra;   // 诊断：多要几张窗口图，看取图的等待是不是交换链反压
      if (caps.maxImageCount && n > caps.maxImageCount) n = caps.maxImageCount;
      char b[160]; snprintf(b, sizeof b, "交换链：驱动最少 %u 张、最多 %u 张，要 %u 张", caps.minImageCount, caps.maxImageCount, n); nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
    if (caps.maxImageCount && n > caps.maxImageCount) n = caps.maxImageCount;
    VkSwapchainCreateInfoKHR ci; memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    ci.surface = s->surface; ci.minImageCount = n; ci.imageFormat = pick.format; ci.imageColorSpace = pick.colorSpace;
    ci.imageExtent = ext; ci.imageArrayLayers = 1; ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = pretransform;
    ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                      : (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR
                      : (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha & (~caps.supportedCompositeAlpha + 1));
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR; ci.clipped = VK_TRUE;
    ci.oldSwapchain = s->swapchain;
    VkSwapchainKHR nsc = VK_NULL_HANDLE;
    VkResult r = vkCreateSwapchainKHR(g.d, &ci, NULL, &nsc);
    // vkCreateSwapchainKHR 带 oldSwapchain 时旧链即退休（失败也一样）；此前已排空，连同旧数组一起回收。
    if (s->swapchain || s->nimages) wsi_destroy_swapchain(s);
    if (r != VK_SUCCESS) return fail(err, r == VK_ERROR_SURFACE_LOST_KHR || r == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR ? NVN_GPU_E_REVOKED : NVN_GPU_E_UNSUPPORTED, "vkCreateSwapchainKHR 失败（%d）", (int)r);
    s->swapchain = nsc; s->format = pick.format; s->color_space = pick.colorSpace; s->extent = ext;
    s->pretransform = pretransform;
    s->logical_extent = wsi_quarter_turn(pretransform) ? (VkExtent2D){ext.height, ext.width} : ext;
    // minImageCount 是下限，不是返回张数。先问实际张数；枚举期间变多则重新问，绝不接受部分句柄。
    VkResult ir = VK_INCOMPLETE;
    uint32_t ni = 0;
    for (unsigned attempt = 0; attempt < 8; attempt++) {
        ni = 0;
        ir = vkGetSwapchainImagesKHR(g.d, nsc, &ni, NULL);
        if (ir != VK_SUCCESS || !ni || ni == UINT32_MAX) break; // acquire 另需一槽
        VkImage *images = calloc(ni, sizeof *images);
        if (!images) { wsi_destroy_swapchain(s); return fail(err, NVN_GPU_E_OOM, "交换链图数组分配失败"); }
        uint32_t capacity = ni;
        ir = vkGetSwapchainImagesKHR(g.d, nsc, &ni, images);
        if (ir == VK_SUCCESS && ni && ni <= capacity) { s->images = images; break; }
        free(images);
        if (ir != VK_INCOMPLETE) break;
    }
    if (!s->images) { wsi_destroy_swapchain(s); return fail(err, NVN_GPU_E_UNSUPPORTED, "取不到完整交换链图（%d）", (int)ir); }
    s->nimages = ni;
    s->acquire = calloc((size_t)ni + 1, sizeof *s->acquire);
    s->rendered = calloc(ni, sizeof *s->rendered);
    s->acquire_pending = calloc((size_t)ni + 1, sizeof *s->acquire_pending);
    s->acquire_waiter = calloc((size_t)ni + 1, sizeof *s->acquire_waiter);
    if (!s->acquire || !s->rendered || !s->acquire_pending || !s->acquire_waiter) { wsi_destroy_swapchain(s); return fail(err, NVN_GPU_E_OOM, "交换链信号量数组分配失败"); }
    VkSemaphoreCreateInfo si; memset(&si, 0, sizeof si); si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (uint32_t i = 0; i < ni + 1; i++) if (!s->acquire[i] && vkCreateSemaphore(g.d, &si, NULL, &s->acquire[i]) != VK_SUCCESS) { wsi_destroy_swapchain(s); return fail(err, NVN_GPU_E_OOM, "信号量创建失败"); }
    for (uint32_t i = 0; i < ni; i++) if (!s->rendered[i] && vkCreateSemaphore(g.d, &si, NULL, &s->rendered[i]) != VK_SUCCESS) { wsi_destroy_swapchain(s); return fail(err, NVN_GPU_E_OOM, "信号量创建失败"); }
    s->held = -1; s->outdated = 0; s->acquire_next = 0;
    s->built_transform = caps.currentTransform; s->subopt_n = 0;
    wsi_timing_init(&s->timing, g.d, nvn_plat_flag("display_timing", 0) == 1, g.dev->has_display_timing);
    return rc(NVN_GPU_OK);
}

nvn_gpu_rc nvn_gpu_surface_attach(void *native, nvn_gpu_surface *out, nvn_gpu_err *err) {
    if (!out) return fail(err, NVN_GPU_E_ARG, "out 为空");
    *out = NULL;
    if (!g_open || !session_accepting()) return fail(err, NVN_GPU_E_STOPPED, "后端未打开");
    if (g_surface) return fail(err, NVN_GPU_E_ORDER, "已经接着一个面");
    if (!native) return fail(err, NVN_GPU_E_ARG, "窗口为空");
    struct nvn_gpu_surface_s *s = calloc(1, sizeof *s);
    if (!s) return fail(err, NVN_GPU_E_OOM, "面结构分配失败");
    s->native = native; s->held = -1;
    VkResult r = nvn_plat_vk_surface_create(g.dev->instance, native, &s->surface);
    if (r != VK_SUCCESS || !s->surface) { free(s); return fail(err, NVN_GPU_E_UNSUPPORTED, "平台建表面失败（%d）", (int)r); }
    VkBool32 can = VK_FALSE;
    if (vkGetPhysicalDeviceSurfaceSupportKHR(g.phys, g.dev->queue_family, s->surface, &can) != VK_SUCCESS || !can) {
        vkDestroySurfaceKHR(g.dev->instance, s->surface, NULL); free(s);
        return fail(err, NVN_GPU_E_UNSUPPORTED, "图形队列族不能向这个表面呈现");
    }
    nvn_gpu_rc b = wsi_build(s, err);
    if (!nvn_gpu_ok(b)) { vkDestroySurfaceKHR(g.dev->instance, s->surface, NULL); free(s); return b; }
    s->gen = 1;
    g_surface = s; *out = s;
    return rc(NVN_GPU_OK);
}

nvn_gpu_rc nvn_gpu_surface_rebuild(nvn_gpu_surface s, nvn_gpu_err *err) {
    if (!s || !s->gen) return fail(err, NVN_GPU_E_REVOKED, "面已撤销");
    if (wsi_wait_drained(2000000000ull)) return fail(err, NVN_GPU_E_TIMEOUT, "在途的段没有完成，不能换交换链");
    uint64_t gen = s->gen;
    // 先消费旧取图信号；wsi_build 建新链后回收旧链与数组，新链使用全新的信号量。
    wsi_consume_acquired(s);
    s->outdated = 1;
    nvn_gpu_rc b = wsi_build(s, err);
    if (!nvn_gpu_ok(b)) { if (b.code == NVN_GPU_E_REVOKED) s->gen = 0; return b; }
    s->gen = gen + 1;
    return rc(NVN_GPU_OK);
}

uint64_t nvn_gpu_surface_gen(nvn_gpu_surface s) { return s ? s->gen : 0; }

nvn_gpu_rc nvn_gpu_surface_detach(nvn_gpu_surface s, uint64_t timeout_ns, nvn_gpu_err *err) {
    if (!s) return rc(NVN_GPU_OK);
    if (wsi_wait_drained(timeout_ns)) return fail(err, NVN_GPU_E_TIMEOUT, "最后一帧的呈现段没有完成证明");
    wsi_destroy_swapchain(s);
    if (s->surface) vkDestroySurfaceKHR(g.dev->instance, s->surface, NULL);
    if (g_surface == s) g_surface = NULL;
    s->gen = 0;
    free(s);
    return rc(NVN_GPU_OK);
}

nvn_gpu_rc nvn_gpu_drawable_acquire(nvn_gpu_surface s, uint64_t timeout_ns, void *plat_frame, nvn_gpu_drawable *out, nvn_gpu_err *err) {
    (void)plat_frame;
    if (out) memset(out, 0, sizeof *out);
    if (!s || !out) return fail(err, NVN_GPU_E_ARG, "参数为空");
    if (!s->gen) return fail(err, NVN_GPU_E_REVOKED, "面已撤销");
    if (s->outdated || !s->swapchain) return fail(err, NVN_GPU_E_OUTDATED, "交换链已过期，先重建");
    uint32_t idx, sem;
    if (s->held >= 0) { idx = (uint32_t)s->held; sem = s->held_sem; s->held = -1; }   // 上次取了没呈现的那张
    else {
        sem = s->acquire_next;
        if (sem > s->nimages) return fail(err, NVN_GPU_E_ORDER, "取图信号量下标越界");
        struct timespec q0, q1; clock_gettime(CLOCK_MONOTONIC, &q0);
        if (wsi_wait_acquire_free(s->acquire_waiter[sem], timeout_ns)) return fail(err, NVN_GPU_E_TIMEOUT, "上一次等这把取图信号量的呈现段还没确认完成");
        VkResult r = vkAcquireNextImageKHR(g.d, s->swapchain, timeout_ns, s->acquire[sem], VK_NULL_HANDLE, &idx);
        clock_gettime(CLOCK_MONOTONIC, &q1); __atomic_fetch_add(&g_acq_ns, (uint64_t)(q1.tv_sec - q0.tv_sec) * 1000000000ull + (uint64_t)q1.tv_nsec - (uint64_t)q0.tv_nsec, __ATOMIC_RELAXED);
        if (r == VK_TIMEOUT || r == VK_NOT_READY) return fail(err, NVN_GPU_E_TIMEOUT, "没有空闲的交换链图");
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { s->outdated = 1; return fail(err, NVN_GPU_E_OUTDATED, "交换链已过期"); }
        if (r == VK_ERROR_SURFACE_LOST_KHR) { s->gen = 0; return fail(err, NVN_GPU_E_REVOKED, "表面已丢失"); }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return fail(err, r == VK_ERROR_DEVICE_LOST ? NVN_GPU_E_DEVICE : NVN_GPU_E_UNSUPPORTED, "vkAcquireNextImageKHR 失败（%d）", (int)r);
        if (r == VK_SUBOPTIMAL_KHR && wsi_suboptimal_stale(s)) s->outdated = 2;   // 表面真变了：这张还能用，呈现之后要重建
        s->acquire_pending[sem] = 1;
        s->acquire_next = (s->acquire_next + 1) % (s->nimages + 1);
    }
    if (idx >= s->nimages || sem > s->nimages) {
        // 成功取图已发信号，保留 pending 让重建 / 拆除消费；不把坏下标交给 GPU。
        s->outdated = 1;
        return fail(err, NVN_GPU_E_OUTDATED, "交换链取图下标越界（%u / %u）", idx, s->nimages);
    }
    out->view = NULL; out->w = s->logical_extent.width; out->h = s->logical_extent.height; out->nvn_format = 0; out->gen = s->gen;
    out->token = (uint64_t)idx | ((uint64_t)sem + 1) << 32;
    return rc(NVN_GPU_OK);
}

void nvn_gpu_drawable_release(nvn_gpu_surface s, const nvn_gpu_drawable *dr) {
    if (!s || !dr || !(dr->token >> 32) || dr->gen != s->gen) return;
    uint32_t idx = (uint32_t)dr->token, sem = (uint32_t)(dr->token >> 32) - 1;
    if (idx >= s->nimages || sem > s->nimages) return;
    s->held = idx; s->held_sem = sem;   // 留作下次取图的结果
}

static void wsi_swap_barrier2(struct nvn_gpu_cmd_s *c, VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to,
                              VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
    VkImageMemoryBarrier2KHR b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR,
        .srcStageMask = ss, .srcAccessMask = sa,
        .dstStageMask = ds, .dstAccessMask = da,
        .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkDependencyInfoKHR di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b };
    sync2_note_stages(ss, ds);
    CLOSED_BARRIER2(c, cb, &di);
}
static void wsi_swap_barrier(struct nvn_gpu_cmd_s *c, VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
    if (g.sync2_on) {
        wsi_swap_barrier2(c, cb, img, from, to, sync2_stage_from_v1(ss, sa), (VkAccessFlags2)sa,
                          sync2_stage_from_v1(ds, da), (VkAccessFlags2)da);
        return;
    }
    VkImageMemoryBarrier b; memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER; b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = img;
    b.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.srcAccessMask = sa; b.dstAccessMask = da;
    CLOSED_BARRIER1(c, cb, ss, ds, 0, 0, NULL, 0, NULL, 1, &b);
}

// vkCmdBlitImage 会解码 sRGB 源。非线性 UNORM 交换链要求编码后的字节，直接 blit 会把线性值交给显示器。
// 在相同通道布局的 sRGB 中间图上缩放（解码、过滤、重新编码），再 copy 原始字节；UNORM 源保持原路径。
static nvn_gpu_rc wsi_compose_image(VkExtent2D extent, VkFormat format, VkImageUsageFlags usage,
                                    VkImage *out_image, VkDeviceMemory *out_memory, nvn_gpu_err *err) {
    VkImageCreateInfo ci = {0}; ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = format;
    ci.extent = (VkExtent3D){extent.width, extent.height, 1};
    ci.mipLevels = ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = usage;
    VkImage image = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE;
    VkResult r = vkCreateImage(g.d, &ci, NULL, &image);
    if (r != VK_SUCCESS) return fail(err, NVN_GPU_E_OOM, "上屏合成中间图创建失败（%d）", (int)r);
    VkMemoryRequirements req; vkGetImageMemoryRequirements(g.d, image, &req);
    uint32_t type = s2a_vk_memory_type(g.dev, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL);
    if (type == UINT32_MAX) type = s2a_vk_memory_type(g.dev, req.memoryTypeBits, 0, NULL);
    VkMemoryAllocateInfo ai = {0}; ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size; ai.memoryTypeIndex = type;
    r = type == UINT32_MAX ? VK_ERROR_FEATURE_NOT_PRESENT : vkAllocateMemory(g.d, &ai, NULL, &memory);
    if (r == VK_SUCCESS) r = vkBindImageMemory(g.d, image, memory, 0);
    if (r != VK_SUCCESS) {
        vkDestroyImage(g.d, image, NULL); if (memory) vkFreeMemory(g.d, memory, NULL);
        return fail(err, NVN_GPU_E_OOM, "上屏合成中间显存绑定失败（%d）", (int)r);
    }
    *out_image = image; *out_memory = memory;
    return rc(NVN_GPU_OK);
}

static nvn_gpu_rc wsi_encoded_target(struct nvn_gpu_surface_s *s, nvn_gpu_err *err) {
    if (s->encoded) return rc(NVN_GPU_OK);
    VkFormat format = s->format == VK_FORMAT_B8G8R8A8_UNORM ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_R8G8B8A8_SRGB;
    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(g.phys, format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
        return fail(err, NVN_GPU_E_UNSUPPORTED, "上屏编码中间格式 %d 不支持缩放目标", (int)format);
    return wsi_compose_image(s->logical_extent, format, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                             &s->encoded, &s->encoded_mem, err);
}

static VkResult wsi_compose_view(VkImage image, VkFormat format, VkImageView *view) {
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    return vkCreateImageView(g.d, &vi, NULL, view);
}

// 每张交换链图一个帧缓冲；换代先排空呈现段，再拆帧缓冲和视图。
static nvn_gpu_rc wsi_prepare_present_target(struct nvn_gpu_surface_s *s, uint32_t idx,
                                            enum present_pipe mode, nvn_gpu_err *err) {
    if (!s->present_targets) s->present_targets = calloc(s->nimages, sizeof *s->present_targets);
    if (!s->present_targets) return fail(err, NVN_GPU_E_OOM, "呈现帧缓冲数组分配失败");
    pthread_mutex_lock(&g_easu_mu);
    int ready = easu_pipelines_locked(s->format, mode);
    pthread_mutex_unlock(&g_easu_mu);
    if (!ready) return fail(err, NVN_GPU_E_UNSUPPORTED, "呈现管线创建失败");
    if (s->present_targets[idx].fb) return rc(NVN_GPU_OK);
    VkImageView *view = &s->present_targets[idx].view;
    if (!*view && wsi_compose_view(s->images[idx], s->format, view) != VK_SUCCESS)
        return fail(err, NVN_GPU_E_OOM, "呈现交换链视图创建失败");
    VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = g_easu.pass,
        .attachmentCount = 1, .pAttachments = view, .width = s->extent.width, .height = s->extent.height, .layers = 1};
    if (vkCreateFramebuffer(g.d, &fi, NULL, &s->present_targets[idx].fb) != VK_SUCCESS)
        return fail(err, NVN_GPU_E_OOM, "呈现帧缓冲创建失败");
    return rc(NVN_GPU_OK);
}

static nvn_gpu_rc wsi_prepare_rotation(struct nvn_gpu_surface_s *s, uint32_t idx, nvn_gpu_err *err) {
    if (!s->upright) {
        nvn_gpu_rc r = wsi_compose_image(s->logical_extent, s->format, VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                       &s->upright, &s->upright_mem, err);
        if (!nvn_gpu_ok(r)) return r;
    }
    if (!s->upright_view && wsi_compose_view(s->upright, s->format, &s->upright_view) != VK_SUCCESS)
        return fail(err, NVN_GPU_E_OOM, "preTransform 合成图视图创建失败");
    return wsi_prepare_present_target(s, idx, PRESENT_ROTATE, err);
}

static void wsi_compose_begin(struct nvn_gpu_cmd_s *c, VkCommandBuffer cb, VkImage dst, int rotate) {
    // 中间图可能还被前一帧的旋转通道读；UNDEFINED 丢内容但不能省掉执行依赖。
    wsi_swap_barrier(c, cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     rotate ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT) : 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                     rotate ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
}

static void wsi_compose_end(struct nvn_gpu_cmd_s *c, VkCommandBuffer cb, VkImage dst, VkImageLayout layout, VkAccessFlags access,
                            VkPipelineStageFlags stage, int rotate) {
    wsi_swap_barrier(c, cb, dst, layout, rotate ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                    access, rotate ? VK_ACCESS_SHADER_READ_BIT : 0, stage,
                    rotate ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
}

static int wsi_compose_rotate(struct nvn_gpu_cmd_s *c, struct nvn_gpu_surface_s *s, uint32_t idx) {
    VkDescriptorSet set;
    if (!alloc_sets(c, &g_easu.dsl, 1, &set, NULL, 0, 0)) return 0;
    VkDescriptorImageInfo img = {g_easu.sampler, s->upright_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &img};
    vkUpdateDescriptorSets(g.d, 1, &wr, 0, NULL);
    VkImage dst = s->images[idx];
    wsi_swap_barrier(c, c->cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    VkRect2D rect = {{0, 0}, s->extent};
    VkViewport viewport = {0, 0, (float)s->extent.width, (float)s->extent.height, 0, 1};
    VkClearValue clear = {.color.float32 = {0, 0, 0, 1}};
    VkRenderPassBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = g_easu.pass,
        .framebuffer = s->present_targets[idx].fb, .renderArea = rect, .clearValueCount = 1, .pClearValues = &clear};
    vkCmdBeginRenderPass(c->cb, &begin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_easu.pipe[PRESENT_ROTATE]);
    vkCmdSetViewport(c->cb, 0, 1, &viewport);
    vkCmdSetScissor(c->cb, 0, 1, &rect);
    vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_easu.layout, 0, 1, &set, 0, NULL);
    _Static_assert(VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR == 2 && VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR == 4 &&
                   VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR == 8, "wsi_rotate.frag transform values");
    const uint32_t transform = (uint32_t)s->pretransform;
    vkCmdPushConstants(c->cb, g_easu.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof transform, &transform);
    vkCmdDraw(c->cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(c->cb);
    wsi_compose_end(c, c->cb, dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0);
    return 1;
}

static int wsi_blit_rects(struct nvn_gpu_view_s *sv, VkExtent2D dstExtent,
                             const int32_t crop[4], const int32_t dstrect[4], struct easu_rects *out) {
    struct nvn_gpu_tex_s *st = sv->tex;
    uint32_t lw = st->w >> sv->base_level, lh = st->h >> sv->base_level;
    if (!lw) lw = 1;
    if (!lh) lh = 1;
    int32_t sx = crop[0], sy = crop[1], sw = crop[2], sh = crop[3];
    if (sw <= 0 || sh <= 0) { sx = 0; sy = 0; sw = (int32_t)lw; sh = (int32_t)lh; }
    int32_t dx = dstrect[0], dy = dstrect[1], dw = dstrect[2], dh = dstrect[3];
    if (dw <= 0 || dh <= 0) { dx = 0; dy = 0; dw = (int32_t)dstExtent.width; dh = (int32_t)dstExtent.height; }
    if (sx < 0 || sy < 0 || (int64_t)sx + sw > lw || (int64_t)sy + sh > lh ||
        dx < 0 || dy < 0 || (int64_t)dx + dw > dstExtent.width || (int64_t)dy + dh > dstExtent.height) return 0;
    *out = (struct easu_rects){lw, lh, sx, sy, sw, sh, dx, dy, dw, dh};
    return 1;
}

static VkClearColorValue wsi_blit_clear_color(void) {
    VkClearColorValue black = {.float32 = {0, 0, 0, 1}};
    { static int bars = -1; if (bars < 0) bars = nvn_plat_flag("nvk_bars", 0);   // 调试：黑边改成品红，截图上一眼分清「没呈现」和「呈现了一张黑图」
      if (bars) { black.float32[0] = 1.0f; black.float32[2] = 1.0f; } }
    return black;
}

static VkFilter wsi_blit_filter(const nvn_gpu_present_desc *d, const VkFormatProperties *fp) {
    return d->filter && (fp->optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
        ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
}

// 先按窗口方向合成；非恒等链把结果留给旋转通道，恒等链直接呈现。
static int wsi_compose_blit(struct nvn_gpu_cmd_s *c, struct nvn_gpu_surface_s *s, uint32_t idx,
                            struct nvn_gpu_tex_s *st, const nvn_gpu_present_desc *d,
                            const VkFormatProperties *fp, int encode) {
    const int rotate = s->pretransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    VkImage dst = rotate ? s->upright : s->images[idx];
    VkImage target = encode ? s->encoded : dst;
    cmd_ref(c, d->src, REF_VIEW);   // 源视图活到呈现段完成（它同时让贴图活着）：后端记录用的是 image，调用方录完就 release 视图也不能把 image 提前拆掉
    image_barrier_xfer(c, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT_KHR);
    if (!rotate && g.sync2_on) {
        wsi_swap_barrier2(c, c->cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          encode ? VK_PIPELINE_STAGE_2_COPY_BIT_KHR : VK_PIPELINE_STAGE_2_CLEAR_BIT_KHR, VK_ACCESS_2_NONE_KHR,
                          encode ? VK_PIPELINE_STAGE_2_COPY_BIT_KHR : VK_PIPELINE_STAGE_2_CLEAR_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR);
        if (encode) wsi_swap_barrier2(c, c->cb, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      VK_PIPELINE_STAGE_2_COPY_BIT_KHR, VK_ACCESS_2_TRANSFER_READ_BIT_KHR,
                                      VK_PIPELINE_STAGE_2_CLEAR_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR);
    } else {
        wsi_compose_begin(c, c->cb, dst, rotate);
        // 下一帧覆盖中间图前，等此前呈现段的 copy 读完；UNDEFINED 仅丢内容，仍需读→写依赖。
        if (encode) wsi_swap_barrier(c, c->cb, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    }
    VkClearColorValue black = wsi_blit_clear_color();
    VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    CLOSED_WORK(c, CLOSED_COPY, vkCmdClearColorImage(c->cb, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &whole));   // 目标矩形外是黑的
    if (g.sync2_on) {
        wsi_swap_barrier2(c, c->cb, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_PIPELINE_STAGE_2_CLEAR_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
                          VK_PIPELINE_STAGE_2_BLIT_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR);
    } else {
        wsi_swap_barrier(c, c->cb, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);   // 清与贴是对同一张图的两次写：之间要有屏障
    }
    struct easu_rects rect;
    const int ok = wsi_blit_rects(d->src, s->logical_extent, d->crop, d->dst, &rect);
    if (ok) {
        const int32_t sx = rect.sx, sy = rect.sy, sw = rect.sw, sh = rect.sh;
        const int32_t dx = rect.dx, dy = rect.dy, dw = rect.dw, dh = rect.dh;
        VkImageBlit bl; memset(&bl, 0, sizeof bl);
        bl.srcSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, d->src->base_level, d->src->base_layer, 1};
        bl.srcOffsets[0] = (VkOffset3D){sx, d->flip_y ? sy + sh : sy, 0}; bl.srcOffsets[1] = (VkOffset3D){sx + sw, d->flip_y ? sy : sy + sh, 1};   // flip_y：两个 y 对调，贴出来上下翻转
        bl.dstSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bl.dstOffsets[0] = (VkOffset3D){dx, dy, 0}; bl.dstOffsets[1] = (VkOffset3D){dx + dw, dy + dh, 1};
        VkFilter filt = wsi_blit_filter(d, fp);
        CLOSED_WORK(c, CLOSED_COPY, vkCmdBlitImage(c->cb, st->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, filt));
    }
    if (encode) {
        if (g.sync2_on) {
            wsi_swap_barrier2(c, c->cb, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              ok ? VK_PIPELINE_STAGE_2_BLIT_BIT_KHR : VK_PIPELINE_STAGE_2_CLEAR_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
                              VK_PIPELINE_STAGE_2_COPY_BIT_KHR, VK_ACCESS_2_TRANSFER_READ_BIT_KHR);
        } else {
            wsi_swap_barrier(c, c->cb, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        }
        VkImageCopy copy = {0};
        copy.srcSubresource = copy.dstSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.extent = (VkExtent3D){s->logical_extent.width, s->logical_extent.height, 1};
        CLOSED_WORK(c, CLOSED_COPY, vkCmdCopyImage(c->cb, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy));
    }
    if (!rotate && g.sync2_on) {
        wsi_swap_barrier2(c, c->cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                          encode ? VK_PIPELINE_STAGE_2_COPY_BIT_KHR : (ok ? VK_PIPELINE_STAGE_2_BLIT_BIT_KHR : VK_PIPELINE_STAGE_2_CLEAR_BIT_KHR),
                          VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR, VK_PIPELINE_STAGE_2_NONE_KHR, VK_ACCESS_2_NONE_KHR);
    } else {
        wsi_compose_end(c, c->cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, rotate);
    }
    image_barrier(c, st, VK_IMAGE_LAYOUT_GENERAL);   // 源图转回常驻布局（见 backend_vulkan.c「图像布局」：别的段一律按 GENERAL 用它）
    return ok;
}

static uint64_t g_wsi_single_pass_hits;
uint64_t s2a_vk_wsi_single_pass_hits(void) { return __atomic_load_n(&g_wsi_single_pass_hits, __ATOMIC_RELAXED); }

static VkRect2D wsi_present_scissor(const struct nvn_gpu_surface_s *s, const struct easu_rects *r) {
    const int32_t w = (int32_t)s->logical_extent.width, h = (int32_t)s->logical_extent.height;
    switch (s->pretransform) {
    case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR:
        return (VkRect2D){{h - r->dy - r->dh, r->dx}, {(uint32_t)r->dh, (uint32_t)r->dw}};
    case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR:
        return (VkRect2D){{w - r->dx - r->dw, h - r->dy - r->dh}, {(uint32_t)r->dw, (uint32_t)r->dh}};
    case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR:
        return (VkRect2D){{r->dy, w - r->dx - r->dw}, {(uint32_t)r->dh, (uint32_t)r->dw}};
    default:
        return (VkRect2D){{r->dx, r->dy}, {(uint32_t)r->dw, (uint32_t)r->dh}};
    }
}

enum wsi_single_fallback {
    WSI_SINGLE_EASU, WSI_SINGLE_FORMAT, WSI_SINGLE_SHAPE, WSI_SINGLE_VIEW_FORMAT,
    WSI_SINGLE_NO_SAMPLED_USAGE, WSI_SINGLE_RECT, WSI_SINGLE_SOURCE_VIEW,
    WSI_SINGLE_TARGET, WSI_SINGLE_SAMPLER, WSI_SINGLE_DESCRIPTORS
};

static int wsi_single_fallback(enum wsi_single_fallback reason, const char *detail) {
    static uint32_t seen;
    const uint32_t bit = 1u << reason;
    if ((__atomic_load_n(&seen, __ATOMIC_RELAXED) & bit) ||
        (__atomic_fetch_or(&seen, bit, __ATOMIC_RELAXED) & bit)) return 0;
    static const char *const names[] = {
        [WSI_SINGLE_EASU] = "easu-eligible",
        [WSI_SINGLE_FORMAT] = "format",
        [WSI_SINGLE_SHAPE] = "source-shape",
        [WSI_SINGLE_VIEW_FORMAT] = "source-view-format",
        [WSI_SINGLE_NO_SAMPLED_USAGE] = "sampled-usage",
        [WSI_SINGLE_RECT] = "rect",
        [WSI_SINGLE_SOURCE_VIEW] = "identity-source-view",
        [WSI_SINGLE_TARGET] = "present-target",
        [WSI_SINGLE_SAMPLER] = "sampler",
        [WSI_SINGLE_DESCRIPTORS] = "descriptors",
    };
    char msg[256];
    snprintf(msg, sizeof msg, "上屏合成：单遍回落 reason=%s%s%s",
             names[reason], detail ? " " : "", detail ? detail : "");
    nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", msg);
    return 0;
}

// blit 取底图的原始通道。RGBX/BGRX 等采样视图会把 X 固定成一，呈现需用恒等视图。
// 普通 2D 首级首层共用随贴图创建的恒等视图，其他范围沿用随源视图保活的恒等形态。
static VkImageView wsi_single_source_view(struct nvn_gpu_view_s *src) {
    if (!src->swizzled) return src->view;
    const struct nvn_gpu_tex_s *st = src->tex;
    if (st->target == NVN_TEXTURE_TARGET_2D && st->sample_format == st->format &&
        !src->base_level && !src->base_layer && st->view) return st->view;
    return view_image_form(src);
}

// 整图 LOAD_OP_CLEAR 只在遍开头做一次，缩放绘制按 scissor 写有效区，旋转合入采样坐标。
static int wsi_compose_single_pass(struct nvn_gpu_cmd_s *c, struct nvn_gpu_surface_s *s, uint32_t idx,
                                   const nvn_gpu_present_desc *d, const VkFormatProperties *fp, int encode) {
    struct nvn_gpu_view_s *src = d->src;
    struct nvn_gpu_tex_s *st = src->tex;
    if (!easu_is_8bit_rgba(st->format) || !easu_is_8bit_rgba(s->format))
        return wsi_single_fallback(WSI_SINGLE_FORMAT, NULL);
    if (st->target == NVN_TEXTURE_TARGET_3D || src->type != VK_IMAGE_VIEW_TYPE_2D ||
        src->aspect != VK_IMAGE_ASPECT_COLOR_BIT)
        return wsi_single_fallback(WSI_SINGLE_SHAPE, NULL);
    if (src->format != st->format || src->p16_remap)
        return wsi_single_fallback(WSI_SINGLE_VIEW_FORMAT, NULL);
    if (!(src->view_usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        return wsi_single_fallback(WSI_SINGLE_NO_SAMPLED_USAGE, NULL);
    struct easu_rects r;
    if (!wsi_blit_rects(src, s->logical_extent, d->crop, d->dst, &r))
        return wsi_single_fallback(WSI_SINGLE_RECT, NULL);
    const VkImageView source_view = wsi_single_source_view(src);
    if (!source_view) return wsi_single_fallback(WSI_SINGLE_SOURCE_VIEW, NULL);
    nvn_gpu_err target_err = {0};
    if (!nvn_gpu_ok(wsi_prepare_present_target(s, idx, PRESENT_SINGLE_PASS, &target_err)))
        return wsi_single_fallback(WSI_SINGLE_TARGET, target_err.why);
    pthread_mutex_lock(&g_easu_mu);
    VkSampler sampler = present_sampler_locked(wsi_blit_filter(d, fp));
    pthread_mutex_unlock(&g_easu_mu);
    if (!sampler) return wsi_single_fallback(WSI_SINGLE_SAMPLER, NULL);
    VkDescriptorSet set;
    if (!alloc_sets(c, &g_easu.dsl, 1, &set, NULL, 0, 0))
        return wsi_single_fallback(WSI_SINGLE_DESCRIPTORS, NULL);
    VkDescriptorImageInfo img = {sampler, source_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &img};
    vkUpdateDescriptorSets(g.d, 1, &wr, 0, NULL);

    const struct {
        float src_origin[2], src_step[2], dst_origin[2], src_mip_size[2], upright_size[2];
        uint32_t transform, encode_srgb;
    } push = {
        .src_origin = {(float)r.sx, (float)(d->flip_y ? r.sy + r.sh : r.sy)},
        .src_step = {(float)r.sw / r.dw, (float)(d->flip_y ? -r.sh : r.sh) / r.dh},
        .dst_origin = {(float)r.dx, (float)r.dy},
        .src_mip_size = {(float)r.lw, (float)r.lh},
        .upright_size = {(float)s->logical_extent.width, (float)s->logical_extent.height},
        .transform = (uint32_t)s->pretransform, .encode_srgb = (uint32_t)encode,
    };
    _Static_assert(sizeof push == 48 && sizeof push <= sizeof(easu_push), "wsi_single_pass.frag push layout");

    cmd_ref(c, src, REF_VIEW);   // 恒等视图归 src 或 st，源引用让两者都活到呈现段结束。
    image_barrier(c, st, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkImage dst = s->images[idx];
    wsi_swap_barrier(c, c->cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    VkViewport viewport = {0, 0, (float)s->extent.width, (float)s->extent.height, 0, 1};
    VkRect2D scissor = wsi_present_scissor(s, &r);
    VkClearValue clear = {.color = wsi_blit_clear_color()};
    VkRenderPassBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = g_easu.pass,
        .framebuffer = s->present_targets[idx].fb, .renderArea = {{0, 0}, s->extent},
        .clearValueCount = 1, .pClearValues = &clear};
    vkCmdBeginRenderPass(c->cb, &begin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_easu.pipe[PRESENT_SINGLE_PASS]);
    vkCmdSetViewport(c->cb, 0, 1, &viewport);
    vkCmdSetScissor(c->cb, 0, 1, &scissor);
    vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_easu.layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(c->cb, g_easu.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push);
    vkCmdDraw(c->cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(c->cb);
    wsi_compose_end(c, c->cb, dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0);
    image_barrier(c, st, VK_IMAGE_LAYOUT_GENERAL);
    return 1;
}

// 可选的上屏 EASU 放大：直接画进交换链图（它本来就带 COLOR_ATTACHMENT 用法）。
// 返回 1 = 已录制；-1 = 自然跳过、未录制；0 = 尝试失败（沿用原诊断与 blit 回退）。
static int wsi_compose_easu(struct nvn_gpu_cmd_s *c, struct nvn_gpu_surface_s *s, uint32_t idx,
                            const nvn_gpu_present_desc *d, int encode) {
    const int rotate = s->pretransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    VkImage dst = rotate ? s->upright : s->images[idx];
    struct easu_rects rect;
    int fit = easu_rects_prepare(d->src, s->logical_extent, d->crop, d->dst, &rect);
    if (fit == EASU_RECT_SKIP) return -1;
    // 整张图先清黑：渲染通道的 CLEAR 只作用于渲染区，dst 之外的边框得自己清（与 blit 路径同一个黑）。
    if (!rotate && g.sync2_on) {
        wsi_swap_barrier2(c, c->cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_PIPELINE_STAGE_2_CLEAR_BIT_KHR, VK_ACCESS_2_NONE_KHR,
                          VK_PIPELINE_STAGE_2_CLEAR_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR);
    } else {
        wsi_compose_begin(c, c->cb, dst, rotate);
    }
    VkClearColorValue black; memset(&black, 0, sizeof black); black.float32[3] = 1.0f;
    if (nvn_plat_flag("nvk_bars", 0)) { black.float32[0] = 1.0f; black.float32[2] = 1.0f; }
    VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    CLOSED_WORK(c, CLOSED_COPY, vkCmdClearColorImage(c->cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &whole));
    if (!rotate && g.sync2_on) {
        wsi_swap_barrier2(c, c->cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_PIPELINE_STAGE_2_CLEAR_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT_KHR, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT_KHR);
    } else {
        wsi_swap_barrier(c, c->cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    }
    if (fit != EASU_RECT_ATTEMPT ||
        !easu_compose(c, dst, s->logical_extent, 0, s->format, d->src, &rect, d->flip_y, s->gen, encode))
        return 0;
    if (!rotate && g.sync2_on) {
        wsi_swap_barrier2(c, c->cb, dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT_KHR, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT_KHR,
                          VK_PIPELINE_STAGE_2_NONE_KHR, VK_ACCESS_2_NONE_KHR);
    } else {
        wsi_compose_end(c, c->cb, dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, rotate);
    }
    return 1;
}

// 保留真实尝试失败的诊断；自然跳过不刷日志，也不跳过 blit 自己的清场/颜色处理。
static int wsi_compose_selected(struct nvn_gpu_cmd_s *c, struct nvn_gpu_surface_s *s, uint32_t idx,
                                struct nvn_gpu_tex_s *st, const nvn_gpu_present_desc *d,
                                const VkFormatProperties *fp, int encode,
                                int elig, int *upscaled) {
    int result = elig ? wsi_compose_easu(c, s, idx, d, encode) : -1;
    if (result == 0) nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", "上屏放大：这次不适用，回落缩放拷贝");
    *upscaled = result > 0;
    return *upscaled ? 1 : wsi_compose_blit(c, s, idx, st, d, fp, encode);
}

nvn_gpu_rc nvn_gpu_present(nvn_gpu_surface s, const nvn_gpu_drawable *dr, const nvn_gpu_present_desc *d, uint64_t ticket,
                           nvn_gpu_presented_fn presented, void *user, nvn_gpu_err *err) {
    nvn_gpu_err local; if (!err) err = &local;
    nvn_gpu_rc out = rc(NVN_GPU_OK);
    nvn_gpu_shown shown = {ticket, NVN_GPU_SHOWN_DROPPED, 0.0};
    nvn_gpu_cmd ch = NULL;
    { static uint64_t np; if (np % 300 == 1) g_draw_tm = nvn_plat_flag("nvk_gputime", 0) != 0;
      const int sample = ++np % 300 == 0;
      if (sample) blend_source_report("periodic");   // force-stop 时以最后一条周期读数为准
      if (sample && g_draw_tm) {   // 诊断读数：见 g_oc
        uint64_t v[OC_N]; for (int i = 0; i < OC_N; i++) v[i] = __atomic_exchange_n(&g_oc[i], 0, __ATOMIC_RELAXED);
        char b[640]; snprintf(b, sizeof b, "对象读数（每帧，近 300 帧）：新建渲染通道 %.1f、帧缓冲 %.1f、命令池 %.1f、描述符池 %.1f；分配描述符集 %.1f 次、写描述符 %.1f 次；遮挡查询 %.1f 个；新建视图 %.1f 个；取窗口图 %.1f 毫秒",
            v[OC_RP] / 300.0, v[OC_FB] / 300.0, v[OC_CPOOL] / 300.0, v[OC_DPOOL] / 300.0, v[OC_DALLOC] / 300.0, v[OC_DWRITE] / 300.0, v[OC_QUERY] / 300.0, v[OC_VIEW] / 300.0, (double)__atomic_exchange_n(&g_acq_ns, 0, __ATOMIC_RELAXED) / 300.0 / 1e6);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
        { static uint64_t last_feedback[5], last_snap[2];
          uint64_t ro = diag_delta(&g_feedback_stats[0], &last_feedback[0]);
          uint64_t cp = diag_delta(&g_feedback_stats[1], &last_feedback[1]);
          uint64_t split = diag_delta(&g_feedback_stats[2], &last_feedback[2]);
          uint64_t loop_draws = diag_delta(&g_feedback_stats[4], &last_feedback[4]);
          uint64_t snew = diag_delta(&g_feedback_snap[0], &last_snap[0]);
          uint64_t sreuse = diag_delta(&g_feedback_snap[1], &last_snap[1]);
          snprintf(b, sizeof b, "只读反馈（每帧，近 300 帧，录制计数）：只读采样 %.2f 笔、反馈环 %.2f 笔、快照拷贝 %.2f 次、重开 %.2f 次、快照图新建 %.2f / 复用 %.2f；nvk_fb_read=%d none_ext=%d nvk_feedback_loop_ext=%d loop_ext=%d",
              ro / 300.0, loop_draws / 300.0, cp / 300.0, split / 300.0, snew / 300.0, sreuse / 300.0, nvn_plat_flag("nvk_fb_read", 0), g.dev->load_store_op_none_enabled, g.feedback_loop_ext, g.dev->attachment_feedback_loop_enabled);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
          static uint64_t last_ls_none[3];
          uint64_t ls_sn = diag_delta(&g_ls_none_stats[0], &last_ls_none[0]);
          uint64_t ls_ln = diag_delta(&g_ls_none_stats[1], &last_ls_none[1]);
          uint64_t ls_dp = diag_delta(&g_ls_none_stats[2], &last_ls_none[2]);
          snprintf(b, sizeof b, "附件 NONE（每帧，近 300 帧）：STORE_NONE %.2f 面、LOAD_NONE %.2f 面、升级重开 0.00 次 / 延迟通道 %.2f 个；nvk_load_store_op_none=%d none_ext=%d",
              ls_sn / 300.0, ls_ln / 300.0, ls_dp / 300.0, nvn_plat_flag("nvk_load_store_op_none", 0), g.dev->load_store_op_none_enabled);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
          uint64_t pskip = diag_delta(&g_feedback_stats[3], &last_feedback[3]);
          snprintf(b, sizeof b, "整池数组读数（每帧，近 300 帧，录制计数）：整池数组与写着的附件重叠而免拷 %.2f 笔；nvk_pool_fb=%d",
              pskip / 300.0, nvn_plat_flag("nvk_pool_fb", 0));
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
          static uint64_t last_push_desc[2];
          uint64_t pd_c = diag_delta(&g_push_desc_stats[0], &last_push_desc[0]);
          uint64_t pd_w = diag_delta(&g_push_desc_stats[1], &last_push_desc[1]);
          snprintf(b, sizeof b, "推描述符（每帧，近 300 帧）：推送 %.1f 次（%.1f 条）；nvk_push_desc=%d push_ext=%d max=%u",
              pd_c / 300.0, pd_w / 300.0, g.push_desc_on, g.dev->push_descriptor_enabled, g.dev->max_push_descriptors);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
          static uint64_t last_s2[4];
          uint64_t s2_0 = diag_delta(&g_sync2_stats[0], &last_s2[0]), s2_1 = diag_delta(&g_sync2_stats[1], &last_s2[1]);
          uint64_t s2_2 = diag_delta(&g_sync2_stats[2], &last_s2[2]), s2_3 = diag_delta(&g_sync2_stats[3], &last_s2[3]);
          snprintf(b, sizeof b, "同步2读数（每帧，近 300 帧）：barrier2 %.1f 次（细传输 %.1f、细顶点索引 %.1f、NONE 阶段 %.1f）；nvk_sync2=%d ext=%d",
              s2_0 / 300.0, s2_1 / 300.0, s2_2 / 300.0, s2_3 / 300.0, g.sync2_on, g.dev->synchronization2_enabled);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
          static uint64_t last_dtpl[4];
          uint64_t dt0 = diag_delta(&g_dtpl_stats[0], &last_dtpl[0]), dt1 = diag_delta(&g_dtpl_stats[1], &last_dtpl[1]);
          uint64_t dt2 = diag_delta(&g_dtpl_stats[2], &last_dtpl[2]), dt3 = diag_delta(&g_dtpl_stats[3], &last_dtpl[3]);
          snprintf(b, sizeof b, "模板更新读数（每帧，近 300 帧）：新建模板 %.2f、模板更新 %.1f 次（%.0f 条描述符）、退回传统写 %.1f 次；nvk_desc_template=%d cap=%d",
              dt0 / 300.0, dt1 / 300.0, dt2 / 300.0, dt3 / 300.0, g.desc_tpl_on, g.dev->desc_update_template_enabled);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
        }
        // 留存读数（#1118）：视图表按存储认视图后，存储在共用表里留着时名下的视图与帧缓冲也留着；看它们在一局里是否有界（取这一刻的现存数，不是窗口平均）
        snprintf(b, sizeof b, "留存读数（取这一刻）：现存后端视图 %llu 个、帧缓冲缓存 %llu / %u 项", (unsigned long long)nvn_vk_dbg_view_stat(0), (unsigned long long)nvn_vk_dbg_view_stat(2), (unsigned)PC_FB_N);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
        // 驱动调用数（每帧）：经过两级回放包装的各类 vkCmd*，按次数从多到少列前 10 类和总数
        { uint64_t c[OP_N], tot = 0; int idx[OP_N];
          for (int i = 0; i < OP_N; i++) { c[i] = __atomic_exchange_n(&g_dq_cnt[i], 0, __ATOMIC_RELAXED); tot += c[i]; idx[i] = i; }
          for (int i = 1; i < OP_N; i++) { int k = idx[i], j = i - 1; while (j >= 0 && c[idx[j]] < c[k]) { idx[j + 1] = idx[j]; j--; } idx[j + 1] = k; }
          size_t o = (size_t)snprintf(b, sizeof b, "驱动调用（每帧，近 300 帧）：共 %.0f 次", tot / 300.0);
          for (int i = 0; i < 10 && i < OP_N && c[idx[i]] && o < sizeof b - 48; i++) if (idx[i] != OP_WRAP) o += (size_t)snprintf(b + o, sizeof b - o, "；%s %.1f", g_dq_names[idx[i]] + (strncmp(g_dq_names[idx[i]], "vkCmd", 5) ? 0 : 5), c[idx[i]] / 300.0);   // 去掉 vkCmd 前缀（暂存填充 fill 没有）
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        if (g_dq_ring && DQ_ON()) {   // 两级回放开着才有这一行：录制线程怎么等活、生产者叫了几次、清空等了多久（nvk_dq_spin / nvk_dq_poll_us / nvk_dq_wake_kb 的 A/B 读数）
          uint64_t s[DQS_N]; for (int i = 0; i < DQS_N; i++) s[i] = __atomic_exchange_n(&g_dq_st[i], 0, __ATOMIC_RELAXED);
          snprintf(b, sizeof b, "两级回放等活读数（每帧，近 300 帧）：录制线程进睡眠 %.1f 次（其中定时醒 %.1f 次、醒来有活 %.1f 次）；生产者真去叫醒 %.1f 次；清空要等 %.1f 次、共 %.0f 微秒",
              s[DQS_SLEEP] / 300.0, s[DQS_TMO] / 300.0, s[DQS_TMO_WORK] / 300.0, s[DQS_WAKE] / 300.0, s[DQS_DRAIN_WAIT] / 300.0, s[DQS_DRAIN_NS] / 300.0 / 1000.0);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
          dq_lat_line(b, sizeof b); nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
          if (atomic_load_explicit(&g_dq_opt, memory_order_relaxed)) {
            static uint64_t l_dqo[4];
            const uint64_t cur[4] = {
                __atomic_load_n(&g_dq_p.opt_pub, __ATOMIC_RELAXED),
                __atomic_load_n(&g_dq_opt_rd, __ATOMIC_RELAXED),
                __atomic_load_n(&g_dq_p.opt_rd_reload, __ATOMIC_RELAXED),
                __atomic_load_n(&g_dq_p.opt_flush, __ATOMIC_RELAXED),
            };
            uint64_t dd[4];
            for (int i = 0; i < 4; i++) { dd[i] = cur[i] >= l_dqo[i] ? cur[i] - l_dqo[i] : cur[i]; l_dqo[i] = cur[i]; }
            snprintf(b, sizeof b, "两级回放批发布（每帧，近 300 帧）：pub 发布 %.1f 次、rd 发布 %.1f 次、生产者重读 rd %.1f 次、drain 强刷 %.1f 次",
                dd[0] / 300.0, dd[1] / 300.0, dd[2] / 300.0, dd[3] / 300.0);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); } }
        { static uint64_t l_draw[3];   // 这个读者上次读到的累加器值（不清零共享累加器，见 diag_delta：每 5 秒的逐笔读数也读它们）
          uint64_t d0 = diag_delta(&g_draw_ns[0], &l_draw[0]), d1 = diag_delta(&g_draw_ns[1], &l_draw[1]), d2 = diag_delta(&g_draw_ns[2], &l_draw[2]);
          snprintf(b, sizeof b, "后端绘制细分（每帧毫秒，近 300 帧）：描述符 %.2f、推常量与状态 %.2f、顶点索引与绘制调用 %.2f", d0 / 300.0 / 1e6, d1 / 300.0 / 1e6, d2 / 300.0 / 1e6);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        { static uint64_t l_nw, l_sets, l_hit, l_ns[4];
          uint64_t v4[4], nwt = diag_delta(&g_desc_nw, &l_nw), nst = diag_delta(&g_desc_sets, &l_sets);
          for (int i = 0; i < 4; i++) v4[i] = diag_delta(&g_desc_ns[i], &l_ns[i]);
          snprintf(b, sizeof b, "描述符细分（每帧毫秒，近 300 帧）：分配 %.2f、构造写入项 %.2f、写入 %.2f、绑定 %.2f；每帧重写 %.0f 组（其中备忘命中 %.0f 组）、写 %.0f 条描述符",
              v4[0] / 300.0 / 1e6, v4[1] / 300.0 / 1e6, v4[2] / 300.0 / 1e6, v4[3] / 300.0 / 1e6, nst / 300.0, diag_delta(&g_desc_hit, &l_hit) / 300.0, nwt / 300.0);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        { static uint64_t l_pn[PN_N], l_pns[3]; uint64_t pn[PN_N], pns[3];   // 整池数组组（贴图池 / 采样器池整表一个绑定）：没有这类组时不打
          for (int i = 0; i < PN_N; i++) pn[i] = diag_delta(&g_pool_n[i], &l_pn[i]);
          for (int i = 0; i < 3; i++) pns[i] = diag_delta(&g_pool_ns[i], &l_pns[i]);
          if (pn[PN_NEED]) {
              snprintf(b, sizeof b, "整池数组组（每帧，近 300 帧）：要 %.1f 组、备忘命中 %.1f 组、新建 %.1f 组（因反馈拷贝在用绕开备忘 %.1f 组）；整池写入 %.0f 项；新建（建池 + 分组）%.2f 毫秒、整池写入 %.2f 毫秒；nvk_pool_memo=%d",
                  pn[PN_NEED] / 300.0, pn[PN_HIT] / 300.0, pn[PN_NEW] / 300.0, pn[PN_FB] / 300.0, pn[PN_ELEMS] / 300.0, pns[0] / 300.0 / 1e6, pns[1] / 300.0 / 1e6, pool_memo_flag());
              nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
              static uint64_t l_why[4]; uint64_t why[4]; for (int i = 0; i < 4; i++) why[i] = diag_delta(&g_prs_why[i], &l_why[i]);
              pthread_mutex_lock(&g_prs_mu);
              const uint32_t rt = g_prs_total, ri = g_prs_idle; const uint64_t rb = g_prs_bytes, rib = g_prs_idle_bytes, rcap = g_prs_cap;
              pthread_mutex_unlock(&g_prs_mu);
              static uint64_t l_ev; const uint64_t ev_win = diag_delta(&g_prs_evict, &l_ev), ev_all = __atomic_load_n(&g_prs_evict, __ATOMIC_RELAXED);
              snprintf(b, sizeof b, "整池组回收（每帧，近 300 帧）：取到键相同的空闲组 %.1f（整池免写）、取到键不同的 %.1f（整表重写）、向驱动新建 %.1f、没走回收 %.1f（碰锁或内存不够 %.2f、写法不同 %.2f、到上限 %.2f、补丁太多 %.2f）；反馈补丁写入 %.1f 项；取组 + 补丁还原放回 %.2f 毫秒；现存 %u 组（空闲 %u），估算占用 %.1f MB（空闲 %.1f MB，封顶 %llu MB）；按字节封顶淘汰空闲组 %llu 个（进程累计 %llu 个）；nvk_pool_rec=%d",
                  pn[PN_RHIT] / 300.0, pn[PN_RMISS] / 300.0, pn[PN_RNEW] / 300.0, pn[PN_RFALL] / 300.0, why[0] / 300.0, why[1] / 300.0, why[2] / 300.0, why[3] / 300.0,
                  pn[PN_RPATCH] / 300.0, pns[2] / 300.0 / 1e6, rt, ri, rb / 1048576.0, rib / 1048576.0, (unsigned long long)(rcap >> 20),
                  (unsigned long long)ev_win, (unsigned long long)ev_all, pool_rec_flag());
              nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
          } }
        { static uint64_t l_rb; const double rb = (double)diag_delta(&g_dyn_rebind, &l_rb) / 300.0;   // 动态 UBO 偏移（#1233）读数
          snprintf(b, sizeof b, "动态 UBO 偏移（每帧，近 300 帧）：只换偏移、不重写组、只重绑 %.0f 次；用动态偏移的管线 %llu 条（建过带 UBO 的管线 %llu 条）；设备动态 UBO 上限 %u；nvk_desc_memo=%d",
              rb, (unsigned long long)__atomic_load_n(&g_dyn_pipes[0], __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&g_dyn_pipes[1], __ATOMIC_RELAXED), g_max_dyn_ubo, desc_memo_flag());
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        { static uint64_t lnew, lreuse, lput, lfreed, lcap, lbusy, lsig;   // 描述符组按布局回收（#1096）：计数开会话起累计，这里按两次打印之差算每帧
          pthread_mutex_lock(&g_dset_mu);
          const uint64_t n1 = g_dset_new, r1 = g_dset_reuse, p1 = g_dset_put, f1 = g_dset_freed, s1 = g_dset_sigmiss, c1 = g_dset_capped; const uint32_t np1 = g_dset_npools, nb1 = g_dset_nbins, cap1 = g_dset_cap;
          pthread_mutex_unlock(&g_dset_mu);
          const uint64_t b1 = __atomic_load_n(&g_dset_busy, __ATOMIC_RELAXED), idle1 = dset_idle_total();
          pthread_mutex_lock(&g_dlay_mu); const uint32_t nl1 = g_dlay_n; const uint64_t la1 = g_dlay_ask, lh1 = g_dlay_hit; pthread_mutex_unlock(&g_dlay_mu);
          if (n1 < lnew || r1 < lreuse || p1 < lput || f1 < lfreed || c1 < lcap || b1 < lbusy || s1 < lsig) lnew = lreuse = lput = lfreed = lcap = lbusy = lsig = 0;   // 新会话：计数从 0 重来
          snprintf(b, sizeof b, "描述符组回收（每帧，近 300 帧）：复用 %.1f、新分 %.1f、放回 %.1f、放弃还池 %.1f、碰锁退回 %.2f 次、写法不同退回 %.2f 次、到上限退回 %.2f 次；空闲 %llu 组、在用加空闲共 %llu 组（上限 %u）、增长池 %u 个、表项 %u 个；布局结构 %u 种（建管线取布局 %llu 次、命中 %llu 次）；nvk_dset_rec=%d",
              (double)(r1 - lreuse) / 300.0, (double)(n1 - lnew) / 300.0, (double)(p1 - lput) / 300.0, (double)(f1 - lfreed) / 300.0, (double)(b1 - lbusy) / 300.0, (double)(s1 - lsig) / 300.0, (double)(c1 - lcap) / 300.0,
              (unsigned long long)idle1, (unsigned long long)(n1 - f1), cap1, np1, nb1, nl1, (unsigned long long)la1, (unsigned long long)lh1, __atomic_load_n(&g_dset_on, __ATOMIC_RELAXED));
          lnew = n1; lreuse = r1; lput = p1; lfreed = f1; lcap = c1; lbusy = b1; lsig = s1;
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        { static const char *const nm[8] = {"建图", "要显存并绑定", "默认视图", "帧缓冲", "附件视图", "拆视图", "从帧缓冲表里摘", "拆贴图"}; int o = snprintf(b, sizeof b, "建拆细分（每帧毫秒 / 次，近 300 帧）：");
          for (int i = 0; i < 8 && o < (int)sizeof b - 40; i++) o += snprintf(b + o, sizeof b - (size_t)o, "%s%s %.2f / %.1f", i ? "、" : "", nm[i], __atomic_exchange_n(&g_life_ns[i], 0, __ATOMIC_RELAXED) / 300.0 / 1e6, __atomic_exchange_n(&g_life_n[i], 0, __ATOMIC_RELAXED) / 300.0);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
          pthread_mutex_lock(&g_texmem_mu); uint64_t th = g_texmem_hit, tm_ = g_texmem_miss; g_texmem_hit = g_texmem_miss = 0; uint32_t tn = g_texmem_n; uint64_t tb = g_texmem_bytes; pthread_mutex_unlock(&g_texmem_mu);
          snprintf(b, sizeof b, "贴图显存池（每帧，近 300 帧）：复用 %.1f 次、向驱动要 %.1f 次；池里现有 %u 块 %llu MB", th / 300.0, tm_ / 300.0, tn, (unsigned long long)(tb >> 20));
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        { static uint64_t l_wr[6], l_pool[5];   // 暂存写（stg_chunk）+ 暂存块回收表：计数开会话起累计，这里按两次打印之差算每帧
          uint64_t w[6], d[5]; for (int i = 0; i < 6; i++) { const uint64_t v = __atomic_load_n(&g_stg_wr[i], __ATOMIC_RELAXED); w[i] = v >= l_wr[i] ? v - l_wr[i] : v; l_wr[i] = v; }
          pthread_mutex_lock(&g_seg_mu);
          const uint64_t p1[5] = {g_seg_stg_hit, g_seg_stg_miss, g_seg_stg_kept, g_seg_stg_rej, g_seg_stg_full}; const uint32_t nstg = g_seg_nstg;
          uint64_t tbytes = 0; for (uint32_t i = 0; i < nstg; i++) tbytes += g_seg_stg[i]->bytes;
          pthread_mutex_unlock(&g_seg_mu);
          for (int i = 0; i < 5; i++) { d[i] = p1[i] >= l_pool[i] ? p1[i] - l_pool[i] : p1[i]; l_pool[i] = p1[i]; }
          char sb[640]; snprintf(sb, sizeof sb, "暂存写（每帧，近 300 帧）：写缓冲 %.1f 笔共 %.0f KB（其中超过一个标准块 %.1f 笔）、拷贝命令 %.1f 条；暂存块：取到 %.1f、新建 %.1f 个共 %.0f KB、放回留下 %.1f、非标准没留 %.1f、表满没留 %.1f；表里现有 %u 块共 %llu MB",
              w[0] / 300.0, w[1] / 1024.0 / 300.0, w[3] / 300.0, w[2] / 300.0, d[0] / 300.0, w[4] / 300.0, w[5] / 1024.0 / 300.0, d[2] / 300.0, d[3] / 300.0, d[4] / 300.0, nstg, (unsigned long long)(tbytes >> 20));
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", sb); }
        if (g.fence_pool) {
          static uint64_t l_fp[5];
          pthread_mutex_lock(&g_seg_mu);
          const uint64_t p1[5] = {g_seg_fence_hit, g_seg_fence_miss, g_seg_fence_kept, g_seg_fence_full, g_seg_fence_reset_fail};
          const uint32_t nf = g_seg_nfence;
          pthread_mutex_unlock(&g_seg_mu);
          uint64_t df[5];
          for (int i = 0; i < 5; i++) { df[i] = p1[i] >= l_fp[i] ? p1[i] - l_fp[i] : p1[i]; l_fp[i] = p1[i]; }
          snprintf(b, sizeof b, "栅栏池（每帧，近 300 帧）：命中 %.1f、新建 %.1f、回池 %.1f、满丢 %.1f、重置败 %.1f；池内 %u 个",
              df[0] / 300.0, df[1] / 300.0, df[2] / 300.0, df[3] / 300.0, df[4] / 300.0, nf);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        if (g.cmd_pool) {
          static uint64_t l_cp[5];
          pthread_mutex_lock(&g_seg_mu);
          const uint64_t p1[5] = {g_seg_cmd_obj_hit, g_seg_cmd_obj_miss, g_seg_cmd_obj_kept, g_seg_cmd_obj_full, g_seg_cmd_obj_trimmed};
          const uint32_t nc = g_seg_ncmd_obj;
          pthread_mutex_unlock(&g_seg_mu);
          uint64_t dc[5];
          for (int i = 0; i < 5; i++) { dc[i] = p1[i] >= l_cp[i] ? p1[i] - l_cp[i] : p1[i]; l_cp[i] = p1[i]; }
          snprintf(b, sizeof b, "段对象池（每帧，近 300 帧）：命中 %.1f、新建 %.1f、回池 %.1f、满丢 %.1f、高水位裁切 %.1f；池内 %u 个",
              dc[0] / 300.0, dc[1] / 300.0, dc[2] / 300.0, dc[3] / 300.0, dc[4] / 300.0, nc);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        if (g.xfer_batch) { static uint64_t l_xb[5]; uint64_t x[5];
          for (int i = 0; i < 5; i++) { const uint64_t v = __atomic_load_n(&g_xb_stat[i], __ATOMIC_RELAXED); x[i] = v >= l_xb[i] ? v - l_xb[i] : v; l_xb[i] = v; }
          snprintf(b, sizeof b, "传输写合并（每帧，近 300 帧，nvk_xfer_batch=1）：写 %.1f 笔、屏障 %.1f 次、拷贝命令 %.1f 条、重叠 WAW %.1f 次、g_mu %.1f 次",
              x[0] / 300.0, x[1] / 300.0, x[2] / 300.0, x[3] / 300.0, x[4] / 300.0);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        if (g.tex_upload_pool) { static uint64_t l_tp[8]; uint64_t t[8];
          for (int i = 0; i < 8; i++) { const uint64_t v = __atomic_load_n(&g_tp_stat[i], __ATOMIC_RELAXED); t[i] = v >= l_tp[i] ? v - l_tp[i] : v; l_tp[i] = v; }
          snprintf(b, sizeof b, "纹理上传池（每帧，近 300 帧，nvk_tex_upload_pool=1）：上传 %.1f 次、full_bar %.1f、图屏障 %.1f、拷贝命令 %.1f、WAW %.1f；大块暂存 命中 %.1f / 新建 %.1f / 淘汰 %.1f",
              t[0] / 300.0, t[1] / 300.0, t[2] / 300.0, t[3] / 300.0, t[4] / 300.0, t[5] / 300.0, t[6] / 300.0, t[7] / 300.0);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        if (g.tsq_pool) { static uint64_t l_tsq[4]; uint64_t t[4];
          for (int i = 0; i < 4; i++) { const uint64_t v = __atomic_load_n(&g_tsq_stat[i], __ATOMIC_RELAXED); t[i] = v >= l_tsq[i] ? v - l_tsq[i] : v; l_tsq[i] = v; }
          snprintf(b, sizeof b, "时间戳查询池（每帧，近 300 帧，nvk_tsq_pool=1）：命中 %.1f、新建 %.1f、保留 %.1f、表满销毁 %.1f",
              t[0] / 300.0, t[1] / 300.0, t[2] / 300.0, t[3] / 300.0);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        { uint64_t ns = __atomic_exchange_n(&g_pl_ns, 0, __ATOMIC_RELAXED), n = __atomic_exchange_n(&g_pl_n, 0, __ATOMIC_RELAXED), st = __atomic_exchange_n(&g_pl_steps, 0, __ATOMIC_RELAXED), cm = __atomic_exchange_n(&g_pl_cmp, 0, __ATOMIC_RELAXED);
          pthread_mutex_lock(&g_mu); const unsigned htn = g_pipe_ht_n, htc = g_pipe_cnt; pthread_mutex_unlock(&g_mu);
          snprintf(b, sizeof b, "取管线查找（每帧，近 300 帧）：%.1f 次、共 %.0f 微秒、每次走 %.1f 条（其中逐字段比 %.2f 条）；散列桶 %u 个、图形管线 %u 条",
              n / 300.0, ns / 300.0 / 1000.0, n ? (double)st / (double)n : 0.0, n ? (double)cm / (double)n : 0.0, htn, htc);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        { uint64_t dn = __atomic_exchange_n(&g_dv_n, 0, __ATOMIC_RELAXED), dt = __atomic_exchange_n(&g_dv_ns[0], 0, __ATOMIC_RELAXED), dl = __atomic_exchange_n(&g_dv_ns[1], 0, __ATOMIC_RELAXED);
          uint64_t gn = __atomic_exchange_n(&g_gmu_n, 0, __ATOMIC_RELAXED), gw = __atomic_exchange_n(&g_gmu_wait_n, 0, __ATOMIC_RELAXED), gwn = __atomic_exchange_n(&g_gmu_wait_ns, 0, __ATOMIC_RELAXED);
          uint64_t rn = __atomic_exchange_n(&g_ref_n, 0, __ATOMIC_RELAXED), rh = __atomic_exchange_n(&g_ref_hit, 0, __ATOMIC_RELAXED);
          snprintf(b, sizeof b, "视图销毁与锁（每帧，近 300 帧）：销毁 %.1f 个、共 %.2f 毫秒（其中摘链 %.3f 毫秒）；回放线程取 g_mu %.0f 次、被占着要等的 %.1f 次、共等 %.2f 毫秒；引用句柄 %.0f 次、其中备忘命中 %.0f 次；开关 nvk_ulist=%d nvk_fbdrop=%d",
              dn / 300.0, dt / 300.0 / 1e6, dl / 300.0 / 1e6, gn / 300.0, gw / 300.0, gwn / 300.0 / 1e6, rn / 300.0, rh / 300.0, view_ulist_on(), fbdrop_mode());
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
        { uint64_t ih = __atomic_exchange_n(&g_ifb_stats[0], 0, __ATOMIC_RELAXED);
          uint64_t im = __atomic_exchange_n(&g_ifb_stats[1], 0, __ATOMIC_RELAXED);
          uint64_t ip = __atomic_exchange_n(&g_ifb_stats[2], 0, __ATOMIC_RELAXED);
          if (g.imageless_fb_on || ih || im || ip) {
              snprintf(b, sizeof b, "无图帧缓冲（每帧，近 300 帧）：命中 %.1f 次、新建 %.2f 次、无图通道 %.1f 个；开关 nvk_imageless_fb=%d ext=%d",
                       ih / 300.0, im / 300.0, ip / 300.0, g.imageless_fb_on, g.dev ? g.dev->imageless_framebuffer_enabled : 0);
              nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
          } }
        { uint64_t ts0 = __atomic_exchange_n(&g_tl_stats[0], 0, __ATOMIC_RELAXED);
          uint64_t ts1 = __atomic_exchange_n(&g_tl_stats[1], 0, __ATOMIC_RELAXED);
          uint64_t ts2 = __atomic_exchange_n(&g_tl_stats[2], 0, __ATOMIC_RELAXED);
          uint64_t ts3 = __atomic_exchange_n(&g_tl_stats[3], 0, __ATOMIC_RELAXED);
          if (g.tl_on || ts0 || ts1 || ts2 || ts3) {
              snprintf(b, sizeof b, "时间线信号量（每帧，近 300 帧）：提交 %.1f、O(1)批量命中 %.1f、非阻塞读 %.1f、等待 %.1f；开关 nvk_timeline_fence=%d ext=%d",
                       ts0 / 300.0, ts1 / 300.0, ts2 / 300.0, ts3 / 300.0, g.tl_on, g.dev ? g.dev->timeline_semaphore_enabled : 0);
              nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
          } }
        // 后端现存对象（显存涨在哪）。悬着 = 上层已放、还被引用着没销毁
        { uint64_t nt = 0, ntd = 0, tb = 0, tdb = 0, nb = 0, nbd = 0, bb = 0, nvw = 0, nq = 0;
          pthread_mutex_lock(&g_mu);
          for (struct nvn_gpu_tex_s *t = g.texs; t; t = t->all_next) { uint64_t sz = t->mem_size; nt++; tb += sz; if (t->released) { ntd++; tdb += sz; } }   // 按向驱动要的显存大小算（原先按 宽×高×深×层×4 估：数组贴图的层数乘了两遍、压缩格式也按每像素 4 字节，外部一台机器上读出 60 GB）
          for (struct nvn_gpu_buf_s *x = g.bufs; x; x = x->all_next) { nb++; bb += x->bytes; if (x->released) nbd++; }
          for (struct nvn_gpu_view_s *x = g.views; x; x = x->all_next) nvw++;
          for (struct vk_segment *q = g.qhead; q; q = q->next) nq++;
          pthread_mutex_unlock(&g_mu);
          snprintf(b, sizeof b, "现存对象：贴图 %llu 张 %llu MB（其中悬着 %llu 张 %llu MB）；缓冲 %llu 个 %llu MB（悬着 %llu 个）；视图 %llu 个；在途段 %llu 个",
              (unsigned long long)nt, (unsigned long long)(tb >> 20), (unsigned long long)ntd, (unsigned long long)(tdb >> 20), (unsigned long long)nb, (unsigned long long)(bb >> 20), (unsigned long long)nbd, (unsigned long long)nvw, (unsigned long long)nq);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); } } }
    if (!s || !dr || !d || !d->src || !d->src->tex) { out = fail(err, NVN_GPU_E_ARG, "present 参数为空"); goto done; }
    if (!s->gen) { out = fail(err, NVN_GPU_E_REVOKED, "面已撤销"); goto done; }
    if (dr->gen != s->gen || !(dr->token >> 32)) { out = fail(err, NVN_GPU_E_OUTDATED, "drawable 不属于当前交换链"); goto done; }
    uint32_t idx = (uint32_t)dr->token, sem = (uint32_t)(dr->token >> 32) - 1;
    if (idx >= s->nimages || sem > s->nimages) { out = fail(err, NVN_GPU_E_ARG, "drawable 下标越界"); goto done; }
    struct nvn_gpu_tex_s *st = d->src->tex;
    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(g.phys, st->format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || st->samples > 1) {
        s->held = idx; s->held_sem = sem;
        out = fail(err, NVN_GPU_E_UNSUPPORTED, "上屏源格式 0x%x 不能当缩放拷贝的源（或是多重采样）", st->nvn_format); goto done;
    }
    nvn_fmt_info info;
    int encode = nvn_fmt_info_of(st->nvn_format, &info) && info.srgb &&
                 s->color_space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
                 (s->format == VK_FORMAT_R8G8B8A8_UNORM || s->format == VK_FORMAT_B8G8R8A8_UNORM);
    out = nvn_gpu_cmd_begin(NULL, &ch, err);
    if (!nvn_gpu_ok(out)) { s->held = idx; s->held_sem = sem; goto done; }
    struct nvn_gpu_cmd_s *c = ch;
    if (c->closed) c->closed->wsi = 1;
    // 上屏 EASU 放大：玩家选「高画质」时开（S2A_HIGH_QUALITY=1，宿主创建前由外壳设，缺省更省电 = 关）；
    //   调试构建里 debug.s2a.nvk_upscale 设了就以它为准（A/B 用），发布包 nvn_plat_flag 恒取缺省 -1 → 按玩家选项
    int upscaled = 0, elig = 0;
    { static int hq = -1; if (hq < 0) { const char *e = getenv("S2A_HIGH_QUALITY"); hq = e && e[0] == '1'; }
      int up = nvn_plat_flag("nvk_upscale", -1); if (up < 0) up = hq;
      elig = up ? easu_eligible(st, s->format) : 0;
      { static int seen = -1; int now = up * 2 + elig;   // 只在「开关 × 适用」变化时记一行
        if (now != seen) { seen = now; char b[160];
          snprintf(b, sizeof b, "上屏放大读数：开关=%d 适用=%d（源格式=%d 交换链=%d）", up, elig, (int)st->format, (int)s->format);
          nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); } }
    }
    const int rotate = s->pretransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    int single = 0;
    if (nvn_plat_flag("nvk_wsi_single_pass", 0)) {
        if (elig) wsi_single_fallback(WSI_SINGLE_EASU, NULL);
        else single = wsi_compose_single_pass(c, s, idx, d, &fp, encode);
    }
    if (!single) {
        if (encode) out = wsi_encoded_target(s, err);
        if (nvn_gpu_ok(out) && rotate) out = wsi_prepare_rotation(s, idx, err);
        if (!nvn_gpu_ok(out)) {
            nvn_gpu_cmd_abort(ch);
            s->held = idx; s->held_sem = sem;
            goto done;
        }
    }
    int ok = single || wsi_compose_selected(c, s, idx, st, d, &fp, encode, elig, &upscaled);
    const int rotation_ok = !ok || single || !rotate || wsi_compose_rotate(c, s, idx);
    // 内部段：摘出活动表，自己提交（等取图信号量、发呈现信号量），交给完成线程只做回收
    pthread_mutex_lock(&g_mu);
    { struct nvn_gpu_cmd_s **pp = &g.live; while (*pp && *pp != c) pp = &(*pp)->live_next; if (*pp) *pp = c->live_next; }
    pthread_mutex_unlock(&g_mu);
    struct vk_segment *seg = calloc(1, sizeof *seg);
    VkFence fence = VK_NULL_HANDLE;
    uint64_t tl_seq = 0;
    if (c->closed) { c->closed->easu = upscaled; closed_last(c); }
    VkResult r = !ok ? VK_ERROR_UNKNOWN : !seg || !rotation_ok ? VK_ERROR_OUT_OF_HOST_MEMORY : vkEndCommandBuffer(c->cb);
    if (r == VK_SUCCESS && !g.tl_on) r = seg_take_fence(&fence);
    pthread_mutex_lock(&g_submit_mu);
    if (r == VK_SUCCESS) {
        VkPipelineStageFlags wait_stage = single ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
        if (!single && (upscaled || rotate)) wait_stage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si; memset(&si, 0, sizeof si);
        VkCommandBuffer cbs[2];
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; si.commandBufferCount = submit_cbs(c, cbs); si.pCommandBuffers = cbs;
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &s->acquire[sem]; si.pWaitDstStageMask = &wait_stage;
        if (g.tl_on) {
            const uint64_t wait_val = 0;
            const uint64_t sig_val = g.tl_next + 1;
            VkSemaphore sig_sems[2] = {s->rendered[idx], g.tl_sem};
            uint64_t sig_vals[2] = {0, sig_val};
            VkTimelineSemaphoreSubmitInfoKHR tsi; memset(&tsi, 0, sizeof tsi);
            tsi.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR;
            tsi.waitSemaphoreValueCount = 1; tsi.pWaitSemaphoreValues = &wait_val;
            tsi.signalSemaphoreValueCount = 2; tsi.pSignalSemaphoreValues = sig_vals;
            si.pNext = &tsi;
            si.signalSemaphoreCount = 2; si.pSignalSemaphores = sig_sems;
            r = si.commandBufferCount ? vkQueueSubmit(g.queue, 1, &si, VK_NULL_HANDLE) : VK_ERROR_OUT_OF_HOST_MEMORY;
            if (r == VK_SUCCESS) {
                g.tl_next = sig_val;
                tl_seq = sig_val;
                __atomic_fetch_add(&g_tl_stats[0], 1, __ATOMIC_RELAXED);
            }
        } else {
            si.signalSemaphoreCount = 1; si.pSignalSemaphores = &s->rendered[idx];
            r = si.commandBufferCount ? vkQueueSubmit(g.queue, 1, &si, fence) : VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }
    if (r != VK_SUCCESS) {
        pthread_mutex_unlock(&g_submit_mu);
        if (fence) vkDestroyFence(g.d, fence, NULL);
        free(seg);
        finish_cmd(c, 0);   // 回滚这一段记下的布局变化
        s->held = idx; s->held_sem = sem;
        out = fail(err, !ok ? NVN_GPU_E_ARG : r == VK_ERROR_DEVICE_LOST ? NVN_GPU_E_DEVICE : NVN_GPU_E_OOM, !ok ? "上屏矩形越界" : "呈现段提交失败（%d）", (int)r);
        goto done;
    }
    s->acquire_pending[sem] = 0;   // 这把信号量已交给呈现段去等
    seg->cmd = c; seg->cb = c->cb; seg->fence = fence; seg->tl_seq = tl_seq; seg->submitted = 1; seg->executed = 1; seg->internal = 1;
    const uint64_t wsi_seq = ++g.wsi_seq;
    seg->wsi_seq = s->acquire_waiter[sem] = wsi_seq;   // 持 g_submit_mu：序号与入队同序
    const int closed_present = g.gpu_closed &&
        closed_samples(atomic_load_explicit(&g.gpu_closed->recording_frame, memory_order_relaxed));
    if (!closed_present) enqueue_segment(&g, seg);
    VkPresentInfoKHR pi; memset(&pi, 0, sizeof pi);
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR; pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &s->rendered[idx];
    pi.swapchainCount = 1; pi.pSwapchains = &s->swapchain; pi.pImageIndices = &idx;
    uint32_t timing_id = wsi_timing_id(&s->timing);
    VkPresentTimeGOOGLE pt = { timing_id, 0 };
    VkPresentTimesInfoGOOGLE pts = { VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, pi.pNext, 1, &pt };
    if (timing_id) pi.pNext = &pts;
    if (single && __atomic_fetch_add(&g_wsi_single_pass_hits, 1, __ATOMIC_RELAXED) == 0)
        nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", "上屏合成：单遍清边与滤波绘制");
    r = vkQueuePresentKHR(g.queue, &pi);
    if (closed_present) {
        seg->closed_wsi_rejected = r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR;
        enqueue_segment(&g, seg);
    }
    pthread_mutex_unlock(&g_submit_mu);
    s->presents++;
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
        wait_trace_present(wsi_seq);
        uint64_t tnow = now_ns();
        if (!s->timing.start) s->timing.start = tnow;
        wsi_timing_submitted(&s->timing, timing_id);
        wsi_timing_poll(&s->timing, g.d, s->swapchain);
        tnow = now_ns();
        wsi_timing_report(&s->timing, tnow);
        wsi_fbpool_report(s, tnow);
        if (g.bind_dedup && (s->presents % 300) == 0) {
            char bd[224];
            snprintf(bd, sizeof bd, "nvk-bind-dedup present=%llu skip=%llu narrow=%llu sets_saved=%llu cpipe_skip=%llu cpush_skip=%llu",
                     (unsigned long long)s->presents,
                     (unsigned long long)__atomic_load_n(&g.bind_dedup_skip, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.bind_dedup_narrow, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.bind_dedup_sets_saved, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.bind_dedup_cpipe_skip, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.bind_dedup_cpush_skip, __ATOMIC_RELAXED));
            nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", bd);
        }
        if (g.hot_hash && (s->presents % 300) == 0) {
            char hh[224];
            snprintf(hh, sizeof hh, "nvk-hot-hash present=%llu rp=%llu/%llu lay=%llu/%llu view=%llu/%llu",
                     (unsigned long long)s->presents,
                     (unsigned long long)__atomic_load_n(&g.hot_rp_lookups, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.hot_rp_steps, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.hot_lay_lookups, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.hot_lay_steps, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.hot_view_lookups, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.hot_view_steps, __ATOMIC_RELAXED));
            nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", hh);
        }
        if (g.draw_fast && (s->presents % 300) == 0) {
            char df[224];
            snprintf(df, sizeof df, "nvk-draw-fast present=%llu lay_skip=%llu lay_full=%llu dyn_hit=%llu wb=%llu",
                     (unsigned long long)s->presents,
                     (unsigned long long)__atomic_load_n(&g.draw_fast_lay_skip, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.draw_fast_lay_full, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.draw_fast_dyn_hit, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&g.draw_fast_wb_calls, __ATOMIC_RELAXED));
            nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", df);
        }
        cold_guard_presented();
        // 每上屏一帧调一次共用 ap_host 的上屏出口（游玩时间、直连安全网帧证据、停帧看门、HUD 与帧计数；同 iOS dm_guest_frame_tick、
        //   旧层 mtl_vk_shim.c mtl_present 的口径）。新旧两层不会编进同一个包（LinkSources.cmake 两张清单互斥），一帧只调一次；
        //   ap_host.c 只在游戏目标里，独立直连探针 / vk 宿主用例没链就跳过
        { extern void s2a_frame_presented(void) __attribute__((weak)); if (s2a_frame_presented) s2a_frame_presented(); }
        shown.status = NVN_GPU_SHOWN_UNKNOWN;   // 交给了呈现引擎，但没有实际上屏时刻（没有 CAP_SHOWN_TIME）
        if ((r == VK_SUBOPTIMAL_KHR && wsi_suboptimal_stale(s)) || s->outdated == 2) s->outdated = 1;
    } else if (r == VK_ERROR_OUT_OF_DATE_KHR) { s->outdated = 1; out = fail(err, NVN_GPU_E_OUTDATED, "呈现时交换链已过期"); }
    else if (r == VK_ERROR_SURFACE_LOST_KHR) { s->gen = 0; out = fail(err, NVN_GPU_E_REVOKED, "表面已丢失"); }
    else out = fail(err, r == VK_ERROR_DEVICE_LOST ? NVN_GPU_E_DEVICE : NVN_GPU_E_UNSUPPORTED, "vkQueuePresentKHR 失败（%d）", (int)r);
done:
    if (presented) { g_in_callback++; presented(user, &shown); g_in_callback--; }
    return out;
}
