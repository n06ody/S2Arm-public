#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""换管线按位清池绑定表（nvn_vk_pool_bind_mask.h）的点变异。

正对照：t_nvn_vk_pool_bind_mask 绿。三个变异体在 build/ 下的副本里重编头文件：
  整表清（旧行为，碰未置位槽）、不清槽、清了槽不清 mask，单测必须红。
源码树不动。

用法：python3 nvn_vk_pool_bind_mask_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / 'build/nvn-vk-pool-bind-mask-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
HEADER = ROOT / 'android/native/nvn/nvn_vk_pool_bind_mask.h'
TEST = ROOT / 'android/tests/nvn_vk_pool_bind_mask_test.c'

DROP_LOOP = '''        uint64_t m = mask[st];
        while (m) {
            const unsigned e = (unsigned)__builtin_ctzll(m);
            m &= m - 1;
            slots[st][e] = NULL;
            n++;
        }
        mask[st] = 0;'''
FULL_CLEAR = '''        for (unsigned e = 0; e < 64; e++) if (slots[st][e]) { slots[st][e] = NULL; n++; }
        mask[st] = 0;'''
NO_SLOT = '''        uint64_t m = mask[st];
        while (m) {
            const unsigned e = (unsigned)__builtin_ctzll(m);
            m &= m - 1;
            n++;
        }
        mask[st] = 0;'''
NO_MASK = '''        uint64_t m = mask[st];
        while (m) {
            const unsigned e = (unsigned)__builtin_ctzll(m);
            m &= m - 1;
            slots[st][e] = NULL;
            n++;
        }'''


def mutate(src, old, new, name):
    if src.count(old) != 1:
        raise SystemExit('%s：变异锚点不唯一（%d 处）' % (name, src.count(old)))
    return src.replace(old, new)


def build_run(name, header_src, strict=True):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    (d / 'nvn_vk_pool_bind_mask.h').write_text(header_src, encoding='utf-8')
    exe = d / 't'
    flags = ['-std=c11', '-Wall', '-Wextra', *(['-Werror'] if strict else ['-w']),
             '-I' + str(ROOT / 'runtime/include'), '-I' + str(d),
             '-I' + str(ROOT / 'android/native/nvn'), '-I' + str(ROOT / 'graphics/nvn/gfx/nvn'),
             '-I' + str(ROOT / 'graphics/nvn/gfx/nvn/include')]
    subprocess.run([CC, *flags, '-o', str(exe), str(TEST)], check=True, cwd=ROOT)
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=60)


def main():
    base = HEADER.read_text(encoding='utf-8')
    pos = build_run('positive', base)
    if pos.returncode or '0 项红' not in pos.stdout:
        raise SystemExit('正对照没过\n' + pos.stdout[-2000:] + pos.stderr[-1000:])
    print('正对照：t_nvn_vk_pool_bind_mask 绿', flush=True)
    print('【负对照开始】', flush=True)
    mutants = [
        ('整表清（旧行为）', DROP_LOOP, FULL_CLEAR, 'slots[0][1] == SLOT(0, 1)'),
        ('不清槽', DROP_LOOP, NO_SLOT, 'slots[st][which[st][k]] == NULL'),
        ('清了槽不清 mask', DROP_LOOP, NO_MASK, 'mask[st] == 0'),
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
    print('PASS: 换管线按位清池绑定表共 %d 个变异体全部被单测拦住' % len(mutants))


main()
