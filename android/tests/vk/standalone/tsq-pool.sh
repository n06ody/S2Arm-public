#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑（run.sh 末段 for 循环），单独跑用 run.sh --tsq-pool
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-tsq-pool"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }

inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
common_src=()
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c android/native/direct/sha256.c; do
    common_src+=("$repo/$f")
done

build_bin() {
    local backend_c=$1 bin=$2
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        "${inc[@]}" \
        "$repo/android/tests/vk/t_tsq_pool.c" "$repo/graphics/nvn/replay/nvn_unimpl.c" \
        "$backend_c" "${common_src[@]}" \
        -Wl,--gc-sections -Wl,--wrap=vkCreateQueryPool -Wl,--wrap=vkGetDeviceProcAddr \
        -Wl,--wrap=vkGetQueryPoolResults -lvulkan -lpthread -lm -o "$bin"
}

build_bin "$repo/android/native/nvn/backend_vulkan.c" "$out/test"

export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"

failed=0
run_cfg() {
    local bin=$1 flag=$2 tag=$3
    local log="$out/${tag}.log"
    set +e
    timeout 120 "$bin" "$flag" 2>&1 | tee "$log"
    local rc=${PIPESTATUS[0]}
    set -e
    if [ "$rc" -ne 0 ] || grep -qE 'Validation Error|VUID-' "$log" ||
       ! grep -q "tsq-pool flag=${flag} .* cases=4 failures=0" "$log"; then
        echo "【红】tsq-pool ${tag}: rc=${rc} or validation failure" >&2
        failed=1
    fi
}

for mode in off inactive on unavailable legacy closed; do
    log="$out/adpf-${mode}.log"
    if ! timeout 120 "$out/test" --adpf "$mode" > "$log" 2>&1 ||
       grep -qE 'Validation Error|VUID-' "$log" ||
       ! grep -q "adpf-gpu-time mode=${mode} .* failures=0" "$log"; then
        echo "【红】adpf-gpu-time ${mode}" >&2
        failed=1
    fi
    grep -E '^adpf-gpu-time |^FAIL ' "$log" || cat "$log"
done

run_cfg "$out/test" 0 "f0"
run_cfg "$out/test" 1 "f1"

# 变异负对照：跳过复用时间戳查询池后的 vkCmdResetQueryPool，确认 Khronos 校验层立即拦截未重置查询（不回流主输出）。
echo "【负对照开始】tsq-pool：跳过复用 c->tsq 的 vkCmdResetQueryPool（预期 Khronos 校验层立即拦截，不回流主输出）"
mut="$out/mut"
mkdir -p "$mut"
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$mut/backend_vulkan.c" <<'PY'
import sys
src = open(sys.argv[1], 'r', encoding='utf-8').read()
old = 'if (tsq_need_reset) query_pool_reset(c->cb, c->tsq, 0, 2 + 2 * TS_PASS_MAX);'
new = 'if (0 && tsq_need_reset) query_pool_reset(c->cb, c->tsq, 0, 2 + 2 * TS_PASS_MAX);'
assert old in src, 'tsq-pool mutation anchor missing'
open(sys.argv[2], 'w', encoding='utf-8').write(src.replace(old, new, 1))
PY
build_bin "$mut/backend_vulkan.c" "$mut/test"
set +e
(timeout 60 "$mut/test" 1 > "$mut/run.log" 2>&1) 2>/dev/null
mut_rc=$?
set -e
mut_vvl=$(grep -cE 'Validation Error|VUID-' "$mut/run.log" || true)
if [ "$mut_vvl" -eq 0 ]; then
    echo "【红】tsq-pool 变异负对照未按预期触发 Khronos 校验层拦截（rc=${mut_rc}, vvl=${mut_vvl}）" >&2
    failed=1
else
    echo "tsq-pool 变异负对照 PASS：Khronos 校验层已拦截（rc=${mut_rc}, 校验命中=${mut_vvl}）"
fi
echo "【负对照结束】"

exit "$failed"
