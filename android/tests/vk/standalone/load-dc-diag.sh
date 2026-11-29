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
for shader in load_dc_fallback_fs.frag load_dc_constant.vert load_dc_vs_unknown.vert solid_green.frag gs_tstrip.frag load_dc_mrt.frag load_dc_discard.frag load_dc_readonly.frag; do
    "${GLSLC:-glslc}" --target-env=vulkan1.1 -O "$repo/android/tests/vk/shaders/$shader" -o "$out/shaders/$shader.spv"
done
for variant in strip fan vb ubo varying six; do
    "${GLSLC:-glslc}" --target-env=vulkan1.1 -O "-DQUAD_${variant^^}" \
        "$repo/android/tests/vk/shaders/load_dc_quad.vert" -o "$out/shaders/load_dc_quad_$variant.vert.spv"
done
python3 - "$repo/android/tests/vk/shaders/load_dc_fs_components.frag.spvasm" "$out/shaders" <<'PY_FS'
from pathlib import Path
import sys

source, out = map(Path, sys.argv[1:])
base = source.read_text()
for i, name in enumerate(('r', 'rg', 'rgb', 'rgba'), 1):
    removed = 'rgba'[i:]
    text = '\n'.join(line for line in base.splitlines()
                     if not any(f'%{lane} =' in line or f'OpStore %{lane} ' in line for lane in removed)) + '\n'
    (out / f"load_dc_fs_{name}.frag.spvasm").write_text(text)
(out / "load_dc_fs_blocks.frag.spvasm").write_text(base.replace(
    '               OpReturn', '               OpBranch %tail\n       %tail = OpLabel\n               OpReturn'))
(out / "load_dc_fs_dynamic.frag.spvasm").write_text(base.replace(
    '          %r = OpAccessChain %lane %color %i0',
    '      %index = OpCopyObject %int %i0\n          %r = OpAccessChain %lane %color %index'))
prefix, terminal = base.split('               OpReturn', 1)
prefix, stores = prefix.split('          %r =', 1)
stores = '          %r =' + stores
before_entry = prefix.replace('       %void =', '       %bool = OpTypeBool\n       %void =')
branch_prefix = before_entry + """        %nan = OpIsNan %bool %one
               OpSelectionMerge %join None
               OpBranchConditional %nan %left %right
       %left = OpLabel
"""
left_stores = '\n'.join(line.replace('%r ', '%lr ').replace('%g ', '%lg ').replace('%b ', '%lb ').replace('%a ', '%la ')
                        for line in stores.splitlines()) + '\n'
for name, left in [('join', left_stores + '               OpBranch %join\n'),
                   ('skip', '               OpBranch %join\n'), ('kill', '               OpKill\n')]:
    text = branch_prefix + left + '      %right = OpLabel\n' + stores + '               OpBranch %join\n'
    text += '       %join = OpLabel\n               OpReturn' + terminal
    (out / f"load_dc_fs_{name}.frag.spvasm").write_text(text)
helper = base.replace('               OpMemoryModel', '       %glsl = OpExtInstImport "GLSL.std.450"\n               OpMemoryModel')
helper = helper.replace('         %v4 =', '       %bool = OpTypeBool\n         %hf = OpTypeFunction %float\n         %v4 =')
helper = helper.replace('      %entry = OpLabel', """      %entry = OpLabel
      %value = OpFunctionCall %float %helper
    %clamped = OpExtInst %float %glsl NMin %one %value""")
for lane in 'rgb':
    helper = helper.replace(f'OpStore %{lane} %one', f'OpStore %{lane} %clamped')
helper = '\n'.join(line for line in helper.splitlines()
                   if '%a =' not in line and 'OpStore %a ' not in line) + '\n'
helper = helper[:helper.index('               OpFunctionEnd')] +"""               OpFunctionEnd
     %helper = OpFunction %float None %hf
        %ent = OpLabel
        %nan = OpIsNan %bool %one
               OpSelectionMerge %end None
               OpBranchConditional %nan %left %right
       %left = OpLabel
         %la = OpAccessChain %lane %color %i3
               OpStore %la %one
               OpReturnValue %one
      %right = OpLabel
         %ra = OpAccessChain %lane %color %i3
               OpStore %ra %one
               OpReturnValue %one
        %end = OpLabel
               OpUnreachable
               OpFunctionEnd
"""
(out / "load_dc_fs_helper.frag.spvasm").write_text(helper)
PY_FS
for source in "$out"/shaders/load_dc_fs_*.frag.spvasm; do
    shader="$out/shaders/$(basename "${source%.spvasm}").spv"
    spirv-as --target-env vulkan1.1 "$source" -o "$shader"
    spirv-val --target-env vulkan1.1 "$shader"
done

ryu="$repo/android/tests/vk/shaders/load_dc_quad_ryu.vert.spvasm"
python3 - "$ryu" "$out/shaders" <<'PY_ASM'
from pathlib import Path
import sys

