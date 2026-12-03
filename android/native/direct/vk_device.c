#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L   // clock_gettime / nanosleep（s2a_vk_wait_fences）
#endif
#if defined(__OHOS__)
#define VK_USE_PLATFORM_OHOS 1
#define S2A_VK_PLATFORM_SURFACE "VK_OHOS_surface"
#else
#define VK_USE_PLATFORM_ANDROID_KHR 1
#define S2A_VK_PLATFORM_SURFACE "VK_KHR_android_surface"
#endif
#include "vk_device.h"
#include "gs_path.h"
#include "../capprobe/capprobe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#include <android/log.h>
#define S2A_DLOG(...) __android_log_print(ANDROID_LOG_INFO, "S2Arm", __VA_ARGS__)
#else
#define S2A_DLOG(...) fprintf(stderr, __VA_ARGS__)
#endif

// 诊断开关读取：Android 走 debug.s2a.* 属性，宿主探针走环境变量（同一个名字）。
static int prop_int(const char *name, int def) {
#if defined(__ANDROID__)
    char b[PROP_VALUE_MAX] = {0};
    return __system_property_get(name, b) > 0 ? atoi(b) : def;
#else
    const char *e = getenv(name);
    return e ? atoi(e) : def;
#endif
}

static int fail(char *why, size_t n, const char *text) {
    if (why && n) snprintf(why, n, "%s", text);
    return -1;
}

// 支持范围的下限：物理设备（GPU 驱动）至少 Vulkan 1.1。loader 是 1.1 不代表 GPU 是（老 Mali / Adreno 5xx 驱动报 1.0），
//   只查 loader 时这类设备会一路走到后面的特性检查或建管线才失败、原因看不懂。0 = 够；-1 = 不够，why 写明 GPU 报的版本。
//   原因串开头的英文短语是契约：外壳 PlayerError.stopText 按它认出来、给玩家换成看得懂的话（android/tests/vk_api_floor_test.sh 核两边一致）。
static int physical_api_floor(uint32_t api, char *why, size_t n) {
    if (api >= VK_API_VERSION_1_1) return 0;
    char text[160];
    snprintf(text, sizeof text, "GPU supports only Vulkan 1.0 (apiVersion=%u.%u.%u), outside the supported range (Vulkan 1.1+ required)",
             VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api), VK_API_VERSION_PATCH(api));
    return fail(why, n, text);
}

// 扩展查询（physical 为空 = 实例扩展，否则 = 该物理设备的设备扩展）：1 = 有，0 = 确实没有（枚举完整成功且不在表里），
//   -1 = 能力未知（枚举失败；why 写原因）。第二次取数回 VK_INCOMPLETE（两次调用之间表变长）按新的数目重取，最多 4 轮；部分结果不拿来判「没有」
static int extension_state(VkPhysicalDevice physical, const char *name, char *why, size_t why_n) {
    for (int round = 1; round <= 4; round++) {
        uint32_t count = 0;
        VkResult r = physical ? vkEnumerateDeviceExtensionProperties(physical, NULL, &count, NULL) : vkEnumerateInstanceExtensionProperties(NULL, &count, NULL);
        if (r != VK_SUCCESS) { snprintf(why, why_n, "取数目回 VkResult %d（第 %d 轮）", (int)r, round); return -1; }
        VkExtensionProperties *ext = calloc(count ? count : 1, sizeof *ext);
        if (!ext) { snprintf(why, why_n, "分配 %u 项失败（第 %d 轮）", count, round); return -1; }
        uint32_t got = count;
        r = physical ? vkEnumerateDeviceExtensionProperties(physical, NULL, &got, ext) : vkEnumerateInstanceExtensionProperties(NULL, &got, ext);
        if (r == VK_INCOMPLETE) { free(ext); continue; }
        if (r != VK_SUCCESS || got > count) {
            free(ext); snprintf(why, why_n, "取表回 VkResult %d、%u / %u 项（第 %d 轮）", (int)r, got, count, round); return -1;
        }
        int found = 0;
        for (uint32_t i = 0; i < got; i++) if (!strcmp(ext[i].extensionName, name)) { found = 1; break; }
        free(ext);
        return found;
    }
    snprintf(why, why_n, "连续 4 轮取表都回 VK_INCOMPLETE");
    return -1;
}
// 启用判断只认「确实有」；能力未知时报红并按未启用处理（不当成「确实不支持」默默略过）
static int has_extension(VkPhysicalDevice physical, const char *name) {
    char why[96] = "";
    int st = extension_state(physical, name, why, sizeof why);
    if (st < 0) S2A_DLOG("【红】vk %s扩展 %s：枚举失败（%s），能力未知，按未启用处理\n", physical ? "设备" : "实例", name, why);
    return st > 0;
}
static int has_instance_extension(const char *name) { return has_extension(VK_NULL_HANDLE, name); }
static int has_device_extension(VkPhysicalDevice physical, const char *name) { return has_extension(physical, name); }

// 弱链接[capshape]：nvn_plat_vk_instance_exts（宿主能力形态档 android/tests/caps_shape 不链平台件，靠弱符号为空）
// 弱链接[capshape]：s2a_android_vk_custom_driver_prepare
const char *const *nvn_plat_vk_instance_exts(uint32_t *n) __attribute__((weak));

// ---------- 调试：Khronos 校验层（开关 debug.s2a.vk_validation=1，默认关） ----------
// 调试包里带了 libVkLayer_khronos_validation.so 时，应用自己在建实例那一刻启用它，报出来的每种错打一行（之后按 2 的幂再报次数）。
// 不改手机的系统设置；包里没有这个库、或开关没开，就和平时完全一样。
#if defined(__ANDROID__)
static VkDebugUtilsMessengerEXT g_val_messenger;
static struct { int32_t id; uint64_t n; } g_val_seen[128]; static int g_val_nseen;
static VKAPI_ATTR VkBool32 VKAPI_CALL val_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                             const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)type; (void)user;
    if (!d || sev < VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) return VK_FALSE;
    int k = 0; for (; k < g_val_nseen; k++) if (g_val_seen[k].id == d->messageIdNumber) break;
    if (k == g_val_nseen) { if (g_val_nseen == 128) return VK_FALSE; g_val_seen[g_val_nseen].id = d->messageIdNumber; g_val_seen[g_val_nseen].n = 0; g_val_nseen++; }
    uint64_t n = ++g_val_seen[k].n;
    if (n == 1) __android_log_print(ANDROID_LOG_ERROR, "S2Arm", "【红】vk 校验（%s）%s：%.700s", sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "错" : "警告", d->pMessageIdName ? d->pMessageIdName : "?", d->pMessage ? d->pMessage : "");
    else if (!(n & (n - 1))) __android_log_print(ANDROID_LOG_INFO, "S2Arm", "vk 校验：%s 累计 %llu 次", d->pMessageIdName ? d->pMessageIdName : "?", (unsigned long long)n);
    return VK_FALSE;
}
static int val_wanted(void) {
    char v[PROP_VALUE_MAX] = {0}, e[PROP_VALUE_MAX] = {0};
    if (__system_property_get("debug.s2a.debug_env", e) <= 0 || e[0] != '1') return 0;
    if (__system_property_get("debug.s2a.vk_validation", v) <= 0 || v[0] != '1') return 0;
    uint32_t n = 0; if (vkEnumerateInstanceLayerProperties(&n, NULL) != VK_SUCCESS || !n) return 0;
    VkLayerProperties *lp = calloc(n, sizeof *lp); if (!lp) return 0;
    int found = 0; if (vkEnumerateInstanceLayerProperties(&n, lp) == VK_SUCCESS || n) for (uint32_t i = 0; i < n; i++) if (!strcmp(lp[i].layerName, "VK_LAYER_KHRONOS_validation")) found = 1;
    free(lp);
    __android_log_print(ANDROID_LOG_INFO, "S2Arm", "vk 校验：开关开着，校验层%s", found ? "在包里，启用" : "不在包里，不启用");
    return found;
}
#endif

void s2a_vk_format_properties(VkPhysicalDevice physical, VkFormat format, VkFormatProperties *out) {
    memset(out, 0, sizeof *out);
    if (format == VK_FORMAT_A4B4G4R4_UNORM_PACK16_EXT) {
        out->optimalTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                     VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                     VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        return;
    }
    vkGetPhysicalDeviceFormatProperties(physical, format, out);
}

