#!/usr/bin/env python3
"""缓冲池第一段无锁快照（rp_buf.c nvk_gwp_seq：持锁发布 [起点, 长度] 表、读者按序号无锁读）的负对照。
正对照两档（关 / 开）整套必须绿；每个变异体改坏一处，开那档必须红（t_gwp_seq / t_gpu_pending_pools），关那档必须仍绿；常开的别名表发布变异在两档均须红。
用法：python3 gwp_seq_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/gwp-seq-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
RES = 'graphics/nvn/replay/rp_buf.c'
ALIAS = 'graphics/nvn/replay/rp_buf_alias.inc'

mutations = [
    ('登记后不发布', RES, 'g_act[g_nact++] = s; s->act = g_nact;\n    actr_pub();', 'g_act[g_nact++] = s; s->act = g_nact;'),
    ('表满时截断而不标一律相交', RES, 'g_nact > ACTR_N ? -1 : g_nact', 'g_nact > ACTR_N ? ACTR_N : g_nact'),
    ('开关开着也不走快照', RES, 'if (!g_gwp_seq) return -1;', 'return -1;'),
    ('改映射后不发布别名副本', ALIAS, '    alias_pub();\n    pthread_mutex_unlock(&g_bmu);\n    return 1;', '    pthread_mutex_unlock(&g_bmu);\n    return 1;'),
]
srcs = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
        *('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_draw.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
        'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
objs = {}


def obj(x):
    o = OUT / ('obj_%s.o' % Path(x).stem)
    subprocess.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
    return str(o)


def run(name, target, code, env=None):
    # target 是 rp_buf.c 本身，或它包含的 rp_buf_alias.inc（改后的 .inc 放在同目录，#include "…" 先找源文件所在目录）
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    (d / Path(target).name).write_text(code, encoding='utf-8')
    if target != RES:
        (d / Path(RES).name).write_text((ROOT / RES).read_text(encoding='utf-8'), encoding='utf-8')
    src = d / Path(RES).name
    o = d / (Path(RES).stem + '.o')
    subprocess.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    subprocess.run([CC, *(v for k, v in objs.items() if k != RES), str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180, env={**os.environ, **(env or {})})


TIERS = [{'T_GWP': '0'}, {'T_GWP': '1'}]


def main():
    for x in srcs:
        objs[x] = obj(x)
    src = {t: (ROOT / t).read_text(encoding='utf-8') for t in (RES, ALIAS)}
    for t in TIERS:
        pos = run('positive', RES, src[RES], t)
        if pos.returncode:
            raise SystemExit('正对照没过 %s\n%s%s' % (t, pos.stdout[-2000:], pos.stderr[-1000:]))
    print('正对照：两档全绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, tgt, old, new) in enumerate(mutations):
        assert src[tgt].count(old) == 1, (name, '变异锚点')
        reds = [[run('m%d_%d' % (i, n), tgt, src[tgt].replace(old, new), t).returncode for _ in range(3)] for n, t in enumerate(TIERS)]   # 各跑 3 次：红得不稳不算拦住
        if tgt == ALIAS and not all(reds[0]):
            raise SystemExit(name + '：常开的别名表变异在关 GWP 档未拦住')
        if tgt != ALIAS and any(reds[0]):
            raise SystemExit(name + '：关 GWP 档也红了')
        if not all(reds[1]):
            raise SystemExit(name + '：变异体居然通过了')
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print("PASS: 缓冲池无锁快照 + 别名表无锁读共 %d 个变异体全部被单测拦住" % len(mutations))


main()