source, out = map(Path, sys.argv[1:])
base = source.read_text()
vb = base.replace('%vertex %out', '%vertex %out %attribute')
vb = vb.replace('OpDecorate %vertex', 'OpDecorate %attribute Location 0\nOpDecorate %vertex')
vb = vb.replace('%out_block =', '%in_v4 = OpTypePointer Input %v4\n%in_float = OpTypePointer Input %float\n%out_block =')
vb = vb.replace('%main =', '%attribute = OpVariable %in_v4 Input\n%main =')
vb = vb.replace('OpStore %px %x\nOpStore %py %y', """%ax = OpAccessChain %in_float %attribute %i0
%ay = OpAccessChain %in_float %attribute %i1
%vx = OpLoad %float %ax
%vy = OpLoad %float %ay
OpStore %px %vx
OpStore %py %vy""")
ubo = base.replace('OpDecorate %vertex', """OpDecorate %support_type Block
OpMemberDecorate %support_type 0 Offset 0
OpDecorate %support DescriptorSet 0
OpDecorate %support Binding 0
OpDecorate %vertex""")
ubo = ubo.replace('%in_int =', """%bool = OpTypeBool
%support_type = OpTypeStruct %v4
%uniform_block = OpTypePointer Uniform %support_type
%uniform_float = OpTypePointer Uniform %float
%in_int =""").replace('%main =', '%support = OpVariable %uniform_block Uniform\n%main =')
ubo = ubo.replace('OpStore %pz %adjusted_z', """%flags_ptr = OpAccessChain %uniform_float %support %i0 %i0
%flags = OpLoad %float %flags_ptr
%bits = OpBitcast %int %flags
%mask = OpBitwiseAnd %int %bits %i1
%flip = OpINotEqual %bool %mask %i0
%selected = OpSelect %float %flip %adjusted_z %flags
OpStore %pz %selected""")
early = base.replace('OpStore %px %x', '%unused = OpLoad %float %pz\nOpStore %px %x')
blocks = base.replace('OpStore %px %x', 'OpBranch %body\n%body = OpLabel\nOpStore %px %x')
opcode = base.replace('OpStore %px %x', '%divided = OpFDiv %float %x %one\nOpStore %px %divided')
# A PointSize store followed by unsupported pure arithmetic in an ordinary varying.
vb_v6p = vb.replace('%vertex %out %attribute', '%vertex %out %attribute %payload')
vb_v6p = vb_v6p.replace('OpDecorate %attribute Location 0', 'OpDecorate %attribute Location 0\nOpDecorate %payload Location 1')
vb_v6p = vb_v6p.replace('OpMemberDecorate %per_vertex 0 BuiltIn Position',
                      'OpMemberDecorate %per_vertex 0 BuiltIn Position\nOpMemberDecorate %per_vertex 1 BuiltIn PointSize')
vb_v6p = vb_v6p.replace('OpTypeStruct %v4', 'OpTypeStruct %v4 %float')
vb_v6p = vb_v6p.replace('%main =', '%payload = OpVariable %out_float Output\n%main =')
vb_v6p = vb_v6p.replace('%entry = OpLabel', """%entry = OpLabel
%point_size = OpAccessChain %out_float %out %i1
OpStore %point_size %one""")
vb_v6p = vb_v6p.replace('OpStore %px %vx', """%opaque = OpFDiv %float %vx %one
OpStore %payload %opaque
OpStore %px %vx""")
vb_depends = vb_v6p.replace('OpStore %px %vx', 'OpStore %px %opaque')
fallback_ubo = ubo.replace('OpStore %px %x', '%dx = OpFDiv %float %x %one\nOpStore %px %dx')
variants = {'fallback_ubo': fallback_ubo, 'vb': vb, 'ubo': ubo, 'early': early, 'blocks': blocks, 'opcode': opcode,
            'vb_v6p': vb_v6p, 'vb_depends': vb_depends}
for name, assembly in variants.items():
    (out / f"load_dc_quad_ryu_{name}.vert.spvasm").write_text(assembly)
PY_ASM
for source in "$ryu" "$out"/shaders/load_dc_quad_ryu_*.vert.spvasm; do
    shader="$out/shaders/$(basename "${source%.spvasm}").spv"
    spirv-as --target-env vulkan1.1 "$source" -o "$shader"
    spirv-val --target-env vulkan1.1 "$shader"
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
        -Wl,--wrap=vkCmdBindDescriptorSets -Wl,--wrap=vkCmdEndRenderPass -Wl,--wrap=vkCmdPipelineBarrier -Wl,--wrap=vkQueueSubmit -Wl,--wrap=vkCmdDrawIndexed -Wl,--wrap=vkCmdDrawIndirect \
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
if [[ ${1:-} == --physical ]]; then
    for dq in 0 1; do
        if [[ $dq == 1 ]]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
        for arm in 0 1; do
            log="$out/physical-$dq-$arm.log"
            S2A_LDC_RYU=1 S2A_LDC_V6P=1 S2A_LDC_RASTER=v6s S2A_LDC_REAL_TEST="$arm" \
                S2A_LDC_PIXEL_DUMP="$out/pixels-$dq-$arm.rgba" timeout 90 "$out/test" "$out/shaders" 0 >"$log" 2>&1 ||
                { cat "$log"; exit 1; }
            if grep -E 'Validation Error|VUID-|SYNC-HAZARD-' "$log"; then exit 1; fi
            grep -E '^load-dc Vulkan .*failures=0$' "$log"
            if [[ $arm == 1 ]]; then python3 "$repo/android/tests/vk/load_dc_real_counts.py" "$log"; fi
        done
        cmp "$out/pixels-$dq-0.rgba" "$out/pixels-$dq-1.rgba"
    done
    python3 "$repo/android/tests/vk/load_dc_fallback_compare.py" "$out"
    exit 0
