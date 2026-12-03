// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

static uint32_t mirror_memory_bits(const struct s2a_vk_device *dev) {
    const VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const VkDeviceSize atom = dev->properties.limits.nonCoherentAtomSize;
    if (!atom || (atom & (atom - 1))) return 0;
    uint32_t bits = 0;
    for (uint32_t i = 0; i < dev->memory.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags flags = dev->memory.memoryTypes[i].propertyFlags;
        if ((flags & cached) != cached) continue;
        if (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) return 0;
        bits |= UINT32_C(1) << i;
    }
    return bits;
}

// Each mirror owns its allocation, is bound at offset zero, and maps it all.
static int mirror_range(nvn_gpu_buf b, VkDeviceSize off, VkDeviceSize bytes, VkMappedMemoryRange *out) {
    if (!b || !b->mirror_allocation || !bytes || off > b->bytes || bytes > b->bytes - off) return 0;
    const VkDeviceSize atom = g.dev->properties.limits.nonCoherentAtomSize;
    const VkDeviceSize end = off + bytes, lo = off & ~(atom - 1);
    if (end > b->mirror_allocation) return 0;
    const VkDeviceSize pad = (0 - end) & (atom - 1);
    const VkDeviceSize hi = end + (pad < b->mirror_allocation - end ? pad : b->mirror_allocation - end);
    *out = (VkMappedMemoryRange){
        .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = b->memory, .offset = lo, .size = hi - lo,
    };
    return 1;
}

static int mirror_available(void) {
    return atomic_load_explicit(&g.mirror_allocated, memory_order_relaxed);
}

static VkResult mirror_flush(const VkMappedMemoryRange *range) {
    if (!g.mirror_diag_on) return vkFlushMappedMemoryRanges(g.d, 1, range);
    const uint64_t start = now_ns();
    const VkResult result = vkFlushMappedMemoryRanges(g.d, 1, range);
    atomic_fetch_add_explicit(&g.mirror_flush_ns, now_ns() - start, memory_order_relaxed);
    atomic_fetch_add_explicit(&g.mirror_flush_count, 1, memory_order_relaxed);
    return result;
}

static VkResult mirror_invalidate(struct nvn_gpu_vk *vk, uint32_t n, const VkMappedMemoryRange *ranges) {
    if (!vk->mirror_diag_on) return vkInvalidateMappedMemoryRanges(vk->d, n, ranges);
    const uint64_t start = now_ns();
    const VkResult result = vkInvalidateMappedMemoryRanges(vk->d, n, ranges);
    atomic_fetch_add_explicit(&vk->mirror_invalidate_ns, now_ns() - start, memory_order_relaxed);
    atomic_fetch_add_explicit(&vk->mirror_invalidate_count, 1, memory_order_relaxed);
    return result;
}

void nvn_vk_mirror_report_window(void) {
    if (!g.mirror_diag_on) return;
    const uint64_t trylock = atomic_exchange_explicit(&g.mirror_trylock_bytes, 0, memory_order_relaxed);
    const uint64_t busy = atomic_exchange_explicit(&g.mirror_busy_bytes, 0, memory_order_relaxed);
    const uint64_t flush = atomic_exchange_explicit(&g.mirror_flush_count, 0, memory_order_relaxed);
    const uint64_t flush_ns = atomic_exchange_explicit(&g.mirror_flush_ns, 0, memory_order_relaxed);
    const uint64_t invalidate = atomic_exchange_explicit(&g.mirror_invalidate_count, 0, memory_order_relaxed);
    const uint64_t invalidate_ns = atomic_exchange_explicit(&g.mirror_invalidate_ns, 0, memory_order_relaxed);
    char msg[256];
    snprintf(msg, sizeof msg,
             "trylock_fallback_KiB=%.3f busy_fallback_KiB=%.3f flush_count=%llu flush_ns=%llu invalidate_count=%llu invalidate_ns=%llu",
             (double)trylock / 1024, (double)busy / 1024, (unsigned long long)flush, (unsigned long long)flush_ns,
             (unsigned long long)invalidate, (unsigned long long)invalidate_ns);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "mirror-cache", msg);
}

