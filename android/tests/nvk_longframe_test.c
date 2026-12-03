// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include "nvn_dirty.h"
#include "nvn_longframe.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static unsigned begins, ends, counters, checks;
static unsigned fault_counter;
static const char *last_section;
static volatile sig_atomic_t in_fault, faults;
static int (*fault_hook)(void *, int, void *);
static void (*prepare_hook)(void *, size_t);

static int ATrace_isEnabled(void) {
    if (in_fault) _exit(90);
    errno = EDOM;
    return 1;
}
static void ATrace_beginSection(const char *name) { last_section = name; begins++; }
static void ATrace_endSection(void) { ends++; }
static void ATrace_setCounter(const char *name, int64_t value) {
    counters++;
    if (!strcmp(name, "S2A.NVN.mp.fault.count")) fault_counter = (unsigned)value;
}
#include "../native/gfx_plat/nvk_longframe.inc"

uint32_t g_nvn_diag;

void dm_fault_hook_register(int (*fn)(void *, int, void *)) { fault_hook = fn; }
void dm_guest_write_prep_register(void (*fn)(void *, size_t)) { prepare_hook = fn; }
void dm_log(const char *fmt, ...) { (void)fmt; }

static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)sig;
    in_fault = 1;
    if (!fault_hook || !fault_hook(info->si_addr, 1, context)) _exit(91);
    faults++;
    in_fault = 0;
}
#define CHECK(c) do { \
    checks++; \
    if (!(c)) { fprintf(stderr, "longframe: expected %s at line %d\n", #c, __LINE__); exit(1); } \
} while (0)

static void write_paths(volatile unsigned char *page, size_t len) {
    nvn_dirty_protect((const void *)page, len);
    *page = 0x7a;
    nvn_dirty_protect((const void *)page, len);
    CHECK(prepare_hook);
    prepare_hook((void *)page, len);
    *page = 0x35;
    CHECK(*page == 0x35);
}

static void first_use(void) {
    const struct {
        struct s2a_fu_verdict verdict;
        enum nvn_lf_event event;
        const char *section;
    } expected[] = {
        {s2a_fu_wait_decide(0, 1, 0, 1, 40, 100, 30, 300),
         NVN_LF_FU_LATE, "S2A.NVN.fu_wait.late"},
        {s2a_fu_wait_decide(0, 0, 1, 0, 40, 100, 30, 300),
         NVN_LF_FU_STUCK, "S2A.NVN.fu_wait.stuck"},
        {s2a_fu_wait_decide(0, 0, 0, 1, 40, 100, 10, 300),
         NVN_LF_FU_BUDGET, "S2A.NVN.fu_wait.budget"}
    };
    for (unsigned i = 0; i < sizeof expected / sizeof *expected; ++i) {
        enum nvn_lf_event event = nvn_longframe_wait_event(expected[i].verdict.timeout);
        CHECK(event == expected[i].event);
        errno = EAGAIN;
        int traced = nvn_longframe_begin(event, expected[i].verdict.action == S2A_FU_SKIP);
        CHECK(errno == EAGAIN && !strcmp(last_section, expected[i].section));
        nvn_longframe_end(traced);
        nvn_longframe_note(event, traced ? 123 : 0, !traced);
    }
}

int main(int argc, char **argv) {
    const int negative = argc == 2 && !strcmp(argv[1], "--mask-off");
    struct sigaction sa = {0};
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    CHECK(!sigaction(SIGBUS, &sa, NULL));
    CHECK(!sigaction(SIGSEGV, &sa, NULL));
    const size_t len = (size_t)getpagesize();
    volatile unsigned char *page = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(page != MAP_FAILED);
    nvn_dirty_add_range((const void *)page, len);

    char line[1024], small[64];
    g_nvn_diag = NVN_DIAG_GPUTIME;
    nvn_longframe_open();
    CHECK(!nvn_longframe_on());
    write_paths(page, len);
    CHECK(!nvn_vk_diag_longframe_json(line, sizeof line) && !begins && !counters && faults == 1);
    nvn_longframe_close();

    g_nvn_diag = negative ? NVN_DIAG_GPUTIME : NVN_DIAG_LONGFRAME;
    nvn_longframe_open();
    write_paths(page, len);
    CHECK(faults == 2);
    CHECK(nvn_vk_diag_longframe_json(line, sizeof line) > 0);
    CHECK(strstr(line, "\"mp_fault\":{\"n\":1,") && fault_counter == 1);
    CHECK(strstr(line, "\"mp_proactive\":{\"n\":1,") && strstr(line, "\"mp_rearm\":{\"n\":2,"));
    CHECK(begins == 3 && ends == 3);   // 缺页不在信号上下文调用任何 ATrace
    CHECK(!nvn_vk_diag_longframe_json(line, sizeof line));

    first_use();
    uint8_t key[16] = {1}, different[16] = {2};
    uint8_t a[32] = {3}, b[32] = {4};
    CHECK(nvn_longframe_identity(3, key, a) == NVN_LF_CACHE_MISS);
    CHECK(nvn_longframe_identity(3, key, b) == NVN_LF_IDENTITY_DRIFT);
    CHECK(nvn_longframe_identity(3, key, b) == NVN_LF_CACHE_MISS);
    CHECK(nvn_longframe_identity(3, different, b) == NVN_LF_CACHE_MISS);
    CHECK(nvn_longframe_identity(32, key, b) == NVN_LF_CACHE_MISS);
    nvn_longframe_note(NVN_LF_CACHE_MISS, 23, 0);
    nvn_longframe_note(NVN_LF_IDENTITY_DRIFT, 47, 1);
    const unsigned before = counters;
    CHECK(!nvn_vk_diag_longframe_json(small, sizeof small) && counters == before);
    const size_t bytes = nvn_vk_diag_longframe_json(line, sizeof line);
    CHECK(bytes && bytes == strlen(line) && counters == before + NVN_LF_NUM);
    CHECK(strstr(line, "\"fu_late\":{\"n\":1,\"ns\":0,\"failed\":1}"));
    CHECK(strstr(line, "\"fu_stuck\":{\"n\":1,\"ns\":0,\"failed\":1}"));
    CHECK(strstr(line, "\"fu_budget\":{\"n\":1,\"ns\":123,\"failed\":0}"));
    CHECK(strstr(line, "\"cache_miss\":{\"n\":1,\"ns\":23,\"failed\":0}"));
    CHECK(strstr(line, "\"identity_drift\":{\"n\":1,\"ns\":47,\"failed\":1}"));
    CHECK(!nvn_vk_diag_longframe_json(line, sizeof line) && begins == ends);
    nvn_longframe_close();
    nvn_longframe_open();
    CHECK(nvn_longframe_identity(3, key, b) == NVN_LF_CACHE_MISS);
    CHECK(!nvn_vk_diag_longframe_json(line, sizeof line) && nvn_longframe_on());
    nvn_longframe_close();

    nvn_dirty_remove_range((const void *)page);
    CHECK(!munmap((void *)page, len));
    printf("RESULT: PASS（长帧诊断 %u 项，真实缺页 2 次，关闭态无读数，信号安全，窗口与换局清理）\n", checks);
    return 0;
}
