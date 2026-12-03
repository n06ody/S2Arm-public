// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

static struct vk_land_slot *dirty_slot_take(void) {
    struct vk_land_slot *slot = NULL;
    pthread_mutex_lock(&g_mu);
    for (size_t i = 0; i < sizeof g.dirty_slots / sizeof g.dirty_slots[0]; i++) {
        struct vk_land_slot *candidate = g.dirty_slots + i;
        if (!candidate->busy && (!slot || candidate->buf)) {
            slot = candidate;
            if (slot->buf) break;
        }
    }
    if (slot) slot->busy = 1;
    pthread_mutex_unlock(&g_mu);
    if (slot && !slot->buf) {
        nvn_gpu_err error;
        if (!nvn_gpu_ok(buf_create_impl(DIRTY_ARENA_BYTES, NVN_GPU_MEM_SHARED, NULL, BUF_PREFER_CACHED,
                                        &slot->buf, &error))) {
            pthread_mutex_lock(&g_mu);
            slot->busy = 0;
            pthread_mutex_unlock(&g_mu);
            return NULL;
        }
    }
    return slot;
}

static int dirty_arena_hold(struct nvn_gpu_cmd_s *c, nvn_gpu_buf b) {
    if (c->dirty_held == b) return 1;
    // 位图是可选资源。先扩表，再取引用，失败不改变命令的粘滞状态。
    if (!cmd_ref_reserve(c, test_dirty_ref_failure(c, b))) return 0;
    gmu_lock_rt();
    if (b->released) {
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    ref_bump(b, REF_BUF);
    pthread_mutex_unlock(&g_mu);
    c->refs[c->nrefs++] = (struct vk_ref){b, REF_BUF};
    c->dirty_held = b;
    return 1;
}

// 每次派发用不重叠的范围。中切只移交账本，已交段保留 Vulkan 引用。
static uint32_t *dirty_arena_alloc(struct nvn_gpu_cmd_s *c, uint32_t words, uint32_t *word) {
    struct nvn_gpu_dirty_submit *d = c->dirty;
    uint32_t align = g.caps.min_ssbo_align > 4 ? g.caps.min_ssbo_align : 4;
    uint64_t at = ((uint64_t)d->arena_used + align - 1) & ~((uint64_t)align - 1);
    uint64_t bytes = (uint64_t)words * 4;
    if (at > DIRTY_ARENA_BYTES || bytes > DIRTY_ARENA_BYTES - at || bytes > g.caps.max_ssbo_range) return NULL;
    if (!d->slot) d->slot = dirty_slot_take();
    if (!d->slot) return NULL;
    if (!dirty_arena_hold(c, d->slot->buf)) {
        d->incomplete = 1;
        return NULL;
    }
    d->arena_used = (uint32_t)(at + bytes);
    *word = (uint32_t)(at / 4);
    uint32_t *data = (void *)(d->slot->buf->mapped + at);
    memset(data, 0, (size_t)bytes);
    return data;
}

static VkDescriptorSetLayout dirty_set_layout(uint32_t count) {
    VkDescriptorSetLayoutBinding entries[3];
    for (uint32_t i = 0; i < count; i++)
        entries[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = count, .pBindings = entries,
    };
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(g.d, &info, NULL, &layout) != VK_SUCCESS) return VK_NULL_HANDLE;
    return layout;
}

static VkDescriptorSet dirty_set_take(struct nvn_gpu_cmd_s *c, VkDescriptorSetLayout layout) {
    struct dirty_pool *pool = c->dirty_pools;
    if (!pool || pool->used == DIRTY_POOL_SETS) {
        pool = calloc(1, sizeof *pool);
        if (!pool) return VK_NULL_HANDLE;
        const VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * DIRTY_POOL_SETS};
        const VkDescriptorPoolCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = DIRTY_POOL_SETS,
            .poolSizeCount = 1, .pPoolSizes = &size,
        };
        if (vkCreateDescriptorPool(g.d, &ci, NULL, &pool->handle) != VK_SUCCESS) {
            free(pool);
            return VK_NULL_HANDLE;
        }
        pool->next = c->dirty_pools;
        c->dirty_pools = pool;
    }
    VkDescriptorSetAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool->handle, .descriptorSetCount = 1, .pSetLayouts = &layout,
    };
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(g.d, &ai, &ds) != VK_SUCCESS) return VK_NULL_HANDLE;
    pool->used++;
    return ds;
}

static void dirty_update_set(VkDescriptorSet ds, const VkDescriptorBufferInfo *info, uint32_t count) {
    VkWriteDescriptorSet writes[3];
    for (uint32_t i = 0; i < count; i++)
        writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = ds, .dstBinding = i, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = info + i};
    vkUpdateDescriptorSets(g.d, count, writes, 0, NULL);
}
