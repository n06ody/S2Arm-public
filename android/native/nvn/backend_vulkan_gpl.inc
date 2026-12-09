// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Optional VK_EXT_graphics_pipeline_library path for replay graphics pipelines.
// Legacy render passes require compatibility even for the pre-raster and fragment
// shader libraries. Their keys include the attachment signature, never a transient
// render pass or pipeline layout handle.
enum { GPL_VI, GPL_PRE, GPL_FS, GPL_OUT, GPL_PARTS };
static const VkGraphicsPipelineLibraryFlagBitsEXT gpl_flags[GPL_PARTS] = {
    VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT,
    VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
    VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
    VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT,
};

static void gpl_key(unsigned part, const nvn_gpu_pipe_desc *d, const VkGraphicsPipelineCreateInfo *gp,
                    const VkPipelineLayoutCreateInfo *layout, uint32_t guard_slots, uint8_t key[32]) {
    s2a_sha256 hash;
    s2a_sha256_init(&hash);
#define GPL_FIELD(x) s2a_sha256_update(&hash, &(x), sizeof(x))
#define GPL_ARRAY(ptr, n) do { GPL_FIELD(n); if (n) s2a_sha256_update(&hash, ptr, (n) * sizeof *(ptr)); } while (0)
    GPL_FIELD(part);
    if (part != GPL_VI) {
        GPL_FIELD(d->cfmt); GPL_FIELD(d->dfmt); GPL_FIELD(d->sfmt); GPL_FIELD(d->samples);
    }
    if (part == GPL_PRE || part == GPL_FS) {
        // dlay_get interns identically defined sets for the whole device session.
        GPL_ARRAY(layout->pSetLayouts, layout->setLayoutCount);
        GPL_ARRAY(layout->pPushConstantRanges, layout->pushConstantRangeCount);
        for (unsigned i = 0; i < 5; ++i) {
            const nvn_gpu_stage_desc *st = &d->st[i];
            if (!st->sh || (i == NVN_GPU_SH_FS) != (part == GPL_FS)) continue;
            GPL_FIELD(i); GPL_FIELD(st->sh->content);
            GPL_ARRAY(st->spec, st->nspec);
        }
    }
    if (part == GPL_VI) {
        int vids = 0;
        for (uint32_t j = 0; j < gp->pDynamicState->dynamicStateCount; j++)
            vids |= gp->pDynamicState->pDynamicStates[j] == VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
        GPL_FIELD(vids);
        const VkPipelineVertexInputStateCreateInfo *vi = gp->pVertexInputState;
        GPL_ARRAY(vi->pVertexBindingDescriptions, vi->vertexBindingDescriptionCount);
        GPL_ARRAY(vi->pVertexAttributeDescriptions, vi->vertexAttributeDescriptionCount);
        const VkPipelineVertexInputDivisorStateCreateInfoEXT *div = vi->pNext;
        if (div) { GPL_ARRAY(div->pVertexBindingDivisors, div->vertexBindingDivisorCount); }
        GPL_FIELD(gp->pInputAssemblyState->topology);
        GPL_FIELD(gp->pInputAssemblyState->primitiveRestartEnable);
    } else if (part == GPL_PRE) {
        GPL_FIELD(*gp->pRasterizationState); // zero initialized, no pointer-valued state
        GPL_FIELD(d->clip_neg1); GPL_FIELD(d->patch_size);
    } else if (part == GPL_FS) {
        GPL_FIELD(*gp->pDepthStencilState);
        GPL_FIELD(*gp->pMultisampleState);
        GPL_FIELD(guard_slots);
    } else {
        const VkPipelineColorBlendStateCreateInfo *cb = gp->pColorBlendState;
        GPL_ARRAY(cb->pAttachments, cb->attachmentCount);
        GPL_FIELD(cb->logicOpEnable); GPL_FIELD(cb->logicOp);
        GPL_FIELD(*gp->pMultisampleState);
    }
#undef GPL_FIELD
#undef GPL_ARRAY
    s2a_sha256_final(&hash, key);
}

// Pin all four handles until the driver returns from the link. A full bucket
// of pinned entries falls back to a temporary library owned by that link.
enum { GPL_BUCKETS = 256, GPL_WAYS = 4 };
struct gpl_entry { uint8_t key[32]; unsigned pins; uint64_t age; VkPipeline handle; };
struct gpl_ref { struct gpl_entry *entry; VkPipeline handle; };
static struct gpl_entry gpl_table[GPL_BUCKETS][GPL_WAYS];
static uint64_t gpl_age;
static _Atomic int gpl_retry_logged;
static pthread_mutex_t gpl_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gpl_changed = PTHREAD_COND_INITIALIZER;

static VkResult gpl_get(const uint8_t key[32], const VkGraphicsPipelineCreateInfo *ci, struct gpl_ref *ref) {
    struct gpl_entry *bucket = gpl_table[key[0]], *slot;
    pthread_mutex_lock(&gpl_mu);
    for (;;) {
        slot = NULL;
        unsigned i;
        for (i = 0; i < GPL_WAYS; ++i) {
            struct gpl_entry *e = &bucket[i];
            if ((e->pins || e->handle) && !memcmp(key, e->key, 32)) {
                if (!e->handle) break; // another thread is compiling this key
                ++e->pins;
                e->age = ++gpl_age;
                *ref = (struct gpl_ref){e, e->handle};
                pthread_mutex_unlock(&gpl_mu);
                return VK_SUCCESS;
            }
            if (!e->pins && (!slot || e->age < slot->age)) slot = e;
        }
        if (i == GPL_WAYS) break;
        pthread_cond_wait(&gpl_changed, &gpl_mu);
    }
    VkPipeline evicted = VK_NULL_HANDLE;
    if (slot) {
        evicted = slot->handle;
        slot->handle = VK_NULL_HANDLE;
        slot->pins = 1;
        slot->age = ++gpl_age;
        memcpy(slot->key, key, 32);
    }
    pthread_mutex_unlock(&gpl_mu);
    if (evicted) vkDestroyPipeline(g.d, evicted, NULL);
    VkPipeline lib = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(g.d, g_plc, 1, ci, NULL, &lib);
    if (slot) {
        pthread_mutex_lock(&gpl_mu);
        if (r == VK_SUCCESS) slot->handle = lib;
        else slot->pins = 0;
        pthread_cond_broadcast(&gpl_changed);
        pthread_mutex_unlock(&gpl_mu);
    }
    if (r == VK_SUCCESS) *ref = (struct gpl_ref){slot, lib};
    return r;
}

