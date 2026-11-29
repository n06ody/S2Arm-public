#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 的 standalone/*.sh。
set -euo pipefail
exec bash "$(dirname "$0")/load-dc-diag.sh" --physical
