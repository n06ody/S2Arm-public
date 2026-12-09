// 管线键归一：管线描述里后端建 VkPipeline 时不读的参数清零，同一条 VkPipeline 只对应一个键。
//   回放取管线（rp_draw.c replay_pipe_desc）和预热派生变体（android/native/nvn/nvn_vk_pipe_warm.c）走同一个函数：
//   派生出来的变体键要和绘制时真实那笔逐字节相同，否则建了也命中不了。
//   每条的条件逐条对齐后端读这些字段的条件（android/native/nvn/backend_vulkan.c pipe_build）。幂等。
#pragma once
#include <string.h>

#include "nvn_backend.h"
#include "nvn_fmt_info.h"

// 只规范化物理键的副本。原始配方仍要保留给绘制，以及关闭动态顶点输入后的静态预热。
static inline void nvn_gpu_pipe_vertex_key_norm(nvn_gpu_pipe_desc *key) {
    for (unsigned i = 0; i < 16; i++) {
        key->attr[i] = (va_st){0};
        key->stream[i] = (vs_st){0};
    }
}

static inline void rp_pipe_desc_key_norm(nvn_gpu_pipe_desc *d) {
    for (int i = 0; i < 8; i++) {
        // 没挂的槽、一个分量都不写的目标：不写、不混合（写掩码那一组清掉；后端对空槽只占位，对写掩码 0 的目标不读混合）
        if (!d->cfmt[i] || !(d->chmask.mask >> (4 * i) & 0xf)) {
            d->chmask.mask &= ~(0xfu << (4 * i)); d->color.blend_en &= (uint8_t)~(1u << i); memset(&d->blend[i], 0, sizeof d->blend[i]);
            continue;
        }
        // 后端只在「这一位开混合、没开逻辑运算、不是整数格式」时读 blend[i]（建 VkPipelineColorBlendAttachmentState 那段）
        nvn_fmt_info cfi; const int is_int = nvn_fmt_info_of(d->cfmt[i], &cfi) && (cfi.kind == NVN_FMT_UINT || cfi.kind == NVN_FMT_SINT);
        if (!(d->color.blend_en >> i & 1) || d->color.logic_op != NVN_LOGIC_OP_COPY || is_int) memset(&d->blend[i], 0, sizeof d->blend[i]);
    }
    // 多重采样：后端只读 a2c（样本数取目标的 samples）
    const uint8_t a2c = d->ms.a2c; memset(&d->ms, 0, sizeof d->ms); d->ms.a2c = a2c;
}

// 预热派生（「种子有、本局空」）：写掩码为 0、却挂着格式的颜色槽全部改成不挂（cfmt 置空 = 管线通道里那一位是 VK_ATTACHMENT_UNUSED），
//   再走同一套归一。同一遍里没人写这个目标时回放不挂它（超集通道规划），那一笔取的就是这个键。
//   返回 1 = 派生出了一条与原条不同的变体（写进 *out）；0 = 没有这样的槽，不派生。一条最多派生一条（所有这样的槽一起置空）。
static inline int rp_pipe_desc_drop_unwritten(const nvn_gpu_pipe_desc *d, nvn_gpu_pipe_desc *out) {
    *out = *d;
    int n = 0;
    for (int i = 0; i < 8; i++)
        if (d->cfmt[i] && !(d->chmask.mask >> (4 * i) & 0xf)) { out->cfmt[i] = 0; n++; }
    if (!n) return 0;
    rp_pipe_desc_key_norm(out);
    return 1;
}