fi
v6r="$out/v6r.log"; v6r_off="$out/v6r-off.log"
for diag in 0 1; do
    log=$v6r_off; if [ "$diag" = 1 ]; then log=$v6r; fi
    S2A_LDC_RASTER=v6r timeout 90 "$out/test" "$out/shaders" "$diag" > "$log" 2>&1 &&
        grep -q 'load-dc Vulkan begins=529 draws=529 loads=529 bytes=67712 flag_reads=1 failures=0$' "$log" &&
        ! grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|^FAIL' "$log" || { cat "$log"; exit 1; }
done
diff -u <(grep '^load-dc pixels' "$v6r_off") <(grep '^load-dc pixels' "$v6r")
! grep -q 'vk-load-dc' "$v6r_off" || { cat "$v6r_off"; exit 1; }
awk '
    /^load-dc raster-case=/ { name = substr($0, index($0, "=") + 1) }
    /vk-load-dc-quad-requested draws=1 actual=1\/128 requested=1\/(96|112) / { requested[name] = $0 }
    /vk-load-dc-quad-requested draws=1 reason=/ { alternate[name] = $0 }
    /vk-load-dc-quad-requested-alias draws=1 reason=/ { alias[name] = $0 }
    /vk-load-dc-quad-fs-transition area=/ { transition[name] = $0 }
    /vk-load-dc-quad-vb-version area=[^ ]+ phase=/ { version[name] = $0 }
    /vk-load-dc-quad-vb-version-producer area=[^ ]+ phase=/ { producer[name] = $0 }
    /vk-load-dc-quad draws=1 parent=513\/65664 bucketed=513\/65664/ { actual[name] = $0 }
    /vk-load-dc-quad-fs-sample area=/ { fs[name] = $0 }
    /vk-load-dc-quad draws=1 parent=1\/128 bucketed=1\/128/ { actual[name] = $0 }
    function expect(name, observed, pattern) {
        if (observed !~ pattern) {
            printf "FAIL v6r %s expected %s, saw %s\n", name, pattern, observed
            failed = 1
        }
    }
    END {
        expect("requested", requested["requested"], "eligible=1/112$")
        expect("requested-actual", actual["requested"], "eligible=0/0$")
        expect("requested-alias", alias["requested"], "reason=disjoint count=1 actual_bytes=128 requested_bytes=112$")
        expect("requested-late", requested["requested-late"], "eligible=0/0$")
        expect("requested-late-phase", version["requested-late"], "area=requested phase=submit reason=pending_write")
        expect("requested-wide", alternate["requested-wide"], "reason=scissor_containment ")
        expect("requested-vp", alternate["requested-vp"], "reason=viewport ")
        expect("pending-transfer", version["pending-transfer"], "area=actual phase=draw reason=pending_write")
        expect("pre-upload", producer["pre-upload"], "producer=cpu_upload order=pre_before_main count=1 bytes=128$")
        expect("requested-late-producer", producer["requested-late"],
               "producer=cpu_upload order=same_cmd_record_after count=1 bytes=112$")
        expect("late-disjoint", actual["late-disjoint"], "eligible=1/128$")
        expect("queue-full", version["queue-full"], "phase=pass_close reason=queue_full count=1 bytes=128$")
        expect("queue-eligible", actual["queue-full"], "eligible=512/65536$")
        expect("fs-r", actual["fs-r"], "eligible=1/128$")
        expect("fs-rg", actual["fs-rg"], "eligible=1/128$")
        expect("fs-rgb", actual["fs-rgb"], "eligible=1/128$")
        expect("fs-rgba", actual["fs-rgba"], "eligible=1/128$")
        expect("fs-v6q-transition", transition["fs-rgba"], "v6q=fragment reason=complete count=1 bytes=128$")
        expect("fs-mask", actual["fs-mask"], "eligible=0/0$")
        expect("fs-rgbx", fs["fs-rgbx"], "format=37 .*required=0xf written=0x7 mask=0x7")
        expect("fs-missing", fs["fs-missing"], "required=0x7 written=0x3")
        expect("fs-blocks", fs["fs-blocks"], "fault=multiple_blocks ")
        expect("fs-dynamic", fs["fs-dynamic"], "fault=access_chain opcode=65 ")
        exit failed
    }' "$v6r" || { cat "$v6r"; exit 1; }