static void mirror_cache_error(VkResult error) {
    if (error == VK_SUCCESS) return;
    pthread_mutex_lock(&g_mu);
    if (g.mirror_error == VK_SUCCESS) g.mirror_error = error;
    if (error == VK_ERROR_DEVICE_LOST) g.device_lost = 1;
    pthread_mutex_unlock(&g_mu);
}

static int mirror_cpu_idle_locked(nvn_gpu_buf b) {
    pthread_mutex_lock(&g_mu);
    const int idle = b->mirror_use <= g.completed && !g.failed && !g.closing &&
        !g.device_lost && g.mirror_error == VK_SUCCESS;
    pthread_mutex_unlock(&g_mu);
    return idle;
}

// Called with the replay pool lock held. A queued GPU upload retains its place
// in command order when the mirror still has a GPU user. Never wait for a
// completion callback while holding the replay lock. NULL means the source
// range has already been proven to contain only zeros.
int nvn_vk_mirror_host_copy(nvn_gpu_buf b, uint64_t off, const void *src, uint64_t bytes) {
    VkMappedMemoryRange range;
    if (!mirror_range(b, off, bytes, &range)) return -1;
    if (pthread_mutex_trylock(&g_mirror_access_mu)) {
        if (g.mirror_diag_on) atomic_fetch_add_explicit(&g.mirror_trylock_bytes, bytes, memory_order_relaxed);
        return 0;
    }
    VkResult r = VK_SUCCESS;
    const int idle = mirror_cpu_idle_locked(b);
    if (idle) {
        // A partial write must preserve other bytes in the atom, including
        // any GPU writes that completed since the host last read this mirror.
        const VkDeviceSize atom = g.dev->properties.limits.nonCoherentAtomSize;
        const VkDeviceSize end = off + bytes;
        VkMappedMemoryRange edges[2];
        uint32_t n = 0;
        if (off != range.offset) {
            edges[n] = range;
            if (edges[n].size > atom) edges[n].size = atom;
            n++;
        }
        if ((end & (atom - 1)) && end < b->mirror_allocation) {
            const VkDeviceSize tail = end & ~(atom - 1);
            if (!n || edges[0].offset != tail) {
                edges[n] = range;
                edges[n].offset = tail;
                edges[n].size = range.offset + range.size - tail;
                n++;
            }
        }
        if (n) r = mirror_invalidate(&g, n, edges);
        if (r == VK_SUCCESS) {
            if (src) memcpy(b->mapped + off, src, (size_t)bytes);
            else memset(b->mapped + off, 0, (size_t)bytes);
            r = mirror_flush(&range);
        }
        mirror_cache_error(r);
    } else if (g.mirror_diag_on) {
        atomic_fetch_add_explicit(&g.mirror_busy_bytes, bytes, memory_order_relaxed);
    }
    pthread_mutex_unlock(&g_mirror_access_mu);
    return r != VK_SUCCESS ? -1 : idle;
}

// The producer segment fence was waited before this call. Read in the same
// allocation without recording a Vulkan copy or changing the public fence.
int nvn_vk_mirror_read_u64(nvn_gpu_buf b, uint64_t off, uint64_t *value) {
    if (!b || !b->mirror_allocation) return 0;
    VkMappedMemoryRange range;
    if (!mirror_range(b, off, sizeof *value, &range)) return -1;
    pthread_mutex_lock(&g_mirror_access_mu);
    VkResult r = VK_ERROR_UNKNOWN;
    if (mirror_cpu_idle_locked(b)) {
        r = mirror_invalidate(&g, 1, &range);
        if (r == VK_SUCCESS) memcpy(value, b->mapped + off, sizeof *value);
        mirror_cache_error(r);
    }
    pthread_mutex_unlock(&g_mirror_access_mu);
    return r == VK_SUCCESS ? 1 : -1;
}

