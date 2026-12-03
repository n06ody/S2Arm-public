#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑（run.sh 末段 for 循环），单独跑用 run.sh --<名>
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-feedback-core"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}"
: "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
glslc=${GLSLC:-glslc}
for shader in feedback feedback_pool feedback_pool_phantom feedback_pool_dyn feedback_combined feedback_depth; do
    "$glslc" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/$shader.frag" -o "$out/shaders/$shader.frag.spv"
done
"$glslc" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.vert.spv"
inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do inc+=(-I "$repo/$d"); done
src=("$repo/android/tests/vk/t_feedback.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c android/native/direct/sha256.c; do src+=("$repo/$f"); done
wrap=()
for fn in vkCreateImageView vkCreateFramebuffer vkCmdBeginRenderPass vkUpdateDescriptorSets vkCmdBindDescriptorSets vkCmdDraw vkCmdCopyImage vkGetDeviceProcAddr vkDestroyImageView vkWaitForFences; do wrap+=(-Wl,--wrap="$fn"); done
build_feedback() {
    local exe=$1
    shift
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        -DS2A_NVK_POOL_HOST_TEST=1 "${inc[@]}" "$@" "${wrap[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$exe"
}
build_feedback "$out/test" "${src[@]}"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
# run.sh 在调用此独立入口之后才开同步校验，不能依赖父进程或本地包装器。
# 同计算写入负控一样同时打开 shader 访问启发式；仅加载 validation 层不够。
export VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
printf 'feedback validation: sync=1 shader_accesses_heuristic=1 settings=%s\n' "$VK_LAYER_SETTINGS_PATH"
failed=0
# 白名单用于整池数组和当前写附件的采样读写别名。其余同步冒险和核心校验错误均判红。
# 只放过这一类：案例 10 / 15 / 18 / 19 里，校验 ID 为 SYNC-HAZARD-READ-AFTER-WRITE 或 SYNC-HAZARD-WRITE-AFTER-READ、命令是 vkCmdDraw、
# 一方是 SYNC_FRAGMENT_SHADER_SHADER_SAMPLED_READ、另一方是 SYNC_COLOR_ATTACHMENT_OUTPUT_COLOR_ATTACHMENT_WRITE。
# 理由：整池数组按设计不追踪反馈环（对齐 Ryujinx 的数组段），描述符里留着原图，读不读由运行时下标决定；这类冒险是该设计的固有结果，不是漏了屏障。
# 其余一切（别的案例、别的访问类型、别的命令、核心校验报错）照红。打印不在白名单里的报错行；全在白名单里返回 0；白名单命中数打在「hazard-whitelist」行。
hazard_check() {
    awk -v allowed='10 15 18 19' '
        BEGIN { n = split(allowed, a, " "); for (i = 1; i <= n; i++) ok_case[a[i]] = 1 }
        /^feedback begin / { if (match($0, /case=[0-9]+/)) cur = substr($0, RSTART + 5, RLENGTH - 5); next }
        /Validation Error|VUID-/ {
            if (/^ /) next
            white = (cur in ok_case) && ($0 ~ /SYNC-HAZARD-(READ-AFTER-WRITE|WRITE-AFTER-READ)/) && ($0 ~ /vkCmdDraw/) &&
                    ($0 ~ /SYNC_FRAGMENT_SHADER_SHADER_SAMPLED_READ/) && ($0 ~ /SYNC_COLOR_ATTACHMENT_OUTPUT_COLOR_ATTACHMENT_WRITE/)
            if (white) hit[cur]++; else { print "case=" cur ": " substr($0, 1, 300); bad++ }
        }
        END { for (c in hit) printf "hazard-whitelist case=%s hits=%d\n", c, hit[c]; exit bad ? 1 : 0 }
    ' "$1"
}
# 诊断开启时，把引起反馈重开的绘制归到真实执行的续遍。
profile_log="$out/sync-profile.log"
timeout 120 "$out/test" "$out/shaders" 0 1 --sync-profile >"$profile_log" 2>&1
grep -Eq 'sync-profile-seg.*fence=17.*fence_seen_ns=[1-9][0-9]*.*publish_ns=[1-9][0-9]*' "$profile_log"
profile_expected='sync-profile-pass-buckets.*fence=17.*missing=0.*zero=3/[0-9]+ one=1/[0-9]+'
grep -Eq "$profile_expected" "$profile_log"
grep -Eq 'sync-profile-pass.*fence=17.*continuation=8.*target=4x4 area=0,0,4,4 draws=1 internal=0.*vs=[0-9a-f]{16} fs=[0-9a-f]{16}.*att0=' "$profile_log"
if grep -Eq 'sync-profile-pass.*draws=1.*(vs|fs)=0{16}( |$)' "$profile_log"; then
    echo 'sync profile feedback: shader digest missing on the actual draw' >&2
    exit 1
fi
if ! rep=$(hazard_check "$profile_log"); then printf '%s\n' "$rep"; exit 1; fi
echo 'sync profile feedback: 3 zero draws, 1 draw on the continuation; validation clean'
# Only omit the diagnostic draw attribution. The real draws and the pixel
# check must still succeed, so this cannot pass as a compile or render failure.
backend="$repo/android/native/nvn/backend_vulkan.c"
mutant="$out/sync-profile-mutant.c"
anchor='    if (c->sync_passes && dm != 1) sync_pass_draw'
[ "$(grep -cF "$anchor" "$backend")" -eq 1 ]
awk -v anchor="$anchor" 'index($0,anchor)!=1' "$backend" > "$mutant"
build_feedback "$out/sync-profile-mutant" "${src[@]/$backend/$mutant}"
mut_log="$out/sync-profile-mutant.log"
timeout 120 "$out/sync-profile-mutant" "$out/shaders" 0 1 --sync-profile >"$mut_log" 2>&1
if grep -Eq "$profile_expected" "$mut_log"; then echo 'sync profile feedback: missing draw attribution went undetected' >&2; exit 1; fi
grep -Eq 'sync-profile-pass-buckets.*fence=17.*missing=0.*zero=4/[0-9]+ one=0/0' "$mut_log"
if ! rep=$(hazard_check "$mut_log"); then printf '%s\n' "$rep"; exit 1; fi
echo 'sync profile feedback negative: missing draw attribution produced 4 zero draws / 0 one draw'

# 21 个案例均按 GENERAL 布局录制，保留两档录制队列。
for dq in 0 1; do
    log="$out/dq$dq.log"
    set +e
    timeout 120 "$out/test" "$out/shaders" "$dq" 1 2>&1 | tee "$log"
    rc=${PIPESTATUS[0]}
    set -e
    if [ "$rc" -ne 0 ] || ! grep -q 'feedback cases=21 failures=0' "$log"; then
        echo "【红】feedback DQ=$dq rc=$rc or case failure" >&2
        failed=1
    fi
    if ! rep=$(hazard_check "$log"); then
        echo "【红】feedback DQ=${dq}：白名单之外的校验报错：" >&2
        echo "$rep" | head -n 12 >&2
        failed=1
    elif [ -n "$rep" ]; then
        echo "$rep" | sort | sed "s/^/DQ=$dq /"
    fi
done
# 核对整池别名、免拷与逐案例日志。
pairs=(
  "$out/dq0.log|case=15 draws=2 live-overlap=2 copies=0 copy-bad=0 begins=3 "
  "$out/dq0.log|case=19 draws=2 live-overlap=2 copies=0 copy-bad=0 begins=3 "
  "$out/dq0.log|feedback guard dq=0 case=18 draws=2 live-overlap=4 copies=0 copy-bad=0 begins=3 begins-bad=0 overlap-bad=0 skip-logs=1 logs-bad=0"
  "$out/dq0.log|case=10 draws=2 live-overlap=4 copies=0 copy-bad=0 begins=3 begins-bad=0 overlap-bad=0 pixel-bad=0 skip-logs=1 logs-bad=0"
)
for p in "${pairs[@]}"; do
    f=${p%%|*}; pat=${p#*|}
    if ! grep -qF "$pat" "$f"; then
        echo "【红】feedback 读数没有按档分开：$(basename "$f") 缺「${pat}」" >&2; failed=1
    fi
done
# 案例 20（整池组回收，反馈补丁段完成时还原）：每一档都必须读到「第 2 段取回 1 个回收组、4 条补丁、没有已销毁的视图被采样」。
for p in dq0 dq1; do
    if ! grep -qE 'feedback rec-restore .* case=20 draws=4 copies=2 dead-samples=0 overlap=0 rec-hit=0/1 patches=4 draws-bad=0 copy-bad=0 dead-bad=0 overlap-bad=0 hit-bad=0 patch-bad=0' "$out/$p.log"; then
        echo "【红】feedback 案例 20（整池组回收）没有读到预期：$p" >&2; grep 'rec-restore' "$out/$p.log" >&2 || true; failed=1
    fi
done
# 整池组回收的负控：段完成时不还原反馈补丁 → 放回空闲串的组里还是已销毁的快照视图，第 2 段取回来就在用已销毁的视图。同一份夹具，只改这一处后端源码。
mut="$out/mut"; mkdir -p "$mut"
cp "$repo/android/native/nvn/backend_vulkan.c" "$mut/backend_vulkan.c"
python3 - "$repo/android/native/nvn/backend_vulkan_pool.inc" "$mut/backend_vulkan_pool.inc" <<'PYMUT'
import pathlib, sys
s = pathlib.Path(sys.argv[1]).read_text()
a = 'if (!u->npatch) { free(u->patch); u->patch = NULL; continue; }'
if s.count(a) != 1: raise SystemExit('rec-restore mutation anchor changed')
pathlib.Path(sys.argv[2]).write_text(s.replace(a, 'if (1) { free(u->patch); u->patch = NULL; continue; }'))
PYMUT
msrc=(); for f in "${src[@]}"; do [ "$f" = "$repo/android/native/nvn/backend_vulkan.c" ] && f="$mut/backend_vulkan.c"; msrc+=("$f"); done
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
    -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_NVK_POOL_HOST_TEST=1 \
    "${inc[@]}" "${msrc[@]}" "${wrap[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test-mut"
set +e
timeout 120 "$out/test-mut" "$out/shaders" 0 1 > "$out/rec-restore-neg.log" 2>&1
mut_rc=$?
set -e
if [ "$mut_rc" -eq 0 ] || ! grep -qE 'feedback rec-restore .* case=20 .* dead-samples=[1-9][0-9]* .* dead-bad=1' "$out/rec-restore-neg.log"; then
    echo '【红】feedback 整池组回收负控：补丁不还原没有被案例 20 判红' >&2; tail -n 12 "$out/rec-restore-neg.log" >&2; failed=1
else
    echo 'feedback rec-restore negative: PASS (补丁不还原 → 第 2 段采样到已销毁的快照视图，案例 20 判红)'
fi
# Negative control disables the whole snapshot path (copy + barriers + descriptor
# substitution), with the same binary and real driver / validation configuration.
set +e
timeout 120 "$out/test" "$out/shaders" 1 0 > "$out/negative.log" 2>&1
negative_rc=$?
set -e
if [ "$negative_rc" -ne 1 ] ||
   ! grep -q 'case=3 draws=2 live-overlap=2 copies=0 copy-bad=1 begins=[0-9]* begins-bad=0 overlap-bad=1 pixel-bad=0' "$out/negative.log" ||
   ! grep -q "feedback cases=21 failures=" "$out/negative.log" ||
   ! grep -q 'SYNC-HAZARD-READ-AFTER-WRITE' "$out/negative.log"; then
    echo '【红】feedback negative did not reach the expected alias failure' >&2
    tail -n 40 "$out/negative.log";failed=1
else
    echo 'feedback negative: PASS (same binary, copy off, live alias + VVL hazard detected)'
fi
# 白名单负控：同一份「快照整条路径关掉」的日志里，冒险出在案例 3 等白名单之外的案例，hazard_check 必须判红（返回非 0 并列出报错行）；
# 判不红 = 白名单放得太宽，缺省档的同步校验形同虚设。
if rep=$(hazard_check "$out/negative.log"); then
    echo '【红】feedback 白名单太宽：快照路径整条关掉后的冒险（案例 3 等）没有被判红' >&2; failed=1
elif ! echo "$rep" | grep -q '^case=3: '; then
    echo '【红】feedback 白名单负控：判红了，但报错行里没有案例 3' >&2; echo "$rep" | head -n 6 >&2; failed=1
else
    echo "feedback whitelist negative: PASS ($(echo "$rep" | grep -c '^case=') 条白名单之外的冒险被判红，含案例 3)"
fi
exit "$failed"
