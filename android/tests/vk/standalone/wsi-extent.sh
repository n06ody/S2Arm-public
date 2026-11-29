#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑（run.sh 末段 for 循环），单独跑用 run.sh --<名>
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
mode=${1:-}
case "$mode" in ''|--gpu-closed|--rgbx|--negative-size|--negative-zero|--negative-transform|--negative-revoke|--negative-single-pass-flip|--negative-rgbx-view) ;; *) exit 64 ;; esac
out="$repo/build/vk-wsi-extent"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_wsi_extent.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c android/native/direct/sha256.c graphics/nvn/replay/nvn_unimpl.c; do
    src+=("$repo/$f")
done
binary="$out/test"; log="$out/run.log"
if [[ "$mode" == --negative-* ]]; then
    python3 - "$repo/android/native/nvn" "$out" "$mode" <<'PY'
import pathlib, sys
root, out, mode = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3]
source = (root / 'backend_vulkan_wsi.inc').read_text()
if mode == '--negative-size':
    before = 'ext.width != s->extent.width || ext.height != s->extent.height;'
    after = '0;'
elif mode == '--negative-zero':
    before = 'if (!ext.width || !ext.height || !caps->maxImageExtent.width || !caps->maxImageExtent.height)'
    after = 'if (0 && (!ext.width || !ext.height || !caps->maxImageExtent.width || !caps->maxImageExtent.height))'
elif mode == '--negative-rgbx-view':
    before = '{sampler, source_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}'
    after = '{sampler, src->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}'
elif mode == '--negative-single-pass-flip':
    before = '(float)(d->flip_y ? r.sy + r.sh : r.sy)'
    after = '(float)r.sy'
    step = '(float)(d->flip_y ? -r.sh : r.sh) / r.dh'
    assert source.count(step) == 1
    source = source.replace(step, '(float)r.sh / r.dh')
elif mode == '--negative-revoke':
    before = 'int unavailable = s->gen ? NVN_GPU_E_OUTDATED : NVN_GPU_E_REVOKED;'
    after = 'int unavailable = NVN_GPU_E_REVOKED;'
else:
    before = 'const uint32_t transform = (uint32_t)s->pretransform;'
    after = 'const uint32_t transform = s->pretransform == 2u ? 8u : s->pretransform == 8u ? 2u : 1u;'
assert source.count(before) == 1, 'WSI mutation anchor changed'
(out / 'wsi_mutant.inc').write_text(source.replace(before, after))
backend = (root / 'backend_vulkan.c').read_text()
anchor = '#include "backend_vulkan_wsi.inc"'
assert backend.count(anchor) == 1
(out / 'backend_mutant.c').write_text(backend.replace(anchor, '#include "wsi_mutant.inc"'))
PY
    src[1]="$out/backend_mutant.c"
    binary="$out/test-${mode#--}"; log="$out/${mode#--}.log"
fi
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" \
    -Wl,--wrap=vkGetPhysicalDeviceSurfaceCapabilitiesKHR -Wl,--wrap=vkCreateSwapchainKHR \
    -Wl,--wrap=vkQueuePresentKHR -Wl,--wrap=vkGetSwapchainImagesKHR \
    -Wl,--wrap=vkCreateQueryPool -Wl,--wrap=vkGetDeviceProcAddr -Wl,--wrap=vkGetQueryPoolResults \
    -Wl,--wrap=vkCreateInstance -Wl,--wrap=vkCreateDevice -Wl,--wrap=vkEnumerateDeviceExtensionProperties \
    -Wl,--gc-sections -lvulkan -lpthread -lm -o "$binary"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
run() {
    local test_log=$1
    shift
    set +e
    timeout 120 "$binary" "$@" > "$test_log" 2>&1
    rc=$?
    set -e
    if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|fixture failure' "$test_log"; then cat "$test_log"; exit 1; fi
}
rgbx() {
    local rgbx_log="$out/rgbx.log"
    S2A_TEST_WSI_RGBX=1 run "$rgbx_log"
    cat "$rgbx_log"
    [ "$rc" = 0 ] && grep -qx 'wsi-rgbx cases=8 bad=0 alpha_bad=0 expected_hits=8 actual_hits=8' "$rgbx_log" &&
        grep -qx 'wsi-rgbx fallback cases=4 bad=0' "$rgbx_log" &&
        [ "$(grep -c '上屏合成：单遍回落 reason=sampled-usage$' "$rgbx_log")" = 1 ] || return 1
    echo '【绿】WSI RGBX8: 8 raw byte comparisons (49152 pixels), 4 legacy fallbacks, one sampled-usage log, validation clean'
}
if [ "$mode" = --gpu-closed ]; then
    export S2A_TEST_CLOSED_VS="$out/closed.vert.spv" S2A_TEST_CLOSED_FS="$out/closed.frag.spv"
    "${GLSLC:-glslc}" --target-env=vulkan1.1 -O "$repo/android/tests/vk/shaders/load_dc_constant.vert" -o "$S2A_TEST_CLOSED_VS"
    "${GLSLC:-glslc}" --target-env=vulkan1.1 -O "$repo/android/tests/vk/shaders/solid_green.frag" -o "$S2A_TEST_CLOSED_FS"
    for arm in off on core dq missing cap; do
        log="$out/gpu-closed-$arm.log"
        case "$arm" in
            core) S2A_TEST_GPU_CLOSED=on S2A_TEST_GPU_CLOSED_CORE=1 run "$log" ;;
            dq) S2A_TEST_GPU_CLOSED=on S2A_TEST_GPU_CLOSED_DQ=1 run "$log" ;;
            *) S2A_TEST_GPU_CLOSED="$arm" run "$log" ;;
        esac
        [ "$rc" = 0 ] || { cat "$log"; exit "$rc"; }
    done
    python3 "$repo/android/tests/vk/check_gpu_time_closed.py" "$out"
    exit 0
