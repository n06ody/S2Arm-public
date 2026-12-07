#!/usr/bin/env python3
"""首用 seen 标记按通道 / 帧去重（rp_draw.c + rp_pass.c rp_pass_gen）的负对照。

正对照：t_nvn_replay 整套必须绿。
每个变异体改坏一处，t_fu_seen_per_pass 的 g_fu_seen_calls == 3 必须红：
  - 每笔都标 / 再也不标 → 调用数不是 3；
  - 通道收了不升代际、换目标不升代际 → 下一遍不再标，调用数少了；
  - 标完不记「这一遍已经标过」→ 每笔都标，调用数多了。
用法：python3 graphics/nvn/tests/fu_seen_mutation_test.py
"""
import os
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/fu-seen-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
DRAW = 'graphics/nvn/replay/rp_draw.c'
PASS = 'graphics/nvn/replay/rp_pass.c'

mutations = [
    ('每笔都标', DRAW, [('if (g_fu_seen_gen != pg || g_fu_seen_frame != ff) {', 'if (1) {')]),
    ('再也不标', DRAW, [('if (g_fu_seen_gen != pg || g_fu_seen_frame != ff) {', 'if (0) {')]),
    ('标完不记已标', DRAW, [('            g_fu_seen_gen = pg; g_fu_seen_frame = ff;\n', '')]),
    ('收通道 / 换目标都不升代际', PASS, [
        ('void rp_pass_end(nvn_gpu_cmd c) { g_pass_gen++; (void)pass_end_checked(c); }',
         'void rp_pass_end(nvn_gpu_cmd c) { (void)pass_end_checked(c); }'),
        ('void rp_pass_set_rt(nvn_gpu_cmd c, const p_set_rt *r) {\n    g_pass_gen++;',
         'void rp_pass_set_rt(nvn_gpu_cmd c, const p_set_rt *r) {'),
    ]),
]

others = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
          *('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c',
                                                 'rp_buf.c', 'rp_present.c', 'nvn_unimpl.c')),   # rp_draw / rp_pass 每次链接单独给（可能被变异）
          'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O2', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-Werror',
         '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_TEST_SEL_MEMO', '-DS2A_TEST_FU_STUBS',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []

objs = []
real = {}   # 未被变异的那一份 rp_draw / rp_pass（每次链接都要带一个）


def build_others():
    for x in others:   # 不变的部分只编一次，每个变异体只重编被改的源再链接
        o = OUT / ('obj_%s.o' % Path(x).stem)
        subprocess.run([CC, *flags, '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
        objs.append(str(o))
    for t in (DRAW, PASS):
        o = OUT / ('real_%s.o' % Path(t).stem)
        subprocess.run([CC, *flags, '-c', str(ROOT / t), '-o', str(o)], check=True, cwd=ROOT)
        real[t] = str(o)


def run(name, target, code):
    src = OUT / ('%s_%s.c' % (Path(target).stem, name))
    src.write_text(code, encoding='utf-8')
    o = OUT / ('%s_%s.o' % (Path(target).stem, name))
    subprocess.run([CC, *flags, '-w', '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    other = PASS if target == DRAW else DRAW
    exe = OUT / ('t_%s' % name)
    lr = subprocess.run([CC, *objs, real[other], str(o), *link, '-lm', '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
    if lr.returncode:
        red_exit('链接失败（%s）' % name, lr)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180)


def main():
    build_others()
    src = {t: (ROOT / t).read_text(encoding='utf-8') for t in (DRAW, PASS)}
    pos = run('positive', DRAW, src[DRAW])
    if pos.returncode:
        red_exit('正对照没过', pos)
    print('正对照：绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, target, edits) in enumerate(mutations):
        code = src[target]
        for old, new in edits:
            if code.count(old) != 1:
                raise SystemExit('【红】%s：变异锚点不唯一或不存在（%d 处）：%r' % (name, code.count(old), old[:70]))
            code = code.replace(old, new)
        r = run('m%d' % i, target, code)
        out = (r.stdout or '') + (r.stderr or '')
        if r.returncode == 0:
            red_exit('%s：变异体居然通过了' % name, r)
        if 'g_fu_seen_calls == 3' not in out:
            red_exit('%s：红在别处（期望 g_fu_seen_calls == 3）' % name, r)
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 首用 seen 去重共 %d 个变异体全部被单测拦住' % len(mutations))


main()