echo 'PASS load-dc requested area, VB version phases, and physical-channel FS outputs'
check_v6s() {
    local v6s=$1
    grep -q '^load-dc Vulkan begins=13 draws=13 loads=13 bytes=1664 flag_reads=1 failures=0$' "$v6s" &&
        ! grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|^FAIL' "$v6s" || { cat "$v6s"; return 1; }
    awk '
        /^load-dc raster-case=/ { name=substr($0, index($0, "=") + 1) }
        /vk-load-dc-quad draws=1 parent=1\/128 bucketed=1\/128/ { actual[name]=$0 }
        /vk-load-dc-quad-requested draws=1 actual=/ { requested[name]=$0 }
        /vb-upload area=.* source_mask=/ { source[name]=$0 }
        /vb-version area=.* reason=upload_/ && !/sample/ { refusal[name]=$0 }
        function check(name, arm, expected) {
            if (arm[name] !~ expected) {
                printf "FAIL v6s %s expected %s, observed %s\n", name, expected, arm[name]
                failed=1
            }
        }
        END {
            check("staging-main", actual, "eligible=1/128$")
            check("staging-main", source, "source_mask=0x4 ")
            check("staging-pre", actual, "eligible=1/128$")
            check("staging-pre", source, "source_mask=0x2 ")
            check("staging-requested", requested, "eligible=1/112$")
            check("staging-unordered", actual, "eligible=0/0$")
            check("staging-unordered", refusal, "reason=upload_order ")
            check("staging-overwritten", actual, "eligible=0/0$")
            check("staging-overwritten", refusal, "reason=upload_changed ")
            check("staging-disjoint", actual, "eligible=1/128$")
            check("staging-accepted", actual, "eligible=1/128$")
            check("staging-accepted", source, "source_mask=0x1 ")
            check("staging-aborted", actual, "eligible=0/0$")
            check("staging-aborted", refusal, "reason=upload_unsubmitted ")
            check("staging-partial", actual, "eligible=0/0$")
            check("staging-partial", refusal, "reason=upload_range ")
            check("fs-join", actual, "eligible=1/128$")
            check("fs-helper", actual, "eligible=1/128$")
            check("fs-skip", actual, "eligible=0/0$")
            check("fs-kill", actual, "eligible=0/0$")
            exit failed
        }' "$v6s" || { cat "$v6s"; return 1; }
}
v6s="$out/v6s-on.log"; v6s_off="$out/v6s-off.log"; v6s_batch="$out/v6s-batch-on.log"
S2A_LDC_RASTER=v6s timeout 90 "$out/test" "$out/shaders" 1 > "$v6s" 2>&1 || { cat "$v6s"; exit 1; }
S2A_LDC_RASTER=v6s timeout 90 "$out/test" "$out/shaders" 0 > "$v6s_off" 2>&1 || { cat "$v6s_off"; exit 1; }
S2A_LDC_RASTER=v6s S2A_LDC_BATCH=1 timeout 90 "$out/test" "$out/shaders" 1 > "$v6s_batch" 2>&1 || { cat "$v6s_batch"; exit 1; }
check_v6s "$v6s"
check_v6s "$v6s_batch"
grep -q '^load-dc Vulkan begins=13 draws=13 loads=13 bytes=1664 flag_reads=1 failures=0$' "$v6s_off"
! grep -qE 'vk-load-dc|Validation Error|VUID-|SYNC-HAZARD-|^FAIL' "$v6s_off" || { cat "$v6s_off"; exit 1; }
diff -u <(grep '^load-dc pixels' "$v6s_off") <(grep '^load-dc pixels' "$v6s")
diff -u <(grep '^load-dc pixels' "$v6s_off") <(grep '^load-dc pixels' "$v6s_batch")
echo 'PASS load-dc staging order and CFG must-write (13 cases, 2496 pixels and 13 physical LOADs per arm, including batched copies)'

