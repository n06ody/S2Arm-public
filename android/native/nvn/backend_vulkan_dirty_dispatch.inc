// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

static VkShaderModule dirty_shader_module(const struct nvn_gpu_shader_s *sh, const uint32_t *code,
                                          size_t words, uint8_t covered[DP_MAX_BINDINGS]) {
    const VkPhysicalDeviceLimits *lim = &g.dev->properties.limits;
    uint32_t set = 0, bindings = 0, storage = 0;
    for (uint32_t i = 0; i < sh->nent; i++) {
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
    uint32_t *rewritten = dp_rewrite(code, words, sh->ents, sh->nent, set, g.dirty_subgroup, covered, &rewritten_words);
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

static void dirty_shader_prepare(struct nvn_gpu_shader_s *sh, const VkShaderModuleCreateInfo *ci) {
    uint8_t covered[DP_MAX_BINDINGS] = {0};
    sh->dirty_module = dirty_shader_module(sh, ci->pCode, ci->codeSize / 4, covered);
    if (!sh->dirty_module) return;
    sh->dirty_covered = malloc(sh->nent);
    if (sh->dirty_covered) memcpy(sh->dirty_covered, covered, sh->nent);
}

static VkPipeline dirty_make_pipeline(struct nvn_gpu_pipe_s *p, VkShaderModule module) {
    if (!module) return VK_NULL_HANDLE;
    if (!p->dirty_layout) {
        p->dirty_dsl = dirty_set_layout(1);
        if (!p->dirty_dsl) return VK_NULL_HANDLE;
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
        if (vkCreatePipelineLayout(g.d, &layout, NULL, &p->dirty_layout) != VK_SUCCESS) {
            vkDestroyDescriptorSetLayout(g.d, p->dirty_dsl, NULL);
            p->dirty_dsl = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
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

static VkPipeline dirty_half_variant(struct nvn_gpu_pipe_s *p, const uint32_t *code, size_t words) {
    if (!p->cshader->dirty_covered) return VK_NULL_HANDLE;
    uint8_t covered[DP_MAX_BINDINGS] = {0};
    VkShaderModule mod = dirty_shader_module(p->cshader, code, words, covered);
    if (!mod) return VK_NULL_HANDLE;
    VkPipeline result = VK_NULL_HANDLE;
    if (!memcmp(covered, p->cshader->dirty_covered, p->cshader->nent))
        result = dirty_make_pipeline(p, mod);
    vkDestroyShaderModule(g.d, mod, NULL);
    return result;
}

static struct nvn_gpu_dirty_submit dirty_incomplete = {.incomplete = 1};

#ifdef S2A_GPU_LAND_TEST
static uint32_t dirty_max_pages = DP_MAX_PAGES;
void nvn_gpu_vk_test_dirty_max_pages(uint32_t cap) { dirty_max_pages = cap ? cap : DP_MAX_PAGES; }
#else
enum { dirty_max_pages = DP_MAX_PAGES };
#endif

static void dirty_select_writers(struct nvn_gpu_cmd_s *c, struct nvn_gpu_pipe_s *p,
                                 const struct half_store_variant *half, VkPipeline *pipeline) {
    const struct nvn_gpu_shader_s *sh = p->cshader;
    struct dirty_writer writers[64];
    struct {
        uint32_t ent, first, limit, bias, word;
    } config[64];
    uint32_t n = 0, measured = 0, words = sh->nent * DP_BINDING_WORDS;
    for (uint32_t i = 0; i < c->nbinds[NVN_GPU_SH_CS]; i++) {
        const nvn_gpu_binding *b = &c->binds[NVN_GPU_SH_CS][i].b;
        if (b->cls != NVN_GPU_RES_SSBO || b->ent >= sh->nent || !b->u.b.buf || !b->u.b.buf->mapped) continue;
        const nvn_gpu_layout_ent *e = &sh->ents[b->ent];
        if (!dp_candidate(e)) continue;
        bool replaced = false;
        for (uint32_t j = i + 1; j < c->nbinds[NVN_GPU_SH_CS]; j++) {
            const nvn_gpu_binding *next = &c->binds[NVN_GPU_SH_CS][j].b;
            if (next->ent == b->ent && next->elem == b->elem) { replaced = true; break; }
        }
        if (replaced) continue;
        const uint64_t len = b->u.b.len;
        if (!buf_range(b->u.b.buf, b->u.b.off, len)) continue;
        const uint64_t skip = b->u.b.land_skip;
        const uint64_t effective = b->u.b.land_bytes;
        const bool noted = effective && skip <= len && effective <= len - skip;
        const uint64_t lo = b->u.b.off + (noted ? skip : 0);
        const uint64_t hi = noted ? lo + effective : b->u.b.off + len;
        writers[n] = (struct dirty_writer){.src = b->u.b.buf, .lo = lo, .hi = hi};
        config[n].word = 0;
        const uint64_t pages = ((hi - 1) >> DP_PAGE_SHIFT) - (lo >> DP_PAGE_SHIFT) + 1;
        const bool eligible = noted && effective >= DP_MIN_BYTES;
        if (eligible) {
            c->dirty_eligible++;
            if (pages > dirty_max_pages) c->dirty_capped++;
        }
        if (eligible && !(b->u.b.off & 3) && pages <= dirty_max_pages &&
            sh->dirty_covered && sh->dirty_covered[b->ent]) {
            config[n].ent = b->ent;
            config[n].first = (uint32_t)(skip / 4);
            // 若最后一个字仅部分落在描述符内，也要保守标记它与回写界相交的部分。
            config[n].limit = (uint32_t)((skip + effective + 3) / 4);
            config[n].bias = (uint32_t)(lo % DP_PAGE_BYTES) / 4;
            config[n].word = words;
            words += (uint32_t)(pages + 31) / 32;
            measured++;
        }
        n++;
    }
    if (!n) return;
    if (!c->dirty) {
        c->dirty = calloc(1, sizeof *c->dirty);
        if (!c->dirty) c->dirty = &dirty_incomplete;
    }
    struct nvn_gpu_dirty_submit *d = c->dirty;
    if (d->incomplete) return;
    enum { MAX_WRITERS = 8192 };
    if (n > MAX_WRITERS - d->count) { d->incomplete = 1; return; }
    if (d->count + n > d->capacity) {
        uint32_t cap = d->capacity ? d->capacity * 2 : 64;
        while (cap < d->count + n) cap *= 2;
        struct dirty_writer *ptr = realloc(d->writers, cap * sizeof *ptr);
        if (!ptr) { d->incomplete = 1; return; }
        d->writers = ptr;
        d->capacity = cap;
    }
    struct dirty_writer *records = d->writers + d->count;
    memcpy(records, writers, n * sizeof *writers);
    d->count += n;
    if (!measured) return;
    VkPipeline variant = half ? half->dirty_pipeline : p->dirty_pipeline;
    if (!half && !p->dirty_attempted) {
        p->dirty_attempted = 1;
        variant = p->dirty_pipeline = dirty_make_pipeline(p, sh->dirty_module);
    }
    if (!variant) return;
    VkDescriptorSet ds = dirty_set_take(c, p->dirty_dsl);
    if (!ds) return;
    uint32_t word;
    uint32_t *data = dirty_arena_alloc(c, words, &word);
    if (!data) return;
    for (uint32_t i = 0; i < n; i++) {
        if (!config[i].word) continue;
        uint32_t *at = data + config[i].ent * DP_BINDING_WORDS;
        at[0] = config[i].first;
        at[1] = config[i].limit;
        at[2] = config[i].bias;
        at[3] = config[i].word;
        records[i].bit_word = word + config[i].word;
    }
    VkDescriptorBufferInfo buffer = {d->slot->buf->buffer, word * 4, words * 4};
    dirty_update_set(ds, &buffer, 1);
    // 游戏的描述符前缀与 push ranges 和原布局完全相同。
    vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->dirty_layout, p->nset, 1, &ds, 0, NULL);
    *pipeline = variant;
    c->dirty_instrumented += measured;
}
