// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// A preceding segment may be aborted or its copy superseded after draw recording.
// Keep the prefix (including all real bindings) open until submit serializes the queue.
// Only a naturally ending, single-draw pass can use this path. Additional work first
// materializes the original LOAD and draw in their original command buffer.
static void load_dc_drop_draw(struct load_dc_late_draw *d) {
    if (!d) return;
    load_dc_vb_drop_pass(&d->proof);
    free(d);
}

static void load_dc_free_late(struct nvn_gpu_cmd_s *c) {
    load_dc_drop_draw(c->late_open);
    for (struct load_dc_late_draw *d = c->late_first, *next; d; d = next) {
        next = d->next;
        vkFreeCommandBuffers(g.d, c->pool, 1, &d->prefix);
        load_dc_drop_draw(d);
    }
}

static void load_dc_capture_begin(struct nvn_gpu_cmd_s *c, const VkRenderPassBeginInfo *bi,
                                  VkImageView view, const VkAttachmentDescription *att) {
    struct load_dc_late_draw *d = c->late_open;
    nvn_gpu_pass_desc desc = c->pass_desc;
    desc.color[0].load = NVN_GPU_LOAD_DONTCARE;
    VkImageView views[9];
    VkAttachmentDescription descriptions[9];
    VkAttachmentReference colors[8], depth = {0};
    struct nvn_gpu_tex_s *textures[9];
    VkImageLayout layouts[9];
    uint32_t count;
    int has_depth;
    VkRenderPass alternative = make_pass(&desc, views, NULL, descriptions, colors, &depth, &count, &has_depth,
        textures, layouts, c->opt, c->feedback_on, 0, c->feedback_loop_on, 0, NULL, 0, 0, 0, NULL);
    if (!alternative || (!g_pc_use && !pass_rec_add(c, alternative, VK_NULL_HANDLE))) {
        if (alternative) vkDestroyRenderPass(g.d, alternative, NULL);
        c->pass_dc_refusal = LDR_LATE_BEGIN;
        load_dc_drop_draw(d);
        c->late_open = NULL;
        return;
    }
    d->discard = alternative;
    d->prefix = c->cb;
    d->begin = *bi;
    d->clear = bi->pClearValues[0];
    d->begin.pClearValues = &d->clear;
    if (bi->pNext) {
        d->imageless = *(const VkRenderPassAttachmentBeginInfoKHR *)bi->pNext;
        d->view = view;
        d->imageless.pAttachments = &d->view;
        d->begin.pNext = &d->imageless;
    }
    d->attachment = *att;
    d->texture = c->pass_tex[0];
}

static void load_dc_emit_late(struct nvn_gpu_cmd_s *c, struct load_dc_late_draw *d, enum load_dc_refusal refusal) {
    const int discard = refusal == LDR_COUNT;
    VkRenderPassBeginInfo bi = d->begin;
    if (discard) {
        bi.renderPass = d->discard;
        bi.renderArea = d->area;
    }
    if (d->closed_pass) {
        struct closed_pass *row = &c->closed->pass[d->closed_pass - 1];
        row->area = bi.renderArea;
        row->draws++;
        if (discard) row->attachments[0].load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
    vkCmdBeginRenderPass(d->prefix, &bi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdDraw(d->prefix, d->draw.vertexCount, d->draw.instanceCount, d->draw.firstVertex, d->draw.firstInstance);
    if (g.pass_io_on) {
        const uint64_t pixels = (uint64_t)bi.renderArea.extent.width * bi.renderArea.extent.height;
        const uint32_t bytes = pass_io_texel_bytes(d->attachment.format, d->texture->nvn_format, PASS_IO_COLOR);
        pthread_mutex_lock(&pass_io_mu);
        pass_io.passes++;
        pass_io.deferred_first++;
        if (!discard) pass_io.refused[refusal]++;
        if (discard) {
            pass_io.physical_dc++;
            pass_io.physical_dc_bytes += pixels * bytes;
        }
        pass_io_add(PASS_IO_DRAW, PASS_IO_COLOR, pixels, bytes,
                    discard ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD, d->attachment.storeOp);
        if (g.load_dc_diag_on && !discard) {
            // Geometry from an unconfirmed upload cannot classify the actual LOAD as covered.
            d->proof.physical_n = 1;
            d->proof.physical_bytes = d->proof.bytes[0] = pixels * bytes;
            d->proof.unknown = !bytes;
            d->proof.quad_requested = memcmp(&d->proof.area, &bi.renderArea, sizeof bi.renderArea) != 0;
            d->proof.area = bi.renderArea;
            load_dc_revoke_vb(&d->proof);
            load_dc_merge_pass(&d->proof);
        }
        pthread_mutex_unlock(&pass_io_mu);
    }
}

static void load_dc_force_original(struct nvn_gpu_cmd_s *c) {
    load_dc_emit_late(c, c->late_open, LDR_LATE_FORCED);
    load_dc_drop_draw(c->late_open);
    c->late_open = NULL;
    c->pass_deferred = 0;
}

// End-of-pass: continue recording the rest of the segment in a fresh primary.
// On allocation failure the original pass can still finish in the current primary.
static int load_dc_split_after_draw(struct nvn_gpu_cmd_s *c) {
    VkCommandBuffer tail = VK_NULL_HANDLE;
    const VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = c->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vkAllocateCommandBuffers(g.d, &allocate, &tail) != VK_SUCCESS) return 0;
    if (vkBeginCommandBuffer(tail, &begin) != VK_SUCCESS) {
        vkFreeCommandBuffers(g.d, c->pool, 1, &tail);
        return 0;
    }
    if (c->late_last) c->late_last->next = c->late_open;
    else c->late_first = c->late_open;
    c->late_last = c->late_open;
    c->late_open = NULL;
    c->late_count++;
    c->cb = tail;
    es_reset(c);
    c->desc_layout = VK_NULL_HANDLE;
    c->desc_fast_pipe = NULL;
    c->desc_dirty = 0xfu;
    c->layout_dirty = 3u;
    return 1;
}

// Called with g_submit_mu held. Other submissions cannot interpose between
// the version check and queue acceptance. No producer tag substitutes for a fence.
static VkResult load_dc_finish_prefixes(struct nvn_gpu_cmd_s *c, VkCommandBuffer *buffers) {
    for (struct load_dc_late_draw *d = c->late_first; d; d = d->next) {
        int ordered = 1;
        pthread_mutex_lock(&load_dc_vb_mu);
        for (unsigned i = 0; ordered && i < d->proof.vb_count; i++) {
            struct load_dc_vb_event producer;
            ordered = load_dc_vb_upload_check(c, &d->proof.vb[i], &producer) == LDC_VBV_OK;
        }
        pthread_mutex_unlock(&load_dc_vb_mu);
        load_dc_emit_late(c, d, ordered ? LDR_COUNT : LDR_LATE_SUBMIT);
        vkCmdEndRenderPass(d->prefix);
        VkResult r = vkEndCommandBuffer(d->prefix);
        if (r != VK_SUCCESS) return r;
        *buffers++ = d->prefix;
    }
    *buffers = c->cb;
    return VK_SUCCESS;
}
