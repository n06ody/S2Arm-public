// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

static uint32_t dirty_copy_page_count(const nvn_gpu_readback_span *s) {
    uint64_t bias = s->offset & (DP_PAGE_BYTES - 1);
    if (!s->bytes || s->bytes > (uint64_t)DP_MAX_PAGES * DP_PAGE_BYTES - bias) return 0;
    return (uint32_t)((bias + s->bytes + DP_PAGE_BYTES - 1) >> DP_PAGE_SHIFT);
}

static int dirty_writer_intersects(const struct dirty_writer *w, const nvn_gpu_readback_span *s) {
    return w->src == s->src && w->lo < s->offset + s->bytes && s->offset < w->hi;
}

static void dirty_land_plan(struct nvn_gpu_cmd_s *c, const nvn_gpu_readback_span *spans, uint32_t count) {
    struct nvn_gpu_dirty_submit *d = c->dirty;
    if (!d || d->incomplete || !d->slot || count > 4096) return;
    struct dirty_landing *lands = calloc(count, sizeof *lands);
    nvn_gpu_readback_mask *masks = calloc(count, sizeof *masks);
    if (!lands || !masks) { free(lands); free(masks); return; }

    uint32_t output_words = 0;
    for (uint32_t i = 0; i < count; i++) {
        const nvn_gpu_readback_span *s = &spans[i];
        struct dirty_landing *land = &lands[i];
        land->staged_offset = UINT64_MAX;
        land->bytes = s->bytes;
        if (!s->src || !s->compute_writes_only || !buf_range(s->src, s->offset, s->bytes)) continue;
        const uint32_t pages = dirty_copy_page_count(s);
        if (!pages) continue;
        uint32_t n = 0;
        for (uint32_t j = 0; j < d->count; j++) {
            const struct dirty_writer *w = d->writers + j;
            if (!dirty_writer_intersects(w, s)) continue;
            if (!w->bit_word) { n = 0; break; }
            n++;
        }
        if (!n) continue;
        uint32_t words = (pages + 31) / 32;
        if (words > DIRTY_ARENA_BYTES / 4 - output_words) continue;
        uint32_t *list = dirty_arena_alloc(c, 4 * n, &land->list_word);
        if (!list) continue;
        const uint64_t first_page = s->offset >> DP_PAGE_SHIFT;
        const uint64_t end_page = first_page + pages;
        for (uint32_t j = 0; j < d->count; j++) {
            const struct dirty_writer *w = d->writers + j;
            if (!dirty_writer_intersects(w, s)) continue;
            const uint64_t writer_first = w->lo >> DP_PAGE_SHIFT;
            const uint64_t writer_end = ((w->hi - 1) >> DP_PAGE_SHIFT) + 1;
            const uint64_t first = writer_first < first_page ? first_page : writer_first;
            const uint64_t end = writer_end < end_page ? writer_end : end_page;
            *list++ = (uint32_t)(first - first_page);
            *list++ = (uint32_t)(end - first);
            *list++ = w->bit_word;
            *list++ = (uint32_t)(first - writer_first);
        }
        land->list_count = n;
        masks[i].page_bias = (uint32_t)(s->offset & (DP_PAGE_BYTES - 1));
        output_words += words;
    }
    uint32_t *output = output_words ? calloc(output_words, sizeof *output) : NULL;
    if (!output) { free(lands); free(masks); return; }
    uint32_t *at = output;
    for (uint32_t i = 0; i < count; i++) {
        if (lands[i].list_count) {
            masks[i].bits = at;
            at += (dirty_copy_page_count(&spans[i]) + 31) / 32;
        }
    }
    c->dirty_lands = lands;
    c->dirty_masks = masks;
    c->dirty_mask_words = output;
    c->dirty_land_count = count;
}