for raster in static dynamic; do
    off="$out/raster-$raster-off.log"; on="$out/raster-$raster-on.log"
    for diag in 0 1; do
        log=$off; if [ "$diag" = 1 ]; then log=$on; fi
        S2A_LDC_RASTER=$raster timeout 90 "$out/test" "$out/shaders" "$diag" > "$log" 2>&1 &&
            grep -q '^load-dc Vulkan begins=16 draws=16 loads=16 bytes=2048 flag_reads=1 failures=0$' "$log" &&
            ! grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|^FAIL' "$log" || { cat "$log"; exit 1; }
    done
    diff -u <(grep '^load-dc pixels' "$off") <(grep '^load-dc pixels' "$on")
    ! grep -q 'vk-load-dc' "$off" || { cat "$off"; exit 1; }
    awk -v arm="$raster" '
        /^load-dc raster-case=/ { name = substr($0, index($0, "=") + 1) }
        /vk-load-dc-quad draws=1 parent=1\/128 bucketed=1\/128/ {
            candidate[name]++
            if ($0 ~ /alias_disjoint=1\/128 eligible=1\/128$/) eligible[name]++
        }
        /vk-load-dc-quad-raster draws=1 phase=v6p reason=/ { split($5, f, "="); legacy[name] = f[2] }
        /vk-load-dc-quad-raster draws=1 phase=proof reason=/ { split($5, f, "="); proof[name] = f[2] }
        /vk-load-dc-quad-raster draws=1 parent=1\/128 v6p=1\/128 proof=1\/128$/ { closed[name]++ }
        /vk-load-dc-quad-raster-sample draws=1 phase=proof reason=cull_survives/ {
            eds = arm == "static" ? "eds1=0 eds2=0" : "eds1=1 eds2=1"
            height = name ~ /-neg$/ ? "vp=4,8,8,-4" : "vp=4,4,8,4"
            cull = name ~ /^front-/ ? 1 : 2
            front = name ~ /^(back-neg|fan-neg|front-pos)$/ ? 0 : 1
            if (index($0, eds) && index($0, height) && index($0, "area=4,4,8,4") &&
                index($0, "requested=4,4,8,4") && index($0, "sc=4,4,8,4") &&
                index($0, "known=1 draw_mode=0 discard=0 polygon=0 cull=" cull " front=" front " ")) sampled[name]++
        }
        /vk-load-dc-quad-raster-sample draws=1 phase=proof reason=scissor / &&
            /area=4,4,8,4 requested=4,4,8,4 sc=4,4,7,4 vp=4,4,8,4/ { sampled[name]++ }
        /vk-load-dc-quad-raster-sample draws=1 phase=proof reason=scissor_padding / &&
            /area=4,4,8,4 requested=4,4,7,4 sc=4,4,7,4 vp=4,4,8,4/ { sampled[name]++ }
        /vk-load-dc-quad-raster-sample draws=1 phase=proof reason=viewport / &&
            /area=4,4,8,4 requested=4,4,8,4 sc=4,4,8,4 vp=4,4,7,4/ { sampled[name]++ }
        /vk-load-dc-quad-vb draws=1 reason=covered count=1 bytes=128$/ { vb[name]++ }
        /vk-load-dc-quad-vb draws=1 reason=version count=1 bytes=128$/ { stale[name]++ }
        function verify(name, old, current, good) {
            need_sample = good || name ~ /^(scissor|padding|viewport)$/
            if (candidate[name] != 1 || eligible[name] != good || legacy[name] != old || proof[name] != current ||
                closed[name] != 1 || (good && vb[name] != 1) || (need_sample && sampled[name] != 1) ||
                (name == "late-write" && stale[name] != 1)) {
                printf "FAIL raster %s/%s: expected eligible=%d v6p=%s proof=%s, saw eligible=%d v6p=%s proof=%s\n",
                       arm, name, good, old, current, eligible[name], legacy[name], proof[name]
                fail = 1
            }
        }
        END {
            verify("back-pos", "cull", "cull_survives", 1)
            verify("front-pos", "cull", "cull_survives", 1)
            verify("back-neg", "cull", "cull_survives", 1)
            verify("front-neg", "cull", "cull_survives", 1)
            verify("fan-pos", "cull", "cull_survives", 1)
            verify("fan-neg", "cull", "cull_survives", 1)
            verify("reverse-strip", "cull", "cull_reject", 0)
            verify("reverse-fan", "cull", "cull_reject", 0)
            verify("both", "cull", "cull_reject", 0)
            verify("discard", "rast_discard", "rast_discard", 0)
            verify("line", "poly_mode", "poly_mode", 0)
            verify("scissor", "scissor", "scissor", 0)
            verify("padding", "scissor_padding", "scissor_padding", 0)
            verify("viewport", "viewport", "viewport", 0)
            verify("span", "passed", "quad_span", 0)
            verify("late-write", "cull", "vb_unproved", 0)
            exit fail
        }' "$on" || { cat "$on"; exit 1; }
    echo "PASS load-dc raster $raster: 6 proven cull cases, 10 controls, 3072 pixels per arm, 16 physical LOADs"
