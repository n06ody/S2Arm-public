#!/usr/bin/env python3
"""薄通道（a：nvn_store_plan.h nsp_skip_empty；b：rp_pass.c thin_clear_outside / 挂起清除落地）的点变异：
每个变异体把判定放宽一处，t_nvn_replay 必须红在点名的那一条检查上（t_skip_empty 的负对照场景、t_thin_clear 的负对照）。
源码树不动：变异体写进 build/ 下的副本，只重编被改的那个文件（改头文件时重编包含它的 t_nvn_replay.c）再链接。
c（全屏一笔颜色免载入）的变异在 c 那一笔里另加。

用法：python3 graphics/nvn/tests/thin_pass_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/thin-pass-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
PASS = 'graphics/nvn/replay/rp_pass.c'
PLAN = 'graphics/nvn/gfx/nvn/nvn_store_plan.h'
TEST = 'graphics/nvn/tests/t_nvn_replay.c'

# (名字, 文件, [(锚点, 替换)], 红行里必须出现的片段)
mutations = [
    ('a：不看录过的调用（查询 / 存储写照省）', PLAN,
     [('static inline int nsp_skip_empty(int on, int written, int work) { return on && !written && !work; }',
       'static inline int nsp_skip_empty(int on, int written, int work) { (void)work; return on && !written; }')],
     'skip empty 正控红：通道里有遮挡查询'),
    ('a：不看清除负载', PLAN,
     [('static inline int nsp_skip_empty(int on, int written, int work) { return on && !written && !work; }',
       'static inline int nsp_skip_empty(int on, int written, int work) { (void)written; return on && !work; }')],
     'skip empty 正控红：清除负载、没画'),
    ('b：不核后端接不接得住', PASS,
     [('if (d->color[i].load == NVN_GPU_LOAD_CLEAR) { clears++; if (!nvn_gpu_clear_att_image_ok(d->color[i].view, 0)) return 0; }',
       'if (d->color[i].load == NVN_GPU_LOAD_CLEAR) { clears++; }')],
     'thin clear case 1：通道 0 个'),
    ('b：没有白载入也改', PASS, [('    if (!clears || !loads) return 0;', '    if (!clears) return 0;')],
     'thin clear case 2：通道 0 个'),
    ('b：清屏后先被采样也照样挂着（读之前不落地）', PASS,
     [('        if (rp_tex_is_read(park_texture(e), reads, n)) groups |= group;', '        (void)reads; (void)n;')],
     '当时已开通道 1 个'),
    ('b：改通道外清后不记 GPU 写过', PASS,
     [('        for (uint32_t i = 0; i < d.ncolor && i < 8; i++) if (d.color[i].view && d.color[i].load == NVN_GPU_LOAD_CLEAR) rp_tex_mark_gpu_written(P.rt.color[i]);\n', '')],
     'P_THIN_CLR_LOADS] == 1 && p1[RP_PERF_P_LAND_SUBMIT] == 1 && nvn_be_tex_gpu_owned(a.serial) == 1'),
]

others = [TEST, 'graphics/nvn/tests/nvn_clear_view_unused.c',
          *('graphics/nvn/replay/' + x for x in ('rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c', 'rp_present.c', 'rp_draw.c', 'nvn_unimpl.c', 'rp_pass.c', 'rp_store_plan.c', 'rp_exec.c', 'rp_split.c')),
          'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
INC = ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay')
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB']
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []


def obj(rel, d, src=None, pre_inc=None, strict=True):
    o = d / (Path(rel).stem + '.o')
    incs = ([] if pre_inc is None else ['-I' + str(pre_inc)]) + ['-I' + str(ROOT / x) for x in INC]
    subprocess.run([CC, *flags, *(['-Werror'] if strict else ['-w']), *incs, '-c', str(src or ROOT / rel), '-o', str(o)], check=True, cwd=ROOT)
    return o


def run_exe(objs, d):
    exe = d / 't'
    subprocess.run([CC, *map(str, objs), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=300)


def main():
    base = OUT / 'base'; shutil.rmtree(base, ignore_errors=True); base.mkdir(parents=True)
    objs = {rel: obj(rel, base) for rel in others}
    pos = run_exe(objs.values(), base)
    tail = [l for l in pos.stdout.splitlines() if '项检查' in l][-1:]
    if pos.returncode or not tail or '，0 项红' not in tail[0]:
        raise SystemExit('正对照没过\n' + pos.stdout[-2000:] + pos.stderr[-1000:])
    print('正对照：', tail[0], flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, rel, edits, want) in enumerate(mutations):
        d = OUT / ('m%d' % i); shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
        code = (ROOT / rel).read_text(encoding='utf-8')
        for old, new in edits:
            assert code.count(old) == 1, (name, '变异锚点', old[:60])
            code = code.replace(old, new)
        mobjs = dict(objs)
        if rel.endswith('.h'):   # 头文件：副本放进变异目录，按它重编包含它的单测
            (d / Path(rel).name).write_text(code, encoding='utf-8')
            mobjs[TEST] = obj(TEST, d, pre_inc=d, strict=False)
        else:
            src = d / Path(rel).name; src.write_text(code, encoding='utf-8')
            mobjs[rel] = obj(rel, d, src=src, strict=False)
        r = run_exe(mobjs.values(), d)
        out = r.stdout + r.stderr
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        reds = [l for l in out.splitlines() if '【红】' in l or '正控红' in l or 'thin clear' in l]
        hit = [l for l in out.splitlines() if want in l]
        if not hit:
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:8])))
        print('  %s：已拦住（%s）' % (name, hit[0].strip()[:120]), flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 薄通道共 %d 个变异体全部被单测拦住' % len(mutations))


main()
