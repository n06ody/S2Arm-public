#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""程序静态事实预计算（rp_draw.c rp_prog_facts_update）的点变异。

正对照：t_nvn_replay 与 t_nvn_res 整套绿。每个变异体在 build/ 下的副本里重编 rp_draw.c：
  少算着色器写 / 少记 SBUFP 项 / 少记 IMG 可写项 / 少算前光栅说不清的写 / 表满不标 overflow，
  对应单测必须红在指定断言。
源码树不动。

用法：python3 prog_facts_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/prog-facts-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
DRAW = 'graphics/nvn/replay/rp_draw.c'

core = [*('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
        'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
srcs = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/t_nvn_res.c', 'graphics/nvn/tests/nvn_clear_view_unused.c', *core]
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
objs = {}


def obj(x):
    o = OUT / ('obj_%s.o' % Path(x).stem)
    subprocess.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
    return str(o)


REPLAY_TEST = 'graphics/nvn/tests/t_nvn_replay.c'
RES_TEST = 'graphics/nvn/tests/t_nvn_res.c'


def run(name, code, tests):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / 'rp_draw.c'; src.write_text(code, encoding='utf-8')
    o = d / 'rp_draw.o'
    subprocess.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    keep = [v for k, v in objs.items() if k not in (DRAW, REPLAY_TEST, RES_TEST)]
    out = []
    for t in tests:
        exe = d / Path(t).stem
        subprocess.run([CC, *keep, objs[t], str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
        r = subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=180)
        out.append((t, r))
    return out


mutations = [
    ('少算着色器写', '                f->shader_writes = 1;', '                f->shader_writes = 0;', REPLAY_TEST, 't_shader_write_barrier_split img=0 facts=1'),
    ('少记 SBUFP 项', '            } else if (e->src_kind == NVN_RB_SBUFP) {', '            } else if (0 && e->src_kind == NVN_RB_SBUFP) {', REPLAY_TEST, 't_vtx_store_war facts=1'),
    ('少记 IMG 可写项', '                    if (f->n_img_write < RP_PROG_FACTS_MAX) f->img_write[f->n_img_write++] = (uint16_t)(st << 8 | i);',
     '                    if (f->n_img_write < RP_PROG_FACTS_MAX) f->img_write[f->n_img_write] = (uint16_t)(st << 8 | i);', RES_TEST, 'g_fprog.facts.n_img_write == 1'),
    ('少算前光栅说不清的写', '                f->any_pre_write = 1;', '                f->any_pre_write = 0;', RES_TEST, 'g_fprog.facts.any_pre_write == 1'),
    ('表满不标 overflow', '                if (f->n_sbufp < RP_PROG_FACTS_MAX) f->sbufp[f->n_sbufp++] = (uint16_t)(st << 8 | i);\n                else f->overflow = 1;',
     '                if (f->n_sbufp < RP_PROG_FACTS_MAX) f->sbufp[f->n_sbufp++] = (uint16_t)(st << 8 | i);', RES_TEST, 'g_fprog.facts.overflow'),
]


def main():
    for x in srcs:
        if x != DRAW:
            objs[x] = obj(x)
    base = (ROOT / DRAW).read_text(encoding='utf-8')
    pos = run('positive', base, [REPLAY_TEST, RES_TEST])
    for t, r in pos:
        if r.returncode:
            raise SystemExit('正对照 %s 没过\n%s%s' % (t, r.stdout[-3000:], r.stderr[-1000:]))
    print('正对照：t_nvn_replay / t_nvn_res 绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, old, new, test, want) in enumerate(mutations):
        if base.count(old) != 1:
            raise SystemExit('%s：变异锚点不唯一（%d 处）\n%s' % (name, base.count(old), old[:80]))
        [(t, r)] = run('m%d' % i, base.replace(old, new), [test])
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        if want not in r.stdout:
            reds = [l for l in r.stdout.splitlines() if '【红】' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:8])))
        print('  %s：已拦住（红在「%s」）' % (name, want), flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 程序静态事实预计算共 %d 个变异体全部被单测拦住' % len(mutations))


main()
