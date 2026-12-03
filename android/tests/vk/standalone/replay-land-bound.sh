#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配逐个执行。
# 直接派发的存储写上界：按真实客体回拷字节和逐字节结果判定。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-replay-land-bound"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
for shader in linear dynamic atomic translated shift probe-static probe-dynamic; do
    flags=()
    case "$shader" in
        translated) flags+=(-DDRIVER_BASE);;
        dynamic) flags+=(-DDATA_INDEX);;
        atomic) flags+=(-DATOMIC_WRITE);;
        shift) flags+=(-DSIGNED_SHIFT);;
        probe-static) flags+=(-DPROBE_STATIC);;
        probe-dynamic) flags+=(-DPROBE_DYNAMIC);;
    esac
    "${GLSLC:-glslc}" --target-env=vulkan1.1 "${flags[@]}" "$repo/android/tests/vk/shaders/land_bound.comp" -o "$out/shaders/$shader.spv"
done
inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost android/tests/vk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_replay_land_bound.c")
for f in graphics/nvn/replay/rp_draw.c graphics/nvn/replay/rp_buf.c graphics/nvn/replay/rp_state.c graphics/nvn/replay/nvn_unimpl.c android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c android/native/direct/sha256.c; do
    src+=("$repo/$f")
done
build_test() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_GPU_LAND_TEST -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" \
    -Wl,--gc-sections -Wl,--wrap=vkGetDeviceProcAddr -Wl,--wrap=vkCreateShaderModule -lvulkan -lpthread -lm -o "$out/test"
}
build_test
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
for arm in off default dynamic atomic indirect over-bound linear translated reopen shift probe-off probe-static probe-dynamic probe-all; do
    timeout 120 "$out/test" "$out/shaders" "$arm" 2>&1 | tee "$out/$arm.log"
    if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out/$arm.log"; then exit 1; fi
done
shift_id=$(spirv-dis --raw-id "$out/shaders/shift.spv" | awk '/OpShiftRightArithmetic/{sub(/^%/, "", $1); print $1; exit}')
test -n "$shift_id"
grep -E "reason=index-expression fail_opcode=195 fail_id=$shift_id fail_word=[1-9]" "$out/shift.log"
atomic_id=$(spirv-dis --raw-id "$out/shaders/atomic.spv" | awk '/OpAtomicIAdd/{sub(/^%/, "", $1); print $1; exit}')
test -n "$atomic_id"
grep -E "reason=store-pointer-use fail_opcode=234 fail_id=$atomic_id fail_word=[1-9]" "$out/atomic.log"
grep -F 'static_ok=1 real_dirty_pages=32 bound_pages=128 ratio=0.250000 samples=1 uncovered=0 capped=0 probe_failed=0 beyond_bound=0' "$out/probe-static.log"
grep -F 'static_ok=0 real_dirty_pages=5 bound_pages=96 ratio=0.052083 samples=1 uncovered=0 capped=0 probe_failed=0 beyond_bound=0' "$out/probe-dynamic.log"
grep -F 'static_ok=0 real_dirty_pages=5 bound_pages=96 ratio=0.052083 samples=1 uncovered=0 capped=0 probe_failed=0 beyond_bound=0' "$out/probe-all.log"
grep -F '[diag] {"v":1,"mask":255,' "$out/probe-all.log"
grep -E '\[write-bound\].*fail_opcode=[1-9][0-9]*.*fail_word=[1-9]' "$out/probe-all.log"
if grep -Fq '[dirty-probe]' "$out/probe-off.log"; then exit 1; fi
S2A_REPLAY_DB_DQ=0 timeout 120 "$out/test" "$out/shaders" probe-dynamic > "$out/probe-dynamic-direct.log" 2>&1
if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out/probe-dynamic-direct.log"; then exit 1; fi
grep -F 'static_ok=0 real_dirty_pages=5 bound_pages=96 ratio=0.052083 samples=1 uncovered=0 capped=0 probe_failed=0 beyond_bound=0' "$out/probe-dynamic-direct.log"

# Both mutations must fail on the intended assertion after completing a real dispatch.
original=${src[1]}
for mutation in whole short; do
    case "$mutation" in
        whole) replacement=bytes; assertion='copied_bytes == want';;
        short) replacement='end - padding - 4'; assertion='!memcmp(guest, expected, sizeof guest)';;
    esac
    src[1]="$out/rp_draw-$mutation.c"
    sed "s/copy_bytes = end - padding;/copy_bytes = $replacement;/" "$original" > "${src[1]}"
    if cmp -s "$original" "${src[1]}"; then exit 1; fi
    build_test
    rc=0
    timeout 120 "$out/test" "$out/shaders" linear > "$out/mutation-$mutation.log" 2>&1 || rc=$?
    [[ $rc == 2 ]]
    grep -F "$assertion" "$out/mutation-$mutation.log"
    if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out/mutation-$mutation.log"; then exit 1; fi
done
echo 'RESULT: PASS（客体回写逐字节，脏页位图与写界拒绝指令，关闭态 SPIR-V 等价，双负控）'
