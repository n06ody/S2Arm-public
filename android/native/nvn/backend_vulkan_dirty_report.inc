// SPDX-License-Identifier: Apache-2.0
// Fence 确认执行且落地成功后才读独立的 HOST_COHERENT 位图。每笔各自去重，窗口累加。
struct dirty_window {
    uint8_t sha[32];
    uint16_t set, binding;
    bool static_ok;
    uint64_t dirty, bound, dispatches, uncovered, capped, failed, beyond;
    struct dirty_window *next;
};

static void dirty_probe_release(struct nvn_gpu_cmd_s *c) {
    while (c->dirty_pools) {
        struct dirty_pool *p = c->dirty_pools;
        c->dirty_pools = p->next;
        vkDestroyDescriptorPool(g.d, p->handle, NULL);
        free(p);
    }
    while (c->dirty_dispatches) {
        struct dirty_dispatch *d = c->dirty_dispatches;
        c->dirty_dispatches = d->next;
        free(d);
    }
}

static void dirty_probe_complete(struct nvn_gpu_vk *vk, const struct nvn_gpu_cmd_s *c) {
    if (!c) return;
    vk->dirty_dropped += c->dirty_dropped;
    for (const struct dirty_dispatch *d = c->dirty_dispatches; d; d = d->next) {
        for (uint32_t i = 0; i < d->count; ++i) {
            const struct dirty_sample *s = &d->samples[i];
            struct dirty_window *w = vk->dirty_window;
            while (w && (w->set != s->set || w->binding != s->binding || w->static_ok != s->static_ok ||
                         memcmp(w->sha, d->sha, sizeof w->sha)))
                w = w->next;
            if (!w) {
                w = calloc(1, sizeof *w);
                if (!w) {
                    vk->dirty_dropped++;
                    continue;
                }
                memcpy(w->sha, d->sha, sizeof w->sha);
                w->set = s->set;
                w->binding = s->binding;
                w->static_ok = s->static_ok;
                w->next = vk->dirty_window;
                vk->dirty_window = w;
            }
            if (s->status == DIRTY_CAP) { w->capped++; continue; }
            if (s->status == DIRTY_UNCOVERED) { w->uncovered++; continue; }
            if (!d->bits) { w->failed++; continue; }
            uint32_t count = 0;
            bool beyond = false;
            for (uint32_t j = 0; j < s->bitmap_words; ++j) {
                const uint32_t word = d->bits[s->first_word + j];
                count += (uint32_t)__builtin_popcount(word);
                if (word && j * 32u + 32u - (uint32_t)__builtin_clz(word) > s->bound_pages)
                    beyond = true;
            }
            if (beyond) { w->beyond++; continue; }
            w->dirty += count;
            w->bound += s->bound_pages;
            w->dispatches++;
        }
    }
}

static void dirty_probe_report(struct nvn_gpu_vk *vk, bool final) {
    if (!vk->dirty_window && !vk->dirty_dropped) return;
    const uint64_t ns = now_ns();
    if (!vk->dirty_until) vk->dirty_until = ns + UINT64_C(5000000000);
    if (ns < vk->dirty_until && !final) return;
    vk->dirty_until = ns + UINT64_C(5000000000);
    while (vk->dirty_window) {
        struct dirty_window *w = vk->dirty_window;
        vk->dirty_window = w->next;
        char sha[65], line[448], ratio[24] = "-";
        s2a_sha256_hex(w->sha, sha);
        if (w->bound) snprintf(ratio, sizeof ratio, "%.6f", (double)w->dirty / w->bound);
        snprintf(line, sizeof line,
                 "v=1 spirv_sha256=%s set=%u binding=%u static_ok=%u real_dirty_pages=%llu bound_pages=%llu ratio=%s samples=%llu uncovered=%llu capped=%llu probe_failed=%llu beyond_bound=%llu final=%d",
                 sha, w->set, w->binding, w->static_ok, (unsigned long long)w->dirty,
                 (unsigned long long)w->bound, ratio, (unsigned long long)w->dispatches,
                 (unsigned long long)w->uncovered, (unsigned long long)w->capped,
                 (unsigned long long)w->failed, (unsigned long long)w->beyond, final);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "dirty-probe", line);
        free(w);
    }
    if (vk->dirty_dropped) {
        char line[96];
        snprintf(line, sizeof line, "v=1 dropped_samples=%llu", (unsigned long long)vk->dirty_dropped);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "dirty-probe", line);
        vk->dirty_dropped = 0;
    }
}
