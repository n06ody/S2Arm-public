#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配执行，单跑用 --downsample-fmt-depth。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
[ -z "${1:-}" ] || exit 64
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
out="$repo/build/vk-downsample-fmt-depth"
mkdir -p "$out"
"${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/fullscreen.vert.spv"
"${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/downsample_sample0.frag" -o "$out/downsample_sample0.frag.spv"
spirv-val --target-env vulkan1.1 "$out/fullscreen.vert.spv"
spirv-val --target-env vulkan1.1 "$out/downsample_sample0.frag.spv"
inc=()
for dir in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
    graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$dir")
done
src=(
    android/tests/vk/t_downsample_fmt_depth.c
    graphics/nvn/replay/{rp_buf,rp_clear_tex,rp_entry,rp_pass,rp_res,rp_state,nvn_unimpl}.c
    graphics/nvn/gfx/nvn/{nvn_dirty,nvn_fmt_expand,nvn_tex}.c
    graphics/nvn/gfx/tex/nvn_deswizzle.c
    android/native/nvn/{backend_vulkan,nvn_pipe_flight,nvn_vk_pipe_once,nvn_vk_format,nvn_vk_bcdec,nvn_vk_driver_cache}.c
    android/native/direct/{vk_device,gs_path,sha256}.c
    android/native/capprobe/capprobe_host.c
)
cc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_COPY_LOAD_TEST=1 \
    "${inc[@]}" "${src[@]/#/$repo/}" -Wl,--wrap=vkCreateRenderPass -Wl,--wrap=vkGetDeviceProcAddr -Wl,--wrap=vkCreateImageView -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"

export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
printf '%s\n' 'khronos_validation.validate_sync = true' 'khronos_validation.syncval_shader_accesses_heuristic = true' > "$out/vk_layer_settings.txt"
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
no_validation_errors() {
    grep -q '^device: llvmpipe' "$1" && ! grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$1"
}

log="$out/run.log"
rc=0
timeout 120 "$out/test" "$out" > "$log" 2>&1 || rc=$?
cat "$log"
[ "$rc" = 0 ] && no_validation_errors "$log" && grep -qx 'downsample-fmt-depth: failures=0' "$log" || exit 1

packed_pixels_ok() {
    for name in RGBA4 RGB5 RGB5A1 RGB565 A1BGR5 native-BGRA8; do
        grep -qx "PACKED16 $name inside=4/4 outside=32/32" "$1" || return 1
    done
    for name in nearest-mirror linear; do
        grep -qx "PACKED16 $name inside=16/16 outside=20/20" "$1" || return 1
    done
}
packed_pixels_ok "$log"
dq="$out/packed16-dq.log"
S2A_TEST_NVK_DQ=1 timeout 120 "$out/test" "$out" --packed16-only > "$dq" 2>&1 || { cat "$dq"; exit 1; }
no_validation_errors "$dq" && packed_pixels_ok "$dq" || { cat "$dq"; exit 1; }

packed_neg="$out/packed16-wrong-channels.log"
rc=0
timeout 120 "$out/test" "$out" --negative-packed16 > "$packed_neg" 2>&1 || rc=$?
if [ "$rc" != 1 ] || ! no_validation_errors "$packed_neg" ||
   ! grep -qx 'downsample-fmt-depth: failures=7' "$packed_neg" ||
   ! grep -qx 'PACKED16 native-BGRA8 inside=4/4 outside=32/32' "$packed_neg" ||
   [ "$(grep -c 'packed16 .* pixels: inside bad=[1-9][0-9]* outside bad=0$' "$packed_neg")" != 7 ]; then
    cat "$packed_neg"; exit 1
fi
echo '【负对照开始】'
grep 'packed16 .* pixels:' "$packed_neg"
echo '【负对照结束】'
echo '【绿】打包源换格式：两档各 8 例、288 像素全对，错通道负控 7 红、原生 blit 绿，Vulkan 校验 0 条'

neg="$out/negative.log"
rc=0
timeout 120 "$out/test" "$out" --negative > "$neg" 2>&1 || rc=$?
if [ "$rc" != 1 ] || ! no_validation_errors "$neg" ||
   ! grep -qx 'downsample-fmt-depth: failures=4' "$neg" ||
   ! grep -q '1x RGBA8->BGRA8 downsample mismatch=' "$neg" ||
   ! grep -q 'D32F 4x->1x sample0 depth resolve mismatch=' "$neg"; then
    cat "$neg"; exit 1
fi
echo '【负对照开始】'
grep -E '1x RGBA8->BGRA8 downsample mismatch=|D32F 4x->1x sample0 depth resolve mismatch=' "$neg"
echo '【负对照结束】'
echo '【绿】Downsample 1x 换格式 blit、D32F/D16/D24 MSAA->1x sample0 深度 resolve、角裁切 MSAA 与负控全通，Vulkan 校验 0 条'

for dq in 0 1; do
    copy_log="$out/copy-load-dq$dq.log"
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    timeout 120 "$out/test" "$out" --copy-loads > "$copy_log" 2>&1 || { cat "$copy_log"; exit 1; }
    no_validation_errors "$copy_log" || { cat "$copy_log"; exit 1; }
    grep '^COPY-LOAD' "$copy_log"
    grep '^PASS: depth-stencil nearest blit' "$copy_log"
done
