// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Included by t_nvn_replay.c (after t_pass_zero_mask.inc: uses zm_mask / zm_targets).
// 超集通道（恒开，开关已删）：同一组目标上写掩码来回变时，把目标的全部普通颜色槽挂上、不收通道；
// 这一笔不写的槽在管线里写掩码为 0。这一笔读了多挂的那张图（自采样）就照旧按写掩码收通道、重开。
// 期望按机制写：通道数、每个通道挂了哪些附件、管线的格式与写掩码，都看后端实际收到的描述。
// 只计新通道决定挂哪些附件，后端不建通道。固定命令流、每组按关开开关轮转。
static void bench_pass_plan(void) {
    enum { calls = 500000 };
    const int tails[] = {1, 8, 32};
    tex_t a = mk_tex(15020, 0, NVN_FORMAT_RGBA8, 64, 36, 1, 0);
    tex_t b = mk_tex(15021, 0x4000, NVN_FORMAT_RGBA8, 64, 36, 1, 0);
    p_set_rt targets = {.n = 2, .color = {&a, &b}};
    for (unsigned i = 0; i < sizeof tails / sizeof tails[0]; i++) {
        stream s = {0};
        for (int draw = 0; draw <= tails[i]; draw++) q_draw(&s);
        end(&s);
        for (int full = 0; full <= 1; full++) {
            for (int run = 0; run < 4; run++) {
                g_flag_plan_full = run == 1 || run == 2;
                rp_pass_set_rt(NULL, &targets);
                rp_S.chmask.mask = 0xff;    // 后续绘制写两槽；本笔的程序可只输出一个槽
                rp_draw_stream = s.b;
                const uint32_t mask = full ? 0xff : 0xf;
                unsigned sum = 0;
                struct timespec start, finish;
                clock_gettime(CLOCK_MONOTONIC, &start);
                for (int n = 0; n < calls; n++) sum += rp_pass_superset_extra(mask, s.b);
                clock_gettime(CLOCK_MONOTONIC, &finish);
                const double ns = (finish.tv_sec - start.tv_sec) * 1e9 + (finish.tv_nsec - start.tv_nsec);
                printf("tail=%d full=%d enabled=%d calls=%d ns/call=%.2f sum=%u\n",
                       tails[i], full, g_flag_plan_full, calls, ns / calls, sum);
                CHECK(sum == (full ? 0u : 2u * calls));
            }
        }
    }
    rp_draw_stream = NULL;
    g_flag_plan_full = 0;
}

static void t_pass_superset(void) {
    int checks = g_checks, fails = g_fail;
    tex_t b = mk_tex(15021, 0x4000, NVN_FORMAT_RGBA8, 64, 36, 1, 0);

#ifdef S2A_TEST_SEL_MEMO
    // 两槽都写时继续看后面的命令不能增加附件。只写槽 0 时仍须看见下一笔写槽 1。
    extern unsigned rp_test_plan_calls(void);
    const int saved = g_flag_plan_full;
    for (int enabled = 0; enabled < 2; enabled++) {
        g_flag_plan_full = enabled;
        for (int full = 0; full < 2; full++) {
            pass_fresh(); g_resolve_rc = g_cresolve_rc = 0;
            stream s = {0}; q_env(&s); zm_targets(&s, &g_qrt, &b, NULL);
            zm_mask(&s, full ? 0xff : 0xf); q_draw(&s);
            zm_mask(&s, 0xf0); q_draw(&s);
            const unsigned before = rp_test_plan_calls();
            const int draws = g_gdraws;
            end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK);
            CHECK(rp_test_plan_calls() - before == (unsigned)!(enabled && full));
            CHECK(g_gdraws == draws + 2 && g_npd == 1 && g_pass_ends == 1);
            CHECK(g_pd[0].color[0].view && g_pd[0].color[1].view);
            CHECK(g_last_pdesc.cfmt[0] == NVN_FORMAT_RGBA8 && g_last_pdesc.cfmt[1] == NVN_FORMAT_RGBA8);
            CHECK(g_last_pdesc.chmask.mask == 0xf0 && nvn_unimpl_kinds() == 0);
        }
    }
    g_flag_plan_full = saved;
