// SPDX-License-Identifier: Apache-2.0
// 实际 SPIR-V、直连派发、GPU fence 后的客体回写。测试钩子只计量真实 memcpy。
#define main barrier_fixture_main
#define nvn_plat_flag barrier_fixture_flag
#define S2A_REPLAY_GUEST_BYTES (512 * 1024)
#include "t_replay_dispatch_barrier.c"
#undef nvn_plat_flag
#undef main

static int force_off, force_bitmap_off, force_staged, full_fallback, static_bound;
static int fail_invalidate, invalidate_calls, failed_callbacks;
static size_t copied_bytes, copied_runs, invalidated_bytes, invalidated_runs;
static nvn_gpu_readback_span dirty_span;
void nvn_gpu_vk_test_dirty_max_pages(uint32_t);
void nvn_gpu_vk_test_dirty_ref_fault(int);
int nvn_gpu_vk_test_dirty_ref_faults(void);
#ifdef S2A_LAND_READBACK_TEST
void nvn_gpu_vk_test_land_gate(VkResult (*gate)(uint64_t));
void nvn_gpu_vk_test_land_invalidate(int on);
int nvn_gpu_vk_test_land_fill(nvn_gpu_cmd c, int value);
int nvn_gpu_vk_test_land_sparse(nvn_gpu_cmd c);
uint32_t nvn_gpu_vk_test_land_busy(int bitmap);
static VkResult test_stage(uint64_t signal) {
  if (fail_invalidate && signal == 1) {
    invalidate_calls++;
    return VK_ERROR_MEMORY_MAP_FAILED;
  }
  return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL __real_vkInvalidateMappedMemoryRanges(VkDevice, uint32_t, const VkMappedMemoryRange *);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkInvalidateMappedMemoryRanges(VkDevice device, uint32_t n,
                                                                    const VkMappedMemoryRange *ranges) {
  for (uint32_t i = 0; i < n; i++)
    invalidated_bytes += ranges[i].size;
  invalidated_runs += n;
  return __real_vkInvalidateMappedMemoryRanges(device, n, ranges);
}
#endif
int nvn_plat_flag(const char* name, int fallback) {
  if (force_off && !strcmp(name, "nvk_land_bound"))
    return 0;
  if (force_bitmap_off && !strcmp(name, "nvk_land_bitmap"))
    return 0;
  if (!strcmp(name, "nvk_land_readback"))
    return force_staged;
  return barrier_fixture_flag(name, fallback);
}
int rp_post_gpu_write_ssbo(uint64_t addr, uint64_t len, uint64_t copy_len, nvn_gpu_buf mirror, uint64_t mirror_off) {
  REQUIRE(nw < 4);
  int merged = 0;
  uint64_t key = 0;
  uint64_t id = rp_buf_gpu_write_note_ssbo(addr, len, copy_len, &key, &merged, mirror, mirror_off);
  REQUIRE(id);
  if (merged) return 1;
  wid[nw] = id;
  wkey[nw] = key;
  ++nw;
  return 1;
}
int rp_post_gpu_write_prefix(uint64_t addr, uint64_t len, uint64_t copy_len) {
  REQUIRE(nw < 4);
  wid[nw] = rp_buf_gpu_write_note_prefix(addr, len, copy_len, &wkey[nw], NULL);
  REQUIRE(wid[nw]);
  ++nw;
  return 1;
}
void rp_test_pool_gone(void) {
}
void rp_test_land_copy(void* dst, const void* src, size_t bytes) {
  copied_bytes += bytes;
  copied_runs++;
  memcpy(dst, src, bytes);
}
static void dirty_done(void *user, const nvn_gpu_done *d) {
  (void)user;
  if (fail_invalidate) {
    REQUIRE(d->status == NVN_GPU_DONE_FAILED && !d->readback && !d->nreadback_masks);
    REQUIRE(nvn_gpu_fence_done() < d->signal && nvn_gpu_fence_failed() == d->signal);
    REQUIRE(nvn_gpu_vk_test_land_busy(0) == 1 && nvn_gpu_vk_test_land_busy(1) == 1);
    rp_buf_gpu_write_land(wkey[0], wid[0], 0);
    failed_callbacks++;
    return;
  }
  REQUIRE(d->status == NVN_GPU_DONE_OK);
  const uint8_t *staged = NULL;
  if (force_staged) {
    REQUIRE(d->readback && dirty_span.readback_offset < d->readback_bytes);
    staged = d->readback + dirty_span.readback_offset;
    if (!full_fallback) {
      REQUIRE(d->nreadback_masks == 1 && d->readback_masks[0].bits);
      // 第零页只读。检查实际暂存内容，防止完整 GPU 拷贝后只缩 CPU 搬运。
      REQUIRE((static_bound || staged[0] == 0x53) && staged[4 * 4096] == 0x53);
    }
  }
  const nvn_gpu_readback_mask *mask = d->nreadback_masks ? &d->readback_masks[0] : NULL;
  rp_buf_gpu_write_land_masked(wkey[0], wid[0], 1, staged, mask);
}

static void run_arm(const char* shaders, const char* arm) {
  nw = 0;
  copied_bytes = copied_runs = invalidated_bytes = invalidated_runs = 0;
  invalidate_calls = failed_callbacks = 0;
  force_off = !strcmp(arm, "off");
  force_bitmap_off = !strcmp(arm, "dirty-off");
  force_staged = strstr(arm, "-stage") != NULL;
  const int dynamic = !strcmp(arm, "dynamic"), atomic_write = !strcmp(arm, "atomic");
  const int over_bound = !strcmp(arm, "over-bound");
  const int translated = over_bound || !strcmp(arm, "translated");
  const int indirect = !strcmp(arm, "indirect");
  const int dirty = !strncmp(arm, "dirty", 5);
  const int clean = !strncmp(arm, "dirty-zero", 10);
  const int cap = !strncmp(arm, "dirty-cap", 9);
  const int ref_oom = !strcmp(arm, "dirty-arena-oom");
  fail_invalidate = !strcmp(arm, "dirty-invalidate-fail-stage");
  const int uncovered = !strncmp(arm, "dirty-uncovered", 15);
  const int split = !strncmp(arm, "dirty-split", 11);
  const int multi = !strncmp(arm, "dirty-multi", 11);
  const int tail = !strncmp(arm, "dirty-tail", 10);
  static_bound = !strncmp(arm, "dirty-static", 12);
  const int cas = !strncmp(arm, "dirty-atomic", 12);
  full_fallback = force_bitmap_off || cap || uncovered || ref_oom;
  nvn_gpu_vk_test_dirty_ref_fault(ref_oom);
  nvn_gpu_vk_test_dirty_max_pages(cap ? 64 : 0);
  struct s2a_vk_device dev;
  char why[256];
  REQUIRE(!s2a_vk_device_create(&dev, why, sizeof why));
  nvn_gpu_open_desc od = {0};
  od.host_device = &dev;
  GPU(nvn_gpu_open(&od, &err));
#ifdef S2A_LAND_READBACK_TEST
  nvn_gpu_vk_test_land_gate(force_staged ? test_stage : NULL);
  nvn_gpu_vk_test_land_invalidate(force_staged);
#endif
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
  if (multi) {
    prog.ent[0][1] = *entry;
    prog.ent[0][1].binding = 1;
    prog.ent[0][1].src_reg = 1;
    prog.nent[0]++;
  }
  if (translated) {
    prog.ent[0][1] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_UBO, .src_kind = NVN_RB_DRV0,
        .access = NVN_GPU_ACC_R, .count = 1, .binding = 1, .stages = 1u << NVN_GPU_SH_CS};
    prog.nent[0]++;
  }
  layout.nent = prog.nent[0];
  const char *shader_name = multi ? "dirty-multi" : cas ? "dirty-atomic" : uncovered ? "dirty-uncovered" :
                            static_bound ? "dirty-static" : "dirty";
  prog.sh[0] = shader(shaders, dirty ? shader_name : translated ? "translated" : dynamic || atomic_write ? arm : "linear", &layout);

  uint32_t expected[sizeof guest / sizeof(uint32_t)];
  for (unsigned i = 0; i < sizeof expected / sizeof *expected; ++i)
    expected[i] = 0xa5a50000u + i;
  for (unsigned i = 0; i < 32; ++i)
    expected[900 + i] = 700 + i;
  const uint32_t groups[3] = {2, 1, 1};
  memcpy(expected + 960, groups, sizeof groups);
  const uint32_t bound_bytes = dirty ? 384 * 1024 - (tail ? 8 : 0) : over_bound ? 2560 : 3840;
  const uint32_t effective_bytes = static_bound ? (31 * 2560 + 2) * 4 : bound_bytes;
  const uint32_t dirty_indices[] = {1027, 2051, tail ? bound_bytes / 4 - 1 : 73733};
  const uint32_t split_indices[] = {3075, 8197, 77829};
  const uint32_t extra_base = 64 * 1024 / 4;
  const uint32_t extra_indices[] = {1280, 10300};
  if (dirty) {
    expected[0] = clean ? 0 : 3;
    memcpy(expected + 1, dirty_indices, sizeof dirty_indices);
    if (split) memcpy(expected + 5, split_indices, sizeof split_indices);
    if (multi) memcpy(expected + extra_base, extra_indices, sizeof extra_indices);
    if (uncovered) {
      expected[0] = 1;
      expected[4] = 73732 / 4;
    }
  }
  memcpy(guest, expected, sizeof guest);
  if (dirty && !clean && !uncovered && !static_bound && !fail_invalidate)
    for (unsigned i = 0; i < 3; ++i)
      if (!cas || i != 1) expected[dirty_indices[i]] = 0xd1240000u + i;
  if (split)
    for (unsigned i = 0; i < 3; ++i) expected[split_indices[i]] = 0xd1240000u + i;
  if (multi)
    for (unsigned i = 0; i < 2; ++i) expected[extra_base + extra_indices[i]] = 0xd1250000u + i;
  if (uncovered)
    for (unsigned i = 0; i < 4; ++i) expected[73732 + i] = 0xd1240000u;
  if (static_bound)
    for (unsigned i = 0; i < 32; ++i) expected[2560 * i + 1] = 0xd1240000u + i;
  for (unsigned i = 0; !dirty && i < 32; ++i) {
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
  rp_S.ssbo[5][0].size = bound_bytes;
  if (multi) {
    rp_S.ssbo[5][1].addr = (uintptr_t)(guest + extra_base * 4);
    rp_S.ssbo[5][1].size = 256 * 1024;
  }
  GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
  p_dispatch dp = {.x = 2, .y = 1, .z = 1};
  if (indirect)
    dp.ind = (uintptr_t)(guest + 3840);
  rp_dispatch(active, &dp, NULL);
  if (split) {
    struct nvn_gpu_dirty_submit *journal = nvn_gpu_readback_dirty_take(active);
    REQUIRE(journal);
    GPU(nvn_gpu_cmd_commit(active, 1, done, NULL, &err));
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    nvn_gpu_readback_dirty_put(active, journal);
    nvn_gpu_barrier(active, NVN_BARRIER_ORDER_PRIMITIVES_BIT | NVN_BARRIER_INVALIDATE_SHADER_BIT);
    dp.x = 3;
    rp_dispatch(active, &dp, NULL);
  }
  REQUIRE(nw == 1 && nvn_unimpl_kinds() == 0);
  if (dirty) {
    dirty_span = (nvn_gpu_readback_span){0};
    const struct rp_gpu_write_ref ref = {wkey[0], wid[0], 0};
    rp_buf_gpu_write_snapshot(&ref, 1, &dirty_span);
    REQUIRE(dirty_span.src && dirty_span.bytes == effective_bytes);
    const uint64_t recorded = nvn_gpu_readback_record(active, &dirty_span, 1);
    REQUIRE(force_staged ? recorded == effective_bytes : recorded == 0);
#ifdef S2A_LAND_READBACK_TEST
    if (force_staged) REQUIRE(nvn_gpu_vk_test_land_fill(active, 0x53));
    if (fail_invalidate) REQUIRE(nvn_gpu_vk_test_land_sparse(active));
#endif
  }
  const uint64_t signal = split ? 2 : 1;
  GPU(nvn_gpu_cmd_commit(active, signal, dirty ? dirty_done : done, NULL, &err));
  const nvn_gpu_rc wait = nvn_gpu_fence_wait(signal, S2A_TEST_FENCE_NS, &err);
  if (fail_invalidate) {
    REQUIRE(wait.code == NVN_GPU_E_FAILED);
    GPU(nvn_gpu_close(5000000000ull, &err));
    REQUIRE(failed_callbacks == 1 && invalidate_calls == 1 && copied_bytes == 0 && invalidated_runs == 0);
    REQUIRE(nvn_gpu_vk_test_land_busy(0) == 0 && nvn_gpu_vk_test_land_busy(1) == 0);
    REQUIRE(!memcmp(guest, expected, sizeof guest));
    REQUIRE(!s2a_vk_device_destroy(&dev, 1));
    puts("land-bound sparse invalidate failure no_landing=1 no_publish=1 held_until_done=1");
    return;
  }
  GPU(wait);
  if (!dirty) rp_buf_gpu_write_land(wkey[0], wid[0], 1);
  REQUIRE(!memcmp(guest, expected, sizeof guest));
  size_t want = bound_bytes;
  if (dirty && !full_fallback) {
    want = clean ? 0 : split ? 6 * 4096 : multi ? 5 * 4096 : cas ? 2 * 4096 : 3 * 4096;
    if (tail) want -= 8;
    if (static_bound) want = 31 * 4096 + (effective_bytes % 4096);
  }
  if (!strcmp(arm, "linear") || !strcmp(arm, "default")) want = 2544;
  if (translated && !over_bound) want = 2604;  // 63 B worst-case descriptor bias, truncated to words
  printf("land-bound %s copied=%zu expected=%zu runs=%zu invalidated=%zu invalidate_runs=%zu all_guest_bytes_match=1\n",
         arm, copied_bytes, want, copied_runs, invalidated_bytes, invalidated_runs);
  if (force_staged) {
    const uint64_t atom = dev.properties.limits.nonCoherentAtomSize;
    REQUIRE(invalidated_bytes == ((want + atom - 1) & ~(atom - 1)));
    REQUIRE(invalidated_runs == copied_runs);
  }
  rp_draw_reset();
  rp_buf_reset();
  nvn_gpu_shader_release(prog.sh[0]);
  GPU(nvn_gpu_close(5000000000ull, &err));
  if (ref_oom) {
    REQUIRE(nvn_gpu_vk_test_dirty_ref_faults() == 1 && nvn_gpu_vk_test_land_busy(1) == 0);
    puts("land-bound optional arena OOM original_dispatch=1 fence_done=1 slot_released=1");
  }
  REQUIRE(!s2a_vk_device_destroy(&dev, 1));
  REQUIRE(copied_bytes == want);
  if (dirty) REQUIRE(copied_runs == (full_fallback ? 1 : clean ? 0 : static_bound ? 32 : multi || split ? 4 : 2));
}

enum { INFLIGHT_BYTES = 384 * 1024, INFLIGHT_NARROW = 4096 };
static void inflight_done(void *user, const nvn_gpu_done *d) {
  const int dirty = (uintptr_t)user != 0;
  REQUIRE(d->status == NVN_GPU_DONE_OK && d->nreadback_masks == 3 && d->readback_masks[1].bits &&
          d->readback_masks[2].bits && d->readback_bytes >= INFLIGHT_BYTES + INFLIGHT_NARROW);
  const uint8_t *staged = d->readback + d->readback_bytes - INFLIGHT_BYTES - INFLIGHT_NARROW;
  for (unsigned i = 0; i < 19; i++) REQUIRE(d->readback[i] == 0);
  REQUIRE(d->readback[19] == 0x53);
  uint64_t cursor = 0, lo, hi;
  int runs = 0;
  while (nvn_gpu_readback_next(&d->readback_masks[1], INFLIGHT_BYTES, &cursor, &lo, &hi)) {
    REQUIRE(dirty && runs == 0 && lo == 4096 && hi == 8192);
    uint32_t value;
    memcpy(&value, staged + 4108, sizeof value);
    REQUIRE(value == 0xd1240000u);
    runs++;
  }
  REQUIRE(runs == dirty && staged[4 * 4096] == 0x53);
  uint32_t narrow_value;
  memcpy(&narrow_value, staged + INFLIGHT_BYTES + 12, sizeof narrow_value);
  REQUIRE(narrow_value == (dirty ? 0xd1240000u : 0x53535353u));
}

static void run_inflight(const char *shaders) {
  struct s2a_vk_device dev;
  char why[256];
  REQUIRE(!s2a_vk_device_create(&dev, why, sizeof why));
  force_staged = 1;
  const nvn_gpu_open_desc od = {.host_device = &dev};
  GPU(nvn_gpu_open(&od, &err));
  nvn_gpu_caps limits;
  nvn_gpu_caps_get(&limits);
  const uint64_t align = limits.min_ssbo_align > 4 ? limits.min_ssbo_align : 4;
  const uint64_t stage_offset = (19 + align - 1) & ~(align - 1);
  nvn_gpu_vk_test_land_gate(test_stage);
  const nvn_gpu_layout_ent entry = {.cls = NVN_GPU_RES_SSBO, .src_kind = NVN_RB_SBUFP,
      .access = NVN_GPU_ACC_RW, .count = 1, .stages = 1u << NVN_GPU_SH_CS};
  const nvn_gpu_layout layout = {.ent = &entry, .nent = 1};
  nvn_gpu_shader sh = shader(shaders, "dirty", &layout);
  const nvn_gpu_stage_desc cs = {.sh = sh};
  nvn_gpu_pipe pipe;
  GPU(nvn_gpu_cpipe_get(&cs, NVN_GPU_PIPE_SYNC, &pipe, &err));

  enum { BYTES = INFLIGHT_BYTES };
  uint32_t *init = calloc(1, BYTES);
  REQUIRE(init);
  nvn_gpu_buf mirror[2];
  nvn_gpu_cmd command[2];
  for (uint32_t i = 0; i < 2; i++) {
    init[0] = i == 0;
    init[1] = 1027;
    GPU(nvn_gpu_buf_create(BYTES, NVN_GPU_MEM_SHARED, init, &mirror[i], &err));
    GPU(nvn_gpu_cmd_begin(NULL, &command[i], &err));
    const nvn_gpu_binding bind = {.cls = NVN_GPU_RES_SSBO, .u.b = {.buf = mirror[i], .len = BYTES, .land_bytes = BYTES}};
    nvn_gpu_set_pipe(command[i], pipe);
    nvn_gpu_bind(command[i], NVN_GPU_SH_CS, &bind, 1);
    nvn_gpu_dispatch(command[i], pipe, 2, 1, 1, NULL, 0);
    nvn_gpu_readback_span spans[] = {
        {.src = mirror[i], .offset = 16384, .bytes = 19},
        {.src = mirror[i], .bytes = BYTES, .compute_writes_only = 1},
        {.src = mirror[i], .offset = 4096, .bytes = INFLIGHT_NARROW, .compute_writes_only = 1},
    };
    REQUIRE(nvn_gpu_readback_record(command[i], spans, 3) == stage_offset + BYTES + INFLIGHT_NARROW &&
            spans[0].readback_offset == 0 && spans[1].readback_offset == stage_offset &&
            spans[2].readback_offset == stage_offset + BYTES);
    REQUIRE(nvn_gpu_vk_test_land_fill(command[i], 0x53));
  }
  free(init);
  // 同时在录的两段各自改数据与清位图。按两个 fence 消费非零和零位图。
  GPU(nvn_gpu_cmd_commit(command[0], 1, inflight_done, (void *)(uintptr_t)1, &err));
  GPU(nvn_gpu_cmd_commit(command[1], 2, inflight_done, NULL, &err));
  GPU(nvn_gpu_fence_wait(2, S2A_TEST_FENCE_NS, &err));
  for (unsigned i = 0; i < 2; i++) nvn_gpu_buf_release(mirror[i], NULL, NULL);
  nvn_gpu_shader_release(sh);
  GPU(nvn_gpu_close(5000000000ull, &err));
  REQUIRE(!s2a_vk_device_destroy(&dev, 1));
  puts("land-bound dirty-inflight two_fences=2 dirty_then_clean=1");
}

int main(int argc, char** argv) {
  REQUIRE(argc == 3);
  if (!strcmp(argv[2], "reopen")) {
    run_arm(argv[1], "off");
    run_arm(argv[1], "default");
  } else if (!strcmp(argv[2], "dirty-inflight")) {
    run_inflight(argv[1]);
  } else {
    run_arm(argv[1], argv[2]);
  }
  return 0;
}
