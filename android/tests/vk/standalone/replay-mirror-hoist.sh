#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个执行。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-replay-mirror-hoist"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$S2A_VK_LAYER_DIR/VkLayer_khronos_validation.json" ] || { echo 'Khronos validation layer missing' >&2; exit 2; }
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
for shader in quad.vert quad.frag mirror_prefix.frag compute_read_args.comp; do
    "${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/$shader" -o "$out/shaders/$shader.spv"
done
"${GLSLC:-glslc}" --target-env=vulkan1.1 -DMIRROR_PREFIX_FEEDBACK \
    "$repo/android/tests/vk/shaders/mirror_prefix.frag" -o "$out/shaders/mirror_prefix_feedback.frag.spv"
inc=()
for dir in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
    graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$dir")
done
src=(
    android/tests/vk/t_replay_mirror_hoist.c
    graphics/nvn/replay/{rp_buf,rp_entry,rp_state,nvn_unimpl}.c
    graphics/nvn/gfx/nvn/{nvn_dirty,nvn_fmt_expand,nvn_tex}.c
    graphics/nvn/gfx/tex/nvn_deswizzle.c
    android/native/nvn/{backend_vulkan,nvn_pipe_flight,nvn_vk_pipe_once,nvn_vk_format,nvn_vk_bcdec,nvn_vk_driver_cache}.c
    android/native/direct/{vk_device,gs_path,sha256}.c
    android/native/capprobe/capprobe_host.c
)
cc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
    "${inc[@]}" "${src[@]/#/$repo/}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