static void mirror_gpu_write(nvn_gpu_cmd c, nvn_gpu_buf b, VkDeviceSize off, VkDeviceSize bytes) {
    if (!b || !b->mirror_allocation || !bytes || !rc_is(c->sticky, NVN_GPU_OK)) return;
    VkMappedMemoryRange range;
    if (!mirror_range(b, off, bytes, &range)) {
        set_sticky(c, NVN_GPU_E_ARG, "缓存镜像写入范围越界");
        return;
    }
    VkDeviceSize lo = range.offset, hi = lo + range.size;
    if (c->mirror_write_count) {
        struct mirror_write *last = &c->mirror_writes[c->mirror_write_count - 1];
        if (last->buf == b && lo <= last->hi && last->lo <= hi) {
            if (lo < last->lo) last->lo = lo;
            if (hi > last->hi) last->hi = hi;
            return;
        }
    }
    if (c->mirror_write_count == c->mirror_write_cap) {
        const size_t cap = c->mirror_write_cap ? (size_t)c->mirror_write_cap * 2 : 16;
        struct mirror_write *p = cap <= UINT32_MAX && cap <= SIZE_MAX / sizeof *p
            ? realloc(c->mirror_writes, cap * sizeof *p) : NULL;
        if (!p) { set_sticky(c, NVN_GPU_E_OOM, "缓存镜像 GPU 写表分配失败"); return; }
        c->mirror_writes = p;
        c->mirror_write_cap = (uint32_t)cap;
    }
    c->mirror_writes[c->mirror_write_count++] = (struct mirror_write){b, lo, hi};
}

static void mirror_write_rows(nvn_gpu_cmd c, nvn_gpu_buf b, uint64_t off, uint64_t packed,
                              uint64_t pitch, uint32_t rows, uint32_t slice_rows, uint32_t slices) {
    if (!b->mirror_allocation) return;
    if (!rows || !slices || !packed || packed > pitch || rows > slice_rows ||
        off > b->bytes || packed > b->bytes - off ||
        (uint64_t)(slices - 1) * slice_rows + (rows - 1) > (b->bytes - off - packed) / pitch) {
        set_sticky(c, NVN_GPU_E_ARG, "缓存镜像图像读回范围越界");
        return;
    }
    if (packed == pitch && (rows == slice_rows || slices == 1)) {
        mirror_gpu_write(c, b, off, packed * rows * slices);
        return;
    }
    for (uint32_t z = 0; z < slices; z++)
        for (uint32_t y = 0; y < rows; y++)
            mirror_gpu_write(c, b, off + ((uint64_t)z * slice_rows + y) * pitch, packed);
}

static void mirror_storage_writes(nvn_gpu_cmd c, const struct nvn_gpu_pipe_s *p, int compute) {
    const int end = compute ? NVN_GPU_SH_CS + 1 : NVN_GPU_SH_CS;
    for (int st = compute ? NVN_GPU_SH_CS : 0; st < end; st++) {
        for (uint32_t i = 0; i < c->nbinds[st]; i++) {
            const nvn_gpu_binding *b = &c->binds[st][i].b;
            if (b->ent >= p->stage_nent[st] || p->stage_ents[st][b->ent].access == NVN_GPU_ACC_R) continue;
            if (b->cls == NVN_GPU_RES_SSBO)
                mirror_gpu_write(c, b->u.b.buf, b->u.b.off, b->u.b.len);
            else if (b->cls == NVN_GPU_RES_IMAGE_TBUF && b->u.view)
                mirror_gpu_write(c, b->u.view->buf, b->u.view->buffer_off, b->u.view->buffer_bytes);
        }
    }
}

void nvn_vk_mirror_readback_oom(nvn_gpu_cmd c) {
    if (c && mirror_available()) set_sticky(c, NVN_GPU_E_OOM, "缓存镜像回写快照分配失败");
}

static int mirror_land_compare(const void *a, const void *b) {
    const struct mirror_land *x = a, *y = b;
    if (x->buf != y->buf) return (uintptr_t)x->buf < (uintptr_t)y->buf ? -1 : 1;
    return (x->range.offset > y->range.offset) - (x->range.offset < y->range.offset);
}

