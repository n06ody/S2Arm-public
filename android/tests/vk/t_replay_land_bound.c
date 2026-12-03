// SPDX-License-Identifier: Apache-2.0
// 实际 SPIR-V、直连派发、GPU fence 后的客体回写。测试钩子只计量真实 memcpy。
#define S2A_REPLAY_TEST_GUEST_BYTES (2 * 1024 * 1024)
#define main barrier_fixture_main
#define nvn_plat_flag barrier_fixture_flag
#include "t_replay_dispatch_barrier.c"
#undef nvn_plat_flag
#undef main
#include "rp_land_bound_diag.h"

static int force_off, diag_on;
static unsigned diag_events;
static struct rp_land_bound_event diag_capture;
static size_t copied_bytes;
int nvn_plat_flag(const char* name, int fallback) {
  if (force_off && !strcmp(name, "nvk_land_bound"))
    return 0;
  if (!strcmp(name, "nvk_land_bound_diag"))
    return diag_on;
  return barrier_fixture_flag(name, fallback);
}
int rp_post_gpu_write_prefix(uint64_t addr, uint64_t len, uint64_t copy_len) {
  REQUIRE(nw < 4);
  wid[nw] = rp_buf_gpu_write_note_prefix(addr, len, copy_len, &wkey[nw], NULL);
  REQUIRE(wid[nw]);
  ++nw;
  return 1;
}
int rp_land_bound_diag_active(void) { return diag_on; }
int rp_post_gpu_write_diag(uint64_t addr, const struct rp_land_bound_event *event) {
  diag_events++;
  diag_capture = *event;
  return rp_post_gpu_write_prefix(addr, event->binding_bytes, event->copy_bytes);
}

void rp_test_pool_gone(void) {
}
void rp_test_land_copy(void* dst, const void* src, size_t bytes) {
  copied_bytes += bytes;
  memcpy(dst, src, bytes);
}

