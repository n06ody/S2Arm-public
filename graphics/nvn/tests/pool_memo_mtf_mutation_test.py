#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""池备忘 MTF（rp_entry.c pool_find_memo）的点变异。

正对照：t_nvn_replay 整套绿。变异体去掉「命中前移一步」，16 槽填满后
反复查槽 0/5/11/14 的 4 个热池，平均探测步数回到 >4，t_pool_memo_mtf 必红。
源码树不动。

用法：python3 pool_memo_mtf_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/pool-memo-mtf-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
ENTRY = 'graphics/nvn/replay/rp_entry.c'
CORE = [*('graphics/nvn/replay/' + x for x in (
    'rp_exec.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c',
    'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'rp_draw.c', 'rp_split.c', 'nvn_unimpl.c')),
    'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
TESTS = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c']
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
        if x == ENTRY:
            continue
        o = BASE / (Path(x).stem + '.o')
        subprocess.run([CC, *FLAGS, '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
        OBJ[x] = str(o)


def run(name, code, strict=False):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    src = d / 'rp_entry.c'
    src.write_text(code, encoding='utf-8')
    o = d / 'rp_entry.o'
    subprocess.run([CC, *FLAGS, *(['-w'] if not strict else []), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    subprocess.run([CC, *[v for k, v in OBJ.items()], str(o), *LINK, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=180)


MOVE = '''        if (i) {   // 前移一步：反复命中后热工作集自然聚到槽 0..3，扫描从 0 起、无取模
            const pool_memo hit = *m; *m = t->memo[i - 1]; t->memo[i - 1] = hit; m = &t->memo[i - 1];
        }'''
NO_MOVE = '        /* 变异：命中不前移 */'


def main():
    base = (ROOT / ENTRY).read_text(encoding='utf-8')
    build_base()
    pos = run('positive', base, strict=True)
    if pos.returncode or '0 项红' not in pos.stdout:
        raise SystemExit('正对照没过\n' + pos.stdout[-3000:] + pos.stderr[-1000:])
    print('正对照：t_nvn_replay 绿', flush=True)
    if base.count(MOVE) != 1:
        raise SystemExit('变异锚点不唯一（%d 处）' % base.count(MOVE))
    r = run('m0', base.replace(MOVE, NO_MOVE))
    if r.returncode == 0:
        raise SystemExit('去掉前移：变异体居然通过了')
    if 'steps <= lookups * 4' not in r.stdout:
        reds = [l for l in r.stdout.splitlines() if '【红】' in l][:8]
        raise SystemExit('去掉前移：红在别处\n' + '\n'.join(reds))
    print('  去掉命中前移：已拦住（红在 steps <= lookups * 4）', flush=True)
    print('PASS: 池备忘 MTF 变异被 t_pool_memo_mtf 拦住')


main()
