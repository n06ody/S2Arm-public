#!/usr/bin/env python3
"""draw_same 同段判定的环境采样（rp_draw_same.inc same_list）的负对照。

正对照：t_nvn_replay 整套必须绿。
每个变异体改坏一处，t_same_env_lazy 的 envn == 8 必须红：
  - 输入键没比就采环境（旧行为）→ 4 笔里每段都采，次数回到 17；
  - 命中那一笔不采环境 → 次数少 1（7），等于不核代号就判 SAME。
用法：python3 graphics/nvn/tests/same_env_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/same-env-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
SRC = 'graphics/nvn/replay/rp_draw_same.inc'

mutations = [
    ('输入没比就采环境（旧行为）',
     [('    int w;\n    if (!g_sm_mode || pg->vac || g_layer_iter) w = SMW_ENV;',
       '    const struct sm_env now_pre = sm_env_now(c); (void)now_pre;\n    int w;\n    if (!g_sm_mode || pg->vac || g_layer_iter) w = SMW_ENV;')]),
]

others = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
          *('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c',
                                                 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
          'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE',
         '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_TEST_SEL_MEMO',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []

objs = []


def build_others():
    for x in others:
        o = OUT / ('obj_%s.o' % Path(x).stem)
        subprocess.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
        objs.append(str(o))


def run(name, code):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    # rp_draw_same.inc 由 rp_draw.c 包含：把两份都拷进临时目录，quote include 落到变异副本
    (d / 'rp_draw_same.inc').write_text(code, encoding='utf-8')
    shutil.copyfile(ROOT / 'graphics/nvn/replay/rp_draw.c', d / 'rp_draw.c')
    o = d / 'rp_draw.o'
    subprocess.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-I' + str(d), '-c', str(d / 'rp_draw.c'), '-o', str(o)], check=True, cwd=ROOT)
    exe = OUT / ('t_%s' % name)
    lr = subprocess.run([CC, *objs, str(o), *link, '-lm', '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
    if lr.returncode:
        red_exit('链接失败（%s）' % name, lr)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180)


def main():
    build_others()
    src = (ROOT / SRC).read_text(encoding='utf-8')
    pos = run('positive', src)
    if pos.returncode:
        red_exit('正对照没过', pos)
    print('正对照：绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, edits) in enumerate(mutations):
        code = src
        for old, new in edits:
            if code.count(old) != 1:
                raise SystemExit('【红】%s：变异锚点不唯一或不存在（%d 处）：%r' % (name, code.count(old), old[:70]))
            code = code.replace(old, new)
        r = run('m%d' % i, code)
        out = (r.stdout or '') + (r.stderr or '')
        if r.returncode == 0:
            red_exit('%s：变异体居然通过了' % name, r)
        if 'envn == 8' not in out:
            red_exit('%s：红在别处（期望 envn == 8）' % name, r)
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 同段判定环境采样共 %d 个变异体全部被单测拦住' % len(mutations))


main()