done
check() {
    local log=$1
    grep -q '^load-dc Vulkan begins=33 draws=36 loads=34 bytes=13952 flag_reads=1 failures=0$' "$log" &&
    ! grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|^FAIL' "$log"
}
buckets() {
    local log=$1
    test "$(grep -c 'vk-load-dc draws=' "$log")" = 14 &&
    test "$(grep -c 'vk-load-dc physical=34/13952 bucketed=34/13952 unknown_formats=0$' "$log")" = 1 &&
    grep -q 'draws=0 reason=empty count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=non_draw count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=raster_area count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=tests count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=blend count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=write_mask count=2 bytes=1536$' "$log" &&
    grep -q 'draws=1 reason=discard count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=proved count=3 bytes=2304$' "$log" &&
    grep -q 'draws=2+ reason=proved count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=pass_shape_whole count=17 bytes=2176$' "$log" &&
    grep -q 'draws=1 reason=reopen_xfer count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=reopen_area count=1 bytes=768$' "$log" &&
    grep -q 'draws=1 reason=reopen_feedback count=1 bytes=768$' "$log" &&
    grep -q 'draws=2+ reason=pass_shape_whole count=2 bytes=256$' "$log" &&
    grep -q '^\[pass\] vk-load-dc area_proved count=2 bytes=256$' "$log" &&
    grep -q 'vk-load-dc-area draws=1 reason=area_position count=14 bytes=1792$' "$log" &&
    grep -q 'vk-load-dc-area draws=1 reason=area_raster_area count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-area draws=1 reason=area_alias count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-area draws=1 reason=area_proved count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-area draws=2+ reason=area_proved count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-area draws=1 detail=position_quad count=9 bytes=1152$' "$log" &&
    grep -q 'vk-load-dc-area draws=1 detail=position_vs count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-area draws=1 detail=raster_scissor_padding count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-area draws=1 whole=17/2176 bucketed=17/2176 alias_disjoint=1/128$' "$log" &&
    grep -q 'vk-load-dc-area draws=2+ whole=2/256 bucketed=2/256 alias_disjoint=0/0$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 reason=proved count=2 bytes=256$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 reason=position count=2 bytes=256$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 reason=raster_scissor_padding count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 reason=params count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 reason=alias count=3 bytes=384$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 source=vertex_index_or_constant count=7 bytes=896$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 source=vb count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 source=ubo count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 topology=fan count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 first=0 base_instance=0 instances=2+ count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 parent=9/1152 bucketed=9/1152 alias_disjoint=3/384 eligible=5/640$' "$log" &&
    grep -q 'vk-load-dc-other draws=1 shape=indexed_4 count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-other draws=1 shape=indexed_6 count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-other draws=1 shape=indirect count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-other draws=1 shape=other_topo_or_count count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-other draws=1 parent=4/512 bucketed=4/512$' "$log" &&
    grep -q 'vk-load-dc-other draws=2+ shape=nonindexed_6 count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-other draws=2+ parent=1/128 bucketed=1/128$' "$log"
}
log="$out/ryu-vb-v6p.log"
S2A_LDC_V6P=1 timeout 90 "$out/test" "$out/shaders" 1 > "$log" 2>&1 &&
    check "$log" &&
    grep -q 'vk-load-dc-quad draws=1 source=vb count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-quad-vb draws=1 reason=covered count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-quad-alias draws=1 reason=disjoint count=3 bytes=384$' "$log" ||
    { cat "$log"; echo 'FAIL: Ryujinx PointSize + varying SSA + actual VB and alias proof'; exit 1; }
echo 'PASS load-dc actual VB coverage and disjoint resources'

for arm in pending pending-publish late short depends; do
    case "$arm" in
        pending|pending-publish|late) expected='vk-load-dc-quad-vb draws=1 reason=version count=1 bytes=128$' ;;
        short) expected='vk-load-dc-quad-vb draws=1 reason=binding count=1 bytes=128$' ;;
        depends) expected='vk-load-dc-quad-unknown draws=1 sample_reason=unsupported_opcode opcode=136 ' ;;
    esac
    log="$out/ryu-vb-$arm.log"
    S2A_LDC_V6P="$arm" timeout 90 "$out/test" "$out/shaders" 1 > "$log" 2>&1 &&
        check "$log" && grep -q "$expected" "$log" &&
        ! grep -q 'vk-load-dc-quad-vb draws=1 reason=covered' "$log" &&
        grep -q 'vk-load-dc-quad-vb draws=1 parent=9/1152 bucketed=9/1152$' "$log" &&
        grep -q 'vk-load-dc-quad-alias draws=1 parent=9/1152 bucketed=9/1152$' "$log" ||
        { cat "$log"; echo "FAIL: actual VB control $arm"; exit 1; }
    diff -u <(grep '^load-dc pixels' "$out/ryu-vb-v6p.log") <(grep '^load-dc pixels' "$log")
done
echo 'PASS load-dc VB controls: pending write, late write, short bound range, opaque position'


for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    for diag in 0 1; do
        log="$out/dq$dq-on$diag.log"
        timeout 90 "$out/test" "$out/shaders" "$diag" > "$log" 2>&1 &&
            check "$log" || { cat "$log"; exit 1; }
        grep -E '^device:|^validation layer:|^load-dc Vulkan ' "$log"
    done
    off="$out/dq$dq-on0.log"; on="$out/dq$dq-on1.log"
    ! grep -q 'vk-load-dc\|vk-pass-io' "$off" || { cat "$off"; exit 1; }
    buckets "$on" || { cat "$on"; exit 1; }
    diff -u <(grep '^load-dc pixels' "$off") <(grep '^load-dc pixels' "$on")
    grep -E 'vk-load-dc(-area|-quad|-other)? ' "$on"
    echo "PASS load-dc diag DQ=$dq: 34 physical loads, 13952 bytes, 6528 pixels per arm, identical commands, validation clean"
done

