#!/usr/bin/env python3
"""计算写集合存储位图（rp_access.h stor_mask）的负对照。

正对照：t_rp_access 必须全绿。
每个变异体改坏一处，t_rp_access 必须红：
  - 写时不置位 / 读时散列与写时不一致 → 写过的存储读不回来（假阴性）；
  - 清空不清位图 / 重置不清位图 → 旧写位残留（发布后仍被位图放行）；
  - 位图直接取低 6 位 → 对齐句柄全撞一个槽（散布断言）。
用法：python3 graphics/nvn/tests/access_bloom_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/access-bloom-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
HDR = 'graphics/nvn/replay/rp_access.h'
TEST = 'graphics/nvn/tests/t_rp_access.c'
INC = ['-Igraphics/nvn/gfx/nvn', '-Igraphics/nvn/gfx/nvn/include', '-Igraphics/nvn/gfx/tex']

mutations = [
    ('写时不置位', '    w->stor_mask |= rp_access_slot(s->storage);', ''),
    ('读时散列与写时不一致', 'if (!(w->stor_mask & rp_access_slot(r->storage))) return 0;',
     'if (!(w->stor_mask & (1ull << (unsigned)((r->storage * 0x9e3779b97f4a7c15ull) >> 63)))) return 0;'),
    ('清空不清位图', 'static inline void rp_access_clear(struct rp_compute_access *w) { w->n = 0; w->stor_mask = 0; }',
     'static inline void rp_access_clear(struct rp_compute_access *w) { w->n = 0; }'),
    ('重置不清位图', 'static inline void rp_access_reset(struct rp_compute_access *w) { free(w->span); memset(w, 0, sizeof *w); }',
     'static inline void rp_access_reset(struct rp_compute_access *w) { free(w->span); w->span = NULL; w->n = w->cap = 0; }'),
    ('位图直接取低 6 位', 'return 1ull << (unsigned)((storage * 0x9e3779b97f4a7c15ull) >> 58);',
     'return 1ull << (unsigned)(storage & 63);'),
]


def run(name, hdr):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    (d / 'rp_access.h').write_text(hdr, encoding='utf-8')
    exe = d / 't'
    cmd = [CC, '-O1', '-g', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I' + str(d), *INC, str(ROOT / TEST), '-o', str(exe)]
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
    for name, old, new in mutations:
        if src.count(old) != 1:
            raise SystemExit('【红】变异锚点不唯一：%s' % name)
        r = run('m_' + name, src.replace(old, new))
        if not r.returncode:
            red_exit('%s：变异体居然通过了' % name, r)
        if '【红】' not in (r.stdout or '') + (r.stderr or ''):
            red_exit('%s：红了但不是断言红' % name, r)
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 计算写集合存储位图共 %d 个变异体全部被单测拦住' % len(mutations))


main()
