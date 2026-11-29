#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Test the base-instance proof against assembled and validated Vulkan shaders."""
import argparse
import ctypes
import shutil
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PROLOGUE = """OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %input
OpDecorate %input Location 0
OpDecorate %array ArrayStride 16
OpDecorate %block Block
OpMemberDecorate %block 0 Offset 0
OpDecorate %ubo DescriptorSet 2
OpDecorate %ubo Binding 7
%void = OpTypeVoid
%fn = OpTypeFunction %void
%u = OpTypeInt 32 0
%vec = OpTypeVector %u 4
%n = OpConstant %u 128
%zero = OpConstant %u 0
%one = OpConstant %u 1
%near = OpConstant %u 99
%target = OpConstant %u 100
%array = OpTypeArray %vec %n
%block = OpTypeStruct %array
%pblock = OpTypePointer Uniform %block
%pvec = OpTypePointer Uniform %vec
%pu = OpTypePointer Uniform %u
%local = OpTypePointer Function %u
%pin = OpTypePointer Input %u
%ubo = OpVariable %pblock Uniform
%input = OpVariable %pin Input
%main = OpFunction %void None %fn
%label = OpLabel
%tmp = OpVariable %local Function
"""
EPILOGUE = "\nOpReturn\nOpFunctionEnd\n"
SAFE, HIT, UNKNOWN = 'unread', 'read', 'unknown'
SCALAR = '%p = OpAccessChain %pu %ubo %zero %target %one\n%v = OpLoad %u %p'
# (name, expected, shader body, set, binding). The layout binding is deliberately nonzero.
CASES = [
    ('scalar-hit', {HIT}, SCALAR, 2, 7),
    ('neighboring-vector', {SAFE}, SCALAR.replace('%target %one', '%near %one'), 2, 7),
    ('adjacent-lane', {SAFE}, SCALAR.replace('%target %one', '%target %zero'), 2, 7),
    ('whole-vector-overlap', {HIT}, '%p = OpAccessChain %pvec %ubo %zero %target\n%v = OpLoad %vec %p', 2, 7),
    ('unused-declaration', {SAFE}, '', 2, 7),
    ('other-binding', {SAFE}, SCALAR, 2, 8),
    ('other-set', {SAFE}, SCALAR, 1, 7),
    ('runtime-index', {UNKNOWN}, '%idx = OpLoad %u %input\n' + SCALAR.replace('%target %one', '%idx %one'), 2, 7),
    ('pointer-copy', {HIT, UNKNOWN}, SCALAR.replace('%v = OpLoad %u %p', '%alias = OpCopyObject %pu %p\n%v = OpLoad %u %alias'), 2, 7),
    ('memory-copy-source', {HIT, UNKNOWN}, SCALAR.replace('%v = OpLoad %u %p', 'OpCopyMemory %tmp %p'), 2, 7),
    ('member-offset', {HIT, UNKNOWN}, '%p = OpAccessChain %pu %ubo %one\n%v = OpLoad %u %p', 2, 7),
]

WRAPPER = """
#include "nvn_vk_binst_spirv.h"
int probe(const uint32_t *words, size_t nwords, uint32_t set, uint32_t binding) {
    switch (nvn_vk_binst_spirv(words, nwords, set, binding)) {
    case NVK_BINST_UNREAD: return 1;
    case NVK_BINST_READ: return 2;
    case NVK_BINST_UNKNOWN: return 0;
    default: return -1;
    }
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--emit', type=Path, help='retain validated modules for the Vulkan loader test')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='s2a-binst-') as temp:
        d = Path(temp)
        wrapper = d / 'probe.c'
        wrapper.write_text(WRAPPER)
        lib = d / 'probe.so'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fPIC', '-shared',
                        '-I', ROOT / 'android/native/nvn', wrapper, '-o', lib], check=True)
        probe = ctypes.CDLL(str(lib)).probe
        probe.argtypes = [ctypes.POINTER(ctypes.c_uint32), ctypes.c_size_t, ctypes.c_uint32, ctypes.c_uint32]
        run_cases(d, probe)
        if args.emit:
            args.emit.mkdir(parents=True, exist_ok=True)
            for spv in d.glob('*.spv'):
                shutil.copyfile(spv, args.emit / spv.name)


def run_cases(d, probe):
    failed = []
    for name, expected, body, desc_set, binding in CASES:
        header = PROLOGUE
        if name == 'member-offset':
            # Shorten member 0 to 1600 bytes, then place member 1 at 0x644.
            header = (header.replace('128\n', '100\n')
                            .replace('OpDecorate %ubo Binding', 'OpMemberDecorate %block 1 Offset 1604\nOpDecorate %ubo Binding')
                            .replace('OpTypeStruct %array', 'OpTypeStruct %array %u'))
        asm, spv = d / (name + '.spvasm'), d / (name + '.spv')
        asm.write_text(header + body + EPILOGUE)
        subprocess.run(['spirv-as', '--target-env', 'vulkan1.1', asm, '-o', spv], check=True)
        subprocess.run(['spirv-val', '--target-env', 'vulkan1.1', spv], check=True)
        raw = spv.read_bytes()
        words = (ctypes.c_uint32 * (len(raw) // 4)).from_buffer_copy(raw)
        actual = {0: UNKNOWN, 1: SAFE, 2: HIT}[probe(words, len(words), desc_set, binding)]
        print(f'{name}: expected {"/".join(sorted(expected))}, got {actual}')
        if actual not in expected:
            failed.append(name)
    if failed:
        raise SystemExit('base-instance proof mismatch: ' + ', '.join(failed))


if __name__ == '__main__':
    main()