static void gpl_close(void) {
    // Device close has joined the workers and drained pipeline creation.
    atomic_store_explicit(&gpl_retry_logged, 0, memory_order_relaxed);
    if (!gpl_age) return;
    for (unsigned i = 0; i < GPL_BUCKETS; ++i)
        for (unsigned j = 0; j < GPL_WAYS; ++j)
            if (gpl_table[i][j].handle) vkDestroyPipeline(g.d, gpl_table[i][j].handle, NULL);
    memset(gpl_table, 0, sizeof gpl_table);
    gpl_age = 0;
}

static VkResult gpl_link(const nvn_gpu_pipe_desc *d, const VkGraphicsPipelineCreateInfo *gp,
                         const VkPipelineLayoutCreateInfo *layout, uint32_t guard_slots, VkPipeline *result) {
    struct gpl_ref refs[GPL_PARTS] = {0};
    VkPipeline handles[GPL_PARTS];
    VkResult r = VK_SUCCESS;
    unsigned n = 0;
    for (; n < GPL_PARTS; ++n) {
        const VkGraphicsPipelineLibraryCreateInfoEXT subset = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .flags = gpl_flags[n]};
        VkGraphicsPipelineCreateInfo ci = {.sType = gp->sType, .pNext = &subset,
            .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR, .basePipelineIndex = -1};
        const VkPipelineDynamicStateCreateInfo *all_dynamic = gp->pDynamicState;
        VkDynamicState states[7];
        VkPipelineDynamicStateCreateInfo dynamic = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        VkPipelineShaderStageCreateInfo stages[5];
        if (n == GPL_VI) {
            ci.pVertexInputState = gp->pVertexInputState;
            ci.pInputAssemblyState = gp->pInputAssemblyState;
        } else {
            ci.renderPass = gp->renderPass;
            ci.subpass = gp->subpass;
        }
        for (uint32_t j = 0; j < all_dynamic->dynamicStateCount; ++j) {
            VkDynamicState state = all_dynamic->pDynamicStates[j];
            unsigned owner;
            switch (state) {
            case VK_DYNAMIC_STATE_VERTEX_INPUT_EXT: owner = GPL_VI; break;
            case VK_DYNAMIC_STATE_VIEWPORT:
            case VK_DYNAMIC_STATE_SCISSOR:
            case VK_DYNAMIC_STATE_DEPTH_BIAS: owner = GPL_PRE; break;
            case VK_DYNAMIC_STATE_BLEND_CONSTANTS: owner = GPL_OUT; break;
            default: owner = GPL_FS; break; // stencil compare mask, write mask, reference
            }
            if (owner == n) states[dynamic.dynamicStateCount++] = state;
        }
        dynamic.pDynamicStates = states;
        if (dynamic.dynamicStateCount) ci.pDynamicState = &dynamic;
        if (n == GPL_PRE || n == GPL_FS) {
            ci.layout = gp->layout;
            for (unsigned i = 0; i < gp->stageCount; ++i)
                if ((gp->pStages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT) == (n == GPL_FS))
                    stages[ci.stageCount++] = gp->pStages[i];
            ci.pStages = stages;
        }
        if (n == GPL_PRE) {
            ci.pTessellationState = gp->pTessellationState;
            ci.pViewportState = gp->pViewportState;
            ci.pRasterizationState = gp->pRasterizationState;
        } else if (n == GPL_FS) {
            ci.pDepthStencilState = gp->pDepthStencilState;
            ci.pMultisampleState = gp->pMultisampleState;
        } else if (n == GPL_OUT) {
            ci.pMultisampleState = gp->pMultisampleState;
            ci.pColorBlendState = gp->pColorBlendState;
        }
        uint8_t key[32];
        gpl_key(n, d, gp, layout, guard_slots, key);
        r = gpl_get(key, &ci, &refs[n]);
        if (r != VK_SUCCESS) break;
        handles[n] = refs[n].handle;
    }
    if (r == VK_SUCCESS) {
        const VkPipelineLibraryCreateInfoKHR libs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
            .pNext = gp->pNext, .libraryCount = GPL_PARTS, .pLibraries = handles};
        const VkGraphicsPipelineCreateInfo link = {.sType = gp->sType, .pNext = &libs, .layout = gp->layout,
            .renderPass = gp->renderPass, .subpass = gp->subpass, .basePipelineIndex = -1};
        r = vkCreateGraphicsPipelines(g.d, g_plc, 1, &link, NULL, result);
    }
    pthread_mutex_lock(&gpl_mu);
    for (unsigned i = 0; i < n; ++i) if (refs[i].entry) --refs[i].entry->pins;
    pthread_mutex_unlock(&gpl_mu);
    for (unsigned i = 0; i < n; ++i) if (!refs[i].entry) vkDestroyPipeline(g.d, refs[i].handle, NULL);
    return r;
}
