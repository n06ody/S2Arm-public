#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""整池数组阶段沿用（C1，rp_draw.c / rp_res.c）的点变异。

正对照：t_nvn_res（带 -DS2A_TEST_POOL_UID）整套绿。每个变异体在 build/ 下的副本里重编：
  ① 漏查管线变化；② 漏查换段；③ 只比指针不比 uid；④ 增量新表不换 uid；⑤ 超表上限未回退。
对应用例必须红在指定断言。源码树不动。

用法：python3 pool_stage_reuse_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/pool-stage-reuse-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
DRAW = 'graphics/nvn/replay/rp_draw.c'
RES = 'graphics/nvn/replay/rp_res.c'
TEST = 'graphics/nvn/tests/t_nvn_res.c'

core = [*('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
        'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
srcs = [TEST, 'graphics/nvn/tests/nvn_clear_view_unused.c', DRAW, RES, *core]
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_TEST_POOL_UID',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
objs = {}


def obj(x):
    o = OUT / ('obj_%s.o' % Path(x).stem)
    subprocess.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
    return str(o)


def run(name, target, code):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / Path(target).name; src.write_text(code, encoding='utf-8')
    o = d / (Path(target).stem + '.o')
    subprocess.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    parts = []
    for k in (DRAW, RES):
        if k == target:
            parts.append(str(o))
        else:
            bo = d / (Path(k).stem + '_base.o')
            subprocess.run([CC, *flags, '-Werror', '-c', str(ROOT / k), '-o', str(bo)], check=True, cwd=ROOT)
            parts.append(str(bo))
    exe = d / 't'
    keep = [v for k, v in objs.items() if k not in (DRAW, RES, TEST)]
    subprocess.run([CC, *keep, objs[TEST], *parts, *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=180)


PIPE = '            else if (g_lb[pi].npool && (g_lb[pi].pipe != g_pipe || g_lb[pi].pipe_gen != g_pipe_gen)) why = RP_PERF_KEEP_F_PIPESET;'
SEG = '            else if (g_lb[pi].seg != rp_seg_serial()) why = RP_PERF_KEEP_F_SEG;'
UIDCMP = '                found = g_lb[pi].pool_t[k] == g_ptd[pr][i] && g_lb[pi].pool_uid[k] == g_ptd_uid[pr][i];'
DELTAUID = '        p->uid = __atomic_add_fetch(&g_pool_uid, 1, __ATOMIC_RELAXED);'
OKOVER = 'g_lb[pi].ok = !has_tbuf && !g_ind_drv_ok[st] && !pool_overflow;'
FOUND = '            if (!found) return 0;\n            break; }'
POOLOVER = '            if (g_lb[pi].pool_overflow) return 0;'
mutations = [
    ('漏查管线变化', DRAW, [(PIPE, '            else if (0 && g_lb[pi].npool && (g_lb[pi].pipe != g_pipe || g_lb[pi].pipe_gen != g_pipe_gen)) why = RP_PERF_KEEP_F_PIPESET;')], 'pb == 2'),
    ('漏查换段', DRAW, [(SEG, '            else if (0 && g_lb[pi].seg != rp_seg_serial()) why = RP_PERF_KEEP_F_SEG;')], 'g_pool_binds - pb0 == 2'),
    ('只比指针不比 uid', DRAW, [(UIDCMP, '                found = g_lb[pi].pool_t[k] == g_ptd[pr][i];')], 'pb == 2'),
    ('增量新表不换 uid', RES, [(DELTAUID, '        (void)0;')], 'u2 != u1'),
    ('超表上限未回退', DRAW, [(OKOVER, 'g_lb[pi].ok = !has_tbuf && !g_ind_drv_ok[st];'), (POOLOVER, '            (void)0;'), (FOUND, '            if (!found && i < RP_POOL_LB_MAX) return 0;\n            break; }')], 'g_pool_binds - pb0 == 9'),
]


def main():
    for x in srcs:
        if x not in (DRAW, RES):
            objs[x] = obj(x)
    base = {DRAW: (ROOT / DRAW).read_text(encoding='utf-8'), RES: (ROOT / RES).read_text(encoding='utf-8')}
    pos = run('positive', DRAW, base[DRAW])   # 正对照：两个源都用原样（run 里对 target 之外用 objs；正对照单独编译两份）
    if pos.returncode:
        raise SystemExit('正对照没过\n' + pos.stdout[-3000:] + pos.stderr[-1000:])
    print('正对照：t_nvn_res 绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, target, reps, want) in enumerate(mutations):
        code = base[target]
        for old, new in reps:
            if code.count(old) != 1:
                raise SystemExit('%s：变异锚点不唯一（%d 处）\n%s' % (name, code.count(old), old[:100]))
            code = code.replace(old, new)
        r = run('m%d' % i, target, code)
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        if want not in r.stdout:
            reds = [l for l in r.stdout.splitlines() if '【红】' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:8])))
        print('  %s：已拦住（红在「%s」）' % (name, want), flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 整池数组阶段沿用共 %d 个变异体全部被单测拦住' % len(mutations))


main()
