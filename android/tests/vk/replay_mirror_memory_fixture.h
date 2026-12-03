// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Simulate non-coherent host memory with a distinct host shadow. Vulkan sees
// real llvmpipe allocations, commands and fences. Test code cannot make stores
// visible by relying on the ICD's coherent mapping.
static uint32_t fixture_real_type, fixture_cached_type;
static int fixture_reject_cached, fixture_poison_cached;
static atomic_int fixture_rejected_cached;
static atomic_uint fixture_submits;
static atomic_int fixture_submit_gate, fixture_submit_entered, fixture_submit_release;
static pthread_mutex_t fixture_memory_mu = PTHREAD_MUTEX_INITIALIZER;
enum { FIXTURE_ATOM = 64 };
static struct fixture_memory {
    VkDeviceMemory handle;
    VkDeviceSize size;
    uint8_t *host, *device;
} fixture_allocations[64];

static void fixture_profile(const char *profile) {
    if (!profile) return;
    VkPhysicalDeviceMemoryProperties *mem = &g_dev.memory;
    const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t i = 0;
    while (i < mem->memoryTypeCount && (mem->memoryTypes[i].propertyFlags & coherent) != coherent) i++;
    REQUIRE(i < mem->memoryTypeCount && mem->memoryTypeCount < VK_MAX_MEMORY_TYPES);
    fixture_real_type = i;
    fixture_cached_type = mem->memoryTypeCount++;
    mem->memoryTypes[fixture_cached_type] = mem->memoryTypes[i];
    mem->memoryTypes[fixture_cached_type].propertyFlags =
        (coherent & ~VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    mem->memoryTypes[i].propertyFlags = coherent;
    if (!strcmp(profile, "coherent-cached")) mem->memoryTypes[i].propertyFlags |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    fixture_reject_cached = !strcmp(profile, "allocation-failure");
    g_dev.properties.limits.nonCoherentAtomSize = FIXTURE_ATOM;
}

static struct fixture_memory *fixture_memory_find(VkDeviceMemory memory) {
    for (size_t i = 0; i < sizeof fixture_allocations / sizeof fixture_allocations[0]; i++)
        if (fixture_allocations[i].handle == memory) return &fixture_allocations[i];
    return NULL;
}

#define FIXTURE_VK(name) \
    extern __typeof__(name) __real_##name; \
    extern __typeof__(name) __wrap_##name; \
    _Static_assert(__builtin_types_compatible_p(__typeof__(&__wrap_##name), PFN_##name), #name " ABI");

FIXTURE_VK(vkGetBufferMemoryRequirements)
VKAPI_ATTR void VKAPI_CALL __wrap_vkGetBufferMemoryRequirements(VkDevice device, VkBuffer buffer,
                                                                VkMemoryRequirements *req) {
    __real_vkGetBufferMemoryRequirements(device, buffer, req);
    if (fixture_cached_type && (req->memoryTypeBits & (1u << fixture_real_type)))
        req->memoryTypeBits |= 1u << fixture_cached_type;
}

FIXTURE_VK(vkAllocateMemory)
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *alloc,
                                                       const VkAllocationCallbacks *cb, VkDeviceMemory *memory) {
    if (!fixture_cached_type || alloc->memoryTypeIndex != fixture_cached_type)
        return __real_vkAllocateMemory(device, alloc, cb, memory);
    if (fixture_reject_cached) {
        atomic_fetch_add(&fixture_rejected_cached, 1);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    VkMemoryAllocateInfo actual = *alloc;
    actual.memoryTypeIndex = fixture_real_type;
    const VkResult r = __real_vkAllocateMemory(device, &actual, cb, memory);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&fixture_memory_mu);
    struct fixture_memory *entry = fixture_memory_find(VK_NULL_HANDLE);
    REQUIRE(entry != NULL);
    *entry = (struct fixture_memory){.handle = *memory, .size = alloc->allocationSize};
    pthread_mutex_unlock(&fixture_memory_mu);
    return VK_SUCCESS;
}

FIXTURE_VK(vkMapMemory)
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkMapMemory(VkDevice device, VkDeviceMemory memory,
                                                  VkDeviceSize off, VkDeviceSize size, VkMemoryMapFlags flags, void **out) {
    const VkResult r = __real_vkMapMemory(device, memory, off, size, flags, out);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&fixture_memory_mu);
    struct fixture_memory *entry = fixture_memory_find(memory);
    if (entry) {
        REQUIRE(!off && (size == VK_WHOLE_SIZE || size == entry->size) && !entry->host);
        entry->device = *out;
        entry->host = calloc(1, entry->size);
        REQUIRE(entry->host != NULL);
        if (fixture_poison_cached) {
            memset(entry->host, 0xa5, entry->size);
            memset(entry->device, 0xa5, entry->size);
        }
        *out = entry->host;
    }
    pthread_mutex_unlock(&fixture_memory_mu);
    return r;
}

FIXTURE_VK(vkFreeMemory)
VKAPI_ATTR void VKAPI_CALL __wrap_vkFreeMemory(VkDevice device, VkDeviceMemory memory,
                                               const VkAllocationCallbacks *cb) {
    pthread_mutex_lock(&fixture_memory_mu);
    struct fixture_memory *entry = fixture_memory_find(memory);
    if (entry) { free(entry->host); *entry = (struct fixture_memory){0}; }
    pthread_mutex_unlock(&fixture_memory_mu);
    __real_vkFreeMemory(device, memory, cb);
}

static void fixture_sync_ranges(uint32_t count, const VkMappedMemoryRange *ranges, int flush) {
    pthread_mutex_lock(&fixture_memory_mu);
    for (uint32_t i = 0; i < count; i++) {
        const VkMappedMemoryRange *r = &ranges[i];
        struct fixture_memory *entry = fixture_memory_find(r->memory);
        if (!entry) continue;
        REQUIRE(entry->host && r->offset < entry->size && r->offset % FIXTURE_ATOM == 0);
        const VkDeviceSize size = r->size == VK_WHOLE_SIZE ? entry->size - r->offset : r->size;
        REQUIRE(size && size <= entry->size - r->offset);
        REQUIRE(size % FIXTURE_ATOM == 0 || r->offset + size == entry->size);
        uint8_t *host = entry->host + r->offset, *device = entry->device + r->offset;
        if (flush) memcpy(device, host, size);
        else memcpy(host, device, size);
    }
    pthread_mutex_unlock(&fixture_memory_mu);
}

FIXTURE_VK(vkFlushMappedMemoryRanges)
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkFlushMappedMemoryRanges(VkDevice device, uint32_t count,
                                                                const VkMappedMemoryRange *ranges) {
    if (!getenv("S2A_FIXTURE_DROP_FLUSH")) fixture_sync_ranges(count, ranges, 1);
    return __real_vkFlushMappedMemoryRanges(device, count, ranges);
}

FIXTURE_VK(vkInvalidateMappedMemoryRanges)
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkInvalidateMappedMemoryRanges(VkDevice device, uint32_t count,
                                                                     const VkMappedMemoryRange *ranges) {
    const VkResult r = __real_vkInvalidateMappedMemoryRanges(device, count, ranges);
    if (r == VK_SUCCESS && !getenv("S2A_FIXTURE_DROP_INVALIDATE")) fixture_sync_ranges(count, ranges, 0);
    return r;
}

FIXTURE_VK(vkQueueSubmit)
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueueSubmit(VkQueue queue, uint32_t count,
                                                    const VkSubmitInfo *info, VkFence fence) {
    if (atomic_exchange(&fixture_submit_gate, 0)) {
        atomic_store(&fixture_submit_entered, 1);
        for (unsigned i = 0; i < 4000 && !atomic_load(&fixture_submit_release); i++) fixture_millisecond();
        REQUIRE(atomic_load(&fixture_submit_release));
    }
    const VkResult r = __real_vkQueueSubmit(queue, count, info, fence);
    if (r == VK_SUCCESS) atomic_fetch_add(&fixture_submits, 1);
    return r;
}

#undef FIXTURE_VK

static int fixture_is_cached(const uint8_t *map) {
    int cached = 0;
    pthread_mutex_lock(&fixture_memory_mu);
    for (size_t i = 0; i < sizeof fixture_allocations / sizeof fixture_allocations[0]; i++)
        if (map && fixture_allocations[i].host == map) cached = 1;
    pthread_mutex_unlock(&fixture_memory_mu);
    return cached;
}
