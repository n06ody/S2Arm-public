// 换翻译器 / 换设备不作废预热清单（12-02 定：游戏侧输入不许因版本 / 设备整份拒）的宿主回归：链生产 nvn_vk_prog_warm.c + nvn_vk_pipe_warm.c。
//   闭包 A、支持布局 L1、directABI 7 下记程序清单（四种阶段掩码各一条）与管线清单（引用这四个程序 + 一个清单外的程序），落盘；改坏其中一条的规范输入原文。
//   两种读回各在一个新进程里做（两个清单模块都是进程单例）：
//     「换闭包」闭包 B（profile 原文里的闭包与 profileHash 跟着变）；
//     「换设备」profile 的 supportLayout hash 换成 L2、directABI 换成 8（文件头设备键与 ABI 都和本机不同）。
//   每一种都要：
//     · 程序清单整份照收，规范输入坏的那条丢掉并计数（input_bad 1、rejected 1、打一行黄）；
//     · 其余每条的身份逐字节等于「按本局闭包 / 本机 profile / 本机 ABI 直接对同一输入编码 + SHA-256」（不是写入方的旧身份）；
//     · 管线清单里引用这些程序的身份同步换成本局身份；引用坏条目与清单外程序的照旧（映射不到不猜）；
//     · 程序清单没定之前，管线清单 load 返回 -1（稍后重试），不拿旧身份入表。
// 期望值不来自被测实现：身份由夹具用编码器（input_identity.c）+ runtime/src/s2a_sha256.c 直接算；文件按格式手工走一遍找到要改坏的那条。
// 负对照在 android/tools/nvk_warm_modules_test.sh：去掉重算身份 / 去掉管线身份映射 / 恢复按闭包整份拒 / 恢复按设备键整份拒，各自必须红在这里对应的断言。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "nvn_vk_prog_warm.h"
#include "nvn_vk_pipe_warm.h"
#include "nvn_plat.h"
#include "rp_shader.h"
#include "direct/compile_request.h"
#include "prog_warm_input_fixture.h"

static int checks, failures;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; fprintf(stderr, "FAIL: "); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

// ---- 平台 / 来源 / 后端替身 ----
static char g_cache[512];
static const char *g_closure = "closure-A", *g_layout = "L1";
static int32_t g_abi = 7;
static char g_profile[512], g_warn[2048];
// 真机形状：profile 原文里有闭包与随它变的 profileHash，还有编译器侧的 supportLayout hash（设备键算在里面）
static const char *profile_as(const char *closure, const char *layout, char *out, size_t n) {
    char both[128]; snprintf(both, sizeof both, "%s|%s", closure, layout);
    uint8_t h[32]; fx_sha(both, strlen(both), h);
    char hx[17]; for (int i = 0; i < 8; i++) snprintf(hx + 2 * i, 3, "%02x", h[i]);
    snprintf(out, n, "{\"schema\":\"s2a-direct-profile-v1\",\"profileHash\":\"sha256-%s\",\"translatorClosure\":\"%s\",\"supportLayout\":{\"hash\":\"sha256-%s\"},\"caps\":\"adreno\"}",
             hx, closure, layout);
    return out;
}
static const char *cur_profile(void) { return profile_as(g_closure, g_layout, g_profile, sizeof g_profile); }
const char *nvn_plat_dir(int which) { return which == NVN_PLAT_DIR_CACHE && g_cache[0] ? g_cache : NULL; }
int nvn_vk_pipe_vids_on(void) { return 0; } // 该夹具使用静态顶点布局。
const char *nvk_session_cache_dir(void) { return g_cache[0] ? g_cache : NULL; }
int nvn_plat_flag(const char *name, int dflt) { (void)name; return dflt; }
void nvn_plat_log(int level, const char *cls, const char *text) {
    (void)cls;
    if (level == NVN_PLAT_LOG_WARN && strlen(g_warn) + strlen(text) + 2 < sizeof g_warn) { strcat(g_warn, text); strcat(g_warn, "\n"); }
}
int s2a_direct_provider_compile_context(struct s2a_direct_compile_context *out) {
    memset(out, 0, sizeof *out);
    cur_profile();
    out->session = 1; out->generation = 1; out->profile_json = g_profile; out->profile_bytes = strlen(g_profile);
    out->direct_abi = (uint32_t)g_abi; out->translator_closure = g_closure;
    return 0;
}
void nvn_gpu_pipe_warm_scope(int on) { (void)on; }
uint64_t nvn_gpu_pipe_warm_hits(void) { return 0; }
uint64_t nvn_gpu_pipe_warm_created(void) { return 0; }
uint64_t nvn_gpu_pipe_warm_tag(nvn_gpu_pipe p) { (void)p; return 0; }
uint32_t nvn_gpu_pipe_build_ms(nvn_gpu_pipe p) { (void)p; return 0; }
void nvn_gpu_pipe_warm_tag_set(nvn_gpu_pipe p, uint64_t tag) { (void)p; (void)tag; }
int rp_shader_prog_identity(const struct rp_prog *p, uint8_t out[32]) { if (!p) return 0; memcpy(out, p->identity, 32); return 1; }
int rp_shader_prog_by_identity(const uint8_t identity[32], const struct rp_prog **out) { (void)identity; if (out) *out = NULL; return 0; }
int rp_shader_prog_borrow(const uint8_t identity[32], const struct rp_prog **out) { (void)identity; if (out) *out = NULL; return 0; }
void rp_shader_prog_return(const uint8_t identity[32]) { (void)identity; }
int rp_shader_prog_borrowed(void) { return 0; }
nvn_gpu_rc nvn_gpu_pipe_get(const nvn_gpu_pipe_desc *d, int mode, nvn_gpu_pipe *out, nvn_gpu_err *err) {
    (void)d; (void)mode; (void)err; *out = NULL; return (nvn_gpu_rc){NVN_GPU_OK};
}
nvn_gpu_rc nvn_gpu_cpipe_get(const nvn_gpu_stage_desc *cs, int mode, nvn_gpu_pipe *out, nvn_gpu_err *err) {
    (void)cs; (void)mode; (void)err; *out = NULL; return (nvn_gpu_rc){NVN_GPU_OK};
}

