#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-vertex-input-dynamic"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
for shader in vids.vert solid_green.frag; do
    "${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/$shader" -o "$out/shaders/$shader.spv"
done
inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost graphics/nvn/third_party/vulkan-headers/include graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/tex graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do inc+=(-I "$repo/$d"); done
src=("$repo/android/tests/vk/t_vids.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/tex/nvn_deswizzle.c graphics/nvn/replay/nvn_unimpl.c; do src+=("$repo/$f"); done
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_VK_VIDS_TEST=1 \
    "${inc[@]}" "${src[@]}" -Wl,--gc-sections -Wl,--wrap=vkGetPhysicalDeviceFeatures2 -Wl,--wrap=vkGetDeviceProcAddr -lvulkan -lpthread -lm -o "$out/test"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_VALIDATE_SYNC=1
run_case() {
    local want=$1 vids=$2 dq=$3 mode=$4 gpl=$5 marker=$6
    local log="$out/vids-$vids-dq-$dq-$mode-gpl-$gpl.log" rc=0
    env "debug.s2a.nvk_pipe_vids=$want" "debug.s2a.nvk_pipe_gpl=$gpl" \
        timeout 120 "$out/test" "$out/shaders" "$vids" "$dq" "$mode" > "$log" 2>&1 || rc=$?
    if [ "$rc" != 0 ] || grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log" || ! grep -F "$marker" "$log"; then
        cat "$log"
        return 1
    fi
}
for gpl in 0 1; do
    for dq in 0 1; do
        for vids in 0 1; do
            run_case "$vids" "$vids" "$dq" normal "$gpl" "PASS vids=$vids dq=$dq mode=normal"
        done
    done
done
run_case 1 0 0 feature-off 0 'PASS vids=0 dq=0 mode=feature-off'
run_case 1 0 0 entry-off 0 'PASS vids=0 dq=0 mode=entry-off'
run_case 1 1 0 unmapped 0 'PASS before-set vertex_input_format'
run_case 1 1 0 chanmap 0 'PASS before-set vertex_input_chanmap'
run_case 1 1 0 decode 0 'PASS before-set vertex_input_cpu_decode'