int s2a_vk_device_create(struct s2a_vk_device *out, char *why, size_t why_size) {
    if (!out) return fail(why, why_size, "null device");
    memset(out, 0, sizeof *out);
    uint32_t api = VK_API_VERSION_1_1;
    vkEnumerateInstanceVersion(&api);
    if (api < VK_API_VERSION_1_1) return fail(why, why_size, "Vulkan loader below 1.1");

    const char *wanted[] = {
        "VK_KHR_get_physical_device_properties2", "VK_KHR_surface", S2A_VK_PLATFORM_SURFACE,
        "VK_KHR_get_surface_capabilities2", "VK_EXT_surface_maintenance1" };
    const char *enabled[sizeof wanted / sizeof *wanted + 9];
    uint32_t enabled_count = 0;
    for (unsigned i = 0; i < sizeof wanted / sizeof *wanted; i++)
        if (has_instance_extension(wanted[i])) enabled[enabled_count++] = wanted[i];
    // 平台件要的表面扩展（graphics/nvn/replay/nvn_plat_vk.h；鸿蒙是 VK_OHOS_surface，宿主测试是无头表面）。
    // 上面写死的安卓名字是旧层留下的，旧层删除后这张表只留与平台无关的几项。
    if (nvn_plat_vk_instance_exts) {
        uint32_t pn = 0; const char *const *pe = nvn_plat_vk_instance_exts(&pn);
        for (uint32_t i = 0; pe && i < pn && i < 8; i++) {
            int dup = 0; for (uint32_t k = 0; k < enabled_count; k++) if (!strcmp(enabled[k], pe[i])) dup = 1;
            if (!dup && has_instance_extension(pe[i])) enabled[enabled_count++] = pe[i];
        }
    }
    int instance_surface_maintenance1 = 0, instance_surface_capabilities2 = 0;
    for (uint32_t i = 0; i < enabled_count; i++) {
        if (!strcmp(enabled[i], "VK_EXT_surface_maintenance1")) instance_surface_maintenance1 = 1;
        if (!strcmp(enabled[i], "VK_KHR_get_surface_capabilities2")) instance_surface_capabilities2 = 1;
    }
    out->has_android_surface = has_instance_extension(S2A_VK_PLATFORM_SURFACE);

    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "s2a-direct-vk";
    app.applicationVersion = 1;
    app.pEngineName = "s2a";
    app.apiVersion = S2A_VK_APP_API_VERSION;
    VkInstanceCreateInfo info = {0};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
#if defined(__ANDROID__)
    static const char *const val_layers[] = {"VK_LAYER_KHRONOS_validation"};
    int validate = val_wanted();
    if (validate) { enabled[enabled_count++] = "VK_EXT_debug_utils"; info.enabledLayerCount = 1; info.ppEnabledLayerNames = val_layers; }
#endif
    info.enabledExtensionCount = enabled_count;
    info.ppEnabledExtensionNames = enabled;
    // nvk 路径也给自定义驱动一个机会：game 构建里 vkCreateInstance 被 --wrap 接管，
    // 这里先填窄 shim。没选驱动时返回 NULL，系统 loader 路径与改前完全相同。
    {
        extern void *s2a_android_vk_custom_driver_prepare(const char *) __attribute__((weak));
        if (s2a_android_vk_custom_driver_prepare) (void)s2a_android_vk_custom_driver_prepare(NULL);
    }
    if (vkCreateInstance(&info, NULL, &out->instance) != VK_SUCCESS)
        return fail(why, why_size, "vkCreateInstance failed");
#if defined(__ANDROID__)
    if (validate) {
        PFN_vkCreateDebugUtilsMessengerEXT mk = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(out->instance, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {0}; mi.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
        mi.pfnUserCallback = val_cb;
        if (!mk || mk(out->instance, &mi, NULL, &g_val_messenger) != VK_SUCCESS) g_val_messenger = VK_NULL_HANDLE;
    }
#endif

    uint32_t physical_count = 0;
    if (vkEnumeratePhysicalDevices(out->instance, &physical_count, NULL) != VK_SUCCESS || !physical_count)
        return fail(why, why_size, "no Vulkan physical device");
    VkPhysicalDevice *physicals = calloc(physical_count, sizeof *physicals);
    if (!physicals) return fail(why, why_size, "out of memory");
    vkEnumeratePhysicalDevices(out->instance, &physical_count, physicals);
    out->physical = physicals[0];   // 首个＝系统主 GPU；多 GPU 选择是 C8，不在首版猜。
    free(physicals);
    vkGetPhysicalDeviceProperties(out->physical, &out->properties);
    // #1749 M0：设备事实现查一次、落盘成设备档案、打【事实】摘要（dev_facts.c，只查询不改启用项）。放在一切「缺能力就拒绝」之前（含下一行的 1.1 版本下限）：
    //   建不成设备的机器也留下档案（1.0 设备只记核心查询）。弱引用：只链 vk_device.c 的宿主探针照旧能链接（没有就不记）。
    {
        extern int s2a_dev_facts_on_device_create(VkPhysicalDevice) __attribute__((weak));
        if (s2a_dev_facts_on_device_create) (void)s2a_dev_facts_on_device_create(out->physical);
    }
    if (physical_api_floor(out->properties.apiVersion, why, why_size)) return -1;
    vkGetPhysicalDeviceMemoryProperties(out->physical, &out->memory);
    out->has_2d_array_compatible = out->properties.apiVersion >= VK_API_VERSION_1_1 ||
                                   has_device_extension(out->physical, "VK_KHR_maintenance1");

    VkPhysicalDeviceDriverProperties driver = {0};
    driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    // 驱动属性是 1.2 核心 / VK_KHR_driver_properties：有效版本（应用申请 1.1 与设备取低）不到 1.2 时只在列了扩展才挂；
    //   都没有 = 驱动身份未知（名字空、ID 0），按名字识别的特殊处理都不命中
    if (s2a_vk_effective_api(out->properties.apiVersion) >= VK_API_VERSION_1_2 ||
        has_device_extension(out->physical, "VK_KHR_driver_properties")) {
        VkPhysicalDeviceProperties2 props2 = {0};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &driver;
        vkGetPhysicalDeviceProperties2(out->physical, &props2);
    }
    snprintf(out->driver_name, sizeof out->driver_name, "%.120s", driver.driverName);
    snprintf(out->driver_info, sizeof out->driver_info, "%.120s", driver.driverInfo);
    out->driver_id = (int)driver.driverID;

    uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(out->physical, &family_count, NULL);
    VkQueueFamilyProperties *families = calloc(family_count ? family_count : 1, sizeof *families);
    if (!families) return fail(why, why_size, "out of memory");
    vkGetPhysicalDeviceQueueFamilyProperties(out->physical, &family_count, families);
    int found = 0;
    for (uint32_t i = 0; i < family_count; i++)
        if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
            families[i].queueCount > 0) { out->queue_family = i; found = 1; break; }
    free(families);
    if (!found) return fail(why, why_size, "no graphics+compute queue family");

    VkPhysicalDeviceFeatures features;
    vkGetPhysicalDeviceFeatures(out->physical, &features);
    const char *required[] = {
        "independentBlend", "fragmentStoresAndAtomics",
#ifndef S2A_ANDROID_VK_BACKEND_NVN_VK
        // The older backend does not use the per-program guard.
        "vertexPipelineStoresAndAtomics",
#endif
        // shaderInt16 不在这里（#1340）：生成器不声明 Int16，设备有就启用；声明了的程序在建程序时按程序拒收。
        "shaderStorageImageWriteWithoutFormat",
        "occlusionQueryPrecise", "shaderImageGatherExtended", "samplerAnisotropy", "depthClamp",
    };
    for (unsigned i = 0; i < sizeof required / sizeof *required; i++) {
        const char *name = required[i];
        VkBool32 value = VK_FALSE;
        if (!strcmp(name, "independentBlend")) value = features.independentBlend;
        else if (!strcmp(name, "fragmentStoresAndAtomics")) value = features.fragmentStoresAndAtomics;
#ifndef S2A_ANDROID_VK_BACKEND_NVN_VK
        else if (!strcmp(name, "vertexPipelineStoresAndAtomics")) value = features.vertexPipelineStoresAndAtomics;
#endif
        else if (!strcmp(name, "shaderStorageImageWriteWithoutFormat")) value = features.shaderStorageImageWriteWithoutFormat;
        else if (!strcmp(name, "occlusionQueryPrecise")) value = features.occlusionQueryPrecise;
        else if (!strcmp(name, "shaderImageGatherExtended")) value = features.shaderImageGatherExtended;
        else if (!strcmp(name, "samplerAnisotropy")) value = features.samplerAnisotropy;
        else if (!strcmp(name, "depthClamp")) value = features.depthClamp;
        if (!value) {
            char text[96];
            snprintf(text, sizeof text, "required feature missing: %.64s", name);
            return fail(why, why_size, text);
        }
    }
    VkPhysicalDeviceFeatures enabled_features = {0};
    // #1581 P OOB 审计：顶点窗口和动态 SSBO/UBO 访问尚未证明自限，保留核心 robustness。
    // 见 rp_draw.c 的顶点绑定、DirectGpuAccessor.QueryHostStorageWindowClamp 和 InstEmitMemory.Ldc。
    enabled_features.robustBufferAccess = features.robustBufferAccess;
    enabled_features.fullDrawIndexUint32 = features.fullDrawIndexUint32;
    enabled_features.imageCubeArray = features.imageCubeArray;
    enabled_features.independentBlend = features.independentBlend;
    enabled_features.dualSrcBlend = features.dualSrcBlend;
    enabled_features.logicOp = features.logicOp;
    enabled_features.multiDrawIndirect = features.multiDrawIndirect;
    enabled_features.drawIndirectFirstInstance = features.drawIndirectFirstInstance;
    enabled_features.depthClamp = features.depthClamp;
    enabled_features.depthBiasClamp = features.depthBiasClamp;
    enabled_features.fillModeNonSolid = features.fillModeNonSolid;
    enabled_features.largePoints = features.largePoints;
    enabled_features.multiViewport = features.multiViewport;
    enabled_features.samplerAnisotropy = features.samplerAnisotropy;
    enabled_features.textureCompressionETC2 = features.textureCompressionETC2;
    enabled_features.textureCompressionASTC_LDR = features.textureCompressionASTC_LDR;
    enabled_features.textureCompressionBC = features.textureCompressionBC;
    enabled_features.occlusionQueryPrecise = features.occlusionQueryPrecise;
    enabled_features.vertexPipelineStoresAndAtomics = features.vertexPipelineStoresAndAtomics;
    enabled_features.fragmentStoresAndAtomics = features.fragmentStoresAndAtomics;
    enabled_features.shaderTessellationAndGeometryPointSize = features.shaderTessellationAndGeometryPointSize;
    enabled_features.shaderStorageImageMultisample = features.shaderStorageImageMultisample;
    enabled_features.shaderUniformBufferArrayDynamicIndexing = features.shaderUniformBufferArrayDynamicIndexing;
    enabled_features.shaderSampledImageArrayDynamicIndexing = features.shaderSampledImageArrayDynamicIndexing;
    enabled_features.shaderStorageBufferArrayDynamicIndexing = features.shaderStorageBufferArrayDynamicIndexing;
    enabled_features.shaderStorageImageArrayDynamicIndexing = features.shaderStorageImageArrayDynamicIndexing;
    enabled_features.shaderResourceMinLod = features.shaderResourceMinLod;
    enabled_features.variableMultisampleRate = features.variableMultisampleRate;
    enabled_features.shaderFloat64 = VK_FALSE;
    enabled_features.shaderInt64 = VK_FALSE;
    enabled_features.sparseBinding = VK_FALSE;
    enabled_features.sparseResidencyBuffer = VK_FALSE;
    enabled_features.sparseResidencyImage2D = VK_FALSE;
    // #1456：与通用侧同一个能力位——capprobe 结果文件判 gs_occlusion 可用才启用 GS；
    // 名单/探测/运行时回写说不行（或无结果文件）就关，走已验证的转计算。
    // 直连执行层首版不建 GS 管线，此位只决定设备特性是否启用并如实进入 caps JSON。
    // #1482：s2a_vk_gs_path 内正向落 "graphics GS path: ..." 一行并内置
    // debug.s2a.gs_path 双门强制开关（native/direct/gs_path.c）。符号弱引用：
    // 只链 vk_device.c 的宿主探针照旧能链接（NULL→关 GS，与无判定文件同向安全）。
    enabled_features.geometryShader =
        s2a_vk_gs_path && s2a_vk_gs_path(features.geometryShader, NULL) ? VK_TRUE : VK_FALSE;
    enabled_features.tessellationShader =
        (features.tessellationShader && out->properties.limits.maxTessellationPatchSize > 0)
            ? VK_TRUE : VK_FALSE;
    // C2 生成的 SPIR-V 会声明这些能力；只在实际支持时启用，不支持则留给 shader 校验显式失败。
    enabled_features.shaderImageGatherExtended = features.shaderImageGatherExtended;
    enabled_features.shaderStorageImageExtendedFormats = features.shaderStorageImageExtendedFormats;
    enabled_features.shaderStorageImageReadWithoutFormat = features.shaderStorageImageReadWithoutFormat;
    enabled_features.shaderStorageImageWriteWithoutFormat = features.shaderStorageImageWriteWithoutFormat;
    enabled_features.shaderInt16 = features.shaderInt16;
    enabled_features.shaderClipDistance = features.shaderClipDistance;
    enabled_features.shaderCullDistance = features.shaderCullDistance;
    enabled_features.sampleRateShading = features.sampleRateShading;
    out->core_features = enabled_features;

    // #1199：逐格式 BC 探测（optimal-tiling 的 SAMPLED_IMAGE）。bit i ↔ NVN 格式 0x41+i；
    // 缺的格式走 compute 解码，不再按 textureCompressionBC 一刀切拒绝整机。
    static const VkFormat bc_vk[16] = {
        VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
        VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK,
        VK_FORMAT_BC1_RGBA_SRGB_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK,
        VK_FORMAT_BC2_SRGB_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK,
        VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_BC4_SNORM_BLOCK,
        VK_FORMAT_BC5_UNORM_BLOCK, VK_FORMAT_BC5_SNORM_BLOCK,
        VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK,
        VK_FORMAT_BC6H_SFLOAT_BLOCK, VK_FORMAT_BC6H_UFLOAT_BLOCK };
    for (int i = 0; i < 16; i++) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(out->physical, bc_vk[i], &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
            out->bc_native_mask |= 1u << i;
    }
#if defined(S2A_ANDROID_DEBUG_ENV) || defined(S2A_BCDEC_HOST_TEST)
    {
        const char *env = getenv("S2A_VK_BC_DECODE");
        out->bc_decode_forced = env && !strcmp(env, "force");
    }
#else
    if (getenv("S2A_VK_BC_DECODE"))
        fprintf(stderr, "[s2a] S2A_VK_BC_DECODE ignored (not a debug build)\n");
#endif
    out->bc_decode_mask = out->bc_decode_forced ? 0xffffu : (~out->bc_native_mask & 0xffffu);
    fprintf(stderr, "[s2a] vk BC route: native=0x%04x compute=0x%04x%s\n",
            out->bc_native_mask, out->bc_decode_mask, out->bc_decode_forced ? " (force)" : "");

    // #398：D24 深度附件不是必备能力（三星 Xclipse 只有 D16S8 / D32S8）。缺了就让 NVN DEPTH24(_STENCIL8)
    // 按 D32 建，与 Mac 后端同一做法。位定义同 nvn_vk_format.h 的 NVN_VK_DEPTH_SUBST_*；格式映射在
    // nvn_vk_format.c，弱引用：只链 vk_device.c 的宿主探针照旧能链接（它们不走 NVN 格式映射）。
    {
        extern uint32_t nvn_vk_depth_subst_pick(VkFormatFeatureFlags, VkFormatFeatureFlags,
                                                VkFormatFeatureFlags, VkFormatFeatureFlags) __attribute__((weak));
        extern void nvn_vk_format_set_depth_subst(uint32_t) __attribute__((weak));
        const VkFormat dv[4] = { VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT,
                                 VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D32_SFLOAT };
        VkFormatFeatureFlags df[4];
        for (int i = 0; i < 4; i++) {
            VkFormatProperties fp;
            memset(&fp, 0, sizeof fp);
            vkGetPhysicalDeviceFormatProperties(out->physical, dv[i], &fp);
            df[i] = fp.optimalTilingFeatures;
        }
        out->depth_subst_mask = nvn_vk_depth_subst_pick ? nvn_vk_depth_subst_pick(df[0], df[1], df[2], df[3]) : 0;
        if (nvn_vk_format_set_depth_subst) nvn_vk_format_set_depth_subst(out->depth_subst_mask);
        fprintf(stderr, "[s2a] vk depth route: D24S8->%s X8D24->%s\n",
                (out->depth_subst_mask & 1u) ? "D32S8" : "native", (out->depth_subst_mask & 2u) ? "D32" : "native");
    }

    out->has_swapchain = has_device_extension(out->physical, "VK_KHR_swapchain");
    out->has_swapchain_maintenance1 = has_device_extension(out->physical, "VK_EXT_swapchain_maintenance1");
    const int has_timeline = has_device_extension(out->physical, "VK_KHR_timeline_semaphore");
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance = {0};
    maintenance.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT;
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {0};
    timeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    VkPhysicalDeviceShaderDrawParametersFeatures draw_parameters = {0};
    draw_parameters.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES;
    VkPhysicalDeviceIndexTypeUint8FeaturesEXT index_u8 = {0};
    index_u8.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_EXT;
    // #975：VK_EXT_4444_formats 给 NVN RGBA4 的精确格式 A4B4G4R4（可选；没有就走退回格式 + 通道补偿）。
    VkPhysicalDevice4444FormatsFeaturesEXT f4444 = {0};
    f4444.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT;
    const int has_4444 = has_device_extension(out->physical, "VK_EXT_4444_formats");
    // #1070：placed 映射探针（只查、不启用）。NDK 29 自带的头（275 版）还没有这个扩展：结构与类型号照 Vulkan 头原文补在本地
#ifndef VK_EXT_map_memory_placed
    typedef struct { VkStructureType sType; void *pNext; VkBool32 memoryMapPlaced, memoryMapRangePlaced, memoryUnmapReserve; } VkPhysicalDeviceMapMemoryPlacedFeaturesEXT;
    typedef struct { VkStructureType sType; void *pNext; VkDeviceSize minPlacedMemoryMapAlignment; } VkPhysicalDeviceMapMemoryPlacedPropertiesEXT;
#define S2A_STYPE_PLACED_FEATURES ((VkStructureType)1000272000)
#define S2A_STYPE_PLACED_PROPERTIES ((VkStructureType)1000272001)
#else
#define S2A_STYPE_PLACED_FEATURES VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT
#define S2A_STYPE_PLACED_PROPERTIES VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT
#endif
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT placed = {0};
    placed.sType = S2A_STYPE_PLACED_FEATURES;
    out->placed_ext = has_device_extension(out->physical, "VK_EXT_map_memory_placed");
    out->map_memory2_ext = has_device_extension(out->physical, "VK_KHR_map_memory2");
    // 出包预编库的顶点着色器不改写深度（near = 0 口径）；near = -w 的游戏靠管线把裁剪深度设成 [-1, 1] 得到同一结果
    VkPhysicalDeviceDepthClipControlFeaturesEXT dcc = {0};
    dcc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT;
    const int has_dcc = has_device_extension(out->physical, "VK_EXT_depth_clip_control");
    // VK_EXT_host_query_reset（三机 8E/9400/9000 与 lavapipe 全支持）：主机侧直接重置查询池，
    // 省去命令缓冲内 vkCmdResetQueryPool 及 report_ts 的独立前置缓冲 init_cb + ALL_COMMANDS 全管线屏障。
    VkPhysicalDeviceHostQueryResetFeaturesEXT hqr = {0};
    hqr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES_EXT;
    const int has_hqr = has_device_extension(out->physical, VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME);
    // 设备按 Vulkan 1.1 创建：扩展的 properties2 / maintenance3 依赖由 1.1 满足。
    // 扩展不可枚举时保持未知；仅在列出且物理设备版本满足依赖时查询。
    char device_fault_why[96];
    out->device_fault_ext_state = extension_state(out->physical, VK_EXT_DEVICE_FAULT_EXTENSION_NAME,
                                                   device_fault_why, sizeof device_fault_why);
    char descriptor_why[96] = "";
    out->descriptor_indexing_ext_state = extension_state(out->physical, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME,
                                                          descriptor_why, sizeof descriptor_why);
    if (out->descriptor_indexing_ext_state < 0)
        S2A_DLOG("【红】vk 设备扩展 %s：枚举失败（%s），能力未知，按未启用处理\n",
                 VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME, descriptor_why);
    int descriptor_query = out->descriptor_indexing_ext_state == 1 && out->properties.apiVersion >= VK_API_VERSION_1_1;
    VkPhysicalDeviceDescriptorIndexingFeaturesEXT descriptor_supported = {0};
    descriptor_supported.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT;
    VkPhysicalDeviceDescriptorIndexingFeaturesEXT descriptor_enabled = {0};
    descriptor_enabled.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT;
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border = {0};
    border.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
    const int want_gpl = prop_int("debug.s2a.nvk_pipe_gpl", 1) == 1;
    const int probe_gpl = want_gpl &&
        has_device_extension(out->physical, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
        has_device_extension(out->physical, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    const int has_cache_ctl = has_device_extension(out->physical, VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME);
    VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT cache_ctl_supported = {0};
    cache_ctl_supported.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT;
    VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT cache_ctl_enabled = {0};
    cache_ctl_enabled.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT;
    const char *robust2_ext = NULL;
    if (enabled_features.robustBufferAccess) {
        if (has_device_extension(out->physical, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME))
            robust2_ext = VK_EXT_ROBUSTNESS_2_EXTENSION_NAME;
        // Vulkan 的 KHR 别名与 EXT 共用结构和 sType；NDK 29 尚未声明 KHR 名。
        else if (has_device_extension(out->physical, "VK_KHR_robustness2"))
            robust2_ext = "VK_KHR_robustness2";
    }
    const int has_vbuf2 = has_device_extension(out->physical, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT vbuf2_supported = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT,
    };
    VkPhysicalDeviceRobustness2FeaturesEXT robust2_supported = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
    };
    {
        VkPhysicalDeviceFeatures2 query = {0};
        query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        // 只属于扩展的特性结构只在设备列出该扩展时挂（规范：pNext 上的结构必须属于设备支持的版本或扩展；没列却挂，驱动多半忽略、位停在 0）。
        //   index_type_uint8 原先无条件挂进查询链（启用时才看扩展），#1879 的形态档假驱动按规范判红后发现
        const int has_u8 = has_device_extension(out->physical, "VK_EXT_index_type_uint8");
        void **tail = &draw_parameters.pNext; *tail = NULL;
        if (has_timeline) { *tail = &timeline; tail = &timeline.pNext; *tail = NULL; }
        if (has_u8) { *tail = &index_u8; tail = &index_u8.pNext; *tail = NULL; }
        if (has_4444) { *tail = &f4444; tail = &f4444.pNext; *tail = NULL; }
        if (has_dcc) { *tail = &dcc; tail = &dcc.pNext; *tail = NULL; }
        if (has_hqr) { *tail = &hqr; tail = &hqr.pNext; *tail = NULL; }
        if (has_cache_ctl) { *tail = &cache_ctl_supported; tail = &cache_ctl_supported.pNext; *tail = NULL; }
        if (probe_gpl) { *tail = &gpl; tail = &gpl.pNext; *tail = NULL; }
        query.pNext = &draw_parameters;
        if (out->has_swapchain_maintenance1) {
            maintenance.pNext = &draw_parameters;
            query.pNext = &maintenance;
        }
        if (out->placed_ext) { placed.pNext = query.pNext; query.pNext = &placed; }   // 只在列出扩展时挂查询结构（同下）
        if (has_device_extension(out->physical, "VK_EXT_custom_border_color")) {   // 只在 advertise 时挂查询结构
            border.pNext = query.pNext;
            query.pNext = &border;
        }
        if (descriptor_query) { descriptor_supported.pNext = query.pNext; query.pNext = &descriptor_supported; }
        if (has_vbuf2) { vbuf2_supported.pNext = query.pNext; query.pNext = &vbuf2_supported; }
        if (robust2_ext) { robust2_supported.pNext = query.pNext; query.pNext = &robust2_supported; }
        vkGetPhysicalDeviceFeatures2(out->physical, &query);
        if (descriptor_query) {
            out->descriptor_indexing_runtime = descriptor_supported.runtimeDescriptorArray == VK_TRUE;
            out->descriptor_indexing_partial = descriptor_supported.descriptorBindingPartiallyBound == VK_TRUE;
            out->descriptor_indexing_sampled_nonuniform = descriptor_supported.shaderSampledImageArrayNonUniformIndexing == VK_TRUE;
            out->descriptor_indexing_storage_nonuniform = descriptor_supported.shaderStorageImageArrayNonUniformIndexing == VK_TRUE;
            out->descriptor_indexing_variable_count = descriptor_supported.descriptorBindingVariableDescriptorCount == VK_TRUE;
            out->descriptor_indexing_sampled_update_after_bind = descriptor_supported.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE;
        }
        out->swapchain_maintenance1_enabled = out->has_swapchain_maintenance1 &&
            instance_surface_maintenance1 && instance_surface_capabilities2 && maintenance.swapchainMaintenance1 == VK_TRUE;
        out->timeline_semaphore_enabled = has_timeline && timeline.timelineSemaphore == VK_TRUE;
        out->shader_draw_parameters_enabled = draw_parameters.shaderDrawParameters == VK_TRUE;
        out->formats_4444_enabled = has_4444 && f4444.formatA4B4G4R4 == VK_TRUE;
        out->depth_clip_control_enabled = has_dcc && dcc.depthClipControl == VK_TRUE;
        out->placed_map = out->placed_ext && placed.memoryMapPlaced == VK_TRUE;
        out->placed_range = out->placed_ext && placed.memoryMapRangePlaced == VK_TRUE;
        out->placed_unmap_reserve = out->placed_ext && placed.memoryUnmapReserve == VK_TRUE;
        index_u8.pNext = NULL;   // 查询链拆掉；建设备的链在下面按启用情况重接
    }
    // C2 顶点 SPIR-V 声明 DrawParameters（gl_VertexIndex / gl_InstanceIndex）；没有该特征不能合法消费模块。
    if (!out->shader_draw_parameters_enabled)
        return fail(why, why_size, "required feature missing: shaderDrawParameters");

    // 容量 = 所有可选扩展同时启用时的项数（swapchain / maintenance1 / 校准 / index_type_uint8 / display_timing / host import /
    // AHB + queue_family_foreign / indirect count / 4444 / 实例除数 / 镜像夹取 / 自定义边框色 / 深度裁剪控制 / min-max 归约，校准 KHR / EXT 二选一 = 15；加 descriptor indexing / load_store_op_none / timeline 共 18），留余量。
    // 整组齐全才启用：缺任一项时可继续启动，但不承诺 pool/non-uniform 能力。
    // 存储图像非一致索引也必须一起启用：生成器（MarkNonUniform）一开就同时声明采样 + 存储两种能力，
    // 只启用采样会让 SPIR-V 的能力声明与设备不符（C1 的 profile 一致性核对按这条走）。
    const int descriptor_enable = descriptor_query && out->descriptor_indexing_runtime &&
                                  out->descriptor_indexing_partial && out->descriptor_indexing_sampled_nonuniform &&
                                  out->descriptor_indexing_storage_nonuniform;
    const int want_hqr = prop_int("debug.s2a.nvk_host_query_reset", 1) != 0;
    const int hqr_enable = has_hqr && hqr.hostQueryReset == VK_TRUE && want_hqr;
    const int want_cache_ctl = prop_int("debug.s2a.nvk_pipe_cache_ctl", 1) != 0;
    const int cache_ctl_enable = want_cache_ctl && has_cache_ctl &&
                                 cache_ctl_supported.pipelineCreationCacheControl == VK_TRUE;
    const char *device_ext[29];
    uint32_t device_ext_count = 0;
    const uint32_t robust2_ext_at = device_ext_count;
    if (robust2_supported.robustBufferAccess2) {
        VkPhysicalDeviceRobustness2PropertiesEXT bounds = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT,
        };
        VkPhysicalDeviceProperties2 properties = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &bounds,
        };
        vkGetPhysicalDeviceProperties2(out->physical, &properties);
        out->robust_uniform_alignment = bounds.robustUniformBufferAccessSizeAlignment;
        out->robust_storage_alignment = bounds.robustStorageBufferAccessSizeAlignment;
        out->robust_buffer_access2_enabled = out->robust_uniform_alignment && out->robust_storage_alignment;
        if (out->robust_buffer_access2_enabled) device_ext[device_ext_count++] = robust2_ext;
    }
    const uint32_t vbuf2_ext_at = device_ext_count;
    int vbuf2_enabled = has_vbuf2 && vbuf2_supported.extendedDynamicState && out->robust_buffer_access2_enabled;
    if (vbuf2_enabled) device_ext[device_ext_count++] = VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME;
    if (hqr_enable) device_ext[device_ext_count++] = VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME;
    // 反馈没有独立的 feature 位。实例仍申请 1.1，物理设备报 1.3 也须实际启用 EXT。
    const int pipe_feedback_core = s2a_vk_effective_api(out->properties.apiVersion) >= VK_API_VERSION_1_3;
    const int pipe_feedback_ext = !pipe_feedback_core &&
        has_device_extension(out->physical, VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME);
    if (pipe_feedback_ext) device_ext[device_ext_count++] = VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME;
    const uint32_t gpl_ext_at = device_ext_count;
    if (gpl.graphicsPipelineLibrary) {
        device_ext[device_ext_count++] = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME;
        device_ext[device_ext_count++] = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME;
    }
    if (cache_ctl_enable) device_ext[device_ext_count++] = VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME;
    // apiVersion=1.1，不能拿物理设备支持 1.3 当作应用已启用核心 NONE。
    // 此扩展没有额外 feature 位；缺失时仍走独立快照，不能用 DONT_CARE 假代 NONE。
    out->load_store_op_none_enabled = has_device_extension(out->physical, VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME);
    if (out->load_store_op_none_enabled) device_ext[device_ext_count++] = VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME;
    S2A_DLOG("[s2a] vk read-only attachment: load_store_op_none=%d\n", out->load_store_op_none_enabled);
    if (out->has_swapchain) device_ext[device_ext_count++] = "VK_KHR_swapchain";
    // 格式列表（VkImageFormatListCreateInfo）：可改格式的颜色图按列表建，Adreno 才保 UBWC 帧缓冲压缩（backend_vulkan.c tex_fmt_allowed 一节）
    out->image_format_list_enabled = has_device_extension(out->physical, "VK_KHR_image_format_list");
    if (out->image_format_list_enabled) device_ext[device_ext_count++] = "VK_KHR_image_format_list";
    if (out->swapchain_maintenance1_enabled) device_ext[device_ext_count++] = "VK_EXT_swapchain_maintenance1";
    if (has_timeline) device_ext[device_ext_count++] = "VK_KHR_timeline_semaphore";
    // 时间戳换算成游戏时钟要用校准扩展求 GPU 域与 CLOCK_MONOTONIC 的偏移。两种扩展同名同签名，
    // 优先 KHR；都没有时时间戳走“完成点取 guest_tick”的兜底（不是伪造 GPU 时刻）。
    out->calibrated_timestamps = 0;
    if (has_device_extension(out->physical, "VK_KHR_calibrated_timestamps")) {
        out->calibrated_timestamps = 1;
        device_ext[device_ext_count++] = "VK_KHR_calibrated_timestamps";
    } else if (has_device_extension(out->physical, "VK_EXT_calibrated_timestamps")) {
        out->calibrated_timestamps = 2;
        device_ext[device_ext_count++] = "VK_EXT_calibrated_timestamps";
    }
    out->index_type_uint8_enabled = has_device_extension(out->physical, "VK_EXT_index_type_uint8") &&
                                    index_u8.indexTypeUint8 == VK_TRUE;
    if (out->index_type_uint8_enabled) device_ext[device_ext_count++] = "VK_EXT_index_type_uint8";
    // B2：display_timing 在驱动 advertise 且 debug.s2a.display_timing=1 时才启用——默认关：
    // 默认路径不请求扩展、不挂 presentID、不轮询（同 frame_log/gpu_time 惯例）。
    // has_display_timing = advertise ∧ 本局已启用，cap 位与 attach 的 supported 都按可用性如实报。
    out->has_display_timing = has_device_extension(out->physical, "VK_GOOGLE_display_timing") &&
                              prop_int("debug.s2a.display_timing", 0) == 1;
    if (out->has_display_timing) device_ext[device_ext_count++] = "VK_GOOGLE_display_timing";
    // 零拷贝可行性探测（只读，不改行为）：VK_EXT_external_memory_host 允许把一个 host 指针导入成 VkBuffer
    // 内存——这是把 guest 内存直接交给 GPU、免掉每笔 memcpy 的唯一合法路径（Metal 侧靠
    // newBufferWithBytesNoCopy 就做到了）。这里只查 advertise + 对齐要求；是否启用由调用方按属性决定。
    out->has_external_memory_host = has_device_extension(out->physical, "VK_EXT_external_memory_host");
    if (out->has_external_memory_host) {
        PFN_vkGetPhysicalDeviceProperties2 get2 = (PFN_vkGetPhysicalDeviceProperties2)
            vkGetInstanceProcAddr(out->instance, "vkGetPhysicalDeviceProperties2");
        if (get2) {
            VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {0};
            hp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT;
            VkPhysicalDeviceProperties2 p2 = {0};
            p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            p2.pNext = &hp;
            get2(out->physical, &p2);
            out->host_pointer_alignment = hp.minImportedHostPointerAlignment;
        }
    }
    {
        int want = prop_int("debug.s2a.host_import", 0);
        out->external_memory_host_enabled = out->has_external_memory_host && want;
        S2A_DLOG( "[s2a] host import: ext=%d want=%d enabled=%d align=%llu\n",
                out->has_external_memory_host, want, out->external_memory_host_enabled,
                (unsigned long long)out->host_pointer_alignment);
    }
    // Android 共享后备页（AHB）：与 host import 同一件事的另一种实现，按设备实际支持二选一。
    out->has_ahb_import = has_device_extension(out->physical, "VK_ANDROID_external_memory_android_hardware_buffer");
    out->ahb_import_enabled = out->has_ahb_import && prop_int("debug.s2a.mem_shared", 1);   // 本片起默认开：设备不支持 AHB 时 has_ahb_import=0，等价于关闭；debug.s2a.mem_shared=0 可关
    // 按规范：导入外部内存后当前队列族要能使用它，必须同时启用 VK_EXT_queue_family_foreign。
    // 设备不提供这条扩展时不能只启用 AHB（会违反 spec），整条零拷贝路径关掉、回退上传。
    out->has_queue_family_foreign = has_device_extension(out->physical, "VK_EXT_queue_family_foreign");
    if (out->ahb_import_enabled && !out->has_queue_family_foreign) {
        out->ahb_import_enabled = 0;
        S2A_DLOG( "[s2a] ahb import disabled: VK_EXT_queue_family_foreign missing\n");
    }
    S2A_DLOG( "[s2a] ahb import: ext=%d qff=%d enabled=%d\n", out->has_ahb_import,
            out->has_queue_family_foreign, out->ahb_import_enabled);

    // host_import 仍默认关（本机驱动不支持）；AHB 默认开（第 ② 片接线，debug.s2a.mem_shared=0 可关）：
    // 设备不支持 AHB 时 has_ahb_import=0，等价于关闭，绘制层继续走正确的上传路径。
    if (out->external_memory_host_enabled) device_ext[device_ext_count++] = "VK_EXT_external_memory_host";
    if (out->ahb_import_enabled) {
        device_ext[device_ext_count++] = "VK_ANDROID_external_memory_android_hardware_buffer";
        device_ext[device_ext_count++] = "VK_EXT_queue_family_foreign";   // 与 AHB 成对（VUID-vkCreateDevice / spec 外部内存要求）
    }
    int indirect_count_ext = has_device_extension(out->physical, "VK_KHR_draw_indirect_count");
    if (indirect_count_ext) device_ext[device_ext_count++] = "VK_KHR_draw_indirect_count";
    // #977：NVN 顶点流的实例除数大于 1 要 VK_EXT_vertex_attribute_divisor（可选；没有时除数大于 1 的管线建不出来、具名报红）。
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT vdiv = {0};
    vdiv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT;
    if (has_device_extension(out->physical, "VK_EXT_vertex_attribute_divisor")) {
        VkPhysicalDeviceFeatures2 q = {0};
        q.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        q.pNext = &vdiv;
        vkGetPhysicalDeviceFeatures2(out->physical, &q);
        VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT vdp = {0};
        vdp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 p2 = {0};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &vdp;
        vkGetPhysicalDeviceProperties2(out->physical, &p2);
        out->vertex_divisor_enabled = vdiv.vertexAttributeInstanceRateDivisor == VK_TRUE && vdp.maxVertexAttribDivisor > 1;
        out->max_vertex_attrib_divisor = out->vertex_divisor_enabled ? vdp.maxVertexAttribDivisor : 0;
    }
    if (out->vertex_divisor_enabled) device_ext[device_ext_count++] = "VK_EXT_vertex_attribute_divisor";
    fprintf(stderr, "[s2a] vk vertex divisor: enabled=%d max=%u\n", out->vertex_divisor_enabled, out->max_vertex_attrib_divisor);
    // #976：NVN 的 MIRROR_CLAMP_TO_EDGE 环绕。扩展没有特性结构，advertise 即可启用；没有时建这种采样器报 UNSUPPORTED。
    out->sampler_mirror_clamp_enabled = has_device_extension(out->physical, "VK_KHR_sampler_mirror_clamp_to_edge");
    if (out->sampler_mirror_clamp_enabled) device_ext[device_ext_count++] = "VK_KHR_sampler_mirror_clamp_to_edge";
    if (out->formats_4444_enabled) device_ext[device_ext_count++] = "VK_EXT_4444_formats";
    if (out->depth_clip_control_enabled) device_ext[device_ext_count++] = "VK_EXT_depth_clip_control";
    // #976：NVN 的任意边框色。要 customBorderColors 特性；customBorderColorWithoutFormat 按设备如实开（没有时后端建这种采样器报 UNSUPPORTED）。
    out->custom_border_enabled = border.customBorderColors == VK_TRUE;
    out->custom_border_without_format = out->custom_border_enabled && border.customBorderColorWithoutFormat == VK_TRUE;
    out->custom_border_max = 0;
    if (out->custom_border_enabled) {
        device_ext[device_ext_count++] = "VK_EXT_custom_border_color";
        VkPhysicalDeviceCustomBorderColorPropertiesEXT bp = {0};
        bp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 p2 = {0};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &bp;
        vkGetPhysicalDeviceProperties2(out->physical, &p2);
        out->custom_border_max = bp.maxCustomBorderColorSamplers;
    }
    if (descriptor_enable) device_ext[device_ext_count++] = VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME;
    // #976：NVN 采样器的 min / max 归约。扩展没有特性结构；属性里的 filterMinmaxImageComponentMapping 决定归约结果的可用分量。
    out->sampler_minmax_enabled = has_device_extension(out->physical, "VK_EXT_sampler_filter_minmax");
    if (out->sampler_minmax_enabled) {
        VkPhysicalDeviceSamplerFilterMinmaxPropertiesEXT mp = {0};
        mp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_FILTER_MINMAX_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 p2 = {0};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &mp;
        vkGetPhysicalDeviceProperties2(out->physical, &p2);
        out->minmax_image_mapping = mp.filterMinmaxImageComponentMapping == VK_TRUE;
        device_ext[device_ext_count++] = "VK_EXT_sampler_filter_minmax";
    }
    fprintf(stderr, "[s2a] vk sampler minmax: enabled=%d image_mapping=%d\n", out->sampler_minmax_enabled, out->minmax_image_mapping);
    out->device_extension_count = device_ext_count;

    // #975：NVN 16 位打包格式的路由（格式表在 nvn_vk_format.c 的 k_p16，弱引用同 #398 深度替换）。
    // 精确格式要扩展的：A4B4G4R4 看上面 4444 是否启用；A1B5G5R5 要 VK_KHR_maintenance5，本设备按 Vulkan 1.1 建，
    // 它的依赖链（dynamic_rendering → depth_stencil_resolve → create_renderpass2）这里不开，按不可用处理（走退回格式）。
    {
        extern int nvn_vk_p16_entry(int, uint32_t *, VkFormat *, VkFormat *) __attribute__((weak));
        extern uint32_t nvn_vk_p16_fallback_pick(const VkFormatFeatureFlags *, const VkFormatFeatureFlags *) __attribute__((weak));
        extern void nvn_vk_format_set_p16_fallback(uint32_t) __attribute__((weak));
        VkFormatFeatureFlags ex[8] = {0}, fb[8] = {0};   // 8 = NVN_VK_P16_N
        VkFormat e = VK_FORMAT_UNDEFINED, f = VK_FORMAT_UNDEFINED;
        for (int i = 0; nvn_vk_p16_entry && i < 8 && nvn_vk_p16_entry(i, NULL, &e, &f); i++) {
            VkFormatProperties fp;
            int gated = (e == VK_FORMAT_A4B4G4R4_UNORM_PACK16_EXT && !out->formats_4444_enabled) || e == VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR;
            if (!gated) { s2a_vk_format_properties(out->physical, e, &fp); ex[i] = fp.optimalTilingFeatures; }
            if (f != VK_FORMAT_UNDEFINED) { s2a_vk_format_properties(out->physical, f, &fp); fb[i] = fp.optimalTilingFeatures; }
        }
        out->p16_fallback_mask = nvn_vk_p16_fallback_pick ? nvn_vk_p16_fallback_pick(ex, fb) : 0;
        if (nvn_vk_format_set_p16_fallback) nvn_vk_format_set_p16_fallback(out->p16_fallback_mask);
        fprintf(stderr, "[s2a] vk packed16 route: 4444=%d fallback=0x%02x\n", out->formats_4444_enabled, out->p16_fallback_mask);
    {   // #1070 placed 探针：对齐值与单次分配上限（属性链；只读，不改任何启用项）
        VkPhysicalDeviceMapMemoryPlacedPropertiesEXT pp = {0}; pp.sType = S2A_STYPE_PLACED_PROPERTIES;
        VkPhysicalDeviceMaintenance3Properties m3 = {0}; m3.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES;
        if (out->placed_ext) m3.pNext = &pp;
        VkPhysicalDeviceProperties2 p2 = {0}; p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2; p2.pNext = &m3;
        vkGetPhysicalDeviceProperties2(out->physical, &p2);
        out->placed_align = out->placed_ext ? (uint64_t)pp.minPlacedMemoryMapAlignment : 0;
        out->max_alloc = (uint64_t)m3.maxMemoryAllocationSize;
        fprintf(stderr, "[s2a] vk placed map: ext=%d map2=%d placed=%d range=%d unmap_reserve=%d align=%llu max_alloc=%llu（只查未启用）\n",
                out->placed_ext, out->map_memory2_ext, out->placed_map, out->placed_range, out->placed_unmap_reserve,
                (unsigned long long)out->placed_align, (unsigned long long)out->max_alloc);
    }
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {0};
    queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue_info.queueFamilyIndex = out->queue_family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    VkDeviceCreateInfo device_info = {0};
    device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    device_info.pEnabledFeatures = &enabled_features;
    device_info.enabledExtensionCount = device_ext_count;
    device_info.ppEnabledExtensionNames = device_ext;
    draw_parameters.shaderDrawParameters = VK_TRUE;
    draw_parameters.pNext = has_timeline ? (VkBaseInStructure *)&timeline
                          : out->index_type_uint8_enabled ? (VkBaseInStructure *)&index_u8 : NULL;
    timeline.timelineSemaphore = out->timeline_semaphore_enabled ? VK_TRUE : VK_FALSE;
    timeline.pNext = out->index_type_uint8_enabled ? (VkBaseInStructure *)&index_u8 : NULL;
    index_u8.indexTypeUint8 = out->index_type_uint8_enabled ? VK_TRUE : VK_FALSE;
    if (out->swapchain_maintenance1_enabled) {
        maintenance.swapchainMaintenance1 = VK_TRUE;
        maintenance.pNext = &draw_parameters;
        device_info.pNext = &maintenance;
    } else {
        device_info.pNext = &draw_parameters;
    }
    if (out->vertex_divisor_enabled) {   // 接在链尾：只开实例除数（零除数用不到：NVN 除数 0 = 逐顶点）
        vdiv.vertexAttributeInstanceRateDivisor = VK_TRUE;
        vdiv.vertexAttributeInstanceRateZeroDivisor = VK_FALSE;
        vdiv.pNext = NULL;
        VkBaseOutStructure *tail = (VkBaseOutStructure *)&device_info;
        while (tail->pNext) tail = tail->pNext;
        tail->pNext = (VkBaseOutStructure *)&vdiv;
    }
    if (out->formats_4444_enabled) {   // 接在链尾：只开 A4B4G4R4（A4R4G4B4 用不到）
        f4444.formatA4B4G4R4 = VK_TRUE;
        f4444.formatA4R4G4B4 = VK_FALSE;
        f4444.pNext = NULL;
        VkBaseOutStructure *tail = (VkBaseOutStructure *)device_info.pNext;
        while (tail->pNext) tail = tail->pNext;
        tail->pNext = (VkBaseOutStructure *)&f4444;
    }
    if (out->depth_clip_control_enabled) {   // 同样接在链尾（查询时它挂在 index_u8 后面，这里重接）
        dcc.depthClipControl = VK_TRUE;
        dcc.pNext = NULL;
        VkBaseOutStructure *tail = (VkBaseOutStructure *)device_info.pNext;
        while (tail->pNext) tail = tail->pNext;
        tail->pNext = (VkBaseOutStructure *)&dcc;
    }
    if (out->custom_border_enabled) {
        border.customBorderColors = VK_TRUE;
        border.customBorderColorWithoutFormat = out->custom_border_without_format ? VK_TRUE : VK_FALSE;
        border.pNext = (void *)device_info.pNext;
        device_info.pNext = &border;
    }
    if (descriptor_enable) {
        // 用全零的新结构，避免把查询结果中其他已支持但当前不用的位误传为启用。
        descriptor_enabled.runtimeDescriptorArray = VK_TRUE;
        descriptor_enabled.descriptorBindingPartiallyBound = VK_TRUE;
        descriptor_enabled.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
        descriptor_enabled.shaderStorageImageArrayNonUniformIndexing = VK_TRUE;
        descriptor_enabled.pNext = (void *)device_info.pNext;
        device_info.pNext = &descriptor_enabled;
    }
    VkPhysicalDeviceHostQueryResetFeaturesEXT hqr_enabled = {0};
    hqr_enabled.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES_EXT;
    if (hqr_enable) {
        hqr_enabled.hostQueryReset = VK_TRUE;
        hqr_enabled.pNext = (void *)device_info.pNext;
        device_info.pNext = &hqr_enabled;
    }
    if (cache_ctl_enable) {
        cache_ctl_enabled.pipelineCreationCacheControl = VK_TRUE;
        cache_ctl_enabled.pNext = (void *)device_info.pNext;
        device_info.pNext = &cache_ctl_enabled;
    }
    VkPhysicalDeviceRobustness2FeaturesEXT robust2_enabled = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
        .robustBufferAccess2 = VK_TRUE,
    };
    if (out->robust_buffer_access2_enabled) {
        robust2_enabled.pNext = (void *)device_info.pNext;
        device_info.pNext = &robust2_enabled;
    }
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT vbuf2_features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT,
        .extendedDynamicState = VK_TRUE,
    };
    if (vbuf2_enabled) {
        vbuf2_features.pNext = (void *)device_info.pNext;
        device_info.pNext = &vbuf2_features;
    }
    if (gpl.graphicsPipelineLibrary) {
        gpl.pNext = (void *)device_info.pNext;
        device_info.pNext = &gpl;
    }
    VkResult device_result = vkCreateDevice(out->physical, &device_info, NULL, &out->device);
    if (gpl.graphicsPipelineLibrary &&
        (device_result == VK_ERROR_FEATURE_NOT_PRESENT || device_result == VK_ERROR_EXTENSION_NOT_PRESENT ||
         device_result == VK_ERROR_INITIALIZATION_FAILED)) {
        // 驱动公布的可选 GPL 能力仍可能在逻辑设备创建时拒绝，只撤这两个扩展及其 feature。
        const uint32_t tail = device_info.enabledExtensionCount - gpl_ext_at - 2;
        memmove(device_ext + gpl_ext_at, device_ext + gpl_ext_at + 2, tail * sizeof device_ext[0]);
        device_info.enabledExtensionCount -= 2;
        device_info.pNext = gpl.pNext;
        gpl.graphicsPipelineLibrary = VK_FALSE;
        S2A_DLOG("[s2a] vk graphics pipeline library: device create rejected (%d), retry without GPL\n", (int)device_result);
        device_result = vkCreateDevice(out->physical, &device_info, NULL, &out->device);
    }
    if (vbuf2_enabled &&
        (device_result == VK_ERROR_FEATURE_NOT_PRESENT || device_result == VK_ERROR_EXTENSION_NOT_PRESENT)) {
        const uint32_t tail = device_info.enabledExtensionCount - vbuf2_ext_at - 1;
        memmove(device_ext + vbuf2_ext_at, device_ext + vbuf2_ext_at + 1, tail * sizeof device_ext[0]);
        device_info.enabledExtensionCount--;
        device_info.pNext = vbuf2_features.pNext;
        vbuf2_enabled = 0;
        out->device_extension_count = device_info.enabledExtensionCount;
        S2A_DLOG("[s2a] vk sized vertex binding: device create rejected (%d), retry without extended dynamic state\n",
                 (int)device_result);
        device_result = vkCreateDevice(out->physical, &device_info, NULL, &out->device);
    }
    if (out->robust_buffer_access2_enabled &&
        (device_result == VK_ERROR_FEATURE_NOT_PRESENT || device_result == VK_ERROR_EXTENSION_NOT_PRESENT)) {
        const uint32_t tail = device_info.enabledExtensionCount - robust2_ext_at - 1;
        memmove(device_ext + robust2_ext_at, device_ext + robust2_ext_at + 1, tail * sizeof device_ext[0]);
        device_info.enabledExtensionCount--;
        device_info.pNext = robust2_enabled.pNext;
        out->robust_buffer_access2_enabled = 0;
        out->robust_uniform_alignment = out->robust_storage_alignment = 0;
        out->device_extension_count = device_info.enabledExtensionCount;
        S2A_DLOG("[s2a] vk robustness2: device create rejected (%d), retry with core robustness\n", (int)device_result);
        device_result = vkCreateDevice(out->physical, &device_info, NULL, &out->device);
    }
    if (device_result != VK_SUCCESS) return fail(why, why_size, "vkCreateDevice failed");
    S2A_DLOG("[s2a] vk robust buffer access2: enabled=%d uniform_align=%llu storage_align=%llu\n",
             out->robust_buffer_access2_enabled, (unsigned long long)out->robust_uniform_alignment,
             (unsigned long long)out->robust_storage_alignment);
    if (vbuf2_enabled) {
        out->bind_vertex_buffers2 = (PFN_vkCmdBindVertexBuffers2EXT)vkGetDeviceProcAddr(out->device, "vkCmdBindVertexBuffers2EXT");
        out->bind_vbuf2_enabled = out->bind_vertex_buffers2 != NULL;
    }
    S2A_DLOG("[s2a] vk sized vertex binding: ext=%d feature=%d enabled=%d\n",
             has_vbuf2, vbuf2_supported.extendedDynamicState == VK_TRUE, out->bind_vbuf2_enabled);
    if (hqr_enable) {
        out->reset_query_pool = (PFN_vkResetQueryPoolEXT)vkGetDeviceProcAddr(out->device, "vkResetQueryPoolEXT");
        out->host_query_reset_enabled = out->reset_query_pool != NULL;
    }
    S2A_DLOG("[s2a] vk host query reset: ext=%d feature=%d want=%d entry=%d enabled=%d\n",
             has_hqr, hqr.hostQueryReset == VK_TRUE, want_hqr, out->reset_query_pool != NULL, out->host_query_reset_enabled);
    out->pipeline_creation_feedback_enabled = pipe_feedback_core || pipe_feedback_ext;
    if (gpl.graphicsPipelineLibrary) {
        // There is no separate independent-sets feature bit. Probe the layout
        // once before admitting this device to the library path.
        const VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT};
        VkPipelineLayout probe;
        VkResult r = vkCreatePipelineLayout(out->device, &ci, NULL, &probe);
        if (r == VK_SUCCESS) {
            out->graphics_pipeline_library_enabled = 1;
            vkDestroyPipelineLayout(out->device, probe, NULL);
        } else {
            S2A_DLOG("[s2a] vk graphics pipeline library: independent layout unavailable (%d)\n", (int)r);
        }
    }
    S2A_DLOG("[s2a] vk graphics pipeline library: want=%d probe=%d enabled=%d\n",
             want_gpl, probe_gpl, out->graphics_pipeline_library_enabled);
    out->pipeline_creation_cache_control_enabled = cache_ctl_enable;
    S2A_DLOG("[s2a] vk pipeline cache control: ext=%d feature=%d want=%d enabled=%d\n",
             has_cache_ctl, cache_ctl_supported.pipelineCreationCacheControl == VK_TRUE,
             want_cache_ctl, out->pipeline_creation_cache_control_enabled);
    out->descriptor_indexing_enabled = descriptor_enable;
    S2A_DLOG("[s2a] vk descriptor indexing: ext_state=%d queried=%d runtime=%d partial=%d sampled_nonuniform=%d "
             "storage_nonuniform=%d variable_count=%d sampled_update_after_bind=%d enabled=%d "
             "stage_sampled=%u stage_samplers=%u set_sampled=%u set_samplers=%u\n",
             out->descriptor_indexing_ext_state, descriptor_query, out->descriptor_indexing_runtime,
             out->descriptor_indexing_partial, out->descriptor_indexing_sampled_nonuniform,
             out->descriptor_indexing_storage_nonuniform, out->descriptor_indexing_variable_count,
             out->descriptor_indexing_sampled_update_after_bind, out->descriptor_indexing_enabled,
             out->properties.limits.maxPerStageDescriptorSampledImages, out->properties.limits.maxPerStageDescriptorSamplers,
             out->properties.limits.maxDescriptorSetSampledImages, out->properties.limits.maxDescriptorSetSamplers);
    if (indirect_count_ext) {
        out->draw_indirect_count = (PFN_vkCmdDrawIndirectCountKHR)vkGetDeviceProcAddr(out->device, "vkCmdDrawIndirectCountKHR");
        out->draw_indexed_indirect_count = (PFN_vkCmdDrawIndexedIndirectCountKHR)vkGetDeviceProcAddr(out->device, "vkCmdDrawIndexedIndirectCountKHR");
        out->draw_indirect_count_enabled = out->draw_indirect_count && out->draw_indexed_indirect_count;
    }
    vkGetDeviceQueue(out->device, out->queue_family, 0, &out->queue);
    VkCommandPoolCreateInfo pool = {0};
    pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = out->queue_family;
    if (vkCreateCommandPool(out->device, &pool, NULL, &out->command_pool) != VK_SUCCESS)
        return fail(why, why_size, "vkCreateCommandPool failed");
    return 0;
}

