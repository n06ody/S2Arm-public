// SPDX-License-Identifier: Apache-2.0
// M1 诊断变体单独使用一组描述符，原描述符和客体回写保持原样。

static VkShaderModule dirty_probe_module(const struct nvn_gpu_shader_s *sh, const uint32_t *code,
                                         size_t words, uint8_t covered[DP_MAX_BINDINGS]) {
    const VkPhysicalDeviceLimits *lim = &g.dev->properties.limits;
    uint32_t set = 0, bindings = 0, storage = 0;
    for (uint32_t i = 0; i < sh->nent; ++i) {
        const nvn_gpu_layout_ent *e = &sh->ents[i];
        if (set <= e->set) set = e->set + 1;
        const uint32_t count = e->count ? e->count : 1;
        bindings += count;
        if (e->cls == NVN_GPU_RES_SSBO) storage += count;
    }
    if (set >= lim->maxBoundDescriptorSets || storage >= lim->maxPerStageDescriptorStorageBuffers ||
        storage >= lim->maxDescriptorSetStorageBuffers || bindings >= lim->maxPerStageResources)
        return VK_NULL_HANDLE;
    size_t rewritten_words;
    uint32_t *rewritten = dp_rewrite(code, words, sh->ents, sh->nent, set, true, covered, &rewritten_words);
    if (!rewritten) return VK_NULL_HANDLE;
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = rewritten_words * sizeof *rewritten, .pCode = rewritten,
    };
    if (vkCreateShaderModule(g.d, &ci, NULL, &mod) != VK_SUCCESS) mod = VK_NULL_HANDLE;
    free(rewritten);
    return mod;
}

static void dirty_probe_shader_prepare(struct nvn_gpu_shader_s *sh, const VkShaderModuleCreateInfo *ci) {
    uint8_t covered[DP_MAX_BINDINGS] = {0};
    sh->dirty_module = dirty_probe_module(sh, ci->pCode, ci->codeSize / 4, covered);
    if (!sh->dirty_module) return;
    sh->dirty_covered = malloc(sh->nent);
    if (sh->dirty_covered) memcpy(sh->dirty_covered, covered, sh->nent);
}

static VkPipeline dirty_probe_make_pipeline(struct nvn_gpu_pipe_s *p, VkShaderModule module) {
    if (!module) return VK_NULL_HANDLE;
    if (!p->dirty_layout) {
        VkDescriptorSetLayoutBinding entry = {
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        };
        VkDescriptorSetLayoutCreateInfo dsl = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &entry,
        };
        if (!p->dirty_dsl && vkCreateDescriptorSetLayout(g.d, &dsl, NULL, &p->dirty_dsl) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        VkDescriptorSetLayout sets[5];
        memcpy(sets, p->dsl, p->nset * sizeof *sets);
        sets[p->nset] = p->dirty_dsl;
        const struct nvn_gpu_shader_s *sh = p->cshader;
        VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, sh->push_off, sh->push_bytes};
        VkPipelineLayoutCreateInfo layout = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = p->nset + 1, .pSetLayouts = sets,
            .pushConstantRangeCount = sh->push_bytes != 0, .pPushConstantRanges = &push,
        };
        if (vkCreatePipelineLayout(g.d, &layout, NULL, &p->dirty_layout) != VK_SUCCESS) return VK_NULL_HANDLE;
    }
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = p->cshader->entry},
        .layout = p->dirty_layout,
    };
    VkPipeline result = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(g.d, VK_NULL_HANDLE, 1, &ci, NULL, &result) != VK_SUCCESS) {
        if (result) vkDestroyPipeline(g.d, result, NULL);
        return VK_NULL_HANDLE;
    }
    return result;
}

static VkPipeline dirty_probe_half_variant(struct nvn_gpu_pipe_s *p, const uint32_t *code, size_t words) {
    if (!p->cshader->dirty_covered) return VK_NULL_HANDLE;
    uint8_t covered[DP_MAX_BINDINGS] = {0};
    VkShaderModule mod = dirty_probe_module(p->cshader, code, words, covered);
    if (!mod) return VK_NULL_HANDLE;
    VkPipeline result = VK_NULL_HANDLE;
    if (!memcmp(covered, p->cshader->dirty_covered, p->cshader->nent))
        result = dirty_probe_make_pipeline(p, mod);
    vkDestroyShaderModule(g.d, mod, NULL);
    return result;
}

