// 逐帧 hitch 拆账（诊断，默认关；nvk_hitch_log 打开时才有值）。
// Android Vulkan 后端与 demand 层各填自己的一半；回放层上屏时取走并打印。
// 关态：各累计点先判一次缓存标志，不取时刻、不写原子量。
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nvn_hitch_frame {
    // 后端贴图生命周期（g_life_* 的帧差分）
    uint64_t img_n, img_ns;          // vkCreateImage 次数 / 总毫秒（纳秒口径见实现）
    uint64_t buf_alloc_ns;           // 暂存块 vkCreateBuffer + vkAllocateMemory + bind
    uint64_t buf_map_ns;             // 暂存块 vkMapMemory
    uint64_t view_ns;                // 默认视图
    // 暂存 / 上传
    uint64_t stg_memcpy_ns;          // 解排 / 上传路径里写暂存块的 memcpy
    uint64_t stg_record_ns;          // 录 copy_buf_tex_impl / 批次
    uint64_t stg_new_n, stg_new_bytes;   // 向驱动新建的暂存块（g_stg_wr[4/5] 差分）
    uint64_t stg_hit, stg_miss, stg_evict; // TEX_STG 桶命中 / 未命中 / 淘汰（累计差分）
    // demand 首用管线
    uint64_t demand_wait_ns, demand_wait_n, demand_qmax;
    uint64_t demand_compile_ns, demand_compile_n, demand_compile_max_ns;
    uint64_t demand_cpu_bits;        // 编译线程 sched_getcpu() 的位图
} nvn_hitch_frame;

#if defined(__GNUC__)
#define NVN_HITCH_WEAK __attribute__((weak))
#else
#define NVN_HITCH_WEAK
#endif

// Android Vulkan 后端实现；其他后端 / 宿主单测可不实现（回放层按弱符号调）。
NVN_HITCH_WEAK void nvn_gpu_hitch_take(nvn_hitch_frame *out);
// 首用管线 demand 层实现（android/native/nvn/nvn_vk_pipe_demand.c）。
NVN_HITCH_WEAK void nvn_vk_pipe_demand_hitch_take(nvn_hitch_frame *out);

// 只读显存预算（VK_EXT_memory_budget；没有该扩展返回 0，不改变任何淘汰策略）。
NVN_HITCH_WEAK int nvn_gpu_memory_budget(uint64_t *usage, uint64_t *budget);

#ifdef __cplusplus
}
#endif
