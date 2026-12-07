#!/usr/bin/env bash
# 门禁只看：graphics/nvn/replay/rp_draw_same.inc graphics/nvn/replay/rp_draw.c graphics/nvn/replay/rp_state.c graphics/nvn/replay/rp_buf.c graphics/nvn/replay/rp_buf_alias.inc graphics/nvn/replay/rp_res.c graphics/nvn/tests/t_nvn_draw_same.c graphics/nvn/replay/rp_res.h
# 一笔里「和上一笔一样」的段短路（nvk_draw_same）：随机命令流三档逐笔相同 + 比对档 0 红 + 回放核整套在比对档 0 红 + 每个失效条件拿掉一个的负对照
set -euo pipefail
repo="$(cd "$(dirname "$0")/.." && pwd)"; tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT; cd "$repo"
python3 - "$repo" "$tmp" <<'PY'
import os, re, subprocess, sys
repo, D = sys.argv[1:]; os.chdir(repo); cc = os.environ.get('CC', 'cc')
def die(s): print('【红】' + s); sys.exit(1)
mk = open('runtime/tests/mk/nvn_replay.mk').read()
core = re.search(r'^NVN_REPLAY_CORE := (.*?)\n(?=[^ \t])', mk, re.M | re.S)[1].replace('\\\n', ' ').replace('$(NVN_REPLAY_DIR)', 'graphics/nvn/replay').split()
weak = subprocess.check_output([sys.executable, 'tools/weak_link_decl.py', 'flags', 'replay'], text=True).split() if sys.platform == 'darwin' else []
INC = ['-I.', '-Igraphics/nvn/gfx/nvn', '-Igraphics/nvn/gfx/nvn/include', '-Igraphics/nvn/gfx/tex', '-Igraphics/nvn/replay']
F = ['-O1', '-g', '-w', '-DS2A_TEST_TS_ALLOC', '-DS2A_TEST_TREG_SCRUB', '-DS2A_TEST_SEL_MEMO', '-std=c11', '-D_DEFAULT_SOURCE', *INC]
srcs = core + ['graphics/nvn/tests/t_nvn_draw_same.c', 'graphics/nvn/tests/nvn_clear_view_unused.c']
def obj(f): return D + '/' + os.path.basename(f) + '.o'
def comp(f, out, extra=()): subprocess.run([cc, *F, *extra, '-c', f, '-o', out], check=True)
def link(objs, out, extra=()): subprocess.run([cc, *objs, *extra, *weak, '-lm', '-o', out], check=True)
for f in srcs: comp(f, obj(f))
SEEDS = range(1, 15)
def run(b, mode, seed):
    r = subprocess.run([b, str(mode), str(seed), '60'], capture_output=True, text=True, errors='replace', timeout=120)
    k = re.search(r'绘制 (\d+) 笔；相同 (\d+)/(\d+)/(\d+)/(\d+)/(\d+) 红 (\d+)/(\d+)/(\d+)/(\d+)/(\d+) 用例内红 (\d+)', r.stderr)
    return r.stdout, (sum(map(int, k.groups()[6:11])) if k else 99), r.returncode, (tuple(map(int, k.groups()[:6])) if k else None)
B = D + '/base'; link([obj(f) for f in srcs], B)
base = {s: run(B, 0, s)[0] for s in SEEDS}
def test(b):
    u = subprocess.run([b, 'unit'], capture_output=True, text=True)
    if u.returncode or ' 0 红' not in u.stdout: return '单元用例红'
    for s in SEEDS:
        o1, _, rc, _ = run(b, 1, s)
        if rc or o1 != base[s]: return '种子 %d 真短路档与基准不同' % s
        o2, r2, rc, _ = run(b, 2, s)
        if rc or r2 or o2 != base[s]: return '种子 %d 比对档红 %d' % (s, r2)
        r = subprocess.run([b, '1', str(s), '60', '22'], capture_output=True, text=True, errors='replace', timeout=120)   # 只开存储 / 常量 / 动态
        k = re.search(r'真沿用 (\d+)/(\d+)/(\d+)/(\d+)/(\d+)', r.stderr)
        if r.returncode or r.stdout != base[s] or not k or int(k[1]) or int(k[4]): return '种子 %d 按类开 0x16 不对（顶点流 / 贴图有沿用或结果不同）' % s
    return None