// ---- 夹具：四条程序（序号 n、阶段掩码、阶段键）----
enum { NPROG = 4 };
static const uint32_t k_n[NPROG] = {11, 12, 13, 14}, k_mask[NPROG] = {3, 1, 7, 32};
static uint8_t g_c1[0x100];
static void keys_of(int i, uint8_t keys[3][8]) { for (int s = 0; s < 3; s++) for (int b = 0; b < 8; b++) keys[s][b] = (uint8_t)(k_n[i] * 5 + s * 3 + b); }
static void ident_as(int i, const char *closure, const char *layout, int32_t abi, uint8_t out[32]) {
    uint8_t keys[3][8]; keys_of(i, keys); char prof[512];
    fx_identity(k_n[i], k_mask[i], (const uint8_t (*)[8])keys, closure, profile_as(closure, layout, prof, sizeof prof), abi, out);
}
static void ident_of(int i, const char *closure, uint8_t out[32]) { ident_as(i, closure, g_layout, g_abi, out); }
static struct nvk_prog_rec rec_of(int i) {
    struct nvk_prog_rec r; memset(&r, 0, sizeof r);
    r.stage_mask = k_mask[i];
    keys_of(i, r.keys);
    r.input = fx_input_dup(k_n[i], k_mask[i], (const uint8_t (*)[8])r.keys, g_closure, cur_profile(), g_abi, &r.input_len);
    ident_of(i, g_closure, r.identity);
    r.c1_ok = 1; r.c1[0] = g_c1; r.c1_len[0] = sizeof g_c1;
    r.uses = (uint32_t)(10 - i);
    return r;
}
static nvn_gpu_pipe_desc desc_of(int tag) {
    nvn_gpu_pipe_desc d; memset(&d, 0, sizeof d);
    d.st[0].sh = (nvn_gpu_shader)(uintptr_t)0x10; d.st[1].sh = (nvn_gpu_shader)(uintptr_t)0x20;
    d.cfmt[0] = 0x25u + (uint32_t)tag; d.samples = 1; d.prim = 5;
    return d;
}
static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t fnv(const uint8_t *b, size_t n) { uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; } return h; }

