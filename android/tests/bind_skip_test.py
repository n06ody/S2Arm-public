#!/usr/bin/env python3
"""描述符绑定按阶段跳过判据（android/native/nvn/nvn_vk_bind_skip.h）的负对照。

正对照：bind_skip_host 必须全绿。
每个变异体改坏判据一处，真值表必须红：
  - 不看脏组 → 这一阶段有脏组也跳过；
  - 不看动态 UBO → 只换偏移的绑定丢更新；
  - 不看纹素缓冲 → 纹素格式不再逐笔核；
  - 空阶段带绑定也跳 → write_binds 的调用方错误报不出来；
  - 纹素标记把「还没数」当没有 → 首笔绑定就可能跳过。
用法：python3 android/tests/bind_skip_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'graphics/nvn/tests')); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / 'build/bind-skip-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
HDR = 'android/native/nvn/nvn_vk_bind_skip.h'
TEST = 'android/tests/bind_skip_host.c'

mutations = [
    ('不看脏组', '!(dirty & stage_set_mask) && ', '1 && '),
    ('不看动态 UBO', '&& !has_dyn ', ''),
    ('不看纹素缓冲', 'texel_binds < 0 && ', ''),
    ('空阶段带绑定也跳', '&& (stage_nent || !nbinds)', ''),
    ('纹素「还没数」当成没有', 'texel_binds < 0', 'texel_binds == 0'),
]


def run(name, hdr):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    (d / 'nvn_vk_bind_skip.h').write_text(hdr, encoding='utf-8')
    exe = d / 't'
    strict = ['-Wall', '-Wextra', '-Werror'] if name == 'positive' else ['-w']   # 变异副本会留下没用的参数
    cmd = [CC, '-O1', '-g', '-std=c11', *strict, '-I' + str(d), str(ROOT / TEST), '-o', str(exe)]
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
        if not r.returncode:
            red_exit('%s：变异体居然通过了' % name, r)
        if '【红】' not in (r.stdout or '') + (r.stderr or ''):
            red_exit('%s：红了但不是断言红' % name, r)
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 按阶段跳过判据共 %d 个变异体全部被真值表拦住' % len(mutations))


main()