e = test(B)
if e: die(e)
k = [run(B, 1, s)[3] for s in SEEDS]; draws = sum(x[0] for x in k); same = [sum(x[i] for x in k) for i in range(1, 6)]
if min(same) < draws // 20: die('短路几乎没走到：绘制 %d，每段相同 %s' % (draws, same))
print('随机流 %d 个种子 %d 笔，三档逐笔相同、比对档 0 红；每段短路成立（顶点流 / 存储 / 常量待写回 / 贴图 / 动态）%s' % (len(SEEDS), draws, same), flush=True)
# 按类开（nvk_draw_same_mask）：只开存储 / 常量 / 动态（2|4|16 = 22）与单开每一类，1 档仍与基准逐笔相同；没开的类一笔不沿用、开了的有沿用
for mask in (22, 1, 2, 4, 8, 16):
    took = [0] * 5
    for sd in SEEDS:
        r = subprocess.run([B, '1', str(sd), '60', str(mask)], capture_output=True, text=True, errors='replace', timeout=120)
        if r.returncode or r.stdout != base[sd]: die('按类开 %#x 种子 %d 与基准不同' % (mask, sd))
        k = re.search(r'真沿用 (\d+)/(\d+)/(\d+)/(\d+)/(\d+)', r.stderr)
        if not k: die('按类开 %#x：没有「真沿用」行' % mask)
        took = [x + int(y) for x, y in zip(took, k.groups())]
    for c in range(5):
        if (mask >> c & 1) != (took[c] > 0): die('按类开 %#x：第 %d 类真沿用 %d 笔（开了的必须有、没开的必须 0）' % (mask, c, took[c]))
print('按类开 6 种掩码：与基准逐笔相同，没开的类 0 笔沿用', flush=True)
# 回放核整套在 1 档（真短路）与 2 档（比对）：用例里注入开关
t = open('graphics/nvn/tests/t_nvn_replay.c').read(); a = '    if (!strcmp(name, "nvk_tex_reupload_diag")) return g_flag_tdiag;'
if t.count(a) != 1: die('回放核用例的开关替身锚点变了')
for dm, lbl in ((1, '真短路档'), (2, '比对档')):
    open(D + '/t_nvn_replay.c', 'w').write(t.replace(a, a + '\n    if (!strcmp(name, "nvk_draw_same")) return %d;' % dm))
    comp(D + '/t_nvn_replay.c', D + '/rt.o', ['-Igraphics/nvn/tests']); link([obj(f) for f in core] + [D + '/rt.o', obj('graphics/nvn/tests/nvn_clear_view_unused.c')], D + '/rt')
    r = subprocess.run([D + '/rt', 'docs/直连_Vulkan回放接线表.tsv'], capture_output=True, text=True); L = [l for l in r.stdout.splitlines() if 't_nvn_replay：' in l]
    if r.returncode or not L or '，0 项红' not in L[-1]: die('回放核整套（%s）：' % lbl + r.stdout[-400:] + r.stderr[-200:])
    if dm == 2 and '短路判定说' in r.stdout + r.stderr: die('回放核整套里比对档有红')
    print('回放核整套，%s：' % lbl + L[-1], flush=True)