// 闭包 A 一局：记程序 + 管线，落盘；然后把文件里最后一条程序的规范输入原文改坏（magic 第 4 字节），FNV 重算。bad_old 写那条的身份。
static int phase_a(uint8_t bad_old[32]) {
    for (int i = 0; i < NPROG; i++) { struct nvk_prog_rec r = rec_of(i); nvk_prog_warm_note(&r); }
    nvk_prog_warm_save();
    for (int i = 0; i < NPROG; i++) { uint8_t id[32]; ident_of(i, g_closure, id); nvn_gpu_pipe_desc d = desc_of(i); nvk_pipe_warm_note(&d, id); }
    { uint8_t stray[32]; memset(stray, 0x77, 32); nvn_gpu_pipe_desc d = desc_of(9); nvk_pipe_warm_note(&d, stray); }   // 清单外的程序
    nvk_pipe_warm_save();
    char path[700]; snprintf(path, sizeof path, "%s/programs-v6.bin", g_cache);
    FILE *f = fopen(path, "rb"); if (!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n); if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return -1; }
    fclose(f);
    // 按格式手走：头 92；每条 112（c1 有效位在 +76、各阶段 c1 长度从 +80 起，五个 NVN 槽）+ 有效阶段 c1（补齐 4）+ 4 + 原文（补齐 4）
    size_t off = 92, last = 0; uint32_t cnt = r32(b + 12);
    for (uint32_t i = 0; i < cnt; i++) {
        last = off;
        const uint8_t *e = b + off; off += 112;
        for (int st = 0; st < 5; st++) if (e[76] & (1u << st)) off += (r32(e + 80 + 4 * st) + 3u) & ~3u;
        off += 4 + ((r32(b + off) + 3u) & ~3u);
    }
    if (off + 8 != (size_t)n || cnt != NPROG) { free(b); return -1; }
    memcpy(bad_old, b + last, 32);
    size_t in = last + 112;
    for (int st = 0; st < 5; st++) if (b[last + 76] & (1u << st)) in += (r32(b + last + 80 + 4 * st) + 3u) & ~3u;
    b[in + 4 + 3] = 'X';   // "S2AI1" → "S2AX1"：结构仍合法（长度不变），解码必失败
    uint64_t h = fnv(b, (size_t)n - 8);
    for (int k = 0; k < 8; k++) b[n - 8 + k] = (uint8_t)(h >> (8 * k));
    f = fopen(path, "wb"); if (!f) { free(b); return -1; }
    int ok = fwrite(b, 1, (size_t)n, f) == (size_t)n; fclose(f); free(b);
    return ok ? 0 : -1;
}

// 一种读回（新进程里调）：label 写进断言文字，负对照按它找红在哪
static void phase_load(const char *label, const uint8_t bad_old[32]) {
    // 程序清单先定，管线清单才收
    CHECK(nvk_pipe_warm_load() == -1, "程序清单没定时管线清单 load 返回 -1（稍后重试），不拿旧身份入表");
    int loaded = nvk_prog_warm_load();
    struct nvk_prog_warm_stats ps; nvk_prog_warm_stats(&ps);
    CHECK(loaded == NPROG - 1, "%s：载入 %d 条（坏原文那条丢掉），得 %d（黄行：%s）", label, NPROG - 1, loaded, g_warn);
    CHECK(ps.input_bad == 1 && ps.rejected == 1 && strstr(g_warn, "规范输入解不开"), "坏原文的那条计 input_bad 1、rejected 1、打黄（input_bad=%llu rejected=%llu）",
          (unsigned long long)ps.input_bad, (unsigned long long)ps.rejected);
    CHECK(ps.remapped == NPROG - 1, "%s：其余 %d 条身份都按本局改算（remapped=%llu）", label, NPROG - 1, (unsigned long long)ps.remapped);
    // 逐条：身份 = 本局（闭包 / profile / ABI）直接编码的 SHA-256（逐字节），且与写入方（闭包 A、L1、ABI 7）的旧身份不同
    uint8_t ida[NPROG][32], idb[NPROG][32]; int bad_i = -1;
    for (int i = 0; i < NPROG; i++) { ident_as(i, "closure-A", "L1", 7, ida[i]); ident_of(i, g_closure, idb[i]); if (!memcmp(ida[i], bad_old, 32)) bad_i = i; }
    CHECK(bad_i >= 0, "改坏的那条是四条之一");
    int taken = 0, match = 0, stale = 0;
    struct nvk_prog_rec got;
    while (nvk_prog_warm_take(&got)) {
        taken++;
        for (int i = 0; i < NPROG; i++) {
            if (!memcmp(got.identity, idb[i], 32) && i != bad_i && got.stage_mask == k_mask[i]) match++;
            if (!memcmp(got.identity, ida[i], 32)) stale++;
        }
    }
    CHECK(taken == NPROG - 1 && match == NPROG - 1 && !stale,
          "%s：身份 = 本局直接编码的 SHA-256：取 %d 条、逐字节对上 %d 条、仍是写入方旧身份 %d 条", label, taken, match, stale);
    for (int i = 0; i < NPROG; i++) {
        if (i == bad_i) continue;
        uint8_t m[32];
        CHECK(nvk_prog_warm_remap(ida[i], m) == 1 && !memcmp(m, idb[i], 32), "%s：映射 程序 %d 的旧身份 → 本局身份", label, i);
    }
    CHECK(!nvk_prog_warm_contains(bad_old) && !nvk_prog_warm_contains(idb[bad_i]), "坏原文那条（旧身份、新身份）都不在表里");
    // 管线清单：本机清单 5 条全收；引用换成本局身份，坏条目与清单外的引用照旧
    CHECK(nvk_pipe_warm_load() == NPROG + 1, "管线清单本机 %d 条全收", NPROG + 1);
    int refs_b = 0, refs_a = 0, refs_bad = 0, refs_stray = 0, n = 0;
    uint8_t stray[32]; memset(stray, 0x77, 32);
    struct nvk_pipe_rec pr;
    while (nvk_pipe_warm_take(&pr)) {
        n++;
        if (!memcmp(pr.prog_identity, stray, 32)) { refs_stray++; continue; }
        if (!memcmp(pr.prog_identity, bad_old, 32)) { refs_bad++; continue; }
        for (int i = 0; i < NPROG; i++) {
            if (i == bad_i) continue;
            if (!memcmp(pr.prog_identity, idb[i], 32) && r32(pr.desc + 1) == 0x25u + (uint32_t)i) refs_b++;
            if (!memcmp(pr.prog_identity, ida[i], 32)) refs_a++;
        }
    }
    CHECK(n == NPROG + 1 && refs_b == NPROG - 1 && !refs_a,
          "%s：管线引用换成本局身份：%d 条里对上 %d 条（配方也对得上号）、仍引用旧身份 %d 条", label, n, refs_b, refs_a);
    CHECK(ps.other_device == (uint64_t)(strcmp(g_layout, "L1") || g_abi != 7), "%s：文件头设备键 / ABI 与本机不同只作标注（other_device=%llu）", label, (unsigned long long)ps.other_device);
    CHECK(refs_bad == 1 && refs_stray == 1, "映射不到的照旧：坏条目 %d 条、清单外程序 %d 条", refs_bad, refs_stray);

}

