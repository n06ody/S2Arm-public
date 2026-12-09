# native-test-nvn_replay：Vulkan 回放核心（graphics/nvn/replay，docs/设计_Vulkan回放层重搭.md）的宿主单测。
# 纯 C：后端（nvn_gpu_*）与平台件（nvn_plat_*）在单测里用替身，不需要 GPU。
#   1. C11 -Werror 编译并运行；接线表 docs/直连_Vulkan回放接线表.tsv 的值与命令名逐行对名字表；
#   2. 分层扫描：回放核心（rp_*.c / rp_*.h / nvn_unimpl.* / nvn_plat.h）注释外不许出现 Vulkan / Metal / 安卓 / 鸿蒙的头文件与类型，
#      也不许直接读系统属性或环境变量（开关只走 nvn_plat_flag）。nvn_plat_vk.h 是给后端的，不在扫描范围。
NVN_REPLAY_DIR := graphics/nvn/replay
NVN_REPLAY_CORE := $(NVN_REPLAY_DIR)/rp_exec.c $(NVN_REPLAY_DIR)/rp_copy_t2b.c $(NVN_REPLAY_DIR)/rp_clear_tex.c $(NVN_REPLAY_DIR)/rp_draw_tex.c $(NVN_REPLAY_DIR)/rp_state.c $(NVN_REPLAY_DIR)/rp_entry.c $(NVN_REPLAY_DIR)/rp_res.c $(NVN_REPLAY_DIR)/rp_buf.c $(NVN_REPLAY_DIR)/rp_pass.c $(NVN_REPLAY_DIR)/rp_present.c $(NVN_REPLAY_DIR)/rp_draw.c $(NVN_REPLAY_DIR)/rp_split.c $(NVN_REPLAY_DIR)/nvn_unimpl.c \
  graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/tex/nvn_deswizzle.c
