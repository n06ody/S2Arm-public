// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include "nvn_backend.h"
#include "nvn_plat_vk.h"
#include "nvn_vk_program_result.h"
#include "vk_device.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned mode;
int nvn_vk_shader_binst_access(nvn_gpu_shader);
const char *const *nvn_plat_vk_instance_exts(uint32_t *n) { *n = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *w, VkSurfaceKHR *s) {
    *s = VK_NULL_HANDLE; return VK_ERROR_EXTENSION_NOT_PRESENT;
}
const char *nvn_plat_dir(int which) { return NULL; }
int nvn_plat_window_size(void *w, uint32_t *x, uint32_t *y) { return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *name, int fallback) {
    if (!strcmp(name, "nvk_binst_spirv_unread")) return mode == 1;
    if (!strcmp(name, "nvk_binst_unread_diag")) return mode == 2;
    return fallback;
}
void nvn_plat_log(int level, const char *cls, const char *line) { fprintf(stderr, "[%s] %s\n", cls, line); }

static int check(const char *dir, const char *name, unsigned binding, int expected) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s.spv", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint32_t words[2048];
    size_t n = fread(words, 4, 2048, f);
    int complete = feof(f) && !ferror(f);
    fclose(f);
    if (!n || !complete) return 0;
    nvn_gpu_layout_ent ent = {.set = 2, .binding = binding, .cls = NVN_GPU_RES_UBO, .access = NVN_GPU_ACC_R,
                              .src_kind = NVN_RB_DRV0, .count = 1, .stages = 1u << NVN_GPU_SH_VS};
    nvn_gpu_layout layout = {.ent = &ent, .nent = 1};
    nvn_gpu_shader_src src = {.stage = NVN_GPU_SH_VS, .kind = NVN_GPU_BLOB_SPIRV, .blob = words,
                              .bytes = n * 4, .entry = "main", .layout = &layout};
    for (mode = 0; mode <= 2; ++mode) for (unsigned lib = 0; lib < 2; ++lib) {
        nvn_gpu_shader shader = NULL;
        nvn_gpu_err err = {0};
        src.precompiled = lib;
        if (!nvn_gpu_ok(nvn_gpu_shader_load(&src, &shader, &err))) {
            fprintf(stderr, "%s shader_load: %s\n", name, err.why); return 0;
        }
        int result = nvn_vk_shader_binst_access(shader);
        nvn_gpu_shader_release(shader);
        if (result != (mode ? expected : NVK_BINST_UNKNOWN)) {
            fprintf(stderr, "%s mode=%u lib=%u got=%d expected=%d\n", name, mode, lib, result, mode ? expected : NVK_BINST_UNKNOWN);
            return 0;
        }
    }
    return 1;
}
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    struct s2a_vk_device device;
    char why[256] = {0};
    if (s2a_vk_device_create(&device, why, sizeof why)) { fprintf(stderr, "%s\n", why); return 1; }
    nvn_gpu_err err = {0};
    nvn_gpu_open_desc open = {.host_device = &device, .app_label = "binst-spirv"};
    if (!nvn_gpu_ok(nvn_gpu_open(&open, &err))) { fprintf(stderr, "%s\n", err.why); return 1; }
    int ok = check(argv[1], "scalar-hit", 7, NVK_BINST_READ) &&
             check(argv[1], "adjacent-lane", 7, NVK_BINST_UNREAD) &&
             check(argv[1], "runtime-index", 7, NVK_BINST_UNKNOWN) &&
             check(argv[1], "pointer-copy", 7, NVK_BINST_UNKNOWN);
    if (!nvn_gpu_ok(nvn_gpu_close(5000000000ull, &err)) || s2a_vk_device_destroy(&device, 1)) ok = 0;
    printf("RESULT: %s binst final Vulkan module (lib/live, default-off/proof/diagnostic)\n", ok ? "PASS" : "FAIL");
    return !ok;
}