int main(void) {
    char tmpl[] = "/tmp/nvk-warm-reident-XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir) { fprintf(stderr, "FAIL: temp dir\n"); return 1; }
    snprintf(g_cache, sizeof g_cache, "%s", dir);
    memset(g_c1, 0x5c, sizeof g_c1);

    // 闭包 A 那一局在子进程里跑（两个清单模块都是进程单例，管线模块没有 reset）；改坏的那条身份写进 bad.id 交回来
    char bad_path[700]; snprintf(bad_path, sizeof bad_path, "%s/bad.id", dir);
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        uint8_t bad[32];
        if (phase_a(bad)) _exit(2);
        FILE *f = fopen(bad_path, "wb");
        _exit(f && fwrite(bad, 1, 32, f) == 32 && !fclose(f) ? 0 : 3);
    }
    int st = 0; waitpid(pid, &st, 0);
    uint8_t bad_old[32] = {0};
    FILE *bf = fopen(bad_path, "rb");
    CHECK(WIFEXITED(st) && !WEXITSTATUS(st) && bf && fread(bad_old, 1, 32, bf) == 32, "closure A session wrote both manifests (status %d)", st);
    if (bf) fclose(bf);
    if (failures) { fprintf(stderr, "FAIL: 换闭包重算身份：闭包 A 那一局没跑完\n"); return 1; }

    int bad_runs = 0;
    static const struct { const char *label, *closure, *layout; int32_t abi; } k_runs[] = {
        {"换闭包", "closure-B", "L1", 7}, {"换设备", "closure-A", "L2", 8},
    };
    for (unsigned r = 0; r < sizeof k_runs / sizeof k_runs[0]; r++) {
        fflush(stdout); fflush(stderr);
        pid_t cp = fork();
        if (cp == 0) {
            g_closure = k_runs[r].closure; g_layout = k_runs[r].layout; g_abi = k_runs[r].abi; cur_profile();
            phase_load(k_runs[r].label, bad_old);
            fprintf(stderr, "%s %s：%d 项检查，%d 项失败\n", failures ? "FAIL" : "ok", k_runs[r].label, checks, failures);
            _exit(failures ? 1 : 0);
        }
        int cs = 0; waitpid(cp, &cs, 0);
        if (!WIFEXITED(cs) || WEXITSTATUS(cs)) bad_runs++;
    }
    CHECK(!bad_runs, "两种读回都过（%d 种没过）", bad_runs);

    pid_t rm = fork();
    if (rm == 0) { execlp("rm", "rm", "-rf", "--", dir, (char *)NULL); _exit(1); }
    waitpid(rm, NULL, 0);
    printf("nvn_vk_warm_reident: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
