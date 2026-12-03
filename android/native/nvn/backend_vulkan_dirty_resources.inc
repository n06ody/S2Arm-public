// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

enum { DIRTY_ARENA_BYTES = 2 << 20, DIRTY_POOL_SETS = 32 };

static void dirty_submit_free(struct nvn_gpu_dirty_submit *d);
static struct nvn_gpu_dirty_submit dirty_incomplete;

struct nvn_gpu_dirty_submit *nvn_gpu_readback_dirty_take(nvn_gpu_cmd c) {
    if (!c) return NULL;
    struct nvn_gpu_dirty_submit *d = c->dirty;
    c->dirty = NULL;
    return d;
}
void nvn_gpu_readback_dirty_put(nvn_gpu_cmd c, struct nvn_gpu_dirty_submit *d) {
    if (c) c->dirty = d;
    else dirty_submit_free(d);
}

static void dirty_submit_free(struct nvn_gpu_dirty_submit *d) {
    if (!d || d == &dirty_incomplete) return;
    if (d->slot) {
        nvn_gpu_buf pending = NULL;
        pthread_mutex_lock(&g_mu);
        if (d->slot->buf->refs) {
            // Aborting the recipient of a handoff can leave its predecessor in flight.
            pending = d->slot->buf;
            d->slot->buf = NULL;
        }
        d->slot->busy = 0;
        pthread_mutex_unlock(&g_mu);
        if (pending) nvn_gpu_buf_release(pending, NULL, NULL);
    }
    free(d->writers);
    free(d);
}

static void dirty_cmd_free(struct nvn_gpu_cmd_s *c) {
    while (c->dirty_pools) {
        struct dirty_pool *pool = c->dirty_pools;
        c->dirty_pools = pool->next;
        vkDestroyDescriptorPool(g.d, pool->handle, NULL);
        free(pool);
    }
    dirty_submit_free(c->dirty);
    free(c->dirty_lands);
    free(c->dirty_masks);
    free(c->dirty_mask_words);
}
