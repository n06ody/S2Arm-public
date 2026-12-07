#!/usr/bin/env python3
"""计算写集合缓冲 / 图像类型门（rp_access.h has_buf / has_img）的负对照。

正对照：t_rp_access_type 必须全绿。
每个变异体改坏一处，单测必须红：
  - 写缓冲不置 has_buf / 写图像不置 has_img → 同类读被排除（假阴性）；
  - 图像读按 has_buf 排除 → 只有图像写时图像读被排除；
  - 一律置两个标记 → 类型分家失效（标记不再反映写集合）；
  - 清空不清标记 → 发布后旧写仍被类型门放行。
用法：python3 graphics/nvn/tests/access_type_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/access-type-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
HDR = 'graphics/nvn/replay/rp_access.h'
TEST = 'graphics/nvn/tests/t_rp_access_type.c'
INC = ['-Igraphics/nvn/gfx/nvn', '-Igraphics/nvn/gfx/nvn/include', '-Igraphics/nvn/gfx/tex']

mutations = [
    ('写缓冲不置 has_buf', 'if (s->aspects) w->has_img = 1; else w->has_buf = 1;', 'if (s->aspects) w->has_img = 1; else (void)0;'),
    ('写图像不置 has_img', 'if (s->aspects) w->has_img = 1; else w->has_buf = 1;', 'if (s->aspects) (void)0; else w->has_buf = 1;'),
    ('图像读按缓冲标记排除', 'return w->has_img && rp_access_read(w, r);', 'return w->has_buf && rp_access_read(w, r);'),
    ('一律置两个标记', 'if (s->aspects) w->has_img = 1; else w->has_buf = 1;', 'w->has_img = w->has_buf = 1;'),
    ('清空不清类型标记', 'static inline void rp_access_clear(struct rp_compute_access *w) { w->n = 0; w->has_img = w->has_buf = 0; }',
     'static inline void rp_access_clear(struct rp_compute_access *w) { w->n = 0; }'),
]


def run(name, hdr):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    (d / 'rp_access.h').write_text(hdr, encoding='utf-8')
    exe = d / 't'
    strict = ['-Wall', '-Wextra', '-Werror'] if name == 'positive' else ['-w']
    cmd = [CC, '-O1', '-g', '-std=c11', *strict, '-I' + str(d), *INC, str(ROOT / TEST), '-o', str(exe)]
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=ROOT)
    if r.returncode:
        red_exit('编译失败（%s）' % name, r)
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=60)


def main():
    src = (ROOT / HDR).read_text(encoding='utf-8')
    pos = run('positive', src)
    if pos.returncode:
        red_exit('正对照没过', pos)
    print('正对照：绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, old, new) in enumerate(mutations):
        if src.count(old) != 1:
            raise SystemExit('【红】%s：变异锚点不唯一或不存在（%d 处）' % (name, src.count(old)))
        r = run('m%d' % i, src.replace(old, new))
        out = (r.stdout or '') + (r.stderr or '')
        if r.returncode == 0:
            red_exit('%s：变异体居然通过了' % name, r)
        if '【红】' not in out:
            red_exit('%s：红了但不是断言红' % name, r)
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 缓冲 / 图像类型门共 %d 个变异体全部被单测拦住' % len(mutations))


main()
