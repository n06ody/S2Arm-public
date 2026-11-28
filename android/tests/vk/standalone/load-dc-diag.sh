#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档逐个执行 standalone/*.sh。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-load-dc-diag"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
for shader in load_dc_constant.vert solid_green.frag load_dc_mrt.frag load_dc_discard.frag; do
    "${GLSLC:-glslc}" --target-env=vulkan1.1 -O "$repo/android/tests/vk/shaders/$shader" -o "$out/shaders/$shader.spv"
done
"${GLSLC:-glslc}" --target-env=vulkan1.1 -O "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.vert.spv"
inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include \
         android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_load_dc_diag.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c \
         android/native/direct/sha256.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c graphics/nvn/replay/nvn_unimpl.c; do
    src+=("$repo/$f")
done
build_test() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -ffunction-sections -fdata-sections \
        -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" -Wl,--gc-sections \
        -Wl,--wrap=vkGetDeviceProcAddr -Wl,--wrap=vkCreateRenderPass -Wl,--wrap=vkCmdBeginRenderPass -Wl,--wrap=vkCmdDraw \
        -Wl,--wrap=vkGetRenderAreaGranularity -lvulkan -ldl -lpthread -lm -o "$out/test"
}
build_test
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
export VK_LAYER_VALIDATE_SYNC=1
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
check() {
    local log=$1
    grep -q '^load-dc Vulkan begins=16 draws=17 loads=17 bytes=11776 flag_reads=1 failures=0$' "$log" &&
    ! grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|^FAIL' "$log"
}
buckets() {
    local log=$1
    test "$(grep -c 'vk-load-dc draws=' "$log")" = 13 &&
    test "$(grep -c 'vk-load-dc physical=17/11776 bucketed=17/11776 unknown_formats=0$' "$log")" = 1 &&
    grep -q 'draws=0 reason=empty count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=non_draw count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=raster_area count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=tests count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=blend count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=write_mask count=2 bytes=1536$' "$log" &&
    grep -q 'draws=1 reason=discard count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=proved count=3 bytes=2304$' "$log" &&
    grep -q 'draws=2+ reason=proved count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=pass_shape_whole count=2 bytes=256$' "$log" &&
    grep -q 'draws=1 reason=reopen_xfer count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=reopen_area count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=reopen_feedback count=1 bytes=768$' "$log" &&
    grep -q 'area_proved count=1 bytes=128$' "$log"
}
for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    for diag in 0 1; do
        log="$out/dq$dq-on$diag.log"
        timeout 90 "$out/test" "$out/shaders" "$diag" > "$log" 2>&1 &&
            check "$log" || { cat "$log"; exit 1; }
        grep '^load-dc Vulkan ' "$log"
    done
    off="$out/dq$dq-on0.log"; on="$out/dq$dq-on1.log"
    ! grep -q 'vk-load-dc\|vk-pass-io' "$off" || { cat "$off"; exit 1; }
    buckets "$on" || { cat "$on"; exit 1; }
    diff -u <(grep '^load-dc pixels' "$off") <(grep '^load-dc pixels' "$on")
    grep 'vk-load-dc ' "$on"
    echo "PASS load-dc diag DQ=$dq: 17 physical loads, 11776 bytes, 3264 pixels per arm, identical commands, validation clean"
done

# 只撤回全屏证明；物理通道、draw 和像素仍全部相同。
mutant="$out/mutant"
mkdir -p "$mutant"
python3 - "$repo/android/native/nvn" "$mutant" <<'PY'
from pathlib import Path
import sys
root, out = map(Path, sys.argv[1:])
source = (root / 'nvn_vk_load_dc_spv.h').read_text()
anchor = 'return corners == 7;'
assert source.count(anchor) == 1
(out / 'nvn_vk_load_dc_spv.h').write_text(source.replace(anchor, '(void)corners; return 0;'))
(out / 'backend_vulkan.c').write_bytes((root / 'backend_vulkan.c').read_bytes())
PY
src[1]="$mutant/backend_vulkan.c"
# The shader certificate includes the repository SPIR-V headers by a relative path.
build_test
log="$out/withdrawn.log"
unset S2A_TEST_NVK_DQ
timeout 90 "$out/test" "$out/shaders" 1 > "$log" 2>&1 &&
    check "$log" && ! buckets "$log" &&
    grep -q 'vk-load-dc physical=17/11776 bucketed=17/11776 unknown_formats=0$' "$log" &&
    ! grep -q 'reason=proved' "$log" &&
    grep -q 'area_proved count=0 bytes=0$' "$log" || { cat "$log"; exit 1; }
echo 'PASS load-dc certificate withdrawal: proved bucket goes red, render and totals unchanged'

# 只给真实颜色图加可别名标志。像素和 Vulkan 命令保持一致，部分区域的候选必须撤回。
alias_mutant="$out/alias-mutant"
mkdir -p "$alias_mutant"
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$alias_mutant/backend_vulkan.c" <<'PY'
from pathlib import Path
import sys
source, output = map(Path, sys.argv[1:])
text = source.read_text()
anchor = '    t->create_flags = ci.flags;'
assert text.count(anchor) == 1
output.write_text(text.replace(anchor,
    '    if (ci.format == VK_FORMAT_R8G8B8A8_UNORM) ci.flags |= VK_IMAGE_CREATE_ALIAS_BIT;\n' + anchor))
PY
src[1]="$alias_mutant/backend_vulkan.c"
build_test
log="$out/alias.log"
timeout 90 "$out/test" "$out/shaders" 1 > "$log" 2>&1 &&
    check "$log" &&
    grep -q 'draws=1 reason=pass_shape_whole count=2 bytes=256$' "$log" &&
    grep -q 'area_proved count=0 bytes=0$' "$log" &&
    grep -q 'draws=1 reason=alias count=3 bytes=2304$' "$log" &&
    grep -q 'vk-load-dc physical=17/11776 bucketed=17/11776 unknown_formats=0$' "$log" || { cat "$log"; exit 1; }
echo 'PASS load-dc alias flag: partial candidate withdrawn, pixels and totals unchanged'