static VkDescriptorSet dirty_probe_set(struct nvn_gpu_cmd_s *c, VkDescriptorSetLayout layout) {
    enum { POOL_SETS = 32 };
    struct dirty_pool *pool = c->dirty_pools;
    if (!pool || pool->used == POOL_SETS) {
        pool = calloc(1, sizeof *pool);
        if (!pool) return VK_NULL_HANDLE;
        VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, POOL_SETS};
        VkDescriptorPoolCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = POOL_SETS, .poolSizeCount = 1, .pPoolSizes = &size,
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

static int dirty_probe_alloc(struct nvn_gpu_cmd_s *c, uint32_t bytes, nvn_gpu_slice *slice) {
    const uint32_t align = g.caps.min_ssbo_align < 4 ? 4 : g.caps.min_ssbo_align;
    uint32_t off = (c->dirty_arena_used + align - 1) & ~(align - 1);
    if (!c->dirty_arena || off + bytes > c->dirty_arena->bytes) {
        c->dirty_arena = new_staging(c, bytes < VK_ARENA_MIN ? VK_ARENA_MIN : bytes);
        if (!c->dirty_arena) return 0;
        off = 0;
    }
    *slice = (nvn_gpu_slice){.buf = c->dirty_arena, .off = off, .cpu = c->dirty_arena->mapped + off};
    c->dirty_arena_used = off + bytes;
    return 1;
}

static VkPipeline dirty_probe_dispatch(struct nvn_gpu_cmd_s *c, struct nvn_gpu_pipe_s *p, VkPipeline original,
                                      const struct half_store_variant *half, uint32_t groups_x) {
    enum { SEGMENT_LIMIT = 64 * 1024 * 1024 };
    const struct nvn_gpu_shader_s *sh = p->cshader;
    struct dirty_sample samples[64];
    uint32_t n = 0, words = sh->nent * DP_BINDING_WORDS;
    bool have_covered = false;
    for (uint32_t i = 0; i < c->nbinds[NVN_GPU_SH_CS]; ++i) {
        const nvn_gpu_binding *b = &c->binds[NVN_GPU_SH_CS][i].b;
        if (b->cls != NVN_GPU_RES_SSBO || b->ent >= sh->nent || !b->u.b.buf) continue;
        const nvn_gpu_layout_ent *e = &sh->ents[b->ent];
        if (!dp_candidate(e)) continue;
        const uint64_t len = b->u.b.len;
        const uint64_t end = nvn_gpu_shader_write_end(p->cshader, b->ent, e->set, e->binding, groups_x);
        const bool static_ok = end && end <= len;
        const uint64_t effective = static_ok ? end : len;
        if (effective < DP_MIN_BYTES) continue;
        // The last descriptor write wins if a caller specifies an element twice.
        bool replaced = false;
        for (uint32_t j = i + 1; j < c->nbinds[NVN_GPU_SH_CS]; ++j)
            if (c->binds[NVN_GPU_SH_CS][j].b.ent == b->ent && c->binds[NVN_GPU_SH_CS][j].b.elem == b->elem)
                replaced = true;
        if (replaced) continue;
        struct dirty_sample *s = &samples[n++];
        *s = (struct dirty_sample) {
            .ent = b->ent, .set = e->set, .binding = e->binding, .static_ok = static_ok,
            .bound_pages = (effective + DP_PAGE_BYTES - 1) >> DP_PAGE_SHIFT,
            .status = DIRTY_UNCOVERED,
        };
        if (len > (uint64_t)DP_MAX_PAGES << DP_PAGE_SHIFT) {
            s->status = DIRTY_CAP;
            continue;
        }
        if (sh->dirty_covered && sh->dirty_covered[b->ent]) {
            s->status = DIRTY_MEASURE;
            s->descriptor_uints = len / 4;
            s->first_word = words;
            s->bitmap_words = (((len + DP_PAGE_BYTES - 1) >> DP_PAGE_SHIFT) + 31) / 32;
            words += s->bitmap_words;
            have_covered = true;
        }
    }
    if (!n) return original;
    struct dirty_dispatch *d = malloc(sizeof *d + n * sizeof *d->samples);
    if (!d) {
        c->dirty_dropped++;
        return original;
    }
    d->count = n;
    d->bits = NULL;
    memcpy(d->sha, sh->spirv_digest, sizeof d->sha);
    memcpy(d->samples, samples, n * sizeof *samples);
    d->next = c->dirty_dispatches;
    c->dirty_dispatches = d;
    if (!have_covered) return original;
    VkPipeline pipeline;
    if (half) {
        pipeline = half->dirty_pipeline;
    } else {
        if (!p->dirty_attempted) {
            p->dirty_attempted = 1;
            p->dirty_pipeline = dirty_probe_make_pipeline(p, sh->dirty_module);
        }
        pipeline = p->dirty_pipeline;
    }
    if (!pipeline) return original;
    const size_t bytes = words * sizeof(uint32_t);
    if (bytes > SEGMENT_LIMIT - c->dirty_bytes || bytes > g.caps.max_ssbo_range) return original;
    VkDescriptorSet ds = dirty_probe_set(c, p->dirty_dsl);
    if (!ds) return original;
    nvn_gpu_slice slice;
    if (!dirty_probe_alloc(c, bytes, &slice)) return original;
    c->dirty_bytes += bytes;
    uint32_t *data = (void *)slice.cpu;
    memset(data, 0, bytes);
    for (uint32_t i = 0; i < n; ++i) {
        const struct dirty_sample *s = &d->samples[i];
        if (s->status != DIRTY_MEASURE) continue;
        data[s->ent * DP_BINDING_WORDS] = s->descriptor_uints;
        data[s->ent * DP_BINDING_WORDS + 1] = s->first_word;
    }
    VkDescriptorBufferInfo buffer = {.buffer = slice.buf->buffer, .offset = slice.off, .range = bytes};
    VkWriteDescriptorSet write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = ds, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &buffer,
    };
    vkUpdateDescriptorSets(g.d, 1, &write, 0, NULL);
    // 两份布局的游戏描述符前缀与 push ranges 相同，原组仍与变体兼容。
    vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->dirty_layout, p->nset, 1, &ds, 0, NULL);
    d->bits = data;
    return pipeline;
}
