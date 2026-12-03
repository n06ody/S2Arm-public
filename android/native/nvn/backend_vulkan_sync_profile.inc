// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Included by backend_vulkan.c. The slowest zero/one-draw passes are emitted
// after the CPU completion signal so log I/O is outside that fence's wait.

struct vk_sync_sample {
    uint64_t wait_fence_ns, invalidate_ns, calibration_ns, query_ns, publish_ns;
    uint64_t calibration[2], deviation;
    struct nvn_sync_land land;
};

// Scoped to the current worker callback; never borrowed by another thread.
static _Thread_local struct nvn_sync_land *g_sync_land_callback;
static _Thread_local uint64_t g_sync_land_signal;

struct nvn_sync_land *nvn_gpu_sync_profile_land(uint64_t signal) {
    return signal == g_sync_land_signal ? g_sync_land_callback : NULL;
}

static struct vk_sync_pass *sync_pass(struct nvn_gpu_cmd_s *c) {
    return c->sync_passes && c->ntsp < TS_PASS_MAX ? &c->sync_passes[c->ntsp] : NULL;
}

static void sync_pass_begin(struct nvn_gpu_cmd_s *c, VkRect2D area, const VkAttachmentDescription *att,
                            uint32_t count, unsigned continuation) {
    struct vk_sync_pass *p = sync_pass(c);
    if (!p) { c->sync_lost_passes++; return; }
    if (!continuation) c->sync_logical++;
    *p = (struct vk_sync_pass){.area = area, .logical = c->sync_logical, .continuation = continuation, .natt = count};
    for (uint32_t i = 0; i < count; i++) {
        p->att[i] = (struct vk_sync_attachment){att[i].format, att[i].samples, att[i].loadOp,
            att[i].storeOp, att[i].stencilLoadOp, att[i].stencilStoreOp};
    }
}

void nvn_gpu_sync_pass_note(nvn_gpu_cmd c, unsigned reason, int opening) {
    if (!c || !c->in_pass) return;
    struct vk_sync_pass *p = sync_pass(c);
    if (!p) return;
    if (opening) p->opening = reason;
    else p->ending = reason;
}

static uint64_t sync_shader_id(nvn_gpu_shader sh) {
    uint64_t id = 0;
    // The content digest is initialized on both the on-device and library paths.
    if (sh) for (unsigned i = 0; i < 8; i++) id = (id << 8) | sh->content[i];
    return id;
}

static void sync_pass_draw(struct nvn_gpu_cmd_s *c, const struct nvn_gpu_pipe_s *pipe, uint32_t draws, int count_indirect) {
    struct vk_sync_pass *p = sync_pass(c);
    if (!p) return;
    if (!p->draws && pipe) {
        p->vs = sync_shader_id(pipe->key.st[NVN_GPU_SH_VS].sh);
        p->fs = sync_shader_id(pipe->key.st[NVN_GPU_SH_FS].sh);
    }
    p->draws += draws;
    if (!pipe) p->internal_draws += draws;
    p->indirect_count |= count_indirect != 0;
}

static void sync_emit_passes(const struct vk_segment *s) {
    const struct nvn_gpu_cmd_s *c = s->cmd;
    if (!c->sync_passes || !c->ntsp || !g.gt_bits) return;
    uint64_t ticks[TS_PASS_MAX * 2][2] = {{0}};
    unsigned n = c->ntsp, count[2] = {0}, missing = 0, top[2] = {0};
    uint64_t total[2] = {0}, peak[2] = {0};
    // Each pair is a timestamp plus availability. No WAIT bit and no reuse before finish_cmd.
    (void)vkGetQueryPoolResults(g.d, c->tsq, 2, n * 2, n * 2 * sizeof(ticks[0]),
                               ticks, sizeof(ticks[0]), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    for (unsigned i = 0; i < n; i++) {
        const struct vk_sync_pass *p = &c->sync_passes[i];
        if (p->draws > 1 || (g.sync_profile_w && g.sync_profile_w != c->tsp[i].w) ||
            (g.sync_profile_h && g.sync_profile_h != c->tsp[i].h)) continue;
        int64_t span = s2a_ts_wrap_diff(ticks[i * 2 + 1][0], ticks[i * 2][0], g.gt_bits);
        if (!ticks[i * 2][1] || !ticks[i * 2 + 1][1] || span < 0) { missing++; continue; }
        const unsigned bucket = p->draws;
        const uint64_t ns = (uint64_t)((double)span * g.gt_period);
        total[bucket] += ns;
        if (!count[bucket] || ns > peak[bucket]) { peak[bucket] = ns; top[bucket] = i; }
        count[bucket]++;
    }
    if (!count[0] && !count[1] && !missing) return;
    char line[768];
    snprintf(line, sizeof line, "fence=%llu samples=%u missing=%u capped=%u filter=%ux%u zero=%u/%llu one=%u/%llu",
             (unsigned long long)s->signal, n, missing, c->sync_lost_passes, g.sync_profile_w, g.sync_profile_h,
             count[0], (unsigned long long)total[0], count[1], (unsigned long long)total[1]);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "sync-profile-pass-buckets", line);
    for (unsigned j = 0; j < 2; j++) if (count[j]) {
        const unsigned i = top[j];
        const struct vk_sync_pass *p = &c->sync_passes[i];
        int used = snprintf(line, sizeof line,
            "fence=%llu slot=%u logical=%u continuation=%u open=%u end=%u target=%ux%u area=%d,%d,%u,%u draws=%u internal=%u indirect_count=%u vs=%016llx fs=%016llx ns=%llu",
            (unsigned long long)s->signal, i, p->logical, p->continuation, p->opening, p->ending,
            c->tsp[i].w, c->tsp[i].h, p->area.offset.x, p->area.offset.y, p->area.extent.width, p->area.extent.height,
            p->draws, p->internal_draws, p->indirect_count, (unsigned long long)p->vs, (unsigned long long)p->fs,
            (unsigned long long)peak[j]);
        for (unsigned a = 0; a < p->natt && used >= 0 && (size_t)used < sizeof line; a++) {
            const struct vk_sync_attachment *at = &p->att[a];
            used += snprintf(line + used, sizeof line - (size_t)used, " att%u=%u/%u/%u/%u/%u/%u", a,
                             at->format, at->samples, at->load, at->store, at->stencil_load, at->stencil_store);
        }
        nvn_plat_log(NVN_PLAT_LOG_INFO, "sync-profile-pass", line);
    }
}

