#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""每笔 resolve 的地址换算 / 序号查存储备忘（C 波方案 2）的点变异。

正对照：t_nvn_res 整套绿。每个变异体在 build/ 下的副本里重编 rp_buf_alias.inc 或 rp_res.c：
  别名备忘少比代际 / 长度，序号备忘少比 g_ser_gen，t_res_resolve_memos 的对应断言必须红。
源码树不动。

用法：python3 resolve_memo_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/resolve-memo-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')

ALIAS = 'graphics/nvn/replay/rp_buf_alias.inc'
BUF = 'graphics/nvn/replay/rp_buf.c'
RES = 'graphics/nvn/replay/rp_res.c'
CORE = [*('graphics/nvn/replay/' + x for x in (
    'rp_exec.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c',
    'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'rp_draw.c', 'rp_split.c', 'nvn_unimpl.c')),
    'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
TESTS = ['graphics/nvn/tests/t_nvn_res.c', 'graphics/nvn/tests/nvn_clear_view_unused.c']
FLAGS = ['-O1', '-g', '-Wall', '-Wextra', '-Werror', '-std=c11', '-D_DEFAULT_SOURCE',
         '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_TEST_SEL_MEMO',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include',
                                          'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
LINK = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'],
                      check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
BASE = OUT / 'base'
BASE.mkdir(exist_ok=True)
OBJ = {}


def build_base():
    for x in [*CORE, *TESTS]:
        o = BASE / (Path(x).stem + '.o')
        subprocess.run([CC, *FLAGS, '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
        OBJ[x] = str(o)


def run(name, target, code, extra=None, strict=False):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    src = d / Path(target).name
    src.write_text(code, encoding='utf-8')
    if extra:
        for fn, text in extra.items():
            (d / fn).write_text(text, encoding='utf-8')
    o = d / (Path(target).stem + '.o')
    subprocess.run([CC, *FLAGS, *(['-w'] if not strict else []), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    parts = [v for k, v in OBJ.items() if k != target]
    subprocess.run([CC, *parts, str(o), *LINK, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe), '--resolve-memos'], capture_output=True, text=True, cwd=ROOT, timeout=120)


ALIAS_COND = 'if (e->gen == gen && e->addr == addr && e->len == len) { g_alias_memo.hits++; return e->phys; }'
SERIAL_COND = 'if (e->gen == gen && e->serial == serial) { g_serial_memo.hits++; return e->x; }'

MUTANTS = [
    ('别名备忘忽略表代际', BUF,
     ALIAS_COND, 'if (e->addr == addr && e->len == len) { g_alias_memo.hits++; return e->phys; }',
     'rp_alias_test_resolve(virt + 0x100, 0x40) == phys + 0x4100'),
    ('别名备忘忽略长度', BUF,
     ALIAS_COND, 'if (e->gen == gen && e->addr == addr) { g_alias_memo.hits++; return e->phys; }',
     'h1 == hz && l1 == lz + 2'),
    ('序号备忘忽略 g_ser_gen', RES,
     SERIAL_COND, 'if (e->serial == serial) { g_serial_memo.hits++; return e->x; }',
     'rp_serial_test_resolve(t.serial) == NULL'),
]


def main():
    base_alias = (ROOT / ALIAS).read_text(encoding='utf-8')
    base_buf = (ROOT / BUF).read_text(encoding='utf-8')
    base_res = (ROOT / RES).read_text(encoding='utf-8')
    build_base()

    pos = run('positive', BUF, base_buf, extra={'rp_buf_alias.inc': base_alias}, strict=True)
    if pos.returncode or '0 项红' not in pos.stdout:
        raise SystemExit('正对照没过\n' + pos.stdout[-3000:] + pos.stderr[-1000:])
    print('正对照：t_nvn_res 绿', flush=True)
    print('【负对照开始】', flush=True)

    for i, (name, target, old, new, want) in enumerate(MUTANTS):
        if target == BUF:
            if base_alias.count(old) != 1:
                raise SystemExit('%s：变异锚点不唯一（%d 处）' % (name, base_alias.count(old)))
            r = run('m%d' % i, BUF, base_buf,
                    extra={'rp_buf_alias.inc': base_alias.replace(old, new)})
        else:
            if base_res.count(old) != 1:
                raise SystemExit('%s：变异锚点不唯一（%d 处）' % (name, base_res.count(old)))
            r = run('m%d' % i, RES, base_res.replace(old, new))
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        if want not in r.stdout:
            reds = [l for l in r.stdout.splitlines() if '【红】' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:8])))
        print('  %s：已拦住（红在「%s」）' % (name, want), flush=True)

    print('【负对照结束】', flush=True)
    print('PASS: 每笔 resolve 地址 / 序号备忘共 %d 个变异体全部被单测拦住' % len(MUTANTS))


main()