static void run_arm(const char* shaders, const char* arm) {
  nw = 0;
  copied_bytes = 0;
  diag_events = 0;
  diag_capture = (struct rp_land_bound_event){0};
  const int diag_case = !strncmp(arm, "diag-", 5);
  const int diag_large = diag_case && strcmp(arm, "diag-small");
  diag_on = diag_case && strcmp(arm, "diag-off");
  force_off = !strcmp(arm, "off");
  const int dynamic = !strcmp(arm, "dynamic"), atomic_write = !strcmp(arm, "atomic") || !strcmp(arm, "diag-atomic");
  const int over_bound = !strcmp(arm, "over-bound");
  const int wrapped = !strcmp(arm, "wrapped") || (diag_case && !atomic_write);
  const int translated = wrapped || over_bound || !strcmp(arm, "translated");
  const int indirect = !strcmp(arm, "indirect");
  struct s2a_vk_device dev;
  char why[256];
  REQUIRE(!s2a_vk_device_create(&dev, why, sizeof why));
  nvn_gpu_open_desc od = {0};
  od.host_device = &dev;
  GPU(nvn_gpu_open(&od, &err));
  prog.is_compute = 1;
  prog.nent[0] = 1;
  nvn_gpu_layout_ent* entry = &prog.ent[0][0];
  entry->cls = NVN_GPU_RES_SSBO;
  entry->src_kind = NVN_RB_SBUFP;
  entry->src_reg2 = UINT16_MAX;
  entry->access = NVN_GPU_ACC_RW;
  entry->count = 1;
  entry->stages = 1u << NVN_GPU_SH_CS;
  nvn_gpu_layout layout = {0};
  layout.ent = entry;
  if (translated) {
    prog.ent[0][1] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_UBO, .src_kind = NVN_RB_DRV0,
        .access = NVN_GPU_ACC_R, .count = 1, .binding = 1, .stages = 1u << NVN_GPU_SH_CS};
    prog.nent[0]++;
  }
  layout.nent = prog.nent[0];
  prog.sh[0] = shader(shaders, wrapped ? "wrapped" : atomic_write ? "atomic" :
                         dynamic ? "dynamic" : translated ? "translated" : "linear", &layout);

  uint32_t expected[sizeof guest / sizeof(uint32_t)];
  for (unsigned i = 0; i < sizeof expected / sizeof *expected; ++i)
    expected[i] = 0xa5a50000u + i;
  for (unsigned i = 0; i < 32; ++i)
    expected[900 + i] = 700 + i;
  const uint32_t groups[3] = {2, 1, 1};
  memcpy(expected + 960, groups, sizeof groups);
  memcpy(guest, expected, sizeof guest);
  for (unsigned i = 0; i < 32; ++i) {
    if (dynamic || atomic_write)
      expected[640 + i] = i + 1;
    unsigned word = dynamic ? 700 + i : 20 * i + 15;
    expected[word] = (atomic_write ? expected[word] : 0u) + i + 1;
  }
  // 首个会话从进程静态初值开始；rp_draw_reset 是退出会话时的清理。
  rp_state_reset();
  nvn_unimpl_reset();
  rp_S.ssbo[5][0].addr = (uintptr_t)guest;
  // 间接参数在同池另一区间，客体绑定不包含它。
  // The translated shader writes through byte 2543 at the aligned address.
  // Its static worst case is 2604 bytes. A 2560-byte binding is legal but
  // cannot be shortened using that proof.
  const uint32_t bound_bytes = diag_large ? sizeof guest : over_bound ? 2560 : 3840;
  rp_S.ssbo[5][0].size = bound_bytes;
  GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
  p_dispatch dp = {.x = 2, .y = 1, .z = 1};
  if (indirect)
    dp.ind = (uintptr_t)(guest + 3840);
  rp_dispatch(active, &dp, NULL);
  REQUIRE(nw == 1 && nvn_unimpl_kinds() == 0);
  GPU(nvn_gpu_cmd_commit(active, 1, done, NULL, &err));
  GPU(nvn_gpu_fence_wait(1, 5000000000ull, &err));
  uint64_t landed = 0;
  if (diag_on && diag_large)
    landed = rp_buf_gpu_write_land_diag(wkey[0], wid[0], 1, NULL);
  else
    rp_buf_gpu_write_land(wkey[0], wid[0], 1);
  REQUIRE(!memcmp(guest, expected, sizeof guest));
  size_t want = bound_bytes;
  if (!strcmp(arm, "linear") || !strcmp(arm, "default")) want = 2544;
  if (translated && !over_bound) want = 2604;  // 63 B worst-case descriptor bias, truncated to words
  printf("land-bound %s copied=%zu expected=%zu all_guest_bytes_match=1\n", arm, copied_bytes,
         want);
  if (diag_case) {
    REQUIRE(diag_events == (unsigned)(diag_on && diag_large));
    if (diag_events) {
      const uint8_t zero_digest[32] = {0};
      REQUIRE(memcmp(diag_capture.info.digest, zero_digest, sizeof zero_digest));
      REQUIRE(diag_capture.groups[0] == 2 && diag_capture.groups[1] == 1 && diag_capture.groups[2] == 1);
      REQUIRE(diag_capture.slot == 0 && diag_capture.set == 0 && diag_capture.binding == 0);
      REQUIRE(diag_capture.binding_bytes == sizeof guest && landed == want);
      REQUIRE(!strcmp(diag_capture.info.reason, atomic_write ? "store-pointer-use" : "prefix"));
      REQUIRE(diag_capture.info.opcode == (atomic_write ? 234u : 0u));
    } else if (!diag_on) {
      struct rp_land_bound_info info = {0};
      const uint8_t zero_digest[32] = {0};
      nvn_gpu_shader_land_bound_info(prog.sh[0], 0, &info);
      REQUIRE(!memcmp(info.digest, zero_digest, sizeof zero_digest));
    }
    printf("land-bound-diag Vulkan %s events=%u landed=%llu reason=%s opcode=%u\n",
           arm, diag_events, (unsigned long long)landed,
           diag_events ? diag_capture.info.reason : "none", diag_capture.info.opcode);
  }
  rp_draw_reset();
  rp_buf_reset();
  nvn_gpu_shader_release(prog.sh[0]);
  GPU(nvn_gpu_close(5000000000ull, &err));
  REQUIRE(!s2a_vk_device_destroy(&dev, 1));
  REQUIRE(copied_bytes == want);
}

int main(int argc, char** argv) {
  REQUIRE(argc == 3);
  if (!strcmp(argv[2], "reopen")) {
    run_arm(argv[1], "off");
    run_arm(argv[1], "default");
  } else {
    run_arm(argv[1], argv[2]);
  }
  return 0;
}
