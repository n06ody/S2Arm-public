#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配执行，单跑用 --bcdec-reuse。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-bcdec-reuse"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
inc=()
for d in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=()
for f in android/tests/vk/t_bcdec_reuse.c graphics/nvn/replay/nvn_unimpl.c \
         android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c android/native/direct/sha256.c graphics/nvn/gfx/nvn/nvn_tex.c \
         graphics/nvn/gfx/tex/nvn_deswizzle.c graphics/nvn/gfx/tex/nvn_bcdec.c; do
    src+=("$repo/$f")
done
"${CC:-cc}" -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_BCDEC_HOST_TEST \
    "${inc[@]}" "${src[@]}" -Wl,--gc-sections -Wl,--wrap=vkCreateComputePipelines -Wl,--wrap=vkCreatePipelineCache -Wl,--wrap=vkCreateImage -Wl,--wrap=vkCreateDescriptorPool -Wl,--wrap=vkCreateImageView -Wl,--wrap=vkBindImageMemory \
    -lvulkan -lpthread -lm -o "$out/test"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
export S2A_VK_BC_DECODE=force
# 夹具阻塞后台编译，核空提交能返回、首用只创建一份、停局可超时再收。
for mode in warm warm-no-cache; do
    rc=0
    timeout 120 "$out/test" "--$mode" > "$out/$mode.log" 2>&1 || rc=$?
    cat "$out/$mode.log"
    [ "$rc" -eq 0 ] || exit 1
done
grep -qx 'BC warm pipelines=11 background=11 cached=11 submit_while_held=1' "$out/warm.log"
grep -qx 'BC warm close first=-1005 retry=0' "$out/warm.log"
grep -qx 'BC warm pipelines=11 background=11 cached=0 submit_while_held=1' "$out/warm-no-cache.log"

for dq in 0 1; do
    log="$out/dq$dq.log"
    command=(env -u S2A_TEST_NVK_DQ)
    if [ "$dq" = 1 ]; then command=(env S2A_TEST_NVK_DQ=1); fi
    rc=0
    "${command[@]}" timeout 120 "$out/test" > "$log" 2>&1 || rc=$?
    cat "$log"
    [ "$rc" -eq 0 ] &&
        [ "$(grep -cE '^BC family .*input=2 output=2 private-pools=0 binds=4 views=4 pixels=150 blocks=14 mismatches=0/0$' "$log")" -eq 18 ] || exit 1
    blocklinear_log="$out/blocklinear-dq$dq.log"
    rc=0
    "${command[@]}" timeout 180 "$out/test" --blocklinear > "$blocklinear_log" 2>&1 || rc=$?
    cat "$blocklinear_log"
    [ "$rc" -eq 0 ] &&
        [ "$(grep -cE '^BC blocklinear .*mismatches=0/0$' "$blocklinear_log")" -eq 49 ] || exit 1
done

rc=0
timeout 120 "$out/test" --wrong-block > "$out/wrong-block.log" 2>&1 || rc=$?
[ "$rc" -eq 1 ] && grep -qE '^FAIL .*BC family pixel/block mismatch format=0x44 pixels=16 blocks=1' "$out/wrong-block.log" &&
    grep -qx 'BC scratch reuse: failures=1' "$out/wrong-block.log" || { cat "$out/wrong-block.log"; exit 1; }
grep '^FAIL ' "$out/wrong-block.log" | sed 's/^FAIL /预期错块负控 /'
if grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$out"/{warm,warm-no-cache,dq0,dq1,blocklinear-dq0,blocklinear-dq1,wrong-block}.log; then exit 1; fi
echo '【绿】BC 16 格式各 150 像素/14 原块 × DQ 两档，段内覆盖和跨段重传另验，VVL/SyncVal 0'
