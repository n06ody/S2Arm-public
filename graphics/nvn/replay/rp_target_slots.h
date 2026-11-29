#pragma once
#include "rp_exec.h"

// 颜色槽 i 挂的图（同一级、同一层）在更靠前的槽里已经挂过。记录里是贴图对象的快照，按序号比
static inline int rp_target_duplicate(const p_set_rt *rt, int i, uint8_t colors) {
    const tex_t *t = rt->color[i]; if (!t) return 0;
    uint32_t lv = rt->has_cview[i] && rt->cview[i].set_levels ? rt->cview[i].base_level : 0, ly = rt->has_cview[i] && rt->cview[i].set_layers ? rt->cview[i].min_layer : 0;
    for (int j = 0; j < i; j++) { const tex_t *u = rt->color[j]; if (!(colors >> j & 1) || !u || u->serial != t->serial) continue;
        uint32_t lj = rt->has_cview[j] && rt->cview[j].set_levels ? rt->cview[j].base_level : 0, yj = rt->has_cview[j] && rt->cview[j].set_layers ? rt->cview[j].min_layer : 0;
        if (lj == lv && yj == ly) return 1; }
    return 0;
}
// 先按这一笔的有效写掩码筛掉，再去重；早先的零掩码别名不能吃掉后面的可写槽。
static inline uint8_t rp_target_select_colors(const p_set_rt *rt, uint8_t wanted) {
    uint8_t selected = 0;
    for (int i = 0; i < rt->n && i < 8; i++)
        if ((wanted >> i & 1) && rt->color[i] && !rp_target_duplicate(rt, i, selected)) selected |= (uint8_t)(1u << i);
    return selected;
}