# 同一绘制走 Ryujinx 生产的 Position 分量读写和深度修正形态。
unset S2A_TEST_NVK_DQ
log="$out/ryu.log"
S2A_LDC_RYU=1 timeout 90 "$out/test" "$out/shaders" 1 > "$log" 2>&1 &&
    check "$log" && buckets "$log" ||
    { cat "$log"; echo 'FAIL: Ryujinx Position component stores and depth correction lost the quad certificate'; exit 1; }
diff -u <(grep '^load-dc pixels' "$out/dq0-on1.log") <(grep '^load-dc pixels' "$log")
echo 'PASS load-dc Ryujinx Position components, vertex input and uniform depth correction'

# 每个错误形态只替换同一四顶点着色器；原始图像和物理 LOAD 仍一致。
for arm in early blocks opcode; do
    case "$arm" in
        early) reason=unwritten_position; opcode=61; words=4; storage=3 ;;
        blocks) reason=multiple_blocks; opcode=248; words=2; storage=65535 ;;
        opcode) reason=unsupported_opcode; opcode=136; words=5; storage=65535 ;;
    esac
    log="$out/ryu-$arm.log"
    S2A_LDC_RYU="$arm" timeout 90 "$out/test" "$out/shaders" 1 > "$log" 2>&1 &&
        check "$log" &&
        grep -q 'vk-load-dc-quad draws=1 source=unknown count=1 bytes=128$' "$log" &&
        grep -q "vk-load-dc-quad-unknown draws=1 reason=$reason count=1 bytes=128$" "$log" &&
        grep -Eq "vk-load-dc-quad-unknown draws=1 sample_reason=$reason opcode=$opcode words=$words storage_class=$storage word_offset=[1-9][0-9]* .*module=[0-9a-f]{64} count=1 bytes=128$" "$log" &&
        grep -q 'vk-load-dc-quad-unknown draws=1 parent=1/128 bucketed=1/128 sampled=1/128 overflow=0/0$' "$log" ||
        { cat "$log"; echo "FAIL: Ryujinx quad first rejection $arm evidence missing"; exit 1; }
    diff -u <(grep '^load-dc pixels' "$out/dq0-on1.log") <(grep '^load-dc pixels' "$log")
done
echo 'PASS load-dc Ryujinx first rejection: unwritten Position, multiple blocks, unsupported opcode'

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
    grep -q 'vk-load-dc physical=34/13952 bucketed=34/13952 unknown_formats=0$' "$log" &&
    ! grep -qE 'vk-load-dc draws=[^ ]+ reason=proved|reason=area_proved' "$log" &&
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
    '    if (ci.format == VK_FORMAT_R8G8B8A8_UNORM && !getenv("S2A_LDC_IDENTITY") &&\n'
    '        (!getenv("S2A_LDC_INPUT_ONLY") || (ci.extent.width == 1 && ci.extent.height == 1)))\n'
    '        ci.flags |= VK_IMAGE_CREATE_ALIAS_BIT;\n' + anchor))
pass_io = source.with_name('backend_vulkan_pass_io.inc')
output.with_name(pass_io.name).write_bytes(pass_io.read_bytes())
load_dc = source.with_name('backend_vulkan_load_dc.inc').read_text()
anchor = '    return load_dc_dense_tex(t) && load_dc_memory_disjoint(c, t->image, t->memory);'
assert load_dc.count(anchor) == 1
load_dc = load_dc.replace(anchor, '''    if (!load_dc_dense_tex(t)) return 0;
    const char *identity = getenv("S2A_LDC_IDENTITY");
    return load_dc_memory_disjoint(c,
        identity && !strcmp(identity, "image") ? c->pass_tex[0]->image : t->image,
        identity && !strcmp(identity, "memory") ? c->pass_tex[0]->memory : t->memory);''')
anchor = '        if (!load_dc_memory_disjoint(c, VK_NULL_HANDLE, b.buf->memory)) return LDC_QALIAS_VB_ATTACHMENT;'
assert load_dc.count(anchor) == 1
output.with_name('backend_vulkan_load_dc.inc').write_text(load_dc.replace(anchor, """        const char *identity = getenv("S2A_LDC_IDENTITY");
        const VkDeviceMemory memory = identity && !strcmp(identity, "vertex") ? c->pass_tex[0]->memory : b.buf->memory;
        if (!load_dc_memory_disjoint(c, VK_NULL_HANDLE, memory)) return LDC_QALIAS_VB_ATTACHMENT;"""))
PY
src[1]="$alias_mutant/backend_vulkan.c"
build_test
log="$out/alias.log"
timeout 90 "$out/test" "$out/shaders" 1 > "$log" 2>&1 &&
    check "$log" &&
    grep -q 'draws=1 reason=pass_shape_whole count=17 bytes=2176$' "$log" &&
    grep -q 'area_proved count=0 bytes=0$' "$log" &&
    grep -q 'draws=1 reason=alias count=3 bytes=2304$' "$log" &&
    grep -q 'vk-load-dc-area draws=1 reason=area_alias count=2 bytes=256$' "$log" &&
    grep -q 'vk-load-dc-area draws=1 whole=17/2176 bucketed=17/2176 alias_disjoint=0/0$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 parent=9/1152 bucketed=9/1152 alias_disjoint=0/0 eligible=0/0$' "$log" &&
    grep -q 'vk-load-dc physical=34/13952 bucketed=34/13952 unknown_formats=0$' "$log" || { cat "$log"; exit 1; }
