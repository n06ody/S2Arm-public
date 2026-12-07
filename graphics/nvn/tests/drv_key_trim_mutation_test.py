#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""驱动段内容键瘦身（rp_draw.c drv0_key / drv2_key）的点变异。

正对照：t_nvn_res 整套绿。每个变异体在 build/ 下的副本里重编 rp_draw.c，
t_res_drv_key_trim 必须红：少比任一有效字段（首实例 / 长度 / 地址 / 句柄值 / 分离贴图）
会错误命中旧片；不归一没地址槽的长度会少命中。
源码树不动。

用法：python3 drv_key_trim_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/drv-key-trim-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
DRAW = 'graphics/nvn/replay/rp_draw.c'
TEST = 'graphics/nvn/tests/t_nvn_res.c'

core = [*('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
        'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
srcs = [TEST, 'graphics/nvn/tests/nvn_clear_view_unused.c', *core]
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
objs = {}


def obj(x):
    o = OUT / ('obj_%s.o' % Path(x).stem)
    subprocess.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
    return str(o)


def run(name, code):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / 'rp_draw.c'; src.write_text(code, encoding='utf-8')
    o = d / 'rp_draw.o'
    subprocess.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    keep = [v for k, v in objs.items() if k not in (DRAW, TEST)]
    subprocess.run([CC, *keep, objs[TEST], str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=180)


mutations = [
    ('首实例不进键', 'k.base_instance = base_instance;', 'k.base_instance = 0;', 'hits == 1'),
    ('存储缓冲长度不进键', 'k.sb_a[r] = sb->addr; k.sb_n[r] = (uint32_t)sb->size;', 'k.sb_a[r] = sb->addr; k.sb_n[r] = 0;', 'hits == 1'),
    ('存储缓冲地址不进键', 'k.sb_a[r] = sb->addr; k.sb_n[r] = (uint32_t)sb->size;', 'k.sb_a[r] = 0; k.sb_n[r] = (uint32_t)sb->size;', 'hits == 1'),
    ('句柄值不进键（只留槽号）', 'k.e[k.n].idx = (uint16_t)((kind) << 12 | (slot)); k.e[k.n].v = v_;', 'k.e[k.n].idx = (uint16_t)((kind) << 12 | (slot)); k.e[k.n].v = 1;', 'hits == 1'),
    ('分离贴图不进键', 'for (int r = 0; r < 128; r++) DRV2_PUT(2, r, rp_S.tex[st][128 + r]);', 'for (int r = 0; r < 128; r++) (void)r;', 'hits == 1'),
    ('没地址槽的长度不归一', 'if (st != 5 && !sb->addr) k.sb_n[r] = 0;', '', 'hits == 2'),
]


def main():
    for x in srcs:
        if x != DRAW:
            objs[x] = obj(x)
    base = (ROOT / DRAW).read_text(encoding='utf-8')
    pos = run('positive', base)
    if pos.returncode:
        raise SystemExit('正对照没过\n' + pos.stdout[-3000:] + pos.stderr[-1000:])
    print('正对照：t_nvn_res 绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, old, new, want) in enumerate(mutations):
        if base.count(old) != 1:
            raise SystemExit('%s：变异锚点不唯一（%d 处）\n%s' % (name, base.count(old), old[:90]))
        r = run('m%d' % i, base.replace(old, new))
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        if want not in r.stdout:
            reds = [l for l in r.stdout.splitlines() if '【红】' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:8])))
        print('  %s：已拦住（红在「%s」）' % (name, want), flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 驱动段内容键瘦身共 %d 个变异体全部被单测拦住' % len(mutations))


main()
