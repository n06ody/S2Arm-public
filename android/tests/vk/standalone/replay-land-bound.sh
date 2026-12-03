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
for shader in linear dynamic atomic translated; do
    flags=()
    case "$shader" in
        translated) flags+=(-DDRIVER_BASE);;
        dynamic) flags+=(-DDATA_INDEX);;
        atomic) flags+=(-DATOMIC_WRITE);;
    esac
    "${GLSLC:-glslc}" --target-env=vulkan1.1 "${flags[@]}" "$repo/android/tests/vk/shaders/land_bound.comp" -o "$out/shaders/$shader.spv"
done
spirv-as --target-env vulkan1.1 "$repo/android/tests/vk/shaders/land_bound_wrapped.spvasm" -o "$out/shaders/wrapped.spv"
spirv-val --target-env vulkan1.1 "$out/shaders/wrapped.spv"
inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost android/tests/vk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
cc -std=c11 -Wall -Wextra -Werror "${inc[@]}" "$repo/android/tests/vk/t_spirv_write_bound.c" -o "$out/host"
"$out/host" "$out/shaders/wrapped.spv" | tee "$out/host.log"
src=("$repo/android/tests/vk/t_replay_land_bound.c")
for f in graphics/nvn/replay/rp_draw.c graphics/nvn/replay/rp_buf.c graphics/nvn/replay/rp_state.c graphics/nvn/replay/nvn_unimpl.c android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c android/native/direct/sha256.c; do
    src+=("$repo/$f")
done
build_test() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_GPU_LAND_TEST -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" \
    -Wl,--gc-sections -Wl,--wrap=vkGetDeviceProcAddr -lvulkan -lpthread -lm -o "$out/test"
}
build_test
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
for arm in off default dynamic atomic indirect over-bound linear translated wrapped reopen diag-proof diag-atomic diag-off diag-small; do
    timeout 120 "$out/test" "$out/shaders" "$arm" 2>&1 | tee "$out/$arm.log"
    if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out/$arm.log"; then exit 1; fi
done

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
