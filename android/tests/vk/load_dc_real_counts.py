# SPDX-License-Identifier: Apache-2.0
"""Account for each deferred pass in the same physical render-pass window."""
import re
import sys
from pathlib import Path

summaries = []
windows = 0
total_refused = 0
for line in Path(sys.argv[1]).read_text().splitlines():
    if "vk-load-dc-real passes=" in line:
        match = re.search(r"deferred=(\d+) recorded_dc=(\d+)", line)
        summaries.append(tuple(map(int, match.groups())))
    if "vk-load-dc-real-reject " not in line:
        continue
    numbers = dict((k, int(v)) for k, v in re.findall(r"(\w+)=(\d+)", line))
    refused = sum(v for k, v in numbers.items() if k.startswith("no_"))
    if windows >= len(summaries) or summaries[windows] != (numbers["deferred"], numbers["recorded_dc"]):
        sys.exit(f"summary and refusal windows differ: {line}")
    if "no_scissor" not in numbers or numbers["deferred"] != numbers["recorded_dc"] + refused:
        sys.exit(f"unaccounted deferred pass window: {line}")
    windows += 1
    total_refused += refused
if not windows or len(summaries) != windows or not total_refused:
    sys.exit("expected a real-mode window and at least one refused LOAD elision")
