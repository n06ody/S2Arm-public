// 计算写集合（rp_access.h）的宿主单测：只测头文件里的纯逻辑，不需要后端 / GPU。
// 重点钉住存储位图（stor_mask）：写过的存储读之前一定能通过位图（零假阴性），
// 且位图散列不能直接取低 6 位（对齐句柄低位常年为 0，会全撞一个槽）。
#include "rp_access.h"
#include <stdio.h>

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("【红】 %s:%d  %s\n", __FILE__, __LINE__, #c); fflush(stdout); } } while (0)

static nvn_gpu_access_span buf_span(uint64_t storage, uint64_t off, uint64_t bytes) {
    nvn_gpu_access_span s = {.storage = storage, .off = off, .bytes = bytes};
    return s;
}
static nvn_gpu_access_span img_span(uint64_t storage, uint32_t level, uint32_t layer) {
    nvn_gpu_access_span s = {.storage = storage, .level = level, .levels = 1, .layer = layer, .layers = 1, .aspects = 1};
    return s;
}
static int read_buf(const struct rp_compute_access *w, uint64_t storage, uint64_t off, uint64_t bytes) {
    nvn_gpu_access_span s = buf_span(storage, off, bytes);
    return rp_access_read(w, &s);
}
static int read_img(const struct rp_compute_access *w, uint64_t storage, uint32_t level, uint32_t layer) {
    nvn_gpu_access_span s = img_span(storage, level, layer);
    return rp_access_read(w, &s);
}

static void t_write_then_read(void) {
    struct rp_compute_access w = {0};
    nvn_gpu_access_span a = buf_span(0x1000, 0, 0x100);
    CHECK(rp_access_reserve(&w, 1));
    rp_access_write(&w, &a);
    CHECK(w.n == 1);
    CHECK(w.stor_mask == rp_access_slot(a.storage));
    CHECK(read_buf(&w, 0x1000, 0x10, 0x10));        // 同存储、相交
    CHECK(!read_buf(&w, 0x1000, 0x100, 0x10));      // 同存储、不相交
    CHECK(!read_buf(&w, 0x2000, 0, 0x10));          // 没写过的存储
    CHECK(!read_img(&w, 0x1000, 0, 0));             // 缓冲写不算图像写
    rp_access_reset(&w);
    CHECK(w.n == 0 && w.stor_mask == 0 && w.span == NULL);
}

static void t_clear_keeps_capacity(void) {
    struct rp_compute_access w = {0};
    nvn_gpu_access_span a = buf_span(0x3000, 0, 0x40);
    CHECK(rp_access_reserve(&w, 1));
    rp_access_write(&w, &a);
    size_t cap = w.cap;
    rp_access_clear(&w);
    CHECK(w.n == 0 && w.stor_mask == 0 && w.cap == cap);             // 发布后只清条数与位图
    CHECK(!read_buf(&w, 0x3000, 0, 0x40));                           // 清掉之后旧写不再可见
    rp_access_reset(&w);
}

// 零假阴性：64 个高位不同、低 6 位全为 0 的对齐句柄逐个写，再逐个读，必须全命中。
// 同时按 6 位位图算散布：直接取低 6 位只会占 1 个槽（64 个低 6 位都是 0），必须明显多于 1。
static void t_no_false_negative(void) {
    enum { N = 64 };
    struct rp_compute_access w = {0};
    uint64_t storage[N];
    CHECK(rp_access_reserve(&w, N));
    for (int i = 0; i < N; i++) {
        storage[i] = 0x1000 + (uint64_t)i * 0x40;
        nvn_gpu_access_span s = buf_span(storage[i], 0, 0x40);
        rp_access_write(&w, &s);
    }
    CHECK(w.n == N);
    for (int i = 0; i < N; i++) CHECK(read_buf(&w, storage[i], 0, 0x40));
    int slots = 0;
    for (int b = 0; b < 64; b++) slots += (int)((w.stor_mask >> b) & 1);
    CHECK(slots >= 16);   // 乘法散列：64 个键至少铺开 16 个槽
    rp_access_reset(&w);
}

// 位图只按存储号记：同存储的另一种跨度、不同 aspects 也要先通过位图，再由逐段比较否决（只可能假阳性）。
static void t_no_false_negative_image(void) {
    struct rp_compute_access w = {0};
    nvn_gpu_access_span a = img_span(0x4000, 2, 1);
    CHECK(rp_access_reserve(&w, 1));
    rp_access_write(&w, &a);
    CHECK(read_img(&w, 0x4000, 2, 1));
    CHECK(!read_img(&w, 0x4000, 3, 1));             // 同存储不同 mip：位图放行、逐段否决
    CHECK(!read_buf(&w, 0x4000, 0, 0x10));          // 同存储但 buffer 口径
    rp_access_reset(&w);
}

int main(void) {
    t_write_then_read();
    t_clear_keeps_capacity();
    t_no_false_negative();
    t_no_false_negative_image();
    printf("rp access bloom: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail != 0;
}
