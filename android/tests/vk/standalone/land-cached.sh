#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档通过 standalone/*.sh，单独跑 --land-cached。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-land-cached"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
"${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/compute_read_args.comp" -o "$out/storage.comp.spv"
"${GLSLC:-glslc}" --target-env=vulkan1.1 -fshader-stage=compute -o "$out/record-rot.comp.spv" - <<'GLSL'
#version 450
layout(local_size_x=1) in;
layout(set=0,binding=0,std430) buffer Args { uint words[4]; } args;
void main() { args.words[0] += 7; }
GLSL
inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
cat > "$out/backend-lock-probe.c" <<'C'
#ifndef S2A_LAND_FIXTURE_BACKEND
#define S2A_LAND_FIXTURE_BACKEND "backend_vulkan.c"
#endif
#include S2A_LAND_FIXTURE_BACKEND

int s2a_land_fixture_queue_lock_available(void) {
    if (pthread_mutex_trylock(&g_submit_mu) != 0) return 0;
    pthread_mutex_unlock(&g_submit_mu);
    return 1;
}
int s2a_land_fixture_timeline_active(void) { return g.tl_on; }

void s2a_land_fixture_copy_unbarriered(nvn_gpu_cmd c, nvn_gpu_buf from, nvn_gpu_buf to, uint64_t off) {
    const VkBufferCopy copy = {off, off, 4};
    vkCmdCopyBuffer(c->cb, from->buffer, to->buffer, 1, &copy);
    cmd_ref(c, from, REF_BUF);
    cmd_ref(c, to, REF_BUF);
}
C
src=()
for f in android/tests/vk/t_land_cached.c graphics/nvn/replay/nvn_unimpl.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c android/native/direct/sha256.c; do
    src+=("$repo/$f")
done
build() {
    local output=$1
    shift
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        "$@" "${inc[@]}" "${src[@]}" "$out/backend-lock-probe.c" -Wl,--gc-sections \
        -Wl,--wrap=vkInvalidateMappedMemoryRanges -Wl,--wrap=vkQueueSubmit -lvulkan -lpthread -lm -o "$out/$output"
}
build test

export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
export VK_LAYER_VALIDATE_SYNC=1
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
for dq in 0 1; do
    for timeline in 0 1; do
        log="$out/dq$dq-timeline$timeline.log"
        if ! timeout 30 "$out/test" "$dq" "$out/storage.comp.spv" "$timeline" "$out/record-rot.comp.spv" > "$log" 2>&1 ||
           grep -qE 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then
            echo "【红】land-cached dq=$dq timeline=$timeline" >&2
            cat "$log" >&2
            exit 1
        fi
        grep '^land-cached ' "$log"
    done
done
python3 - "$repo/android/native/nvn/backend_vulkan.c" "$out" <<'PY_MUTANT'
from pathlib import Path
import sys
source, out = map(Path, sys.argv[1:])
code = source.read_text()
start = code.index('int nvn_gpu_mirror_inherit_record(')
end = code.index('void nvn_gpu_mirror_copy_span(', start)
body = code[start:end]
barriers = {
    'before': '    full_barrier(c);   // earlier producer/storage writes -> transfer reads\n',
    'after': '    full_barrier(c);   // transfer writes -> the first consumer of the new mirror\n',
}
for name, line in barriers.items():
    assert body.count(line) == 1
    (out / ('backend-withdraw-' + name + '.c')).write_text(code[:start] + body.replace(line, '') + code[end:])
PY_MUTANT
check_withdrawal() {
    local barrier=$1 fixture=$2 writer=$3 log=$4
    rc=0
    timeout 30 "$out/withdraw-$barrier" 0 "$out/storage.comp.spv" 1 "$out/record-rot.comp.spv" "$fixture" > "$log" 2>&1 || rc=$?
    if [ "$rc" -gt 1 ] || ! grep -Fq 'SYNC-HAZARD-READ-AFTER-WRITE' "$log"; then
        echo "【红】record rotation $fixture 撤回 $barrier 屏障未命中同步校验" >&2
        cat "$log" >&2
        exit 1
    fi
    # Across submissions VVL resolves the gated queue when the host signals
    # the timeline. Match the commands in the report, including both CBs.
    detail="^vk(SignalSemaphoreKHR|QueueSubmit)\\(\\): READ_AFTER_WRITE hazard detected\\. vkCmdCopyBuffer \\(from VkCommandBuffer [^)]*\\) reads VkBuffer .*previously written by (another )?${writer}( command)? \\(from VkCommandBuffer [^)]*\\)\\."
    hazards=$(grep -Fc 'SYNC-HAZARD-READ-AFTER-WRITE' "$log")
    findings=$(grep -Ec 'Validation Error|VUID-|SYNC-HAZARD-' "$log")
    pairs=$(grep -Ec "$detail" "$log" || true)
    if [ "$hazards" -ne "$findings" ] || [ "$hazards" -ne "$pairs" ]; then
        echo "【红】record rotation $fixture 撤回 $barrier 屏障出现其它校验问题或命令对不符" >&2
        cat "$log" >&2
        exit 1
    fi
    # Keep raw expected findings in the mutation log. The parity wrapper treats
    # direct validation error output here as an unhandled positive-case failure.
    printf 'record-rot %s withdrawn %s: detected %s expected READ_AFTER_WRITE (%s -> vkCmdCopyBuffer); raw log %s\n' \
        "$fixture" "$barrier" "$hazards" "$writer" "$log"
}
for barrier in before after; do
    build "withdraw-$barrier" "-DS2A_LAND_FIXTURE_BACKEND=\"$out/backend-withdraw-$barrier.c\""
    writer=vkCmdCopyBuffer
    if [ "$barrier" = before ]; then writer=vkCmdFillBuffer; fi
    check_withdrawal "$barrier" --barriers-only "$writer" "$out/withdraw-$barrier.log"
    check_withdrawal "$barrier" --mixed-barriers-only vkCmdCopyBuffer "$out/withdraw-mixed-$barrier.log"
done
echo 'RESULT: PASS（缓存及分代镜像：68 个 Vulkan 场景，原路径及混合写分别撤回两条屏障均被同步校验抓到）'