echo 'PASS load-dc alias flag: partial candidate withdrawn, pixels and totals unchanged'

# 独立撤去采样输入的非别名证据。ID 对照只改诊断比较入参，不让 Vulkan 实际绑定别名内存。
for arm in input-flag image memory; do
    log="$out/alias-$arm.log"
    if [ "$arm" = input-flag ]; then ctl=(S2A_LDC_INPUT_ONLY=1); else ctl=("S2A_LDC_IDENTITY=$arm"); fi
    env "${ctl[@]}" timeout 90 "$out/test" "$out/shaders" 1 > "$log" 2>&1 &&
        check "$log" &&
        grep -q 'vk-load-dc area_proved count=2 bytes=256$' "$log" &&
        grep -q 'vk-load-dc-area draws=1 reason=area_alias count=1 bytes=128$' "$log" &&
        grep -q 'vk-load-dc-area draws=1 whole=17/2176 bucketed=17/2176 alias_disjoint=0/0$' "$log" &&
        grep -q 'vk-load-dc-quad draws=1 parent=9/1152 bucketed=9/1152 alias_disjoint=2/256 eligible=4/512$' "$log" ||
        { cat "$log"; exit 1; }
done
echo 'PASS load-dc resource alias controls: sampled image flag, same image, same memory'

log="$out/alias-vertex.log"
S2A_LDC_IDENTITY=vertex timeout 90 "$out/test" "$out/shaders" 1 > "$log" 2>&1 &&
    check "$log" &&
    grep -q 'vk-load-dc-quad-vb draws=1 reason=covered count=1 bytes=128$' "$log" &&
    grep -q 'vk-load-dc-quad-alias draws=1 reason=vb_attachment count=2 bytes=256$' "$log" &&
    grep -q 'vk-load-dc-quad draws=1 parent=9/1152 bucketed=9/1152 alias_disjoint=1/128 eligible=3/384$' "$log" ||
    { cat "$log"; echo 'FAIL: same allocation must reject independent VB alias witness'; exit 1; }
echo 'PASS load-dc VB alias control: same allocation rejects both position and varying fetch'

# 绕序通过也必须独立证明 VB 分配与附件不相交。
log="$out/raster-alias-vertex.log"
S2A_LDC_RASTER=dynamic S2A_LDC_IDENTITY=vertex timeout 90 "$out/test" "$out/shaders" 1 > "$log" 2>&1 &&
    grep -q '^load-dc Vulkan begins=16 draws=16 loads=16 bytes=2048 flag_reads=1 failures=0$' "$log" &&
    ! grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|^FAIL|eligible=1/128' "$log" &&
    test "$(grep -c 'vk-load-dc-quad-raster draws=1 phase=proof reason=cull_survives count=1 bytes=128$' "$log")" = 6 &&
    test "$(grep -c 'vk-load-dc-quad-alias draws=1 reason=vb_attachment count=1 bytes=128$' "$log")" = 6 ||
    { cat "$log"; echo 'FAIL: surviving triangles still require a separate VB alias proof'; exit 1; }
diff -u <(grep '^load-dc pixels' "$out/raster-dynamic-on.log") <(grep '^load-dc pixels' "$log")
echo 'PASS load-dc raster alias control: all 6 surviving cull cases rejected after VB allocation collision'

log="$out/v6r-alias.log"
S2A_LDC_RASTER=v6r S2A_LDC_IDENTITY=vertex timeout 90 "$out/test" "$out/shaders" 1 > "$log" 2>&1 &&
    ! grep -qE 'Validation Error|VUID-|SYNC-HAZARD-|^FAIL' "$log" &&
    grep -q 'load-dc Vulkan begins=529 draws=529 loads=529 bytes=67712 flag_reads=1 failures=0$' "$log" &&
    grep -q 'vk-load-dc-quad-requested-vb draws=1 reason=covered count=1 actual_bytes=128 requested_bytes=112$' "$log" &&
    grep -q 'vk-load-dc-quad-requested-alias draws=1 reason=vb_attachment count=1 actual_bytes=128 requested_bytes=112$' "$log" &&
    ! grep -qE 'vk-load-dc-quad-requested draws=1 .*eligible=[1-9]' "$log" ||
    { cat "$log"; echo 'FAIL: requested proof must honor the independent VB alias gate'; exit 1; }
diff -u <(grep '^load-dc pixels' "$v6r") <(grep '^load-dc pixels' "$log")
echo 'PASS load-dc requested alias control: coverage retained, eligible withdrawn, Vulkan LOADs unchanged'
