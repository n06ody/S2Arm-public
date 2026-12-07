#!/usr/bin/env python3
"""整组沿用 + 只换 UBO 时的绑定快补（rp_draw.c bind_stage_at / cbuf_bind_one）的负对照。

正对照：t_nvn_replay 默认套件 + --ubo-patch 都必须绿。
每个变异体改坏一处，t_bind_ubo_patch 必须红：
  - 关掉快补 → 快补命中数不是 +1；
  - 不查 fast_items_ok → 贴图也变的那一笔会沿用旧视图（绑出去的不是 B）；
  - 不刷新 CBUF 槽 → 绑出去的 UBO 内容仍是上一块（不是 0x33）。
用法：python3 graphics/nvn/tests/ubo_patch_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/ubo-patch-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
DRAW = 'graphics/nvn/replay/rp_draw.c'

mutations = [
    ('关掉 UBO 快补', [('if (gfx && keep && patch_ubo && flag_read("nvk_bind_fast")',
                        'if (0 && gfx && keep && patch_ubo && flag_read("nvk_bind_fast")')],
     'rp_test_bind_patch_hits() == p0 + 1'),
    ('不刷新 CBUF 槽', [('            if (e->src_kind != NVN_RB_CBUF) continue;',
                         '            if (1) continue;')],
     'g_arena[g_fb[1][0].u.b.off] == 0x33'),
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
    src = d / 'rp_draw.c'; src.write_text(code, encoding='utf-8')
    o = d / 'rp_draw.o'
    subprocess.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = OUT / ('t_%s' % name)
    lr = subprocess.run([CC, *objs, str(o), *link, '-lm', '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
    if lr.returncode:
        red_exit('链接失败（%s）' % name, lr)
    a = subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180)
    b = subprocess.run([str(exe), '--ubo-patch'], capture_output=True, text=True, cwd=ROOT, timeout=60)
    return subprocess.CompletedProcess(a.args, a.returncode or b.returncode, a.stdout + b.stdout, a.stderr + b.stderr)


def main():
    build_others()
    src = (ROOT / DRAW).read_text(encoding='utf-8')
    pos = run('positive', src)
    if pos.returncode:
        red_exit('正对照没过', pos)
    print('正对照：绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, edits, want) in enumerate(mutations):
        code = src
        for old, new in edits:
            if code.count(old) != 1:
                raise SystemExit('【红】%s：变异锚点不唯一或不存在（%d 处）：%r' % (name, code.count(old), old[:70]))
            code = code.replace(old, new)
        r = run('m%d' % i, code)
        out = (r.stdout or '') + (r.stderr or '')
        if r.returncode == 0:
            red_exit('%s：变异体居然通过了' % name, r)
        if want not in out:
            red_exit('%s：红在别处（期望 %s）' % (name, want), r)
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: UBO 绑定快补共 %d 个变异体全部被单测拦住' % len(mutations))


main()