printf '%s\n' 'khronos_validation.validate_sync = true' > "$out/vk_layer_settings.txt"
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
failed=0
for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    for arm in off gap overlap pending alias exact-pending-gap exact-pending-hit exact-grown-gap span-pending span-read; do
        marker='^MIRROR_HOIST '
        if [ "$arm" = alias ]; then marker='^VPOOL_ALIAS '; fi
        log="$out/dq$dq-$arm.log"
        rc=0
        timeout 20 "$out/test" "$out/shaders" "$arm" > "$log" 2>&1 || rc=$?
        grep "$marker" "$log" || true
        if [ "$rc" -ne 0 ] || ! grep -q '^device: llvmpipe' "$log" ||
           ! grep -q "$marker" "$log" || grep -qE 'Validation Error|VUID-|SYNC-HAZARD' "$log"; then
            echo "【红】池镜像前置 DQ=$dq arm=$arm rc=$rc" >&2
            cat "$log" >&2
            failed=1
        fi
    done
    for batch in 0 1; do
        if [ "$batch" = 1 ]; then export S2A_TEST_XFER_BATCH=1; else unset S2A_TEST_XFER_BATCH; fi
        for arm in prefix-off prefix-on prefix-consumed prefix-no-diag prefix-earlier prefix-alias prefix-partial \
            prefix-overflow prefix-clear prefix-query prefix-feedback; do
            log="$out/dq$dq-batch$batch-$arm.log"
            rc=0
            S2A_TEST_PREFIX_IO=1 timeout 20 "$out/test" "$out/shaders" "$arm" > "$log" 2>&1 || rc=$?
            grep '^MIRROR_HOIST ' "$log" || true
            case "$arm" in
            prefix-off|prefix-consumed|prefix-earlier|prefix-alias|prefix-partial|prefix-overflow|prefix-clear|prefix-query|prefix-feedback)
                case "$arm" in
                prefix-off) cut_reason=mirror-ordered-prefix;;
                prefix-consumed|prefix-earlier|prefix-clear|prefix-query|prefix-feedback) cut_reason=mirror-main-access;;
                prefix-alias) cut_reason=mirror-alias-or-mapping;;
                prefix-partial) cut_reason=mirror-pending-gpu-write;;
                prefix-overflow) cut_reason=mirror-proof-overflow;;
                esac
                if ! grep -q "xfer-boundary id=1 event=cut .*reason=$cut_reason " "$log" ||
                   ! grep -q 'xfer-boundary id=1 event=end area=0,0,4,4 layers=1 attachments=5' "$log" ||
                   ! grep -q 'xfer-boundary id=1 event=begin area=0,0,4,4 layers=1 attachments=5' "$log" ||
                   ! grep -q 'xfer-boundary id=1 event=matched store_load_pairs=5 color_bytes_each=256 ds_bytes_each=64 unknown_formats=0' "$log"; then
                    rc=1
                else
                    grep 'xfer-boundary id=1 event=matched' "$log"
                fi
                ;;
            prefix-on|prefix-no-diag)
                if grep -q 'xfer-boundary id=' "$log"; then rc=1; fi
                ;;
            esac
            if [ "$arm" = prefix-query ]; then grep '^MIRROR_QUERY ' "$log" || true; fi
            case "$arm" in
                prefix-on|prefix-no-diag) physical=1;;
                prefix-earlier|prefix-feedback) physical=3;;
                *) physical=2;;
            esac
            if [ "$rc" -ne 0 ] || ! grep -q '^device: llvmpipe' "$log" ||
               ! grep -q '^MIRROR_HOIST ' "$log" || ! grep -q "vk-pass-io passes=$physical " "$log" ||
               grep -qE 'Validation Error|VUID-|SYNC-HAZARD' "$log"; then
                echo "【红】镜像已排序前缀 DQ=$dq batch=$batch arm=$arm rc=$rc" >&2
                cat "$log" >&2
                failed=1
            else
                printf 'PASS ordered prefix DQ=%d batch=%d arm=%s physical=%d\n' "$dq" "$batch" "$arm" "$physical"
            fi
        done
    done
    unset S2A_TEST_XFER_BATCH
    for timeline in 0 1; do
        if [ "$timeline" = 1 ]; then export S2A_TEST_ROT_TIMELINE=1; else unset S2A_TEST_ROT_TIMELINE; fi
        for ready_diag in 0 1; do
            if [ "$ready_diag" = 1 ]; then export S2A_TEST_ROT_READY_DIAG=1; else unset S2A_TEST_ROT_READY_DIAG; fi
            for wide in 0 1; do
                if [ "$wide" = 1 ]; then arm=rot-cap32-on; else arm=rot-cap32-off; fi
                log="$out/dq$dq-timeline$timeline-ready$ready_diag-$arm.log"
                rc=0
                timeout 20 "$out/test" "$out/shaders" "$arm" > "$log" 2>&1 || rc=$?
                ready_lines=$(grep -c 'land-defer-record-ready.*max_ready_spans=' "$log" || true)
                empty_lines=$(grep -c 'land-defer-record-no-ready.*never_synced=' "$log" || true)
                if [ "$rc" -ne 0 ] || [ "$ready_lines" -ne "$ready_diag" ] || [ "$empty_lines" -ne "$ready_diag" ] ||
                   ! grep -q '^device: llvmpipe' "$log" ||
                   ! grep -Fxq "ROT_CAP wide=$wide writes=18 switched=$wide exact_copy_and_eager_ok=1" "$log" ||
                   grep -qE 'Validation Error|VUID-|SYNC-HAZARD' "$log"; then
                    echo "【红】混合轮转 DQ=$dq timeline=$timeline ready_diag=$ready_diag arm=$arm rc=$rc" >&2
                    cat "$log" >&2
                    failed=1
                else
                    printf 'PASS mixed rotation DQ=%d timeline=%d wide=%d writes=18 ready_diag=%d\n' "$dq" "$timeline" "$wide" "$ready_diag"
                fi
            done
        done
        for mode in off on dirty; do
            enabled=1 dirty=0 switched=0
            if [ "$mode" = off ]; then enabled=0; fi
            if [ "$mode" = on ]; then switched=1; fi
            if [ "$mode" = dirty ]; then dirty=1; fi
            log="$out/dq$dq-timeline$timeline-rot-range-$mode.log"
            rc=0
            timeout 20 "$out/test" "$out/shaders" "rot-range-$mode" > "$log" 2>&1 || rc=$?
            if [ "$rc" -ne 0 ] ||
               ! grep -q '^device: llvmpipe' "$log" ||
               ! grep -Fxq "ROT_RANGE enabled=$enabled dirty=$dirty writes=18 switched=$switched exact_copy_and_eager_ok=1" "$log" ||
               ! grep -Eq "land-defer-record-range-proof.* legacy_missed_pages=[1-9][0-9]* .* accepted=$switched$" "$log" ||
               grep -qE 'Validation Error|VUID-|SYNC-HAZARD' "$log"; then
                echo "【红】逐范围轮转 DQ=$dq timeline=$timeline arm=$mode rc=$rc" >&2
                cat "$log" >&2
                failed=1
            else
                printf 'PASS range proof DQ=%d timeline=%d enabled=%d dirty=%d switched=%d writes=18\n' \
                       "$dq" "$timeline" "$enabled" "$dirty" "$switched"
            fi
        done
    done
    for enabled in 0 1; do
        mode=off
        if [ "$enabled" = 1 ]; then mode=on; fi
        log="$out/dq$dq-rot-publish-$mode.log"
        rc=0
        timeout 20 "$out/test" "$out/shaders" "rot-publish-$mode" > "$log" 2>&1 || rc=$?
        if [ "$rc" -ne 0 ] ||
           ! grep -q '^device: llvmpipe' "$log" ||
           ! grep -Fxq "PROTECTED_PUBLISH enabled=$enabled calls=$enabled landing_mp=$((1 - enabled)) bytes_and_guest_fault_ok=1" "$log" ||
           grep -qE 'Validation Error|VUID-|SYNC-HAZARD' "$log"; then
            echo "【红】只读发布 DQ=$dq arm=$mode rc=$rc" >&2
            cat "$log" >&2
            failed=1
        else
            printf 'PASS protected publish DQ=%d enabled=%d landing_mp=%d\n' "$dq" "$enabled" "$((1 - enabled))"
        fi
    done
done
exit "$failed"
