// 计算写集合的缓冲 / 图像类型门（rp_access.h has_buf / has_img）：只编头文件，不需要后端 / GPU。
// 写集合里没有这一类写时，另一类读必须直接判不中（调用方因此不用向后端要跨度）；零假阴性：写过的同一类读一定命中。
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
    return rp_access_read_buf(w, &s);
}
static int read_img(const struct rp_compute_access *w, uint64_t storage, uint32_t level, uint32_t layer) {
    nvn_gpu_access_span s = img_span(storage, level, layer);
    return rp_access_read_img(w, &s);
}

static void t_buf_only(void) {
    struct rp_compute_access w = {0};
    nvn_gpu_access_span s = buf_span(0x1000, 0, 0x100);
    CHECK(rp_access_reserve(&w, 1));
    rp_access_write(&w, &s);
    CHECK(w.has_buf == 1 && w.has_img == 0);
    CHECK(read_buf(&w, 0x1000, 0x10, 0x10));       // 同类：相交
    CHECK(!read_buf(&w, 0x1000, 0x100, 0x10));     // 同类：不相交
    CHECK(!read_img(&w, 0x1000, 0, 0));            // 只有缓冲写：图像读直接排除
    rp_access_clear(&w);
    CHECK(w.n == 0 && w.has_buf == 0 && w.has_img == 0);
    rp_access_reset(&w);
    CHECK(w.has_buf == 0 && w.has_img == 0 && w.span == NULL);
}

static void t_img_only(void) {
    struct rp_compute_access w = {0};
    nvn_gpu_access_span s = img_span(0x2000, 2, 1);
    CHECK(rp_access_reserve(&w, 1));
    rp_access_write(&w, &s);
    CHECK(w.has_img == 1 && w.has_buf == 0);
    CHECK(read_img(&w, 0x2000, 2, 1));             // 同类、同层：相交
    CHECK(!read_img(&w, 0x2000, 3, 1));            // 同类、异层
    CHECK(!read_buf(&w, 0x2000, 0, 0x10));         // 只有图像写：缓冲读直接排除
    rp_access_reset(&w);
    CHECK(w.has_buf == 0 && w.has_img == 0);
}

static void t_mixed(void) {
    struct rp_compute_access w = {0};
    nvn_gpu_access_span a = buf_span(0x3000, 0, 0x40), b = img_span(0x4000, 0, 0);
    CHECK(rp_access_reserve(&w, 2));
    rp_access_write(&w, &a);
    rp_access_write(&w, &b);
    CHECK(w.has_buf == 1 && w.has_img == 1);
    CHECK(read_buf(&w, 0x3000, 0x20, 0x10));
    CHECK(read_img(&w, 0x4000, 0, 0));
    CHECK(!read_img(&w, 0x3000, 0, 0));            // 缓冲写不参与图像读
    CHECK(!read_buf(&w, 0x4000, 0, 0x10));         // 图像写不参与缓冲读
    rp_access_reset(&w);
}

// 零假阴性：每一种写，写完立刻用同一类型的读查同一段，必须命中（合并 / 去重路径也要置位）。
static void t_no_false_negative(void) {
    struct rp_compute_access w = {0};
    CHECK(rp_access_reserve(&w, 64));
    for (int i = 0; i < 16; i++) {
        nvn_gpu_access_span b = buf_span(0x5000 + (uint64_t)i * 0x1000, 0, 0x80);
        rp_access_write(&w, &b);
        CHECK(read_buf(&w, 0x5000 + (uint64_t)i * 0x1000, 0x40, 0x20));
        nvn_gpu_access_span m = img_span(0x6000 + (uint64_t)i * 0x1000, 0, 0);
        rp_access_write(&w, &m);
        CHECK(read_img(&w, 0x6000 + (uint64_t)i * 0x1000, 0, 0));
        // 同一段再写一次（走合并 / 去重早退）：类型标记不能只在新追加那一支上置
        nvn_gpu_access_span b2 = buf_span(0x5000 + (uint64_t)i * 0x1000, 0x10, 0x40);
        rp_access_write(&w, &b2);
        CHECK(read_buf(&w, 0x5000 + (uint64_t)i * 0x1000, 0x20, 0x10));
    }
    CHECK(w.has_buf == 1 && w.has_img == 1);
    rp_access_reset(&w);
}

int main(void) {
    t_buf_only();
    t_img_only();
    t_mixed();
    t_no_false_negative();
    printf("rp access type gate: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail != 0;
}