fi
if [ "$mode" = --rgbx ]; then
    rgbx
    exit $?
fi
if [ "$mode" = --negative-rgbx-view ]; then
    S2A_TEST_WSI_RGBX=1 run "$log"
    [ "$rc" = 1 ] &&
        grep -qE '^wsi-rgbx cases=8 bad=[1-9][0-9]* alpha_bad=[1-9][0-9]* expected_hits=8 actual_hits=8$' "$log" &&
        grep -qx 'wsi-rgbx fallback cases=4 bad=0' "$log" &&
        [ "$(grep -cE '^wsi-rgbx subresource=(base|mip1-layer1) .*rgb_bad=0 alpha_bad=[1-9][0-9]* ' "$log")" = 8 ] ||
        { cat "$log"; exit 1; }
    echo 'PASS --negative-rgbx-view: all 8 raw alpha comparisons detect A=ONE, 4 fallback controls, validation clean'
    exit 0
fi
if [ "$mode" = --negative-single-pass-flip ]; then
    export S2A_TEST_WSI_SINGLE_PASS=1
fi
run "$log"
if [ "$mode" = --negative-single-pass-flip ]; then
    [ "$rc" = 1 ] && grep -q 'wsi-extent cases=19 failures=0' "$log" &&
    grep -q 'wsi-single-pass expected=14 actual=14$' "$log" &&
    [ "$(grep -cE '^wsi-pixels .*crop=1 .*bad=[1-9][0-9]*$' "$log")" = 4 ] &&
    [ "$(grep -cE '^wsi-pixels .*crop=[02] .*bad=0$' "$log")" = 7 ] &&
    [ "$(grep -cE '^wsi-linear transform=.*bad=[1-9][0-9]*$' "$log")" = 4 ] || { cat "$log"; exit 1; }
    echo 'wsi-extent --negative-single-pass-flip: PASS (4 wrong cropped frames, 4 wrong linear comparisons, 7 controls, validation clean)'
    exit 0
fi
if [ "$mode" = --negative-transform ]; then
    [ "$rc" = 1 ] && grep -q 'wsi-extent cases=19 failures=0' "$log" || { cat "$log"; exit 1; }
    [ "$(grep -c '^wsi-pixels transform=0x1 .*bad=0$' "$log")" = 2 ] &&
    [ "$(grep -c '^wsi-pixels transform=0x8 crop=2 .*bad=0$' "$log")" = 2 ] &&
    [ "$(grep -cE '^wsi-pixels transform=0x[248] .*bad=[1-9][0-9]*$' "$log")" = 7 ] || { cat "$log"; exit 1; }
    echo 'wsi-extent --negative-transform: PASS (7 wrong rotated frames, 4 controls, validation clean)'
    exit 0
fi
if [ -n "$mode" ]; then
    expected=2; names=(zero-extent zero-restore)
    if [ "$mode" = --negative-size ]; then expected=3; names=(undefined-resize clamped-resize fixed-resize); fi
    if [ "$mode" = --negative-revoke ]; then names=(zero-restore zero-window-restore); fi
    if [ "$rc" != 1 ] || ! grep -q "wsi-extent cases=19 failures=$expected" "$log" ||
       ! grep -q 'wsi-pixels cases=11 bad=0' "$log"; then cat "$log"; exit 1; fi
    for name in "${names[@]}"; do grep -q "wsi-extent case=$name bad=1" "$log" || { cat "$log"; exit 1; }; done
    echo "wsi-extent $mode: PASS (expected $expected behavior failures; remaining controls pass; validation clean)"
    exit 0
fi
cat "$log"
[ "$rc" = 0 ] || exit "$rc"
grep -q 'wsi-extent cases=19 failures=0' "$log"
grep -q 'wsi-pixels cases=11 bad=0' "$log"
echo '【绿】WSI extent: 19 cases, 11 readbacks, validation 0 errors'
grep -q 'wsi-single-pass expected=0 actual=0$' "$log"
! grep -q '上屏合成：单遍回落' "$log"
export S2A_TEST_WSI_SINGLE_PASS=1
log="$out/single-pass.log"
run "$log"
unset S2A_TEST_WSI_SINGLE_PASS
cat "$log"
[ "$rc" = 0 ] || exit "$rc"
grep -q 'wsi-pixels cases=11 bad=0$' "$log"
grep -q 'wsi-linear cases=4 bad=0$' "$log"
grep -q 'wsi-single-pass expected=14 actual=14$' "$log"
[ "$(grep -c '上屏合成：单遍回落 reason=easu-eligible$' "$log")" = 1 ]
echo '【绿】WSI single-pass: 11 pixel readbacks, 4 linear blit comparisons, 14 route hits, validation 0 errors'
rgbx
for mutant in size zero transform revoke single-pass-flip rgbx-view; do bash "$0" "--negative-$mutant"; done