# 回放核心对平台 / 后端的可选件写的是弱引用（缺实现 = 地址为空、走不到调用）。ELF 链接器认未定义弱符号，苹果 ld 默认不认：
#   逐个列名允许缺，不用 dynamic_lookup 一刀切——真漏掉的强符号照样链接红。放行清单只从源码登记生成（「// 弱链接[replay]：符号」，见 tools/weak_link_decl.py）
ifeq ($(shell uname -s),Darwin)
NVN_REPLAY_WEAK = $(shell S2A_GATE_STEP=0 python3 tools/weak_link_decl.py flags replay)   # 用到才求值（= 不是 :=）：本文件随 runtime 总 make 引入，iOS 出壳也会读到这行；立即求值会让出壳去扫安卓源码（壳输入表外 112 个文件）
endif
NVN_REPLAY_SCAN = perl -0pe 's\#/\*.*?\*/\#\#gs; s\#//[^\n]*\#\#g' $(NVN_REPLAY_DIR)/rp_*.c $(NVN_REPLAY_DIR)/rp_*.h $(wildcard $(NVN_REPLAY_DIR)/rp_*.inc) $(NVN_REPLAY_DIR)/nvn_unimpl.c $(NVN_REPLAY_DIR)/nvn_unimpl.h $(NVN_REPLAY_DIR)/nvn_plat.h
.PHONY: native-test-nvn_replay
native-test-nvn_replay:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -DS2A_TEST_ANDROID_SPLIT -DS2A_TEST_TS_ALLOC -DS2A_GPU_LAND_TEST -DS2A_TEST_TREG_SCRUB -DS2A_TEST_SEL_MEMO -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_replay graphics/nvn/tests/t_nvn_replay.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lm
	@bad=$$($(NVN_REPLAY_SCAN) | grep -nE '\b(MTL[A-Za-z0-9_]*|CAMetal[A-Za-z]*|Vk[A-Z][A-Za-z0-9]*|VK_[A-Z0-9_]+|vk[A-Z][A-Za-z]*|ANativeWindow|AHardwareBuffer|OHNativeWindow|__system_property_get|getenv)\b|#(include|import) *[<"](Metal|QuartzCore|vulkan|android|jni|hilog)' || true); \
	  if [ -n "$$bad" ]; then echo "【红】 回放核心出现图形 API / 平台专有内容（注释外）：$$bad"; exit 1; fi; \
	  echo "分层扫描：回放核心注释外图形 API / 平台专有 0 处"
	timeout 30 $(BUILD)/tests/t_nvn_replay --split-draws
	timeout 30 $(BUILD)/tests/t_nvn_replay --split-idle
	timeout 30 $(BUILD)/tests/t_nvn_replay docs/直连_Vulkan回放接线表.tsv
	timeout 30 $(BUILD)/tests/t_nvn_replay --sync-reuse
	timeout 30 $(BUILD)/tests/t_nvn_replay --sync-mid
	T_SYNC_MID=0 timeout 30 $(BUILD)/tests/t_nvn_replay --sync-mid
	timeout 30 $(BUILD)/tests/t_nvn_replay --land-missing-write
	timeout 30 $(BUILD)/tests/t_nvn_replay --ubo-dirty-split
	timeout 30 $(BUILD)/tests/t_nvn_replay --bind-only
	timeout 30 $(BUILD)/tests/t_nvn_replay --bindless-inc
	@out=$$(mktemp); trap 'rm -f "$$out"' EXIT; rc=0; \
	  S2A_TEST_WITHDRAW_BINDLESS_INC=1 timeout 30 $(BUILD)/tests/t_nvn_replay --bindless-inc > "$$out" 2>&1 || rc=$$?; \
	  test "$$rc" -eq 1 && grep -qF 'unrelated=16 changed=16 repeat=0 expected=0/1/0' "$$out" && \
	  grep -qF 'bindless RT wake changed=0 repeated=0 writes=0 expected=1/0/0' "$$out" || { cat "$$out"; exit 1; }; \
	  echo '✓ 整池增量撤回：异池登记重写 16 槽，RT 首写未触发复核'
	timeout 30 $(BUILD)/tests/t_nvn_replay --pin-tmp-owner   # 钉住临时视图归建它的线程：别的线程多收一次窗口不放它、本线程收窗口才放
	T_VIEW_MEMO=1 timeout 30 $(BUILD)/tests/t_nvn_replay --view-memo-tmp   # 取视图备忘不许记窗口内临时视图（视图表一组全钉住时建、窗口结束即放）
	@n=$$(grep -c '负对照锚点：view-memo-tmp' $(NVN_REPLAY_DIR)/rp_res.c); if [ "$$n" != 1 ]; then echo "【红】 负对照锚点 view-memo-tmp 应恰 1 处，实为 $$n 处"; exit 1; fi; \
	  perl -ne 'print unless /负对照锚点：view-memo-tmp/' $(NVN_REPLAY_DIR)/rp_res.c > $(BUILD)/tests/rp_res_neg_vmtmp.c
	$(CC) $(CFLAGS) -DS2A_TEST_TS_ALLOC -DS2A_GPU_LAND_TEST -DS2A_TEST_TREG_SCRUB -DS2A_TEST_SEL_MEMO -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_replay_neg_vmtmp graphics/nvn/tests/t_nvn_replay.c graphics/nvn/tests/nvn_clear_view_unused.c $(filter-out $(NVN_REPLAY_DIR)/rp_res.c,$(NVN_REPLAY_CORE)) $(BUILD)/tests/rp_res_neg_vmtmp.c $(NVN_REPLAY_WEAK) -lm
	@if T_VIEW_MEMO=1 timeout 30 $(BUILD)/tests/t_nvn_replay_neg_vmtmp --view-memo-tmp > $(BUILD)/tests/t_nvn_replay_neg_vmtmp.out 2>&1; then echo "【红】 负对照（撤掉临时视图置 g_res_volatile）没红"; cat $(BUILD)/tests/t_nvn_replay_neg_vmtmp.out; exit 1; \
	  else grep -q 'stale=1' $(BUILD)/tests/t_nvn_replay_neg_vmtmp.out || { echo "【红】 负对照红了但不是 stale=1（场景没成立）"; cat $(BUILD)/tests/t_nvn_replay_neg_vmtmp.out; exit 1; }; echo "负对照：撤掉修法后 --view-memo-tmp 红（stale=1）"; fi
	timeout 30 $(BUILD)/tests/t_nvn_replay --frec-gputex   # 帧回放载回只在 GPU 上的贴图：直接进后端存储、归 GPU，不经游戏内存（同址的不互相盖掉、同一存储的别的对象共用）
	@n=$$(grep -c '负对照锚点：frec-gputex' $(NVN_REPLAY_DIR)/rp_res.c); if [ "$$n" != 1 ]; then echo "【红】 负对照锚点 frec-gputex 应恰 1 处，实为 $$n 处"; exit 1; fi; \
	  perl -ne 'print unless /负对照锚点：frec-gputex/' $(NVN_REPLAY_DIR)/rp_res.c > $(BUILD)/tests/rp_res_neg_frec.c
	$(CC) $(CFLAGS) -DS2A_TEST_TS_ALLOC -DS2A_GPU_LAND_TEST -DS2A_TEST_TREG_SCRUB -DS2A_TEST_SEL_MEMO -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -Wno-unused-parameter -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_replay_neg_frec graphics/nvn/tests/t_nvn_replay.c graphics/nvn/tests/nvn_clear_view_unused.c $(filter-out $(NVN_REPLAY_DIR)/rp_res.c,$(NVN_REPLAY_CORE)) $(BUILD)/tests/rp_res_neg_frec.c $(NVN_REPLAY_WEAK) -lm
	@if timeout 30 $(BUILD)/tests/t_nvn_replay_neg_frec --frec-gputex > $(BUILD)/tests/t_nvn_replay_neg_frec.out 2>&1; then echo "【红】 负对照（撤掉载回进后端存储）没红"; cat $(BUILD)/tests/t_nvn_replay_neg_frec.out; exit 1; \
	  else grep -q 'owned=0,0 ups=0' $(BUILD)/tests/t_nvn_replay_neg_frec.out && grep -q 'frec-gputex verify: 2/0/2' $(BUILD)/tests/t_nvn_replay_neg_frec.out || { echo "【红】 负对照红了但不是 owned=0,0 ups=0、载回核对读不回 2 条（场景没成立）"; cat $(BUILD)/tests/t_nvn_replay_neg_frec.out; exit 1; }; \
	  echo "负对照：撤掉载回进后端存储后 --frec-gputex 红（$$(grep -c '【红】' $(BUILD)/tests/t_nvn_replay_neg_frec.out) 项，owned=0,0 ups=0；载回核对 2 条读不回，核对本身抓得到）"; fi
	@perl -pe 's/vol = img \* \(size_t\)\(r->depth > 1 \? r->depth : 1\)/vol = img/ if /负对照锚点：frec-gputex.*frec-gputex-vol/' $(NVN_REPLAY_DIR)/rp_res.c > $(BUILD)/tests/rp_res_neg_frecvol.c; \
	  if cmp -s $(NVN_REPLAY_DIR)/rp_res.c $(BUILD)/tests/rp_res_neg_frecvol.c; then echo "【红】 负对照 frec-gputex-vol 没改到（锚点行的体积写法变了）"; exit 1; fi
	$(CC) $(CFLAGS) -DS2A_TEST_TS_ALLOC -DS2A_GPU_LAND_TEST -DS2A_TEST_TREG_SCRUB -DS2A_TEST_SEL_MEMO -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_replay_neg_frecvol graphics/nvn/tests/t_nvn_replay.c graphics/nvn/tests/nvn_clear_view_unused.c $(filter-out $(NVN_REPLAY_DIR)/rp_res.c,$(NVN_REPLAY_CORE)) $(BUILD)/tests/rp_res_neg_frecvol.c $(NVN_REPLAY_WEAK) -lm
	@if timeout 30 $(BUILD)/tests/t_nvn_replay_neg_frecvol --frec-gputex > $(BUILD)/tests/t_nvn_replay_neg_frecvol.out 2>&1; then echo "【红】 负对照（交后端只给一片的长度）没红"; cat $(BUILD)/tests/t_nvn_replay_neg_frecvol.out; exit 1; \
	  else grep -q 'short=2 ups=2 verify=.* img=32,64' $(BUILD)/tests/t_nvn_replay_neg_frecvol.out || { echo "【红】 负对照红了但不是 short=2 img=32,64（场景没成立）"; cat $(BUILD)/tests/t_nvn_replay_neg_frecvol.out; exit 1; }; \
	  echo "负对照：交后端只给一片长度（12-04 真机的错）后 --frec-gputex 红（$$(grep -c '【红】' $(BUILD)/tests/t_nvn_replay_neg_frecvol.out) 项，short=2 img=32,64）"; fi
	@n=$$(grep -c '负对照锚点：frec-wstamp' $(NVN_REPLAY_DIR)/rp_res.c); if [ "$$n" != 1 ]; then echo "【红】 负对照锚点 frec-wstamp 应恰 1 处，实为 $$n 处"; exit 1; fi; \
	  perl -ne 'print unless /负对照锚点：frec-wstamp/' $(NVN_REPLAY_DIR)/rp_res.c > $(BUILD)/tests/rp_res_neg_wstamp.c
	$(CC) $(CFLAGS) -DS2A_TEST_TS_ALLOC -DS2A_GPU_LAND_TEST -DS2A_TEST_TREG_SCRUB -DS2A_TEST_SEL_MEMO -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_replay_neg_wstamp graphics/nvn/tests/t_nvn_replay.c graphics/nvn/tests/nvn_clear_view_unused.c $(filter-out $(NVN_REPLAY_DIR)/rp_res.c,$(NVN_REPLAY_CORE)) $(BUILD)/tests/rp_res_neg_wstamp.c $(NVN_REPLAY_WEAK) -lm
	@if timeout 30 $(BUILD)/tests/t_nvn_replay_neg_wstamp --frec-gputex > $(BUILD)/tests/t_nvn_replay_neg_wstamp.out 2>&1; then echo "【红】 负对照（撤掉写序记录）没红"; cat $(BUILD)/tests/t_nvn_replay_neg_wstamp.out; exit 1; \
	  else grep -q 'frec-end: n=3 st=1,1,1' $(BUILD)/tests/t_nvn_replay_neg_wstamp.out || { echo "【红】 负对照红了但不是 st=1,1,1（场景没成立）"; cat $(BUILD)/tests/t_nvn_replay_neg_wstamp.out; exit 1; }; \
	  echo "负对照：撤掉写序记录后 --frec-gputex 红（$$(grep -c '【红】' $(BUILD)/tests/t_nvn_replay_neg_wstamp.out) 项，帧末对照全成「回放没写」st=1,1,1）"; fi
	@n=$$(grep -c '负对照锚点：frec-memd' $(NVN_REPLAY_DIR)/rp_frec.inc); if [ "$$n" != 1 ]; then echo "【红】 负对照锚点 frec-memd 应恰 1 处，实为 $$n 处"; exit 1; fi; \
	  mkdir -p $(BUILD)/tests/neg_memd && perl -pe 's/h != hash\[hi\]/0/ if /负对照锚点：frec-memd/' $(NVN_REPLAY_DIR)/rp_frec.inc > $(BUILD)/tests/neg_memd/rp_frec.inc && cp $(NVN_REPLAY_DIR)/rp_entry.c $(BUILD)/tests/neg_memd/rp_entry.c; \
	  if cmp -s $(NVN_REPLAY_DIR)/rp_frec.inc $(BUILD)/tests/neg_memd/rp_frec.inc; then echo "【红】 负对照 frec-memd 没改到（锚点行的比较写法变了）"; exit 1; fi
	$(CC) $(CFLAGS) -DS2A_TEST_TS_ALLOC -DS2A_GPU_LAND_TEST -DS2A_TEST_TREG_SCRUB -DS2A_TEST_SEL_MEMO -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-variable -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_replay_neg_memd graphics/nvn/tests/t_nvn_replay.c graphics/nvn/tests/nvn_clear_view_unused.c $(filter-out $(NVN_REPLAY_DIR)/rp_entry.c,$(NVN_REPLAY_CORE)) $(BUILD)/tests/neg_memd/rp_entry.c $(NVN_REPLAY_WEAK) -lm
	@if timeout 30 $(BUILD)/tests/t_nvn_replay_neg_memd --frec-gputex > $(BUILD)/tests/t_nvn_replay_neg_memd.out 2>&1; then echo "【红】 负对照（变页一律判不变）没红"; cat $(BUILD)/tests/t_nvn_replay_neg_memd.out; exit 1; \
	  else grep -q 'frec-memd: chg=0 bytes=0' $(BUILD)/tests/t_nvn_replay_neg_memd.out || { echo "【红】 负对照红了但不是 chg=0（场景没成立）"; cat $(BUILD)/tests/t_nvn_replay_neg_memd.out; exit 1; }; \
	  echo "负对照：变页一律判不变后 --frec-gputex 红（$$(grep -c '【红】' $(BUILD)/tests/t_nvn_replay_neg_memd.out) 项，chg=0：提交之间的变页录不下）"; fi
	@n=$$(grep -c '负对照锚点：frec-regchg' $(NVN_REPLAY_DIR)/rp_res.c); if [ "$$n" != 1 ]; then echo "【红】 负对照锚点 frec-regchg 应恰 1 处，实为 $$n 处"; exit 1; fi; \
	  perl -pe 's/ g_reg_changes\+\+; \}/ }/ if /负对照锚点：frec-regchg/' $(NVN_REPLAY_DIR)/rp_res.c > $(BUILD)/tests/rp_res_neg_regchg.c; \
	  if cmp -s $(NVN_REPLAY_DIR)/rp_res.c $(BUILD)/tests/rp_res_neg_regchg.c; then echo "【红】 负对照 frec-regchg 没改到（锚点行写法变了）"; exit 1; fi
	$(CC) $(CFLAGS) -DS2A_TEST_TS_ALLOC -DS2A_GPU_LAND_TEST -DS2A_TEST_TREG_SCRUB -DS2A_TEST_SEL_MEMO -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_replay_neg_regchg graphics/nvn/tests/t_nvn_replay.c graphics/nvn/tests/nvn_clear_view_unused.c $(filter-out $(NVN_REPLAY_DIR)/rp_res.c,$(NVN_REPLAY_CORE)) $(BUILD)/tests/rp_res_neg_regchg.c $(NVN_REPLAY_WEAK) -lm
	@if timeout 30 $(BUILD)/tests/t_nvn_replay_neg_regchg --frec-gputex > $(BUILD)/tests/t_nvn_replay_neg_regchg.out 2>&1; then echo "【红】 负对照（贴图号换内容不计）没红"; cat $(BUILD)/tests/t_nvn_replay_neg_regchg.out; exit 1; \
	  else grep -q 'frec-regchg: 0 0 0 1 0 1 0 1' $(BUILD)/tests/t_nvn_replay_neg_regchg.out || { echo "【红】 负对照红了但不是 frec-regchg: 0 0 0 1 0 1 0 1（场景没成立）"; cat $(BUILD)/tests/t_nvn_replay_neg_regchg.out; exit 1; }; \
	  echo "负对照：贴图号换内容不计后 --frec-gputex 红（$$(grep -c '【红】' $(BUILD)/tests/t_nvn_replay_neg_regchg.out) 项，新登记 / 换贴图都量不到）"; fi
	@n=$$(grep -c '负对照锚点：frec-pass-reset' $(NVN_REPLAY_DIR)/rp_res.c); if [ "$$n" != 1 ]; then echo "【红】 负对照锚点 frec-pass-reset 应恰 1 处，实为 $$n 处"; exit 1; fi; \
	  perl -ne 'print unless /负对照锚点：frec-pass-reset/' $(NVN_REPLAY_DIR)/rp_res.c > $(BUILD)/tests/rp_res_neg_passreset.c
	$(CC) $(CFLAGS) -DS2A_TEST_TS_ALLOC -DS2A_GPU_LAND_TEST -DS2A_TEST_TREG_SCRUB -DS2A_TEST_SEL_MEMO -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_replay_neg_passreset graphics/nvn/tests/t_nvn_replay.c graphics/nvn/tests/nvn_clear_view_unused.c $(filter-out $(NVN_REPLAY_DIR)/rp_res.c,$(NVN_REPLAY_CORE)) $(BUILD)/tests/rp_res_neg_passreset.c $(NVN_REPLAY_WEAK) -lm
	@if timeout 30 $(BUILD)/tests/t_nvn_replay_neg_passreset --frec-gputex > $(BUILD)/tests/t_nvn_replay_neg_passreset.out 2>&1; then echo "【红】 负对照（每遍开头不清落回账）没红"; cat $(BUILD)/tests/t_nvn_replay_neg_passreset.out; exit 1; \
	  else grep -q 'frec-pass-reset: dropped=1 read=2 guest_zero=0' $(BUILD)/tests/t_nvn_replay_neg_passreset.out || { echo "【红】 负对照红了但不是 read=2 guest_zero=0（场景没成立）"; cat $(BUILD)/tests/t_nvn_replay_neg_passreset.out; exit 1; }; \
	  echo "负对照：每遍开头不清落回账后 --frec-gputex 红（$$(grep -c '【红】' $(BUILD)/tests/t_nvn_replay_neg_passreset.out) 项，上一遍的 GPU 内容落回进游戏内存 read=2 guest_zero=0）"; fi
	timeout 30 $(BUILD)/tests/t_nvn_replay --ds-none   # 开关 nvk_ds_none 开那一档（鸿蒙产品缺省）：清除开通道不吃绘制留下的「不用深度」意向
	timeout 30 $(BUILD)/tests/t_nvn_replay --dirtylog-off docs/直连_Vulkan回放接线表.tsv   # 开关 nvk_buf_dirtylog 关那一档整套再跑一遍：逐页退回路径
	@echo '✓ t_nvn_replay：回放核心状态继承 / 未接命令报名 / 一次提交一段 / 完成后回写 / 接线表与名字表一致 / 分层扫描'
