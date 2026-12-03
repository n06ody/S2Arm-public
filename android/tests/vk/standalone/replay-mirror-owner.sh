#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配逐个执行。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-replay-mirror-owner"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ]
for shader in tri3.vert mirror_fetch.vert solid_green.frag mirror_descriptor.comp; do
    "${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/$shader" -o "$out/$shader.spv"
done
inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost android/tests/vk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_replay_mirror_owner.c")
for f in graphics/nvn/replay/rp_draw.c graphics/nvn/replay/rp_buf.c graphics/nvn/replay/rp_state.c graphics/nvn/replay/nvn_unimpl.c android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c android/native/direct/sha256.c; do
    src+=("$repo/$f")
done
build_test() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_LAND_READBACK_TEST -DS2A_GPU_LAND_TEST -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" \
    -Wl,--gc-sections -Wl,--wrap=vkQueueSubmit,--wrap=vkGetDeviceProcAddr,--wrap=vkGetPhysicalDeviceFeatures2 \
    -lvulkan -lpthread -lm -o "$out/test"
}
build_test
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
failed=0
run_arm() {
    local log=$1
    shift
    S2A_REPLAY_DB_DQ="$dq" timeout 60 "$out/test" "$@" > "$out/$log.log" 2>&1 || failed=1
    cat "$out/$log.log"
    if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out/$log.log"; then failed=1; fi
}
for dq in 0 1; do
    run_arm "dq$dq"
    run_arm "core-default-dq$dq" core-default
    run_arm "robust2-off-dq$dq" robust2-off
    run_arm "vertex-dq$dq" vertex "$out/tri3.vert.spv" "$out/solid_green.frag.spv"
    run_arm "indexed-dq$dq" indexed "$out/tri3.vert.spv" "$out/solid_green.frag.spv"
    run_arm "instance-dq$dq" instance "$out/mirror_fetch.vert.spv" "$out/solid_green.frag.spv"
    run_arm "zero-dq$dq" zero "$out/mirror_fetch.vert.spv" "$out/solid_green.frag.spv"
    run_arm "indirect-dq$dq" indirect "$out/tri3.vert.spv" "$out/solid_green.frag.spv"
    run_arm "descriptor-dq$dq" descriptor "$out/mirror_descriptor.comp.spv"
    run_arm "descriptor-basic-dq$dq" descriptor-basic "$out/mirror_descriptor.comp.spv"
    run_arm "landing-gap-dq$dq" landing-gap
    run_arm "landing-hit-dq$dq" landing-hit
    run_arm "landing-clear-dq$dq" landing-clear
    run_arm "sized-indirect-dq$dq" sized-indirect "$out/mirror_fetch.vert.spv" "$out/solid_green.frag.spv"
    run_arm "sized-u32-dq$dq" sized-u32 "$out/mirror_fetch.vert.spv" "$out/solid_green.frag.spv"
    run_arm "sized-fallback-dq$dq" sized-fallback "$out/mirror_fetch.vert.spv" "$out/solid_green.frag.spv"
    run_arm "sized-off-default-dq$dq" sized-off-default
    run_arm "sized-missing-entry-default-dq$dq" sized-missing-entry-default
    run_arm "land-dq$dq" land
    run_arm "land-stage-dq$dq" land-stage
done
exit "$failed"
