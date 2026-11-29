# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Compare the Vulkan calls made by the same forced-LOAD workload with the flag off and on."""
from collections import defaultdict
from difflib import unified_diff
from pathlib import Path
import re
import sys

CASES = {"uncertified-vs": "vs_shape", "uncertified-fs": "fs_write", "sample-self": "same_image"}
POSITIVE = "sample-previous-rt"


def read_log(path):
    traces = defaultdict(list)
    reasons = {}
    subreasons = {}
    handles = defaultdict(dict)
    next_recording = defaultdict(int)
    case = None
    for line in path.read_text().splitlines():
        if line.startswith("load-dc physical-case="):
            case = line.split("=", 1)[1]
        if line.startswith("LDC_TRACE "):
            _, label, call = line.split(" ", 2)

            def normalize(match):
                kind, address = match.groups()
                seen = handles[label, kind]
                if kind != "cb":
                    return f"{kind}={seen.setdefault(address, len(seen) + 1)}"
                # Each recording in this fixture is submitted once. Pool reuse can give
                # the next recording the same address after the preceding fence.
                if address not in seen:
                    next_recording[label] += 1
                    seen[address] = next_recording[label]
                recording = seen[address]
                if call.startswith("submit-cb "):
                    del seen[address]
                return f"cb={recording}"

            traces[label].append(re.sub(r"(\w+)=(0x[0-9a-fA-F]+)", normalize, call))
        for marker, table in (("vk-load-dc-real-reject ", reasons), ("vk-load-dc-disjoint-detail ", subreasons)):
            if marker in line:
                if case in table:
                    raise ValueError(f"{case}: repeated physical window in {path}")
                table[case] = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line.split(marker)[1])}
    return traces, reasons, subreasons


def main(out):
    errors = []
    for dq in (0, 1):
        off, _, _ = read_log(out / f"physical-{dq}-0.log")
        on, reasons, detail = read_log(out / f"physical-{dq}-1.log")
        for window, main_reason in reasons.items():
            if sum(detail.get(window, {}).values()) != main_reason["no_disjoint"]:
                errors.append(f"DQ={dq} {window}: disjoint subcounts differ from physical LOAD count")
        for case, reason in CASES.items():
            if reasons.get(case, {}).get("no_disjoint") != 1:
                errors.append(f"DQ={dq} {case}: expected one physical LOAD with no_disjoint; got {reasons.get(case)}")
            events = on[case]
            for command in ("begin", "draw", "bind", "end", "barrier", "submit"):
                if not any(line.startswith(command + " ") for line in events):
                    errors.append(f"DQ={dq} {case}: missing {command} observation")
            mismatch = list(unified_diff(off[case], events, fromfile="off", tofile="on", lineterm=""))
            if mismatch:
                errors.append(f"DQ={dq} {case} trace differs\n" + "\n".join(mismatch))
            print(f"DQ={dq} {case}: calls={len(events)} difference={len(mismatch)} "
                  f"no_disjoint={reasons.get(case, {}).get('no_disjoint')} detail={detail.get(case)}")
            observed = detail.get(case, {})
            if observed.get(reason) != 1 or sum(observed.values()) != 1:
                errors.append(f"DQ={dq} {case}: expected exactly {reason}=1, got {observed}")
        if reasons.get(POSITIVE, {}).get("recorded_dc") != 1 or on[POSITIVE] == off[POSITIVE]:
            errors.append(f"DQ={dq}: positive control did not distinguish successful DONT_CARE")
    if errors:
        sys.exit("\n".join(errors))


if __name__ == "__main__":
    main(Path(sys.argv[1]))