TEST_TARGETS += native-test-nvn_replay
# 交段笔数缺省（rp_exec.c rp_split_draws）：编译期断言，非安卓 300 / 安卓 64；期望写反必须编不过
.PHONY: native-test-split_default
native-test-split_default:
	@sd='-std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -I$(NVN_REPLAY_DIR) -fsyntax-only graphics/nvn/tests/t_split_default.c'; \
	  $(CC) $$sd -DT_EXPECT_SPLIT=300 && $(CC) $$sd -DS2A_TEST_ANDROID_SPLIT -DT_EXPECT_SPLIT=64 || { echo '【红】交段笔数缺省：非安卓应为 300、安卓应为 64'; exit 1; }; \
	  echo '【负对照开始】交段笔数缺省期望写反'; \
	  if $(CC) $$sd -DT_EXPECT_SPLIT=64 2>/dev/null; then echo '【红】负对照没红：非安卓期望写成 64 也编过了'; exit 1; fi; \
	  echo '【负对照结束】期望写反编不过（应有的红）'; echo '✓ t_split_default：交段笔数缺省 非安卓 300 / 安卓 64'
TEST_TARGETS += native-test-split_default

# native-test-nvn_res：资源池与绑定构造的省重（贴图内容纪元 / 整组绑定沿用 / 驱动段暂存按内容命中 / 换管线按布局立脏）。
# 与 t_nvn_replay 共用同一份替身（重命名它的 main 后 include）。
.PHONY: native-test-nvn_res
native-test-nvn_res:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_res graphics/nvn/tests/t_nvn_res.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lm
	timeout 30 $(BUILD)/tests/t_nvn_res
	timeout 30 $(BUILD)/tests/t_nvn_res --dirtylog-off   # 开关 nvk_buf_dirtylog 关：贴图核对走整张逐页比（同修前）
	@echo '✓ t_nvn_res：贴图内容按纪元只查一次（换段重查 / 写后重传 / WriteTexels 强制作废）/ 连续同参数绘制第二笔整组沿用 / 驱动段暂存按内容命中 / 换管线按布局立脏'
