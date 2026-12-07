#!/usr/bin/env python3
"""提交内 DONT_CARE 前瞻（rp_store_plan.c）的点变异：
每个变异体把判定放宽一处，t_nvn_replay 的 t_store_dontcare 必须红在点名的那一条检查上。
源码树不动：变异体写进 build/ 下的副本，只重编被改的那个文件再链接。
用法：python3 graphics/nvn/tests/store_dontcare_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build/store-dontcare-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
PLAN = 'graphics/nvn/replay/rp_store_plan.c'
TEST = 'graphics/nvn/tests/t_nvn_replay.c'
mutations = [
    ('读 / NEED 不拦（采样后照样 DONT_CARE）', PLAN,
     [('if (e->kind == SP_READ || e->kind == SP_NEED) { if (why) *why = RP_STORE_READ; return 0; }',
       'if (e->kind == SP_READ || e->kind == SP_NEED) continue;')],
     'q1[2] > 0'),
    ('部分清除当整面（scissor / 掩码不算）', PLAN,
     [('const int full = mask == 0xf && sp_scissor_full(g_rt.color[c.index], hv, v);',
       'const int full = mask != 0;')],
     'q1[4] >= 2'),
    ('续开 ATT 不拦（barrier 后 LOAD 也当无读）', PLAN,
     [('if (e->seq < end && e->rtseq < P) continue;', 'if (1) continue;')],
     'q1[3] > 0'),
    ('整面 CLEAR 不当证明（全 STORE）', PLAN,
     [('if (sp_match_clear(e, plane, lv, sl)) { if (why) *why = RP_STORE_CLEAR; return 1; }',
       'if (sp_match_clear(e, plane, lv, sl)) continue;')],
     'q1[0] - q0[0] >= 2'),
    ('OP_JUMP 不跟（跨块链整提交作废）', PLAN,
     [('            p = t; continue; }', '            sp_fail(SP_IX_JUMP_CALL); return; }')],
     'g_pd[0].store_proven == (uint16_t)(1u | (1u << 8))'),
    ('OP_CALL 不跟（子列表的整面清看不见）', PLAN,
     [('            sp_walk((const uint8_t *)(uintptr_t)t, depth + 1);', '            (void)t;')],
     'g_pd[0].store_proven == (uint16_t)(1u | (1u << 8))'),
    ('列表 END 当提交尾（跨列表的读看不见）', PLAN,
     [('        case OP_BARRIER: case OP_WAIT_SYNC: return i;   // OP_END 不截：一个提交可以有多条命令列表，后面列表的读 / 清仍要看见',
       '        case OP_BARRIER: case OP_WAIT_SYNC: case OP_END: return i;')],
     '(g_pd[0].store_proven & 1) == 0'),
    ('重复 CALL 的同一笔绘制让整提交作废', PLAN,
     [('        if (g_oph[h].p == p) { sp_ix(SP_IX_DUP_PTR); g_oph[h].seq = UINT32_MAX; return; }   // 同一笔绘制记录被执行两次：这一笔的序号有歧义，只拒这一遍，不整提交作废',
       '        if (g_oph[h].p == p) { sp_fail(SP_IX_DUP_PTR); return; }')],
     'g_pd[0].store_proven == (uint16_t)(1u | (1u << 8))'),
    ('未登记句柄当整提交作废（1024 格快照爆表）', PLAN,
     [('            if (!ok) sp_ix(SP_IX_HANDLE_MISS);   // 未登记按空槽处理：真回放也采不到，不整提交作废',
       '            if (!ok && h) { sp_fail(SP_IX_HANDLE_MISS); return 0; }')],
     'g_pd[0].store_proven == (uint16_t)(1u | (1u << 8))'),
    ('延后绑定不解析（源内存里就是本附件也当空槽）', PLAN,
     [('            p_bind_handles hb; b = rp_bind_handles_fresh(b, 0, &hb);\n            if (b->defer || b->src) sp_ix(SP_IX_DEFER_BIND);   // 源指针不可用：按记录里的零句柄（真回放同样落零）',
       '            p_bind_handles hb; (void)hb;\n            if (b->defer || b->src) sp_ix(SP_IX_DEFER_BIND);')],
     '(g_pd[0].store_proven & 1) == 0 && (g_pd[0].store_proven & (1u << 8))'),
]
others = [TEST, 'graphics/nvn/tests/nvn_clear_view_unused.c',
          *('graphics/nvn/replay/' + x for x in (
              'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c',
              'rp_buf.c', 'rp_present.c', 'rp_draw.c', 'nvn_unimpl.c', 'rp_pass.c', 'rp_exec.c', 'rp_store_plan.c', 'rp_split.c')),
          'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
INC = ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay')
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE',
         '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB']
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'],
                      check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []


def obj(rel, d, src=None, pre_inc=None, strict=True):
    o = d / (Path(rel).stem + '.o')
    incs = ([] if pre_inc is None else ['-I' + str(pre_inc)]) + ['-I' + str(ROOT / x) for x in INC]
    subprocess.run([CC, *flags, *(['-Werror'] if strict else ['-w']), *incs, '-c', str(src or ROOT / rel), '-o', str(o)],
                   check=True, cwd=ROOT)
    return o


def run_exe(objs, d):
    exe = d / 't'
    subprocess.run([CC, *map(str, objs), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True,
                          cwd=ROOT, timeout=300)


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
            assert code.count(old) == 1, (name, '变异锚点', old[:70])
            code = code.replace(old, new)
        src = d / Path(rel).name; src.write_text(code, encoding='utf-8')
        mobjs = dict(objs); mobjs[rel] = obj(rel, d, src=src, strict=False)
        r = run_exe(mobjs.values(), d)
        out = r.stdout + r.stderr
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        reds = [l for l in out.splitlines() if '【红】' in l]
        hit = [l for l in reds if want in l]
        if not hit:
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:8])))
        print('  %s：已拦住（%s）' % (name, hit[0].strip()[:120]), flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 提交内 DONT_CARE 共 %d 个变异体全部被单测拦住' % len(mutations))


main()
