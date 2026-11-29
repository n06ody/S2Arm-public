#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
set -euo pipefail
bash "$(dirname "$0")/wsi-extent.sh" --gpu-closed
S2A_LDC_GPU_CLOSED=1 bash "$(dirname "$0")/load-dc-real.sh"