TEST_TARGETS += native-test-nvn_res

# native-test-nvn_rscale_vk（同步自 S2Harmony 的 native-test-nvn_rscale；本仓同名目标是 Metal 版 t_nvn_rscale.m，故改名）：内部分辨率（rp_rscale.h / rp_rscale.inc）。开关按进程只读一次，三种模式各跑一遍：
#   关（逐字节同没有内部分辨率）/ 只报告（不换存储、不发缩放拷贝、候选与会退回各一行）/ 50%（同遍颜色深度一起缩、读回退回带内容、同遍退回全遍原尺寸）。
.PHONY: native-test-nvn_rscale_vk
native-test-nvn_rscale_vk:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_rscale_vk graphics/nvn/tests/t_nvn_rscale.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lm
	timeout 30 $(BUILD)/tests/t_nvn_rscale_vk off
	timeout 30 $(BUILD)/tests/t_nvn_rscale_vk report
	timeout 30 $(BUILD)/tests/t_nvn_rscale_vk 50
	@echo '✓ t_nvn_rscale_vk：关 / 只报告 / 50% 三档'
TEST_TARGETS += native-test-nvn_rscale_vk

# native-test-nvn_tm：分时读数抽样（绘制 / 开通道 / 贴图解析的逐步计时每 N 帧只完整计 1 帧，读数按计时过的帧数求每帧值；#1103）。
# 与 t_nvn_replay 共用同一份替身（重命名它的 main 后 include）；Linux 上另用假时钟数取时钟次数、核对抽样与全量打出的读数逐字相同。
.PHONY: native-test-nvn_tm
native-test-nvn_tm:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_tm graphics/nvn/tests/t_nvn_tm.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lm
	timeout 30 $(BUILD)/tests/t_nvn_tm
	@echo '✓ t_nvn_tm：逐步计时按帧抽样（开关缺省每 32 帧计 1 帧 / 夹取 / nvk_tm_full 压过 / 会话重开重读；采样帧数数得对；非采样帧不取时钟；抽样与全量打出的三行读数逐字相同）'
