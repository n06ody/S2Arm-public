// SPDX-License-Identifier: Apache-2.0
// 一份池镜像使用一笔独立 VkDeviceMemory，不与别的 VkBuffer 别名。复用地址不复用代次。
// 记录实际读写范围，未知的引用记录整份。命令持有引用，区间保留到栅栏与回写完成。
struct vk_mirror_use { uint64_t generation, lo, hi; };
static uint64_t access_id(uint64_t *slot);
static pthread_mutex_t g_mirror_mu = PTHREAD_MUTEX_INITIALIZER;
static struct nvn_gpu_cmd_s *g_mirror_cmds;

int nvn_gpu_buf_mirror_track(nvn_gpu_buf b, nvn_gpu_mirror_snapshot_fn snapshot, const void *user) {
    b->mirror_generation = access_id(&b->access_id);
    b->mirror_snapshot = snapshot;
    b->mirror_snapshot_user = user;
    return g.mirror_owner;
}

// 查同一份 backing 的首个右端在 off 之后的区间。合并允许首尾相接，查询真实重叠时跳过它。
static uint32_t mirror_first(const struct nvn_gpu_cmd_s *c, uint64_t generation, uint64_t off, int adjacent) {
    uint32_t lo = 0, hi = c->mirror_nuses;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        const struct vk_mirror_use *r = &c->mirror_uses[mid];
        if (r->generation < generation || (r->generation == generation && (r->hi < off || (!adjacent && r->hi == off))))
            lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void mirror_use(struct nvn_gpu_cmd_s *c, nvn_gpu_buf b, uint64_t lo, uint64_t bytes) {
    if (!b || !b->mirror_generation || !g.mirror_owner || c->mirror_unknown || !bytes) return;
    if (lo > b->bytes || bytes > b->bytes - lo) { lo = 0; bytes = b->bytes; }
    const uint64_t generation = b->mirror_generation;
    uint64_t hi = lo + bytes;
    pthread_mutex_lock(&g_mirror_mu);
    if (!c->mirror_seen) {
        c->mirror_seen = 1;
        c->mirror_next = g_mirror_cmds;
        g_mirror_cmds = c;
    }
    const uint32_t first = mirror_first(c, generation, lo, 1);
    uint32_t end = first;
    struct vk_mirror_use *r = c->mirror_uses;
    for (; end < c->mirror_nuses && r[end].generation == generation && r[end].lo <= hi; ++end) {
        if (r[end].lo < lo) lo = r[end].lo;
        if (r[end].hi > hi) hi = r[end].hi;
    }
    if (first == end && c->mirror_nuses == c->mirror_cap) {
        const uint32_t cap = c->mirror_cap ? c->mirror_cap * 2 : 16;
        r = cap > c->mirror_cap ? realloc(r, (size_t)cap * sizeof *r) : NULL;
        if (!r) {
            c->mirror_unknown = 1;
            pthread_mutex_unlock(&g_mirror_mu);
            return;
        }
        c->mirror_uses = r;
        c->mirror_cap = cap;
    }
    if (end != first + 1)
        memmove(r + first + 1, r + end, (size_t)(c->mirror_nuses - end) * sizeof *r);
    r[first] = (struct vk_mirror_use){generation, lo, hi};
    c->mirror_nuses = c->mirror_nuses - (end - first) + 1;
    pthread_mutex_unlock(&g_mirror_mu);
}

static void mirror_submitted(struct nvn_gpu_cmd_s *c) {
    if (!c->mirror_seen) return;
    pthread_mutex_lock(&g_mirror_mu);
    c->mirror_submitted = 1;
    pthread_mutex_unlock(&g_mirror_mu);
}

static void mirror_retire(struct nvn_gpu_cmd_s *c) {
    if (!c || !c->mirror_seen) return;
    pthread_mutex_lock(&g_mirror_mu);
    struct nvn_gpu_cmd_s **p = &g_mirror_cmds;
    while (*p && *p != c) p = &(*p)->mirror_next;
    if (*p) *p = c->mirror_next;
    pthread_mutex_unlock(&g_mirror_mu);
    free(c->mirror_uses);
    c->mirror_seen = 0;
}

nvn_gpu_upload_route nvn_gpu_buf_mirror_upload(nvn_gpu_buf b, uint64_t off, const void *src, uint64_t *bytes, int ordered) {
    if (ordered || !b->mirror_generation || !b->mapped || !(b->memory_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return NVN_GPU_UPLOAD_MAIN;
    const uint64_t generation = b->mirror_generation;
    uint64_t end = off + *bytes;
    nvn_gpu_upload_route route = NVN_GPU_UPLOAD_DIRECT;
    pthread_mutex_lock(&g_mirror_mu);
    for (const struct nvn_gpu_cmd_s *c = g_mirror_cmds; c; c = c->mirror_next) {
        const nvn_gpu_upload_route staged = c->mirror_submitted ? NVN_GPU_UPLOAD_PRE : NVN_GPU_UPLOAD_MAIN;
        if (c->mirror_unknown) {
            if (route != NVN_GPU_UPLOAD_MAIN) route = staged;
            continue;
        }
        const uint32_t i = mirror_first(c, generation, off, 0);
        if (i == c->mirror_nuses) continue;
        const struct vk_mirror_use *r = &c->mirror_uses[i];
        if (r->generation != generation || r->lo >= end) continue;
        if (r->lo > off) end = r->lo;
        else {
            if (r->hi < end) end = r->hi;
            if (route != NVN_GPU_UPLOAD_MAIN) route = staged;
        }
    }
    *bytes = end - off;
    if (route == NVN_GPU_UPLOAD_DIRECT) {
        // 终态也在 g_mu 下发布；判定和 memcpy 必须在发布前或发布后整体发生。
        // 锁序 g_bmu → g_mirror_mu → g_mu。锁内只有主机拷贝，不等 GPU。
        pthread_mutex_lock(&g_mu);
        if (g.failed || g.device_lost || g.closing) route = NVN_GPU_UPLOAD_MAIN;
        else memcpy(b->mapped + off, src, (size_t)*bytes);
        pthread_mutex_unlock(&g_mu);
    }
    pthread_mutex_unlock(&g_mirror_mu);
    return route;
}
