#!/usr/bin/env python3
"""提交线程 TLS 快路（rp_exec.c tls_claim_all / rp_entry.c / rp_res.c）的负对照。

正对照：t_nvn_replay 整套必须绿。
每个变异体改坏一处，t_submit_tls_own 必须红：
  - 池备忘 claim 记到别的对象（g_pool_own）→ 提交线程读到的不是自己那份；
  - 快路不看「本线程正在提交」→ 别的线程读走提交线程的地址；
  - 快路命中时返回别的对象 → 同上。
rp_exec.h 的判据被 rp_entry.c / rp_res.c / rp_exec.c 三处内联：每个变异体把这三份源连同（可能变异的）头一起拷到临时目录重编，
再与其余目标文件链接。
用法：python3 graphics/nvn/tests/submit_tls_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/submit-tls-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
ENTRY = 'graphics/nvn/replay/rp_entry.c'
RES = 'graphics/nvn/replay/rp_res.c'
BUF = 'graphics/nvn/replay/rp_buf.c'
DRAW = 'graphics/nvn/replay/rp_draw.c'
EXEC = 'graphics/nvn/replay/rp_exec.c'
HDR = 'graphics/nvn/replay/rp_exec.h'
SUB = 'graphics/nvn/replay/rp_submit_thread.h'
ALIAS = 'graphics/nvn/replay/rp_buf_alias.inc'

mutations = [
    ('池备忘 claim 记错对象', ENTRY,
     [('void rp_pool_tls_claim(void) { atomic_store_explicit(&g_pool_rt, &g_pool_tls, memory_order_relaxed); }',
       'void rp_pool_tls_claim(void) { atomic_store_explicit(&g_pool_rt, &g_pool_own, memory_order_relaxed); }')],
     'rp_pool_tls_is_own() && rp_res_tls_is_own()'),
    ('快路不看提交线程', SUB,
     [('return atomic_load_explicit(&g_sub_tp, memory_order_relaxed) == (RP_THREAD_ID() | 1u);',
       'return 1;')],
     'own_other'),
    ('录制上下文 claim 记错对象', DRAW,
     [('void rp_rec_tls_claim(void) { atomic_store_explicit(&g_rec_sub, rp_rec_cur_tls, memory_order_relaxed); }',
       'void rp_rec_tls_claim(void) { atomic_store_explicit(&g_rec_sub, &g_rec_def, memory_order_relaxed); }')],
     'rp_rec_current() == &rec_ctx'),
    ('池快路命中返回别的对象', ENTRY,
     [('        if (t) return t;   // 同 res_tls：指针没装好就退回本线程那份',
       '        if (t) return &g_pool_own;   // 变异：返回别的对象')],
     'rp_pool_tls_is_own() && rp_res_tls_is_own()'),
    ('别名 TLS claim 记错对象', ALIAS,
     [('void rp_alias_tls_claim(void) { atomic_store_explicit(&g_alias_rt, &g_alias_tls, memory_order_relaxed); }',
       'void rp_alias_tls_claim(void) { static struct alias_tls bad; atomic_store_explicit(&g_alias_rt, &bad, memory_order_relaxed); }')],
     'rp_alias_tls_is_own'),
    ('别名 TLS 快路不看提交线程', ALIAS,
     [('    if (rp_on_submit_thread()) {\n        struct alias_tls *const t = atomic_load_explicit',
       '    if (1) {\n        struct alias_tls *const t = atomic_load_explicit')],
     'own_other'),
]

others = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
          *('graphics/nvn/replay/' + x for x in ('rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c',
                                                 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
          'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O2', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-Werror',
         '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_TEST_SEL_MEMO',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []

objs = []


def build_others():
    for x in others:
        o = OUT / ('obj_%s.o' % Path(x).stem)
        subprocess.run([CC, *flags, '-w', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
        objs.append(str(o))


def run(name, target, code, hdr, sub):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    (d / 'rp_exec.h').write_text(hdr, encoding='utf-8')
    (d / 'rp_submit_thread.h').write_text(sub, encoding='utf-8')
    shutil.copyfile(ROOT / 'graphics/nvn/replay/rp_rec.h', d / 'rp_rec.h')   # 它的 quote include 也要落到 d 里的那份 sub 头
    if target == ALIAS:
        (d / Path(ALIAS).name).write_text(code, encoding='utf-8')   # quote include 先找 rp_buf.c 所在目录；必须在编 rp_buf.c 之前落盘
    trio = {}
    for t in (ENTRY, RES, EXEC, BUF, DRAW):
        text = code if t == target else (ROOT / t).read_text(encoding='utf-8')
        src = d / Path(t).name
        src.write_text(text, encoding='utf-8')
        o = d / (Path(t).stem + '.o')
        subprocess.run([CC, *flags, '-w', '-I' + str(d), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
        trio[t] = str(o)
    exe = OUT / ('t_%s' % name)
    lr = subprocess.run([CC, *objs, *trio.values(), *link, '-lm', '-o', str(exe)], capture_output=True, text=True, cwd=ROOT)
    if lr.returncode:
        red_exit('链接失败（%s）' % name, lr)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180)


def main():
    build_others()
    src = {t: (ROOT / t).read_text(encoding='utf-8') for t in (ENTRY, RES, EXEC, BUF, DRAW, HDR, SUB, ALIAS)}
    pos = run('positive', None, None, src[HDR], src[SUB])
    if pos.returncode:
        red_exit('正对照没过', pos)
    print('正对照：绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, target, edits, want) in enumerate(mutations):
        code = src[target]
        for old, new in edits:
            if code.count(old) != 1:
                raise SystemExit('【红】%s：变异锚点不唯一或不存在（%d 处）：%r' % (name, code.count(old), old[:70]))
            code = code.replace(old, new)
        hdr = code if target == HDR else src[HDR]
        sub = code if target == SUB else src[SUB]
        r = run('m%d' % i, target if target not in (HDR, SUB) else None, code if target not in (HDR, SUB) else None, hdr, sub)
        out = (r.stdout or '') + (r.stderr or '')
        if r.returncode == 0:
            red_exit('%s：变异体居然通过了' % name, r)
        if want not in out:
            red_exit('%s：红在别处（期望 %s）' % (name, want), r)
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 提交线程 TLS 快路共 %d 个变异体全部被单测拦住' % len(mutations))


main()