TEST_TARGETS += native-test-nvn_tm

.PHONY: native-test-nvn_wait_sync
native-test-nvn_wait_sync:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_wait_sync graphics/nvn/tests/t_nvn_wait_sync.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lm
	timeout 30 $(BUILD)/tests/t_nvn_wait_sync
TEST_TARGETS += native-test-nvn_wait_sync

.PHONY: native-test-nvn_copy_t2b
native-test-nvn_copy_t2b:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_copy_t2b graphics/nvn/tests/t_nvn_copy_t2b.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lm
	timeout 30 $(BUILD)/tests/t_nvn_copy_t2b
TEST_TARGETS += native-test-nvn_copy_t2b

.PHONY: native-test-nvn_clear_tex
native-test-nvn_clear_tex:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_nvn_clear_tex graphics/nvn/tests/t_nvn_clear_tex.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lm
	timeout 30 $(BUILD)/tests/t_nvn_clear_tex
TEST_TARGETS += native-test-nvn_clear_tex

# native-test-rp_split：并行回放切 chunk 规划器（rp_split.c 纯逻辑）宿主单测；mutation 负对照见 graphics/nvn/tests/rp_split_mutation_test.py。
.PHONY: native-test-rp_split
native-test-rp_split:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -I$(NVN_REPLAY_DIR) \
	  -o $(BUILD)/tests/t_rp_split graphics/nvn/tests/t_rp_split.c $(NVN_REPLAY_DIR)/rp_split.c
	timeout 30 $(BUILD)/tests/t_rp_split
	@echo '✓ t_rp_split：切 chunk 规划器 分区 / hazard / 下限 / 上限 / 分类表'