int s2a_vk_device_wait_idle(struct s2a_vk_device *device) {
    if (!device || !device->device) return VK_SUCCESS;
    return (int)vkDeviceWaitIdle(device->device);
}

int s2a_vk_device_destroy(struct s2a_vk_device *device, int idle_proven) {
    if (!device) return 0;
    if (device->device) {
        if (!idle_proven && s2a_vk_device_wait_idle(device) != VK_SUCCESS) return -1;
        if (device->command_pool) vkDestroyCommandPool(device->device, device->command_pool, NULL);
        vkDestroyDevice(device->device, NULL);
    }
#if defined(__ANDROID__)
    if (device->instance && g_val_messenger) {
        PFN_vkDestroyDebugUtilsMessengerEXT rm = (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(device->instance, "vkDestroyDebugUtilsMessengerEXT");
        if (rm) rm(device->instance, g_val_messenger, NULL);
        g_val_messenger = VK_NULL_HANDLE;
    }
#endif
    if (device->instance) vkDestroyInstance(device->instance, NULL);
    memset(device, 0, sizeof *device);
    return 0;
}

uint32_t s2a_vk_memory_type(const struct s2a_vk_device *device, uint32_t type_bits,
                            VkMemoryPropertyFlags required, VkMemoryPropertyFlags *actual) {
    for (uint32_t i = 0; i < device->memory.memoryTypeCount && i < 32; i++) {
        VkMemoryPropertyFlags flags = device->memory.memoryTypes[i].propertyFlags;
        if ((type_bits & (1u << i)) && (flags & required) == required) {
            if (actual) *actual = flags;
            return i;
        }
    }
    return UINT32_MAX;
}

// 零拷贝探针：把一个真实 host 指针（guest 内存池的直映射地址）导入成 VkBuffer 内存，走完
// 「查 host 指针属性 → 建 buffer → 带 import 信息分配 → 绑定 → 映射 → 与 guest 内存对读」全流程，
// 再自己销毁。全程不改运行状态；任一步失败都写清是第几步、哪个 VkResult。
int s2a_vk_probe_host_import(struct s2a_vk_device *device, const void *host, size_t len,
                             char *why, size_t why_size) {
    if (!device || !device->device) return fail(why, why_size, "no device");
    if (!device->external_memory_host_enabled)
        return fail(why, why_size, "host import not enabled (needs VK_EXT_external_memory_host + debug.s2a.host_import=1)");
    if (!host || !len) return fail(why, why_size, "no host range");
    PFN_vkGetMemoryHostPointerPropertiesEXT get_props = (PFN_vkGetMemoryHostPointerPropertiesEXT)
        vkGetDeviceProcAddr(device->device, "vkGetMemoryHostPointerPropertiesEXT");
    if (!get_props) return fail(why, why_size, "vkGetMemoryHostPointerPropertiesEXT missing");

    // 1) 这个 host 指针能不能当 external memory 的来源？驱动在这里给出可用内存类型位。
    VkMemoryHostPointerPropertiesEXT hp = {0};
    hp.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;
    VkResult r = get_props(device->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &hp);
    if (r != VK_SUCCESS) {
        char t[96];
        snprintf(t, sizeof t, "step1 vkGetMemoryHostPointerPropertiesEXT rc=%d", (int)r);
        return fail(why, why_size, t);
    }
    size_t align = (size_t)(device->host_pointer_alignment ? device->host_pointer_alignment : 1);
    if ((uintptr_t)host % align) {
        char t[128];
        snprintf(t, sizeof t, "step1 host pointer %p not %zu-aligned", host, align);
        return fail(why, why_size, t);
    }

    // 2) 建一个和真实用途同形的 buffer（VB/IB/UBO 都要能当）。
    VkBufferCreateInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = len;
    bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buf = VK_NULL_HANDLE;
    r = vkCreateBuffer(device->device, &bi, NULL, &buf);
    if (r != VK_SUCCESS) {
        char t[96];
        snprintf(t, sizeof t, "step2 vkCreateBuffer rc=%d", (int)r);
        return fail(why, why_size, t);
    }
    int rc = -1;
    char text[160] = "";
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(device->device, buf, &mr);
    uint32_t bits = mr.memoryTypeBits & hp.memoryTypeBits;
    VkMemoryPropertyFlags flags = 0;
    uint32_t mt = s2a_vk_memory_type(device, bits, 0, &flags);
    if (mt == UINT32_MAX) {
        snprintf(text, sizeof text, "step2 no memory type shared by buffer(%#x)/host ptr(%#x)",
                 mr.memoryTypeBits, hp.memoryTypeBits);
        goto done;
    }
    // 3) 带 import 信息分配：这步成功才说明“驱动同意把这段 guest 内存当显存缓冲用”。
    {
        VkImportMemoryHostPointerInfoEXT imp = {0};
        imp.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        imp.pHostPointer = (void *)host;
        VkMemoryAllocateInfo mai = {0};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mt;
        mai.pNext = &imp;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        r = vkAllocateMemory(device->device, &mai, NULL, &mem);
        if (r != VK_SUCCESS) {
            snprintf(text, sizeof text, "step3 vkAllocateMemory(import) rc=%d allocSize=%llu mt=%u flags=%#x",
                     (int)r, (unsigned long long)mr.size, mt, flags);
            goto done;
        }
        // 4) 绑定 + 映射 + 对读：零拷贝要求 GPU 看到的就是 guest 内存本身。
        r = vkBindBufferMemory(device->device, buf, mem, 0);
        if (r != VK_SUCCESS) {
            snprintf(text, sizeof text, "step4 vkBindBufferMemory rc=%d", (int)r);
            vkFreeMemory(device->device, mem, NULL);
            goto done;
        }
        void *map = NULL;
        r = vkMapMemory(device->device, mem, 0, len, 0, &map);
        if (r != VK_SUCCESS) {
            snprintf(text, sizeof text, "step5 vkMapMemory rc=%d", (int)r);
            vkFreeMemory(device->device, mem, NULL);
            goto done;
        }
        int same = (map && memcmp(map, host, len) == 0);
        snprintf(text, sizeof text, "ok align=%zu mt=%u flags=%#x map=%p same_content=%d",
                 align, mt, flags, map, same);
        vkUnmapMemory(device->device, mem);
        vkFreeMemory(device->device, mem, NULL);
        rc = 0;
    }
done:
    vkDestroyBuffer(device->device, buf, NULL);
    if (why && why_size) snprintf(why, why_size, "%s", text);
    return rc;
}

VkResult s2a_vk_wait_fences(VkDevice device, uint32_t n, const VkFence *fences, uint64_t timeout_ns) {
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    uint64_t el = 0;
    for (;;) {
        VkResult r = vkWaitForFences(device, n, fences, VK_TRUE, timeout_ns - el);
        if (r != VK_TIMEOUT) return r;
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        el = (uint64_t)(t.tv_sec - t0.tv_sec) * 1000000000ull + (uint64_t)t.tv_nsec - (uint64_t)t0.tv_nsec;
        if (el >= timeout_ns) return VK_TIMEOUT;                    // 墙钟真到时限
        struct timespec nap = {0, 200000}; nanosleep(&nap, NULL);   // 提前返回：让出 0.2 毫秒再等，不空转
    }
}
