#!/usr/bin/env python3
"""池影子表备忘（rp_buf.c shadow_get，键 = 池起点 / 池长 / 表代际）的负对照。

正对照：t_nvn_replay 整套必须绿。
每个变异体改坏一处，单测必须红在指定断言上：
  - 删表项 / 重置会话不升代际 → 备忘还指着已释放的 shadow，同地址再解析不重建镜像
    （t_shadow_memo 的 g_buf_creates == c0 + 1 / c1 + 1）；
  - 命中不看代际 → 同上；
  - 新建影子不装回备忘 → 第二次解析不命中（rp_test_shadow_memo_hits() == h0 + 1）；
  - 失败影子进备忘 → 同一个池三次解析只记一次未接（t_buf_mirror_fail_once 的 unimpl_count == 3）。
用法：python3 graphics/nvn/tests/shadow_memo_mutation_test.py
"""
import os
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

CRASH = object()   # 备忘指着已释放的 shadow，可能在打印断言之前就访问违例：被信号杀掉也算拦住
ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/shadow-memo-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
BUF = 'graphics/nvn/replay/rp_buf.c'

mutations = [
    ('删表项不升代际', 'if (s) g_shadow_gen++;   // 表项没了：线程内的影子备忘不能再指向它', '(void)s;   // 变异：不升代际',
     ('g_buf_creates == c0 + 1', CRASH)),
    ('重置不升代际', '    g_shadow_gen++;   // 全部表项要放掉：线程内的影子备忘随之作废\n', '',
     ('g_buf_creates == c1 + 1', CRASH)),
    ('命中不看代际', 'if (g_shadow_memo.gen != g_shadow_gen) { g_shadow_memo.gen = g_shadow_gen; memset(g_shadow_memo.e, 0, sizeof g_shadow_memo.e); }   // 表变过：整张备忘作废',
     'if (0) { g_shadow_memo.gen = g_shadow_gen; memset(g_shadow_memo.e, 0, sizeof g_shadow_memo.e); }   // 变异：不看代际',
     ('g_buf_creates == c0 + 1', 'g_buf_creates == c1 + 1', CRASH)),
    ('新建影子不装回备忘', '    nvn_hm_put(&g_shadow, &k, s);\n    *e = (struct shadow_memo){.mem = mem, .size = size, .s = s};',
     '    nvn_hm_put(&g_shadow, &k, s);   // 变异：不装回备忘',
     'rp_test_shadow_memo_hits() == h0 + 1'),
    ('失败影子进备忘', 'if (s->failed) { nvn_unimpl("gpu", "buf_create_pool_mirror", mem); return NULL; }   // 失败影子不进备忘：每次照样记未接',
     'if (s->failed) { *e = (struct shadow_memo){.mem = mem, .size = size, .s = s}; nvn_unimpl("gpu", "buf_create_pool_mirror", mem); return NULL; }   // 变异：失败也进备忘',
     ('nvn_unimpl_count("gpu", "buf_create_pool_mirror") == 3', CRASH)),
]

others = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
          *('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_res.c',
                                                 'rp_pass.c', 'rp_present.c', 'rp_draw.c', 'rp_entry.c', 'nvn_unimpl.c')),
          'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O2', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-Werror',
         '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_TEST_SEL_MEMO',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []

objs = []


def build_others():
    for x in others:   # 不变的部分只编一次，每个变异体只重编 rp_buf.c 再链接
        o = OUT / ('obj_%s.o' % Path(x).stem)
        subprocess.run([CC, *flags, '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
        objs.append(str(o))


def run(name, code):
    src = OUT / ('buf_%s.c' % name)
    src.write_text(code, encoding='utf-8')
    o = OUT / ('buf_%s.o' % name)
    subprocess.run([CC, *flags, '-w', '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = OUT / ('t_%s' % name)
    subprocess.run([CC, *objs, str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180)


def main():
    build_others()
    src = (ROOT / BUF).read_text(encoding='utf-8')
    pos = run('positive', src)
    if pos.returncode:
        red_exit('正对照没过', pos)
    print('正对照：绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, old, new, want) in enumerate(mutations):
        if src.count(old) != 1:
            raise SystemExit('【红】%s：变异锚点不唯一或不存在（%d 处）' % (name, src.count(old)))
        r = run('m%d' % i, src.replace(old, new))
        out = (r.stdout or '') + (r.stderr or '')
        wants = (want,) if isinstance(want, str) else tuple(want)
        if r.returncode == 0:
            red_exit('%s：变异体居然通过了' % name, r)
        hit = any(w is not CRASH and w in out for w in wants)
        if not hit and CRASH in wants and r.returncode < 0:
            hit = True
        if not hit:
            red_exit('%s：红在别处（期望断言含 %s）' % (name, ' 或 '.join('信号杀掉' if w is CRASH else w for w in wants)), r)
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 池影子表备忘共 %d 个变异体全部被单测拦住' % len(mutations))


main()
