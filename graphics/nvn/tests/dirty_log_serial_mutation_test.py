#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""脏页日志事件序号（nvn_dirty_log_serial）的点变异。

正对照：t_dirty_log 整套绿。每个变异体在 build/ 下的副本里重编 nvn_dirty.c：
  恒返 0 / 总是 settled=1 / pub 在 ser 前加 / 不发布 pub，
  t_dirty_log 的序号断言必须红。源码树不动。

用法：python3 dirty_log_serial_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/dirty-log-serial-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
DIRTY = 'graphics/nvn/gfx/nvn/nvn_dirty.c'
TEST = 'graphics/nvn/tests/t_dirty_log.c'
FLAGS = ['-O1', '-g', '-Wall', '-Wextra', '-Werror', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_DIRTY_LOG',
         '-I' + str(ROOT / 'runtime/include'), '-I' + str(ROOT / 'graphics/nvn/gfx/nvn')]

SERIAL_FN = '''uint64_t nvn_dirty_log_serial(int *settled) {
    uint64_t s1, pub, s2;
    do {
        s1 = atomic_load_explicit(&g_log_ser, memory_order_acquire);
        pub = atomic_load_explicit(&g_log_pub, memory_order_acquire);
        s2 = atomic_load_explicit(&g_log_ser, memory_order_acquire);
    } while (s1 != s2);
    if (settled) *settled = pub == s2;
    return s2;
}'''
SER = '    atomic_fetch_add_explicit(&g_log_ser, 1, memory_order_acq_rel);'
PUB = '    atomic_fetch_add_explicit(&g_log_pub, 1, memory_order_release);'


def mutate(source, old, new, name):
    if source.count(old) != 1:
        raise SystemExit('%s：变异锚点不唯一或不存在（%d 处）：%r' % (name, source.count(old), old[:90]))
    return source.replace(old, new)


def build_run(name, dirty_src, strict=True):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    src = d / 'nvn_dirty.c'
    src.write_text(dirty_src, encoding='utf-8')
    exe = d / 't'
    flags = FLAGS if strict else [*FLAGS, '-w']
    subprocess.run([CC, *flags, '-o', str(exe), str(ROOT / TEST), str(src), '-lpthread'], check=True, cwd=ROOT)
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=120)


def main():
    base = (ROOT / DIRTY).read_text(encoding='utf-8')
    pos = build_run('positive', base)
    if pos.returncode:
        raise SystemExit('正对照没过\n' + pos.stdout[-3000:] + pos.stderr[-1000:])
    if '0 项红' not in pos.stdout:
        raise SystemExit('正对照没打出「0 项红」\n' + pos.stdout[-1500:])
    print('正对照：t_dirty_log 绿', flush=True)
    print('【负对照开始】', flush=True)

    mutants = [
        ('恒返 0 / settled=1（线上旧行为）', SERIAL_FN, 'uint64_t nvn_dirty_log_serial(int *settled) { if (settled) *settled = 1; return 0; }',
         'st == 1 && s_after > s_idle'),
        ('总是 settled=1', SERIAL_FN,
         SERIAL_FN.replace('if (settled) *settled = pub == s2;', 'if (settled) *settled = 1;'),
         'st == 0 && s_mid > s_after'),
        ('pub 在 ser 前加', None, None, 'st == 0 && s_mid > s_after'),
        ('不发布 pub', None, None, 'st == 1'),
    ]

    for idx, (name, old, new, want) in enumerate(mutants):
        if name == 'pub 在 ser 前加':
            code = mutate(base, SER, SER + '\n' + PUB, name)
            code = mutate(code, PUB + '\n}', '\n}', name)
        elif name == '不发布 pub':
            code = mutate(base, PUB + '\n}', '}', name)
        else:
            code = mutate(base, old, new, name)
        r = build_run('m%d' % idx, code, strict=False)
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        if want not in r.stdout:
            reds = [l for l in r.stdout.splitlines() if 'FAIL' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:8])))
        print('  %s：已拦住（红在「%s」）' % (name, want), flush=True)

    print('【负对照结束】', flush=True)
    print('PASS: 日志事件序号共 %d 个变异体全部被单测拦住' % len(mutants))


main()