TEST_TARGETS += native-test-rp_split

# native-test-rp_prefix：前缀走等价性（串行全量 vs 前缀走+skip_defer）；mutation 负对照见 graphics/nvn/tests/rp_prefix_mutation_test.py。
.PHONY: native-test-rp_prefix
native-test-rp_prefix:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -DS2A_TEST_TS_ALLOC -DS2A_GPU_LAND_TEST -DS2A_TEST_TREG_SCRUB -DS2A_RP_PREFIX_TEST -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_rp_prefix graphics/nvn/tests/t_rp_prefix.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lm
	timeout 30 $(BUILD)/tests/t_rp_prefix
	@echo '✓ t_rp_prefix：前缀走+skip_defer 与串行全量等价（状态/条件渲染账/回写账/同步校验）'
TEST_TARGETS += native-test-rp_prefix

# native-test-rp_rec：录制上下文隔离（并行执行器每个 worker 一份，私有量互不覆盖）。
.PHONY: native-test-rp_rec
native-test-rp_rec:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -DS2A_TEST_TS_ALLOC -DS2A_GPU_LAND_TEST -DS2A_TEST_TREG_SCRUB -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_rp_rec graphics/nvn/tests/t_rp_rec.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lm
	timeout 30 $(BUILD)/tests/t_rp_rec
	@echo '✓ t_rp_rec：录制上下文隔离（worker 各一份，私有量互不覆盖；install 返回原上下文）'
