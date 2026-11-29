#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -std=c11 -Wall -Wextra -Werror \
    -I "$repo/android/native/nvn" -I "$repo/android/native" -I "$repo/graphics/nvn/gfx/nvn" \
    -I "$repo/graphics/nvn/gfx/nvn/include" -I "$repo/runtime/include" \
    "$repo/android/tests/vk/t_cold_asset.c" "$repo/android/native/direct/sha256.c" -o "$out/contract"
"$out/contract" "$@"
