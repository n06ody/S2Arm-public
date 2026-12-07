#!/usr/bin/env python3
"""回放状态跨线程延续守卫的负对照：每个变异体撤掉一处「状态延续」，t_rp_state 必须红在指定标记。
源码树不动：变异体复制到 build/ 下重编（编译命令与 runtime/tests/mk/nvn_replay.mk 的 native-test-nvn_state 同款）。
用法：python3 graphics/nvn/tests/rp_state_thread_mutation_test.py"""
import pathlib
import subprocess
import sys
import tempfile
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / 'tools'))
import cc_cache  # noqa: E402

REPO = pathlib.Path(__file__).resolve().parents[3]
CORE = ['graphics/nvn/replay/' + x for x in (
    'rp_exec.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c',
    'rp_pass.c', 'rp_store_plan.c', 'rp_present.c', 'rp_draw.c', 'rp_split.c', 'nvn_unimpl.c')]
CORE += ['graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
TEST = ['graphics/nvn/tests/t_rp_state.c', 'graphics/nvn/tests/nvn_clear_view_unused.c']
FLAGS = ['-O1', '-g', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_RP_STATE_TEST',
         '-Wall', '-Wextra', '-Wno-unused-parameter',
         '-I.', '-Igraphics/nvn/gfx/nvn', '-Igraphics/nvn/gfx/nvn/include', '-Igraphics/nvn/gfx/tex', '-Igraphics/nvn/replay']

# Darwin 的 ld64 不接受未定义弱引用：按源码登记（弱链接[replay]）逐个放行（与 native-test-nvn_* 同款）
WEAK = subprocess.run([sys.executable, str(REPO / 'tools/weak_link_decl.py'), 'flags', 'replay'],
                      check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []

MUTANTS = [
    ('提交起点清掉长期状态（模拟「每线程一份状态」）',
     '    rp_dirty_all();   // 新段：已发给后端的状态全部重发；rp_S / rp_R 不动',
     '    memset(&rp_S, 0, sizeof rp_S);   // 变异：状态不延续\n    rp_dirty_all();   // 新段：已发给后端的状态全部重发；rp_S / rp_R 不动',
     'RED S1-carry'),
]


def build(exec_src, out):
    srcs = [str(exec_src) if p == 'graphics/nvn/replay/rp_exec.c' else p for p in CORE]
    cmd = ['cc', *FLAGS, '-w', '-o', str(out), *TEST, *srcs, *WEAK, '-lm', '-lpthread']
    return cc_cache.run(cmd, cwd=REPO, capture_output=True, text=True)   # 不变的源文件本进程内只编一次（tools/cc_cache.py）


def main() -> int:
    fails = []
    with tempfile.TemporaryDirectory(prefix='rp_state_mut_') as td:
        work = pathlib.Path(td)
        base_src = REPO / 'graphics/nvn/replay/rp_exec.c'
        bin_base = work / 't_base'
        r = build(base_src, bin_base)
        if r.returncode:
            print('RED 本体编译失败', r.stderr[-400:])
            return 1
        r = subprocess.run([str(bin_base)], capture_output=True, text=True, cwd=REPO)
        if r.returncode or '0 项红' not in r.stdout:
            print('RED 本体未全绿：', r.stdout.strip()[-200:])
            return 1
        print('本体全绿：', [l for l in r.stdout.splitlines() if '项检查' in l][-1])
        print('【负对照开始】')
        for i, (why, old, new, expect) in enumerate(MUTANTS):
            text = base_src.read_text(encoding='utf-8')
            if text.count(old) != 1:
                fails.append(f'{why}：锚点不唯一或缺失')
                continue
            mut = work / f'rp_exec_mut{i}.c'
            mut.write_text(text.replace(old, new), encoding='utf-8')
            bin_mut = work / f't_mut{i}'
            r = build(mut, bin_mut)
            if r.returncode:
                fails.append(f'{why}：变异体编译失败（编译失败不算有效的红）')
                continue
            r = subprocess.run([str(bin_mut)], capture_output=True, text=True, cwd=REPO)
            if r.returncode == 0 or expect not in r.stdout:
                fails.append(f'{why}：期望 {expect}，实得退出 {r.returncode} / 输出 {r.stdout.strip()[-160:]}')
            else:
                print(f'变异{i} 红在 {expect}（{why}）')
        print('【负对照结束】')
    if fails:
        for f in fails:
            print('RED', f)
        return 1
    print(f'rp_state_thread_mutation：{len(MUTANTS)} 个变异体全部红在指定断言')
    return 0


if __name__ == '__main__':
    sys.exit(main())