static void dirty_land_resolve(struct nvn_gpu_cmd_s *c) {
    if (!c || !c->dirty_lands) return;
    const uint32_t *arena = (const void *)c->dirty->slot->buf->mapped;
    for (uint32_t i = 0; i < c->dirty_land_count; i++) {
        const struct dirty_landing *land = &c->dirty_lands[i];
        uint32_t *out = (uint32_t *)c->dirty_masks[i].bits;
        if (!out) continue;
        const uint32_t *item = arena + land->list_word;
        for (uint32_t j = 0; j < land->list_count; j++, item += 4) {
            for (uint32_t page = 0; page < item[1];) {
                const uint32_t src = page + item[3], dst = page + item[0];
                const uint32_t src_shift = src & 31, dst_shift = dst & 31;
                uint32_t n = 32 - dst_shift;
                if (n > item[1] - page) n = item[1] - page;
                const uint32_t *word = arena + item[2] + (src >> 5);
                uint32_t bits = word[0] >> src_shift;
                if (n > 32 - src_shift) bits |= word[1] << (32 - src_shift);
                out[dst >> 5] |= (bits & (UINT32_MAX >> (32 - n))) << dst_shift;
                page += n;
            }
        }
    }
}

static VkPipeline dirty_copy_pipeline(void) {
    if (g.dirty_copy_attempted) return g.dirty_copy_pipe;
    g.dirty_copy_attempted = 1;
    g.dirty_copy_dsl = dirty_set_layout(3);
    if (!g.dirty_copy_dsl) return VK_NULL_HANDLE;
    const VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 6 * sizeof(uint32_t)};
    const VkPipelineLayoutCreateInfo layout = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &g.dirty_copy_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
    };
    if (vkCreatePipelineLayout(g.d, &layout, NULL, &g.dirty_copy_layout) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    const VkShaderModuleCreateInfo shader = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof nvk_dirty_copy_spv, .pCode = nvk_dirty_copy_spv,
    };
    VkShaderModule module;
    if (vkCreateShaderModule(g.d, &shader, NULL, &module) != VK_SUCCESS) return VK_NULL_HANDLE;
    const VkComputePipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
        .layout = g.dirty_copy_layout,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(g.d, VK_NULL_HANDLE, 1, &info, NULL, &pipe) == VK_SUCCESS)
        g.dirty_copy_pipe = pipe;
    else if (pipe) vkDestroyPipeline(g.d, pipe, NULL);
    vkDestroyShaderModule(g.d, module, NULL);
    return g.dirty_copy_pipe;
}

static int dirty_stage_copy(struct nvn_gpu_cmd_s *c, const nvn_gpu_readback_span *s, uint32_t i, int *started) {
    struct dirty_landing *land = &c->dirty_lands[i];
    const uint64_t align = g.caps.min_ssbo_align > 4 ? g.caps.min_ssbo_align : 4;
    const uint32_t src_bias = (uint32_t)(s->offset & (align - 1));
    const uint32_t dst_bias = (uint32_t)(s->readback_offset & (align - 1));
    if ((s->bytes | src_bias | dst_bias) & 3) return 0;
    if (src_bias + s->bytes > g.caps.max_ssbo_range || dst_bias + s->bytes > g.caps.max_ssbo_range ||
        c->dirty->arena_used > g.caps.max_ssbo_range) return 0;
    VkPipeline pipeline = dirty_copy_pipeline();
    if (!pipeline) return 0;
    VkDescriptorSet set = dirty_set_take(c, g.dirty_copy_dsl);
    if (!set) return 0;
    const VkDescriptorBufferInfo buffers[] = {
        {c->dirty->slot->buf->buffer, 0, c->dirty->arena_used},
        {s->src->buffer, s->offset - src_bias, src_bias + s->bytes},
        {c->land_slot->buf->buffer, s->readback_offset - dst_bias, dst_bias + s->bytes},
    };
    dirty_update_set(set, buffers, 3);
    const uint32_t push[] = {land->list_word, land->list_count, src_bias / 4, dst_bias / 4,
                             (uint32_t)(s->bytes / 4), c->dirty_masks[i].page_bias / 4};
    uint32_t groups = dirty_copy_page_count(s);
    const uint32_t max_groups = g.dev->properties.limits.maxComputeWorkGroupCount[0];
    if (groups > max_groups) groups = max_groups;
    if (!*started) {
        // 所有稀疏 dispatch 读同一批已完成的写，目标描述符区间互不相交。
        mem_barrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        *started = 1;
    }
    vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.dirty_copy_layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(c->cb, g.dirty_copy_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, push);
    vkCmdDispatch(c->cb, groups, 1, 1);
    c->desc_layout = VK_NULL_HANDLE;
    return 1;
}
