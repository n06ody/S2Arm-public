#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
import hashlib
import re
import sys
from pathlib import Path


def rows(text, kind):
    prefix = f"[gpu] nvk-gputime-closed {kind} "
    return [dict(re.findall(r"(\S+?)=(\S+)", line[len(prefix):]))
            for line in text.splitlines() if line.startswith(prefix)]


def require(condition, arm, detail):
    if not condition:
        raise SystemExit(f"【红】GPU 段内账 {arm}：{detail}")


def main():
    fs_digest = hashlib.sha256((Path(sys.argv[1]) / "closed.frag.spv").read_bytes()).hexdigest()
    for arm in ("off", "on", "core", "dq", "missing", "cap"):
        log = Path(sys.argv[1]) / f"gpu-closed-{arm}.log"
        text = log.read_text()
        if arm == "off":
            require("pools=0 writes=0 reads=0" in text and "nvk-gputime-closed" not in text,
                    arm, "默认路径不创建、不写、不读时间戳")
            continue

        windows = rows(text, "window")
        require(len(windows) == 1 and windows[0]["frames"] == "3", arm, f"连续三帧窗口 {windows}")
        window = windows[0]
        totals = rows(text, "ticks")
        if arm in ("missing", "cap"):
            require(window["valid"] == "0" and int(window[arm]) > 0 and not totals,
                    arm, f"无效窗口不能发分账 {window}")
            require(not any(rows(text, k) for k in ("copy_bucket", "copy", "pass")),
                    arm, "无效窗口不能发明细")
            continue

        require(window["valid"] == "1" and window["segments"] == "7", arm, f"提交与呈现覆盖 {window}")
        require(len(totals) == 1, arm, "应有一个有效合计")
        ledger = {key: int(value) for key, value in totals[0].items()}
        summed = sum(ledger[k] for k in ("top6", "non_top6", "compute", "copy_blit", "gap"))
        require(summed == ledger["ordinary"], arm, f"整数 tick 严格闭合 {ledger}")
        require(all(ledger[k] > 0 for k in ("top6", "non_top6", "compute", "copy_blit", "gap", "init", "wsi_easu")),
                arm, f"所有预期类别有独立跨度 {ledger}")
        require(ledger["render_runs"] == 21 and ledger["compute_runs"] == 3 and ledger["easu_frames"] == 1,
                arm, f"物理遍、计算与 EASU 实录数 {ledger}")

        copies = rows(text, "copy_bucket")
        expected = dict.fromkeys(("copy_buffer", "copy_image", "copy_buf2img", "copy_img2buf", "blit_image"), 3)
        expected["copy_buf2img"] += 2  # 主夹具在闭合窗第 1 帧上传线性和 sRGB 两张源图。
        expected["clear_resolve"] = 4
        require(len(copies) == len(expected) and {c["kind"]: int(c["calls"]) for c in copies} == expected,
                arm, f"六类 transfer 实发调用数应逐项吻合 {copies}")
        require(sum(int(c["ticks"]) for c in copies) == ledger["copy_blit"] and
                sum(expected.values()) == ledger["copy_runs"] and window["copy_unclassified"] == "0",
                arm, "子桶 ticks 和调用次数应与 copy_blit 严格闭合")
        heavy = rows(text, "copy")
        weight = [int(c["ticks"]) for c in heavy]
        require(len(heavy) == 5 and weight == sorted(weight, reverse=True), arm, "缺有序的 Top-5 transfer")
        require(all(re.fullmatch(r"\w+:\d+", c["call"]) and int(c["regions"]) == 1 and (int(c["bytes"]) == 64 or
                    (c["extent"] in ("4x4x1", "64x64x1") and int(c["format"]) in (37, 126)))
                    for c in heavy), arm, f"Top-5 载荷描述失配 {heavy}")

        fixture = re.search(r"frames=4 buffer_words=128 pools=(\d+) writes=(\d+) reads=(\d+)", text)
        require(fixture is not None, arm, "缺实录时间戳计数")
        stamps = list(map(int, window["stamps"].split(",")))
        require(sum(stamps) == int(fixture[2]) and max(stamps) < 40, arm, f"时间戳密度 {stamps}")
        passes = rows(text, "pass")
        draws = "2" if arm == "dq" else "1"
        require(len(passes) == 10 and all(p["draws"] == draws and p["ds_unused_raster"] == "0x2" for p in passes),
                arm, f"Top-10 实录绘制及闲置深度 {passes}")
        source = {"core": "libpack", "dq": "mixed"}.get(arm, "runtime")
        key, digest = ("-", "-") if arm == "dq" else ("0102030405060708", fs_digest)
        require(all((p.get("fs_source"), p.get("fs_key"), p.get("fs_sha256")) == (source, key, digest)
                    for p in passes), arm, "Top-10 片元来源、阶段键或 SHA-256 失配")
        require(all(p["area"] == "1,2,30,29" for p in passes),
                arm, "实际 renderArea 应为裁区 (1,2,30,29)")
        require(len({(p["segment"], p["pass_seq"]) for p in passes}) == len(passes),
                arm, "同段的物理遍序号不能重复")
        for p in passes:
            ordinal = int(p["pass_seq"])
            reason = "base-instance-copy" if ordinal % 2 == 0 else "ordered-mirror-xfer"
            require(1 <= ordinal <= 7 and p["cut_reason"] == reason, arm,
                    f"物理遍序号或收遍原因失配 {p}")
            key = "att(slot:fmt:samples:aspects:load:store:stencil_load:stencil_store)"
            require("0:37:1:0x1:0:0:" in p[key] and "8:126:1:0x2:0:0:" in p[key], arm,
                    f"颜色或深度 LOAD/STORE 失配 {p[key]}")
        barriers = rows(text, "barrier")
        require(any(b["call"].startswith("commit_impl:") and b["dst_stage"] == "0x4000" for b in barriers),
                arm, "缺段尾 HOST 依赖的调用点与 stage")
        require({"ordinary", "init", "wsi"} <= {b["lane"] for b in barriers}, arm, "缺分层屏障计数")
        print(f"【绿】GPU 段内账 {arm}：3 帧 / 7 段 / 21 遍，Top-10 与整数闭合，戳数 {stamps}")
    print("【绿】GPU 段内账默认关闭 0 池/0 写/0 读，缺查询与触顶两负控拒绝发布分账，128 字读回各臂一致")


if __name__ == "__main__":
    main()
