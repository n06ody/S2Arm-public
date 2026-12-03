#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 发现 standalone/*.sh。单跑用 --replay-desc-memo。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-replay-desc-memo"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
glslc=${GLSLC:-glslc}
"$glslc" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.vert.spv"
"$glslc" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/replay_desc_memo.frag" -o "$out/shaders/replay_desc_memo.frag.spv"
inc=()
for dir in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
    graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$dir")
done
src=(
    android/tests/vk/t_replay_desc_memo.c
    graphics/nvn/replay/{rp_buf,rp_draw,rp_state,nvn_unimpl}.c
    graphics/nvn/gfx/nvn/{nvn_fmt_expand,nvn_tex}.c
    graphics/nvn/gfx/tex/nvn_deswizzle.c
    android/native/nvn/{nvn_pipe_flight,nvn_vk_pipe_once,nvn_vk_format,nvn_vk_bcdec,nvn_vk_driver_cache}.c
    android/native/direct/{vk_device,gs_path,sha256}.c
    android/native/capprobe/capprobe_host.c
)
compile() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_DESC_MEMO_TEST=1 \
        "${inc[@]}" "${src[@]/#/$repo/}" "$1" -Wl,--gc-sections -Wl,--wrap=nvn_gpu_draw \
        -lvulkan -lpthread -lm -o "$2"
}
backend="$repo/android/native/nvn/backend_vulkan.c"
compile "$backend" "$out/test"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
printf 'khronos_validation.validate_sync = true\nkhronos_validation.syncval_shader_accesses_heuristic = true\n' > "$out/vk_layer_settings.txt"
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"

run() {
    local binary=$1 dq=$2 log=$3 status=0
    shift 3
    timeout 90 "$binary" "$out/shaders" "$dq" "$@" > "$log" 2>&1 || status=$?
    if ! grep -q '^device: llvmpipe' "$log" || grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
        cat "$log" >&2
        return 2
    fi
    grep '^desc memo ' "$log" || { cat "$log" >&2; return 2; }
    return "$status"
}
bad=0
for dq in 0 1; do
    run "$out/test" "$dq" "$out/dq$dq.log" || bad=1
    run "$out/test" "$dq" "$out/dq$dq-collision.log" collision || bad=1
done
if [ "$bad" -ne 0 ]; then
    echo '【红】描述符早查或强制散列碰撞未通过'
    exit 1
fi

# Force colliding fingerprints with the same layout and entry count. Removing
# just the payload comparison must return the first texture for the second draw.
python3 - "$backend" "$out/collision-neg.c" <<'MUTATE'
import sys
from pathlib import Path

backend, mutant = map(Path, sys.argv[1:])
source = backend.read_text()
anchor = '        if (a->slot != b->slot || a->type != b->type || a->a != b->a || a->b != b->b || a->c != b->c) return 0;'
if source.count(anchor) != 1:
    raise SystemExit("desc memo collision mutation anchor must be unique")
mutant.write_text(source.replace(anchor, "        (void)a; (void)b;"))
MUTATE
compile "$out/collision-neg.c" "$out/test-collision-neg"
for dq in 0 1; do
    rc=0
    log="$out/dq$dq-collision-neg.log"
    echo '【负对照开始】'
    run "$out/test-collision-neg" "$dq" "$log" collision || rc=$?
    echo '【负对照结束】'
    if [ "$rc" -ne 1 ] || ! grep -q 'pixels-wrong=0/1024/0/0' "$log"; then
        cat "$log" >&2
        echo "【红】散列碰撞负控 DQ=$dq 未命中第二块像素断言"
        exit 1
    fi
done
echo '【绿】描述符早查：DQ 开/关、普通及碰撞各 4096 像素正确，碰撞负控命中，VVL/SyncVal 零错误'