static void sync_emit_segment(const struct vk_segment *s, struct vk_sync_sample *p) {
    const struct nvn_gpu_cmd_s *c = s->cmd;
    uint64_t raw[2][2] = {{0}}, start = 0, end = 0;
    const VkQueryPool q = c->tsq ? c->tsq : c->gtq;
    int valid = 0;
    if (q && g.report_bits && vkGetQueryPoolResults(g.d, q, 0, 2, sizeof raw, raw, sizeof raw[0],
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == VK_SUCCESS && raw[0][1] && raw[1][1] &&
        (p->calibration[1] || report_calibration(p->calibration, &p->deviation))) {
        const uint64_t anchor = (p->calibration[0] - (uint64_t)g.report_corr_ticks) & s2a_ts_valid_mask(g.report_bits);
        const uint64_t err = p->deviation + g.report_corr_dev;
        valid = s2a_report_ts_segment(raw[0][0], raw[1][0], anchor, p->calibration[1], g.report_bits, g.report_period,
                                      c->gt_commit_ns, p->wait_fence_ns, now_ns(), err, &start, &end);
    }
    char line[720];
    const struct nvn_sync_land *l = &p->land;
    snprintf(line, sizeof line,
        "fence=%llu submit_ns=%llu gpu_valid=%d gpu_start_ns=%llu gpu_end_ns=%llu gpu_exclusive_ns=%llu error_ns=%llu fence_seen_ns=%llu cal_ns=%llu query_ns=%llu invalidate_ns=%llu land_enter_ns=%llu land_exit_ns=%llu memcpy_wall_ns=%llu memcpy_cpu_ns=%llu copies=%u bytes=%llu staged=%llu publish_ns=%llu",
        (unsigned long long)s->signal, (unsigned long long)c->gt_commit_ns, valid,
        (unsigned long long)(valid ? start : 0), (unsigned long long)(valid ? end : 0),
        (unsigned long long)(c->gt_ok ? c->gt_ns : 0), (unsigned long long)(p->deviation + g.report_corr_dev),
        (unsigned long long)p->wait_fence_ns, (unsigned long long)p->calibration_ns, (unsigned long long)p->query_ns,
        (unsigned long long)p->invalidate_ns, (unsigned long long)l->begin_ns, (unsigned long long)l->end_ns,
        (unsigned long long)l->copy_ns, (unsigned long long)l->copy_cpu_ns, l->copies, (unsigned long long)l->bytes,
        (unsigned long long)c->land_bytes, (unsigned long long)p->publish_ns);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "sync-profile-seg", line);
    for (unsigned i = 0; i < NVN_SYNC_LAND_TOP && l->top[i].bytes; i++) {
        const struct nvn_sync_land_span *w = &l->top[i];
        snprintf(line, sizeof line, "fence=%llu rank=%u writers=%#x registered_range=%llu bytes=%llu wall_ns=%llu cpu_ns=%llu",
                 (unsigned long long)s->signal, i + 1, w->writers, (unsigned long long)w->range, (unsigned long long)w->bytes,
                 (unsigned long long)w->wall_ns, (unsigned long long)w->cpu_ns);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "sync-profile-land-top", line);
    }
    for (unsigned i = 0; i <= NVN_SYNC_WRITERS; i++) if (l->registered[i] || l->landed_bytes[i]) {
        snprintf(line, sizeof line, "fence=%llu writer=%u registered=%u range_bytes=%llu requested_copy_bytes=%llu landed_bytes=%llu",
                 (unsigned long long)s->signal, i, l->registered[i], (unsigned long long)l->registered_bytes[i],
                 (unsigned long long)l->requested_bytes[i], (unsigned long long)l->landed_bytes[i]);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "sync-profile-land-writer", line);
    }
    sync_emit_passes(s);
}