# 消毒器
subprocess.run([cc, *F, '-fsanitize=address,undefined', *srcs, *weak, '-lm', '-o', D + '/asan'], check=True)
for m in ('0', '1', '2'):
    for s in (1, 2, 3):
        r = subprocess.run([D + '/asan', m, str(s), '30'], capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        if r.returncode or 'ERROR: AddressSanitizer' in r.stderr or 'runtime error' in r.stderr: die('ASan / UBSan 档 %s 种子 %d：' % (m, s) + r.stderr[-600:])
print('ASan / UBSan 干净', flush=True)
MUT = (lambda I,S,B,R:[
('取不到页代号的整段重传不推解析代号',B,'if (!tracked && !s->untracked && synced_pages) ep_bump();',''),
('加保护没落地的页不推解析代号',B,'                    else ep_bump();   // 加保护没落地','                    else (void)0;   // 加保护没落地'),
('按类开：不看掩码',I,'return g_sm_mode == 1 && (g_sm_mask >> s & 1); }','return g_sm_mode == 1; }'),
('段：不看日志序号',I,'p->e.dirty != now.dirty || p->e.lser != now.lser ? SMW_DIRTY','p->e.dirty != now.dirty ? SMW_DIRTY'),
('贴图：不看日志序号',R,'t->lser != vt_lser(&st_) || ',''),
('段：不看日志写到一半',I,'p->ok = g_sm_mode && !big && !p->e.lbusy; }','p->ok = g_sm_mode && !big; }'),
('贴图：不看日志写到一半',R,' || (g_vt.cpu && g_vt.lbusy)) return 0;',') return 0;'),
('段：不看提交',I,'p->e.sub != now.sub ? SMW_SUB','0 ? SMW_SUB'),
('段：不看解析代号',I,'p->e.ep != now.ep ? SMW_EPOCH','0 ? SMW_EPOCH'),
('段：不看写代号',I,'p->e.dirty != now.dirty || p->e.lser','0 || p->e.lser'),
('段：不看映射代号',I,'p->e.map != now.map || p->e.pool != now.pool','p->e.pool != now.pool'),
('段：不看程序',I,'else if (p->pg != pg) w = SMW_PROG;','else if (0) w = SMW_PROG;'),
('段：不看地址表',I,'p->key != key || p->n != n || memcmp(p->a, a, sizeof *a * (size_t)n) || memcmp(p->l, l, sizeof *l * (size_t)n)','p->key != key || p->n != n || memcmp(p->l, l, sizeof *l * (size_t)n)'),
('段：不看长度表',I,' || memcmp(p->l, l, sizeof *l * (size_t)n)) w = SMW_INPUT',') w = SMW_INPUT'),
('段：不看跟踪可靠',I,': nvn_dirty_tracking_unreliable() || !rp_buf_reuse_ok() || __atomic','  : !rp_buf_reuse_ok() || __atomic'),
('动态：不看版本',I,'g_sm.dyn_ver != rp_V.dyn || ',''),
('动态：不看命令段',I,'g_sm.dyn_c != c || g_sm.dyn_all != rp_V.all ? SMW_CMD','0 ? SMW_CMD'),
('动态：不看尺寸',I,'g_sm.tw != tw || g_sm.th != th || ',''),
('贴图：不看版本',I,'memcmp(g_sm.tv, v, sizeof v) ? SMW_INPUT','0 ? SMW_INPUT'),
('贴图：不看全脏号',I,'g_sm.tex_all != rp_V.all ? SMW_CMD','0 ? SMW_CMD'),
('贴图：不看池起点',I,'g_sm.tex_base != rp_S.tex_base || g_sm.samp_base != rp_S.samp_base || g_sm.samp_pool_n != rp_S.samp_pool_n ? SMW_INPUT','0 ? SMW_INPUT'),
('贴图：只看前两阶段',I,'for (int st = 0; st < RP_PROG_STAGES; st++)','for (int st = 0; st < RP_PROG_STAGES && st < 2; st++)'),
('贴图：不看程序',I,'g_sm.tex_pg != pg ? SMW_PROG','0 ? SMW_PROG'),
('贴图：不核视图代号',I,': !rp_view_track_reuse(&g_sm.track) ? SMW_STAMP : SMW_SAME',': SMW_SAME'),
('解析代号：换镜像不立',B,'g_mirror_cur ^= 1; ep_bump();','g_mirror_cur ^= 1;'),
('解析代号：登记不立',B,'    ep_bump();\n    struct shadow *s = shadow_get(mem, size); uint64_t id = 0;','    struct shadow *s = shadow_get(mem, size); uint64_t id = 0;'),
('解析代号：落地不立',B,'    ep_bump();\n    for (int i = s->nlr','    for (int i = s->nlr'),
('解析代号：别名两处都不立','graphics/nvn/replay/rp_buf_alias.inc',[('pthread_mutex_lock(&g_bmu); ep_bump();','pthread_mutex_lock(&g_bmu);'),('    if (!m->synced) return;\n    ep_bump();','    if (!m->synced) return;')],''),
('状态：贴图不换号',S,'ARGS(b->stage); VERL(tex[b->stage]);','ARGS(b->stage);'),
('状态：视口不换号',S,"if (memcmp(S->vp[b->first + i], b->v[i], 16)) VERL(dyn); ",""),
('状态：裁剪不换号',S,"if (!R->has_sc || memcmp(&R->sc, a, sizeof R->sc)) VERL(dyn);",""),
('状态：模板不换号',S,"            VERL(dyn);   // 模板三个动态量",'            ;   // 模板三个动态量'),
('状态：混合常量不换号',S,"if (memcmp(S->blend_color, ((const p_blend_color *)a)->rgba, 16)) VERL(dyn);",""),
('状态：深度范围不换号',S,"if (memcmp(&S->dr[0], &b->n, 4) || memcmp(&S->dr[1], &b->f, 4)) VERL(dyn); ",""),
('状态：偏移不换号',S,"if (memcmp(&S->po, a, sizeof S->po)) VERL(dyn);",""),
('状态：深度状态不换号',S,"if (b->kind == 4 || b->kind == 5) VERL(dyn); ",""),
('状态：视口重排不换号',S,"            if (memcmp(S->vp_sw[b->first], b->sw, 4 * (size_t)b->n)) VERL(dyn);\n",""),
('动态：不看深度夹取',I,' || g_sm.clamp != (rp_S.depth_clamp != 0)',''),
('解析代号：页作废不立',B,'    ep_bump();\n    if (len > s->size - off) len = s->size - off;','    if (len > s->size - off) len = s->size - off;'),

('全部重发不换号',S,'args_dirty_all(); VER(all); }','args_dirty_all(); }'),
('跟踪：CPU 内容不看写代号',R,"t->dnow != nvn_dirty_now() || ",""),
('跟踪：不比代号',R,"if (!t->ok || rp_rs_on() || vm_stamp_now() != t->stamp) return 0;","if (!t->ok || rp_rs_on()) return 0;"),
('跟踪：不可记的也沿用',R,"g_vt.on = 0; out->ok = 0; if (g_vt.bad) return 0;","g_vt.on = 0; out->ok = 0;"),
('跟踪：不标本轮交出',R,"for (int i = 0; i < t->n; i++) __atomic_store_n(&g_vf_seen[t->slot[i]], (uint32_t)tok, __ATOMIC_SEQ_CST);",""),
('顶点流：新段不清已发','graphics/nvn/replay/rp_draw.c',"if (g_sm.sent_c != c || g_sm.sent_all != rp_V.all) { g_sm.sent_c = c; g_sm.sent_all = rp_V.all; g_sm.sent = 0; }","if (g_sm.sent_c != c) { g_sm.sent_c = c; g_sm.sent = 0; }"),
('跟踪：采样预绑定复用不报','graphics/nvn/replay/rp_draw.c',"            rp_view_track_note(slot->cpu);","            (void)slot;"),
('顶点流：已发不比偏移','graphics/nvn/replay/rp_draw.c',"g_sm.sent_vb[i] == vb_buf[i] && g_sm.sent_vo[i] == vb_off[i]","g_sm.sent_vb[i] == vb_buf[i]"),
('存储：不看地址','graphics/nvn/replay/rp_draw.c',"same_list(SM_SB, c, (uint32_t)nb, nb, ba, bl, g_prog)","same_list(SM_SB, c, (uint32_t)nb, 0, ba, bl, g_prog)"),
])('graphics/nvn/replay/rp_draw_same.inc','graphics/nvn/replay/rp_state.c','graphics/nvn/replay/rp_buf.c','graphics/nvn/replay/rp_res.c')
print('【负对照开始】', flush=True)
for name, f, a, b in MUT:
    s = open(f).read(); pairs = a if isinstance(a, list) else [(a, b)]
    for x, _ in pairs:
        if s.count(x) != 1: die('负对照锚点失效：%s（%d 处）' % (name, s.count(x)))
    for x, y in pairs: s = s.replace(x, y)
    objs = {g: obj(g) for g in srcs}
    if f.endswith('.inc'):
        host = 'graphics/nvn/replay/rp_draw.c' if 'draw_same' in f else 'graphics/nvn/replay/rp_buf.c'
        os.makedirs(D + '/inc', exist_ok=True)
        for q in os.listdir(D + '/inc'): os.remove(D + '/inc/' + q)
        open(D + '/inc/' + os.path.basename(f), 'w').write(s); src = D + '/inc/' + os.path.basename(host); open(src, 'w').write(open(host).read())
        ex = ['-I' + D + '/inc', '-Igraphics/nvn/replay']
    else: host = f; src = D + '/mut_' + os.path.basename(f); open(src, 'w').write(s); ex = ['-Igraphics/nvn/replay']
    comp(src, D + '/m.o', ex); objs[host] = D + '/m.o'; link([objs[g] for g in srcs], D + '/mut')
    why = test(D + '/mut')
    if not why: die('负对照没变红：' + name)
print('负对照 %d 个都红' % len(MUT)); print('【负对照结束】')
PY
echo 'rp_draw_same_test 全过'
