#!/usr/bin/env python3
"""绑定脏位拆细（rp_state.c rp_bind_dirty / rp_ubo_facts_live，rp_draw.c 沿用判据）的点变异：
常量缓冲只换地址、推送常量只重发绑定不重取程序；有程序要从常量缓冲取句柄、或槽有没有绑变了，照旧重取；只换地址后不许沿用上一笔的绑定表。
每个变异体在 build/ 下的副本里重编 t_nvn_replay，t_bind_dirty_split 必须红在指定的断言上；源码树不动。

用法：python3 bind_dirty_split_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/bind-dirty-split-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
STATE, DRAW = 'graphics/nvn/replay/rp_state.c', 'graphics/nvn/replay/rp_draw.c'

mutations = [
    ('只换地址后仍沿用上一笔的绑定表', DRAW,
     ('g_bind_keep[st] = !rp_args_dirty[st] && !rp_bind_dirty[st];', 'g_bind_keep[st] = !rp_args_dirty[st];'),
     'got[0] == 0x11 && got[1] == 0x22 && got[2] == 0x33'),
    ('有程序从常量缓冲取句柄时换地址也不重取程序', STATE,
     ('const int bind_only = op == OP_BIND_UBO && !rp_ubo_facts_live && ', 'const int bind_only = op == OP_BIND_UBO && '),
     'g_resolves == want_resolves'),
    ('槽有没有绑变了也不重取程序', STATE,
     (' && (d->size != 0) == (b->size != 0);', ';'),
     'g_resolves == want_resolves'),
    ('推送常量退回重取程序', STATE,
     ('else LIVE(memset(rp_bind_dirty, 1, 5));', 'else LIVE(memset(rp_args_dirty, 1, 5));'),
     'g_resolves == want_resolves'),
    # 旧行为：把「常量缓冲只换地址」也当成取程序的脏位（rp_draw.c 原先 args_dirty |= rp_args_ubo）。
    # 默认档 mode 0 期望只取 1 次程序；这个变异会取 3 次。
    ('只换地址也重取程序（旧行为）', DRAW,
     ('int args_dirty = rp_args_dirty[0] || rp_args_dirty[1] || rp_args_dirty[2] || rp_args_dirty[3] || rp_args_dirty[4];',
      'int args_dirty = rp_args_ubo[0] || rp_args_ubo[1] || rp_args_ubo[2] || rp_args_ubo[3] || rp_args_ubo[4];'),
     'g_resolves == want_resolves'),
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


def run(name, target, code):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / Path(target).name; src.write_text(code, encoding='utf-8')
    o = d / (Path(target).stem + '.o')
    subprocess.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    subprocess.run([CC, *(v for k, v in objs.items() if k != target), str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    # 本仓的常量缓冲「只换地址」用例在单独进程 --bind-only（按 nvk_ubo_dirty_split=0）跑：主流程 + 它两个都过才算过
    a = subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180)
    b = subprocess.run([str(exe), '--bind-only'], capture_output=True, text=True, cwd=ROOT, timeout=180)
    return subprocess.CompletedProcess(a.args, a.returncode or b.returncode, a.stdout + b.stdout, a.stderr + b.stderr)


def main():
    for x in srcs:
        objs[x] = obj(x)
    pos = run('positive', DRAW, (ROOT / DRAW).read_text(encoding='utf-8'))
    if pos.returncode:
        red_exit('正对照没过', pos)
    print('正对照：', [l for l in pos.stdout.splitlines() if '项检查' in l][-1:], flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, target, (old, new), want) in enumerate(mutations):
        code = (ROOT / target).read_text(encoding='utf-8')
        assert code.count(old) == 1, (name, '变异锚点', old[:60])
        r = run('m%d' % i, target, code.replace(old, new))
        out = r.stdout + r.stderr
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        if want not in out:
            reds = [l for l in out.splitlines() if '【红】' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:6])))
        print('  %s：已拦住（红在「%s」）' % (name, want), flush=True)
    print('【负对照结束】', flush=True)
    print("PASS: 绑定脏位拆细共 %d 个变异体全部被单测拦住" % len(mutations))


main()
