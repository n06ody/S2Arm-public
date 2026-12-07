#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""Run the real alias reader/reset under ASan and TSan with an early-free mutation."""

import argparse
import os
import shlex
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
REPLAY = ROOT / "graphics/nvn/replay"
TEST = Path(__file__).with_name("t_alias_rcu.c")
MUTATION = "if (old) { old->next = g_alias_deferred; g_alias_deferred = old; }"


def build(out, includes, sanitizer=None):
    cc = shlex.split(os.environ.get("CC", "cc"))
    link = (["-Wl,-dead_strip", "-Wl,-exported_symbol,_main"]
            if sys.platform == "darwin" else ["-Wl,--gc-sections"])
    san = ["-fsanitize=" + sanitizer, "-fno-omit-frame-pointer"] if sanitizer else []
    cmd = [*cc, "-std=c11", "-D_DEFAULT_SOURCE", "-DS2A_TEST_ALIAS_RCU",
           "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pthread",
           "-ffunction-sections", "-fdata-sections", *san,
           *("-I" + str(p) for p in includes), *link, "-o", str(out), str(TEST)]
    subprocess.run(cmd, check=True, cwd=ROOT)


def run(exe, log, sanitizer=None, negative=False):
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "halt_on_error=1"
    env["TSAN_OPTIONS"] = "halt_on_error=1"
    with log.open("w", encoding="utf-8") as f:
        result = subprocess.run([str(exe)], cwd=ROOT, env=env, stdout=f, stderr=subprocess.STDOUT, timeout=120)
    text = log.read_text(encoding="utf-8", errors="replace")
    if negative:
        if sanitizer == "address":
            diagnostic = ("AddressSanitizer: heap-use-after-free",)
            if result.returncode == 0 or not any(h in text for h in diagnostic) or "buf_address" not in text:
                raise SystemExit(f"address: 立即释放负对照未在别名读取上报错\n{text}")
            error = next(line for line in text.splitlines() if any(h in line for h in diagnostic))
            print(f"address 负对照（立即释放）：{error}")
        else:
            # TSan 不把 free 当访存：本机最小用例确认普通 free 后的读不报 UAF（free 不是访存事件）。
            # 变异体由测试的宽限期不变量判红；如果某个平台的 TSan 报了 UAF，也照样算拦住。
            race = ("ThreadSanitizer: data race", "ThreadSanitizer: heap-use-after-free")
            guard = "立即释放负对照：被读者钉住的别名快照没有进入宽限期"
            caught_uaf = any(h in text for h in race) and "buf_address" in text
            if result.returncode == 0 or not (caught_uaf or guard in text):
                raise SystemExit(f"thread: 立即释放负对照未命中宽限期断言或 UAF 报告\n{text}")
            error = next((line for line in text.splitlines() if any(h in line for h in race) or guard in line), guard)
            print(f"thread 负对照（立即释放）：{error}")
    else:
        print(text, end="")
        if result.returncode:
            raise SystemExit(f"{sanitizer or 'host'}: 别名正对照失败，日志 {log}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--sanitizers", action="store_true")
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    inc = [REPLAY, *(ROOT / "graphics/nvn" / p for p in ("gfx/nvn", "gfx/nvn/include", "gfx/tex", "gfx"))]
    if not args.sanitizers:
        exe = out / "host"
        build(exe, inc)
        run(exe, out / "host.log")
        return
    mutation = out / "immediate-free"
    mutation.mkdir(exist_ok=True)
    alias = (REPLAY / "rp_buf_alias.inc").read_text(encoding="utf-8")
    if alias.count(MUTATION) != 1:
        raise SystemExit("立即释放负对照的锚点必须恰好出现一次")
    (mutation / "rp_buf.c").write_text((REPLAY / "rp_buf.c").read_text(encoding="utf-8"), encoding="utf-8")
    (mutation / "rp_buf_alias.inc").write_text(alias.replace(MUTATION, "if (old) { free(old); }"), encoding="utf-8")
    print("【负对照开始】", flush=True)
    for san in ("address", "thread"):
        exe = out / san
        build(exe, inc, san)
        run(exe, out / f"{san}.log", san)
        bad = mutation / san
        build(bad, [mutation, *inc], san)
        run(bad, mutation / f"{san}.log", san, negative=True)
    print("【负对照结束】", flush=True)


if __name__ == "__main__":
    main()