TEST_TARGETS += native-test-rp_rec


# native-test-rp_state：回放长期状态跨线程延续守卫（游戏两队列两线程交替提交时，绑定/计数必须延续）。
.PHONY: native-test-rp_state
native-test-rp_state:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -DS2A_TEST_TS_ALLOC -DS2A_GPU_LAND_TEST -DS2A_TEST_TREG_SCRUB -DS2A_RP_STATE_TEST -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Iandroid/native/nvn \
	  -o $(BUILD)/tests/t_rp_state graphics/nvn/tests/t_rp_state.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lm -lpthread
	timeout 30 $(BUILD)/tests/t_rp_state
	@echo '✓ t_rp_state：长期回放状态跨线程延续（换线程接手续提交仍见前一线程的绑定与计数）'
TEST_TARGETS += native-test-rp_state

# native-test-gw_cover：写回覆盖游标与整表扫描逐查询等价（rp_gw_cover.h）。单独一个目标：runtime/gate.sh 按 graphics/nvn/tests/t_*.c 认构建目标
.PHONY: native-test-gw_cover
native-test-gw_cover:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -I$(NVN_REPLAY_DIR) graphics/nvn/tests/t_gw_cover.c -o $(BUILD)/tests/t_gw_cover
	timeout 60 $(BUILD)/tests/t_gw_cover
TEST_TARGETS += native-test-gw_cover