#endif

    // ① 两槽交替写（0xf = 只写槽 0，0xf0 = 只写槽 1）→ 一个通道、两槽都挂；最后一笔只写槽 1：槽 0 照挂、写掩码 0
    {
        pass_fresh(); g_resolve_rc = g_cresolve_rc = 0;
        stream s = {0}; q_env(&s); zm_targets(&s, &g_qrt, &b, NULL);
        int draws = g_gdraws;
        zm_mask(&s, 0xf); q_draw(&s);
        zm_mask(&s, 0xf0); q_draw(&s);
        zm_mask(&s, 0xf); q_draw(&s);
        zm_mask(&s, 0xf0); q_draw(&s);
        end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK);
        CHECK(g_gdraws == draws + 4);
        CHECK(g_npd == 1 && g_pass_ends == 1);
        CHECK(g_pd[0].color[0].view && g_pd[0].color[1].view);
        CHECK(g_last_pdesc.cfmt[0] == NVN_FORMAT_RGBA8 && g_last_pdesc.cfmt[1] == NVN_FORMAT_RGBA8);
        CHECK(g_last_pdesc.chmask.mask == 0xf0u);
        CHECK(nvn_unimpl_kinds() == 0);
    }

    // ② 第二笔只写槽 0、并采样一张图：采样的是无关的图 → 照样合成一个通道（正对照）；采样的是槽 1 那张图 → 多挂槽 1 会读自己正在写的附件，
    //   照旧收通道、第二个通道不挂槽 1
    for (int self = 0; self < 2; self++) {
        pass_fresh(); g_resolve_rc = g_cresolve_rc = 0;
        tex_t other = mk_tex(15022, 0, NVN_FORMAT_RGBA8, 16, 16, 1, 0);
        samp_par sp; memset(&sp, 0, sizeof sp); sp.minf = NVN_MIN_FILTER_NEAREST; sp.magf = NVN_MAG_FILTER_NEAREST; sp.ws = sp.wt = sp.wr = NVN_WRAP_MODE_CLAMP_TO_EDGE; sp.aniso = 1;
        nvn_be_reg_tex(7, self ? &b : &other, NULL); nvn_be_reg_samp(3, &sp);
        stream s = {0}; q_env(&s); zm_targets(&s, &g_qrt, &b, NULL);
        // 两笔两份程序（替身逐次解析依次交出）：第一笔不采样，第二笔采样片元句柄表第 5 项；第二笔换图元 = 换管线，重新解析程序
        static struct rp_prog p0, p1; p0 = g_fprog; p1 = g_fprog;
        p1.nent[1] = 1; p1.ent[1][0].cls = NVN_GPU_RES_TEX_SAMP; p1.ent[1][0].src_kind = NVN_RB_TEX; p1.ent[1][0].src_reg = 5; p1.ent[1][0].src_reg2 = UINT16_MAX;
        p1.dtt[1][0] = NVN_TEXTURE_TARGET_2D + 1;
        g_resolve_seq[0] = &p0; g_resolve_seq[1] = &p1; g_resolve_seq_i = 0; g_resolve_seq_n = 2;
        int draws = g_gdraws;
        zm_mask(&s, 0xff); q_draw(&s);                     // 两槽都写：一个通道两槽都挂
        p_bind_handles *bh = put(&s, OP_BIND_TEX, sizeof *bh); bh->stage = 1; bh->first = 5; bh->n = 1; bh->h[0] = 7 | 3 << 20;
        zm_mask(&s, 0xf);                                  // 只写槽 0、采样
        { p_draw *d = put(&s, OP_DRAW, sizeof *d); d->prim = 5; d->count = 3; d->instances = 1; }
        end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK);
        g_resolve_seq_n = 0;
        { char ub[2000]; nvn_unimpl_dump(ub, sizeof ub); printf("superset ② self=%d: draws %d, passes %d, unimpl %s\n", self, g_gdraws - draws, g_npd, ub); }
        CHECK(g_gdraws == draws + 2);
        if (!self) CHECK(g_npd == 1 && g_pd[0].color[0].view && g_pd[0].color[1].view && g_last_pdesc.chmask.mask == 0xfu && g_last_pdesc.cfmt[1] == NVN_FORMAT_RGBA8);
        else { CHECK(g_npd == 2 && g_pd[0].color[0].view && g_pd[0].color[1].view);
               CHECK(g_pd[1].color[0].view && !g_pd[1].color[1].view && g_last_pdesc.cfmt[1] == 0); }
    }
    // ③ 通道规划：开通道时只挂「从这笔往后到通道必然结束为止」各笔写掩码要写的槽，不再一律挂全部槽
    //   P1：两笔都只写槽 0 → 一个通道、只挂槽 0（改前挂两槽：槽 1 白白整张载入 + 保存）
    {
        pass_fresh(); g_resolve_rc = g_cresolve_rc = 0;
        stream s = {0}; q_env(&s); zm_targets(&s, &g_qrt, &b, NULL);
        int draws = g_gdraws;
        zm_mask(&s, 0xf); q_draw(&s); q_draw(&s);
        end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK);
        CHECK(g_gdraws == draws + 2 && g_npd == 1);
        CHECK(g_pd[0].color[0].view && !g_pd[0].color[1].view);
        CHECK(nvn_unimpl_kinds() == 0);
    }
    //   P2：中间同一组目标再设一次（换目标类命令：规划在这里停，通道本身照旧续接），之后一笔只写槽 1 →
    //   第一个通道只挂槽 0；这一笔要写没挂的槽 → 收通道，新通道按它往后的规划只挂槽 1
    {
        pass_fresh(); g_resolve_rc = g_cresolve_rc = 0;
        stream s = {0}; q_env(&s); zm_targets(&s, &g_qrt, &b, NULL);
        int draws = g_gdraws;
        zm_mask(&s, 0xf); q_draw(&s);
        zm_targets(&s, &g_qrt, &b, NULL);
        zm_mask(&s, 0xf0); q_draw(&s);
        end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK);
        CHECK(g_gdraws == draws + 2 && g_npd == 2);
        CHECK(g_pd[0].color[0].view && !g_pd[0].color[1].view);
        CHECK(!g_pd[1].color[0].view && g_pd[1].color[1].view);
        CHECK(nvn_unimpl_kinds() == 0);
    }
    // ④ 同一笔在两种通道里的键（预热派生「不挂」变体的依据，nvk_warm_detach）：
    //   通道 A 里前一笔写两槽 → 槽 1 挂着，这一笔只写槽 0：键里 cfmt[1] 有格式、写掩码 0；
    //   通道 B 里只有这一笔 → 槽 1 不挂，键里 cfmt[1] 为空。rp_pipe_desc_drop_unwritten(A 的键) 必须与 B 的键逐字节相同，且 A ≠ B
    {
        nvn_gpu_pipe_desc ka, kb, kv;
        pass_fresh(); g_resolve_rc = g_cresolve_rc = 0;
        { stream s = {0}; q_env(&s); zm_targets(&s, &g_qrt, &b, NULL);
          zm_mask(&s, 0xff); q_draw(&s); zm_mask(&s, 0xf); q_draw(&s);
          end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK); }
        ka = g_last_pdesc;
        pass_fresh(); g_resolve_rc = g_cresolve_rc = 0;
        { stream s = {0}; q_env(&s); zm_targets(&s, &g_qrt, &b, NULL);
          zm_mask(&s, 0xf); q_draw(&s);
          end(&s); submit1(&s); fake_complete(NVN_GPU_DONE_OK); }
        kb = g_last_pdesc;
        const int derived = rp_pipe_desc_drop_unwritten(&ka, &kv);
        const int same = derived && memcmp(&kv, &kb, sizeof kv) == 0;
        printf("superset ④ 不挂变体：A cfmt[1]=0x%x 写掩码 0x%x；B cfmt[1]=0x%x；派生 %d、与 B 的键逐字节相同 %d\n",
               (unsigned)ka.cfmt[1], (unsigned)ka.chmask.mask, (unsigned)kb.cfmt[1], derived, same);
        CHECK(ka.cfmt[1] == NVN_FORMAT_RGBA8 && ka.chmask.mask == 0xfu && kb.cfmt[1] == 0 && memcmp(&ka, &kb, sizeof ka) != 0);
        CHECK(same);
        nvn_gpu_pipe_desc kn;   // 写着的槽不派生：B 的键里没有挂着不写的槽
        CHECK(!rp_pipe_desc_drop_unwritten(&kb, &kn));
    }
    // ⑤ 句柄 → (序号, 后端图) 的缓存必须跟着「序号 → 存储」代号（g_ser_gen）作废：
    //   采样句柄 7 的存储被别名接管、同一个序号重新解析到附件那张图的后端存储时，登记表代号（reg_gen）不变、ser_gen 变。
    //   修前内层 cache[SUPC] 只比 reg_gen：第二笔仍用旧后端图判，判成「不冲突」，把没写的槽也挂上；
    //   修后必须判出自采样，只挂本笔要写的槽（cfmt[1] 为空、最后一个通道不挂槽 1）。
    {
        const int saved_misc = g_flag_misc_fast;
        g_flag_misc_fast = 0;   // 缺省路径：超集自采样判定走内层缓存，不靠 misc_fast 的外层备忘
        pass_fresh(); g_resolve_rc = g_cresolve_rc = 0;
        tex_t sampled = mk_tex(16000, 0x10000, NVN_FORMAT_RGBA8, 32, 32, 1, 0);   // 句柄 7 采样它
        tex_t extra = mk_tex(16001, 0x20000, NVN_FORMAT_RGBA8, 32, 32, 1, 0);     // 第一组目标的槽 1
        tex_t takeover = mk_tex(16002, 0x10000, NVN_FORMAT_RGBA8, 48, 48, 1, 0);  // 覆盖旧存储的别名键，接管后旧存储释放
        tex_t extra2 = mk_tex(16003, 0x10000, NVN_FORMAT_RGBA8, 32, 32, 1, 0);    // 与 sampled 同键：接管后共用新存储
        samp_par sp; memset(&sp, 0, sizeof sp);
        nvn_be_reg_tex(7, &sampled, NULL); nvn_be_reg_samp(3, &sp);
        static struct rp_prog p;
        p = g_fprog; p.nent[1] = 1;
        p.ent[1][0].cls = NVN_GPU_RES_TEX_SAMP; p.ent[1][0].src_kind = NVN_RB_TEX; p.ent[1][0].src_reg = 5;
        p.ent[1][0].src_reg2 = UINT16_MAX; p.ent[1][0].access = NVN_GPU_ACC_R;
        p.dtt[1][0] = NVN_TEXTURE_TARGET_2D + 1;
        g_resolve_seq[0] = &p; g_resolve_seq[1] = &p; g_resolve_seq_i = 0; g_resolve_seq_n = 2;
        // 第一笔写两槽开通道，第二笔只写槽 0 并采样句柄 7：这一笔才走超集自采样判定，缓存记下序号 16000 / 旧后端图
        stream s1 = {0}; q_env(&s1); zm_targets(&s1, &g_qrt, &extra, NULL);
        { p_bind_handles *bh = put(&s1, OP_BIND_TEX, sizeof *bh); bh->stage = 1; bh->first = 5; bh->n = 1; bh->h[0] = 7 | 3 << 20; }
        zm_mask(&s1, 0xff); q_draw(&s1);
        zm_mask(&s1, 0xf); q_draw(&s1);
        end(&s1); submit1(&s1); fake_complete(NVN_GPU_DONE_OK);
        CHECK(g_last_pdesc.cfmt[1] == NVN_FORMAT_RGBA8);   // 正对照：这一笔确实按「挂两槽」画了
        // 采样对象 Finalize：序号表里的 16000 撤掉（存储暂留共用表，等别名接管）；登记快照里的序号仍是 16000。
        // 让旧存储闲置满 ALIAS_IDLE 次提交后，48x48 覆盖它并接手；再按同键建 extra2（新后端存储），
        // 最后把 sampled 重新解析：共用 extra2 的存储。reg_gen 从头到尾没变。
        subs_pass(16);
        const nvn_gpu_tex old_be = rp_tex_backend_by_serial(sampled.serial);
        nvn_be_sub_begin();
        nvn_be_tex_release(&sampled);
        CHECK(rp_tex_resolve(&takeover, &g_fake_cmd) != NULL);
        // 旧后端图在接管时释放：先占一块，免得新存储的分配复用它的地址、让旧缓存里的指针「碰巧又对了」
        nvn_gpu_tex_desc bd; memset(&bd, 0, sizeof bd);
        bd.d.target = NVN_TEXTURE_TARGET_2D; bd.d.format = NVN_FORMAT_RGBA8; bd.d.width = 1; bd.d.height = 1; bd.d.depth = 1; bd.d.levels = 1;
        nvn_gpu_err be = {0}; nvn_gpu_tex ballast = NULL;
        CHECK(nvn_gpu_ok(nvn_gpu_tex_create(&bd, &ballast, &be)) && ballast);
        CHECK(rp_tex_resolve(&extra2, &g_fake_cmd) != NULL);
        CHECK(rp_tex_resolve(&sampled, &g_fake_cmd) == rp_tex_resolve(&extra2, &g_fake_cmd));
        const nvn_gpu_tex new_be = rp_tex_backend_by_serial(extra2.serial);
        printf("superset ⑤ 后端图：旧 %p → 新 %p（必须不同）\n", (void *)old_be, (void *)new_be);
        CHECK(old_be && new_be && old_be != new_be);
        nvn_gpu_tex_release(ballast);
        nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);
        // 第二组目标（槽 1 = extra2）：第一笔写两槽开通道，第二笔只写槽 0——句柄 7 的采样存储现在就是槽 1 的后端图。
        // 修前这里回旧 be、判成不冲突（cfmt[1] = RGBA8、最后一个通道挂着槽 1）；修后必须判出冲突（cfmt[1] = 0）。
        stream s2 = {0}; q_env(&s2); zm_targets(&s2, &g_qrt, &extra2, NULL);
        { p_bind_handles *bh = put(&s2, OP_BIND_TEX, sizeof *bh); bh->stage = 1; bh->first = 5; bh->n = 1; bh->h[0] = 7 | 3 << 20; }
        zm_mask(&s2, 0xff); q_draw(&s2);
        zm_mask(&s2, 0xf); q_draw(&s2);
        end(&s2); submit1(&s2); fake_complete(NVN_GPU_DONE_OK);
        printf("superset ⑤ ser_gen：cfmt[1]=0x%x 最后一个通道槽 1 挂载=%d\n", (unsigned)g_last_pdesc.cfmt[1], g_npd > 0 && g_pd[g_npd - 1].color[1].view != NULL);
        CHECK(g_last_pdesc.cfmt[1] == 0);
        CHECK(g_npd > 0 && !g_pd[g_npd - 1].color[1].view);
        CHECK(nvn_unimpl_kinds() == 0);
        g_resolve_seq_n = 0;
        g_flag_misc_fast = saved_misc;
    }
    pass_fresh();
    printf("superset pass replay: checks=%d failures=%d\n", g_checks - checks, g_fail - fails);
}