static void mirror_land_record(nvn_gpu_cmd c, const nvn_gpu_readback_span *spans, uint32_t count) {
    if (!mirror_available()) return;
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) n += spans[i].src && spans[i].src->mirror_allocation;
    if (!n) return;
    struct mirror_land *ranges = calloc(n, sizeof *ranges);
    if (!ranges) { nvn_vk_mirror_readback_oom(c); return; }
    c->mirror_land = ranges;
    n = 0;
    for (uint32_t i = 0; i < count; i++) {
        const nvn_gpu_readback_span *s = &spans[i];
        if (!s->src || !s->src->mirror_allocation) continue;
        if (!mirror_range(s->src, s->offset, s->bytes, &ranges[n].range)) {
            set_sticky(c, NVN_GPU_E_ARG, "缓存镜像回写范围越界");
            return;
        }
        ranges[n++].buf = s->src;
    }
    qsort(ranges, n, sizeof *ranges, mirror_land_compare);
    for (uint32_t i = 0; i < n; i++) {
        const struct mirror_land r = ranges[i];
        struct mirror_land *last = c->mirror_land_count ? &ranges[c->mirror_land_count - 1] : NULL;
        if (!last || last->buf != r.buf) cmd_ref(c, r.buf, REF_BUF);
        else if (r.range.offset <= last->range.offset + last->range.size) {
            const VkDeviceSize end = r.range.offset + r.range.size;
            if (end > last->range.offset + last->range.size) last->range.size = end - last->range.offset;
            continue;
        }
        ranges[c->mirror_land_count++] = r;
    }
}

static VkResult mirror_land_invalidate(struct nvn_gpu_vk *vk, nvn_gpu_cmd c) {
    for (uint32_t i = 0; c && i < c->mirror_land_count;) {
        VkMappedMemoryRange batch[32];
        uint32_t n = 0;
        while (i < c->mirror_land_count && n < sizeof batch / sizeof batch[0])
            batch[n++] = c->mirror_land[i++].range;
        const VkResult r = mirror_invalidate(vk, n, batch);
        if (r != VK_SUCCESS) return r;
    }
    return VK_SUCCESS;
}

static uint64_t mirror_landing_dependency(nvn_gpu_cmd c) {
    uint64_t signal = 0;
    pthread_mutex_lock(&g_mu);
    for (uint32_t i = 0; i < c->mirror_write_count; i++) {
        const struct mirror_write *w = &c->mirror_writes[i];
        for (const struct mirror_land *r = w->buf->mirror_land; r; r = r->next) {
            if (r->signal <= g.completed || r->signal <= signal) break;
            if (w->lo < r->range.offset + r->range.size && r->range.offset < w->hi) {
                signal = r->signal;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_mu);
    return signal;
}

// Publish GPU ownership before entering the driver. A failed submit retires
// the reservations through the failed segment's normal cleanup.
static void mirror_reserve(nvn_gpu_cmd c, uint64_t signal) {
    pthread_mutex_lock(&g_mirror_access_mu);
    pthread_mutex_lock(&g_mu);
    for (uint32_t i = 0; i < c->nrefs; i++) {
        const struct vk_ref *ref = &c->refs[i];
        nvn_gpu_buf b = ref->type == REF_BUF ? ref->obj :
            ref->type == REF_VIEW ? ((nvn_gpu_view)ref->obj)->buf : NULL;
        if (b && b->mirror_allocation) b->mirror_use = signal;
    }
    for (uint32_t i = 0; i < c->mirror_land_count; i++) {
        struct mirror_land *r = &c->mirror_land[i];
        r->signal = signal;
        r->link = &r->buf->mirror_land;
        r->next = *r->link;
        if (r->next) r->next->link = &r->next;
        *r->link = r;
    }
    pthread_mutex_unlock(&g_mu);
    pthread_mutex_unlock(&g_mirror_access_mu);
}

static void mirror_retire_locked(nvn_gpu_cmd c) {
    for (uint32_t i = 0; i < c->mirror_land_count; i++) {
        struct mirror_land *r = &c->mirror_land[i];
        if (!r->link) continue;
        *r->link = r->next;
        if (r->next) r->next->link = r->link;
    }
    free(c->mirror_land);
    free(c->mirror_writes);
}
