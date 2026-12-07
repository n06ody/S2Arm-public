#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""反馈环附件 image 布隆位（nvn_vk_att_mask.h）的点变异。

正对照：t_nvn_vk_att_mask 绿。两个变异体在 build/ 下的副本里重编头文件：
  删过滤（恒真）→ 空掩码也答「在」，过滤失效必红；
  错掩码（恒 0）→ 附件也答「不在」，假阴性必红。
源码树不动。

用法：python3 nvn_vk_att_mask_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / 'build/nvn-vk-att-mask-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
HEADER = ROOT / 'android/native/nvn/nvn_vk_att_mask.h'
TEST = ROOT / 'android/tests/nvn_vk_att_mask_test.c'
MAYBE = '    return (mask & nvn_vk_att_img_bit(img)) != 0;'
BIT = '    return UINT64_C(1) << ((((img >> 4) * UINT64_C(0x9E3779B97F4A7C15)) >> 58) & 63);'
STAGE = '    return (stage_mask & att_mask) != 0;'


def build_run(name, header_src, strict=True):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    (d / 'nvn_vk_att_mask.h').write_text(header_src, encoding='utf-8')
    exe = d / 't'
    flags = ['-std=c11', '-Wall', '-Wextra', *(['-Werror'] if strict else ['-w']), '-I' + str(ROOT / 'runtime/include'),
             '-I' + str(d), '-I' + str(ROOT / 'android/native/nvn')]
    subprocess.run([CC, *flags, '-o', str(exe), str(TEST)], check=True, cwd=ROOT)
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=60)


def mutate(src, old, new, name):
    if src.count(old) != 1:
        raise SystemExit('%s：变异锚点不唯一（%d 处）' % (name, src.count(old)))
    return src.replace(old, new)


def main():
    base = HEADER.read_text(encoding='utf-8')
    pos = build_run('positive', base)
    if pos.returncode or '0 项红' not in pos.stdout:
        raise SystemExit('正对照没过\n' + pos.stdout[-2000:] + pos.stderr[-1000:])
    print('正对照：t_nvn_vk_att_mask 绿', flush=True)
    print('【负对照开始】', flush=True)
    mutants = [
        ('删过滤：恒真', MAYBE, '    return 1;', '!nvn_vk_att_img_maybe(0, att[0])'),
        ('错掩码：恒 0', BIT, '    return 0;', 'nvn_vk_att_img_maybe(mask, att[i])'),
        ('阶段过滤：恒 0', STAGE, '    return 0;', 'nvn_vk_att_stage_maybe(one, one)'),
        ('阶段过滤：恒真', STAGE, '    return 1;', '!nvn_vk_att_stage_maybe(0, one)'),
    ]
    for i, (name, old, new, want) in enumerate(mutants):
        r = build_run('m%d' % i, mutate(base, old, new, name), strict=False)
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        if want not in r.stdout:
            reds = [l for l in r.stdout.splitlines() if 'FAIL' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:8])))
        print('  %s：已拦住（红在「%s」）' % (name, want), flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 反馈环附件布隆位共 %d 个变异体全部被单测拦住' % len(mutants))


main()
