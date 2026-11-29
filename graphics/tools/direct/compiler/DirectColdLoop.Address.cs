// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

using System;
using System.Linq;
using static Spv.Specification;

namespace S2A.DirectCompiler
{
    public static partial class DirectColdLoop
    {
        private sealed partial class Module
        {
            private bool Decorated(uint id, Decoration kind) => _decorations.ContainsKey((id, kind));
            private bool MemberDecorated(uint id, Decoration kind) => _members.ContainsKey((id, 0, kind));

            private uint[] Type(uint id, Op op)
            {
                Need(_types.TryGetValue(id, out var type) && (Op)(type[0] & 65535) == op);
                return type;
            }

            private bool Scalar32(uint id, bool unsigned = false)
            {
                if (!_types.TryGetValue(id, out var t) || t.Length < 3 || t[2] != 32) return false;
                Op op = (Op)(t[0] & 65535);
                if (unsigned) return op == Op.OpTypeInt && t.Length == 4 && t[3] == 0;
                return op is Op.OpTypeInt or Op.OpTypeFloat;
            }

            private void CheckEffects()
            {
                foreach (Instruction i in _instructions)
                {
                    Need((uint)i.Op < 333 && i.Op is not (Op.OpUndef or Op.OpTypeForwardPointer or
                        Op.OpCopyMemory or Op.OpCopyMemorySized or Op.OpPtrAccessChain or Op.OpInBoundsPtrAccessChain or
                        Op.OpKill or Op.OpImageWrite or Op.OpControlBarrier or Op.OpMemoryBarrier or
                        Op.OpDecorationGroup or Op.OpGroupDecorate or Op.OpGroupMemberDecorate or Op.OpDecorateId or
                        Op.OpAtomicFlagTestAndSet or Op.OpAtomicFlagClear) &&
                        (i.Op < Op.OpAtomicLoad || i.Op > Op.OpAtomicXor));
                    if (i.Op == Op.OpMemoryModel)
                        Need(Word(i, 1) == (uint)AddressingModel.Logical && Word(i, 2) == (uint)MemoryModel.GLSL450);
                    if (i.Op == Op.OpCapability)
                        Need(Word(i, 1) is not ((uint)Capability.VariablePointers or
                            (uint)Capability.VariablePointersStorageBuffer or (uint)Capability.PhysicalStorageBufferAddresses));
                    if (i.Op is Op.OpDecorate or Op.OpMemberDecorate)
                    {
                        uint decoration = Word(i, i.Op == Op.OpDecorate ? 2 : 3);
                        // Address normalization is bit-exact at 32 bits. Reduced arithmetic
                        // precision can change which SSBO word the shader reads.
                        Need(decoration is not ((uint)Decoration.RelaxedPrecision or (uint)Decoration.Volatile or
                            (uint)Decoration.Aliased or (uint)Decoration.AliasedPointer));
                        if (decoration == (uint)Decoration.BuiltIn)
                        {
                            int value = i.Op == Op.OpDecorate ? 3 : 4;
                            Need(Word(i, value) is not ((uint)BuiltIn.FragDepth or (uint)BuiltIn.SampleMask or (uint)BuiltIn.FragStencilRefEXT) ||
                                // SampleMaskIn may be retained: output and struct members fail closed below.
                                (i.Op == Op.OpDecorate && _defs.TryGetValue(Word(i, 1), out var v) &&
                                    v.Op == Op.OpVariable && Word(v, 3) == (uint)StorageClass.Input));
                        }
                    }
                    if (i.Op == Op.OpExtInst)
                    {
                        // GLSL.std.450's pointer-output Modf and Frexp are not pure.
                        Need(Word(i, 3) == _glsl && Word(i, 4) is >= 1 and <= 81 and not (35 or 51));
                    }
                    if (i.Op is Op.OpLoad or Op.OpStore)
                    {
                        int ordinaryLength = i.Op == Op.OpLoad ? 4 : 3;
                        if (i.Length > ordinaryLength)
                            Need(Word(i, ordinaryLength) == (uint)MemoryAccessMask.Aligned && i.Length == ordinaryLength + 2);
                        if (i.Op == Op.OpStore)
                        {
                            var pointer = Type(Def(Word(i, 1)).Type, Op.OpTypePointer);
                            Need(pointer[2] is (uint)StorageClass.Function or (uint)StorageClass.Private or (uint)StorageClass.Output);
                        }
                    }
                    if (i.Type != 0 && _types.TryGetValue(i.Type, out var type) && (Op)(type[0] & 65535) == Op.OpTypePointer)
                    {
                        Need(i.Op is Op.OpVariable or Op.OpAccessChain or Op.OpInBoundsAccessChain or Op.OpFunctionParameter);
                        if (i.Op == Op.OpFunctionParameter) Need(type[2] == (uint)StorageClass.Function);
                    }
                }
            }

            private uint? Constant(uint value)
            {
                if (_defs.TryGetValue(value, out Instruction i) && i.Op == Op.OpConstant && i.Length == 4 && Scalar32(i.Type) &&
                    (Op)(_types[i.Type][0] & 65535) == Op.OpTypeInt) return Word(i, 3);
                return null;
            }

            private uint? ForwardLocal(Instruction load)
            {
                uint ptr = Word(load, 3);
                Instruction variable = Def(ptr);
                if (variable.Op != Op.OpVariable || variable.Length != 4 ||
                    Word(variable, 3) != (uint)StorageClass.Function ||
                    !_stores.TryGetValue(ptr, out var stores) || stores.Count != 1 || stores[0].Length != 3 ||
                    !Dominates(stores[0], load)) return null;
                foreach (var use in _instructions)
                {
                    int first = use.Op switch
                    {
                        Op.OpFunctionCall => 4,
                        Op.OpAccessChain or Op.OpInBoundsAccessChain => 3,
                        Op.OpStore => 2,
                        Op.OpReturnValue => 1,
                        _ => use.Length
                    };
                    for (int j = first; j < use.Length; j++)
                        if (Word(use, j) == ptr) return null;
                }
                return Word(stores[0], 2);
            }

            // Strip only bit-preserving scalar casts, copies and one dominating local store.
            // The intermediate value's other uses remain untouched by the rewrite.
            private Instruction Value(uint value)
            {
                for (int i = 0; i < 64; i++)
                {
                    Instruction d = Def(value);
                    if (d.Op == Op.OpCopyObject ||
                        (d.Op == Op.OpBitcast && Scalar32(d.Type) && Scalar32(Def(Word(d, 3)).Type)))
                        value = Word(d, 3);
                    else if (d.Op == Op.OpLoad && ForwardLocal(d) is uint source)
                        value = source;
                    else
                        return d;
                }
                throw new Unproved();
            }

            private uint CountOnBypass(uint condition, bool bypassWhenTrue)
            {
                Instruction cmp = Def(condition);
                for (int i = 0; cmp.Op == Op.OpLogicalNot && i < 64; i++)
                {
                    bypassWhenTrue = !bypassWhenTrue;
                    cmp = Def(Word(cmp, 3));
                }
                bool zero = cmp.Op switch
                {
                    Op.OpIEqual or Op.OpULessThanEqual or Op.OpUGreaterThanEqual => true,
                    Op.OpINotEqual or Op.OpULessThan or Op.OpUGreaterThan => false,
                    _ => throw new Unproved()
                };
                Need(bypassWhenTrue == zero && cmp.Length == 5);
                uint a = Word(cmp, 3), b = Word(cmp, 4);
                Need(Scalar32(Def(a).Type, unsigned: true) && Scalar32(Def(b).Type, unsigned: true));
                if (Constant(b) == 0) return a;
                Need(Constant(a) == 0);
                return b;
            }

            private (Instruction Pointer, uint Root, uint Block, uint[] Array, DirectBinding Binding) ArrayAccess(
                Instruction load, bool ssbo, int indices)
            {
                Need(load.Op == Op.OpLoad && load.Length == 4);
                uint pointerId = Word(load, 3);
                Instruction pointer = Def(pointerId);
                Need(pointer.Op is Op.OpAccessChain or Op.OpInBoundsAccessChain &&
                    pointer.Length == 5 + indices && Constant(Word(pointer, 4)) == 0);
                uint root = Word(pointer, 3);
                Instruction variable = Def(root);
                Need(variable.Op == Op.OpVariable);
                uint[] ptr = Type(variable.Type, Op.OpTypePointer);
                Need(ptr.Length == 4 && (ptr[2] == (uint)StorageClass.Uniform ||
                    (ssbo && ptr[2] == (uint)StorageClass.StorageBuffer)));
                uint[] elementPointer = Type(pointer.Type, Op.OpTypePointer);
                Need(elementPointer.Length == 4 && elementPointer[2] == ptr[2] && elementPointer[3] == load.Type);
                uint block = ptr[3];
                uint[] schema = Type(block, Op.OpTypeStruct);
                Decoration blockKind = ssbo && ptr[2] == (uint)StorageClass.Uniform ? Decoration.BufferBlock : Decoration.Block;
                Need(schema.Length == 3 && Decorated(block, blockKind) &&
                    _members.TryGetValue((block, 0, Decoration.Offset), out var offset) && Word(offset, 4) == 0);
                Need(_types.TryGetValue(schema[2], out var array) &&
                    (Op)(array[0] & 65535) is Op.OpTypeArray or Op.OpTypeRuntimeArray);
                var set = FindDecoration(root, Decoration.DescriptorSet);
                var binding = FindDecoration(root, Decoration.Binding);
                Need(set <= int.MaxValue && binding <= int.MaxValue);
                Need(!_decorations.Any(pair => pair.Key.Item2 == Decoration.Binding && pair.Key.Item1 != root &&
                    Word(pair.Value, 3) == binding && _decorations.TryGetValue((pair.Key.Item1, Decoration.DescriptorSet), out var otherSet) &&
                    Word(otherSet, 3) == set));
                var matches = _layout.Where(b => b != null && b.Stage == "fs" && b.Set == set && b.Binding == binding).ToArray();
                Need(matches.Length == 1 && matches[0].Count == 1 && matches[0].Kind == (ssbo ? "storage" : "uniform") &&
                    !matches[0].Writable && (ssbo ? matches[0].NvnSlot >= 0 : matches[0].Slot == 0));
                return (pointer, root, block, array, matches[0]);
            }

            private uint FindDecoration(uint id, Decoration kind)
            {
                Need(_decorations.TryGetValue((id, kind), out var value));
                return Word(value, 3);
            }

            private Prefix DriverPrefix(Instruction load, uint mask)
            {
                var access = ArrayAccess(load, ssbo: false, indices: 2);
                uint[] array = access.Array;
                uint[] vec = Type(array[2], Op.OpTypeVector);
                Need(array.Length == 4 && (Op)(array[0] & 65535) == Op.OpTypeArray &&
                    FindDecoration(array[1], Decoration.ArrayStride) == 16 && vec.Length == 4 && vec[3] == 4 && vec[2] == load.Type && Scalar32(vec[2]));
                uint? index = Constant(Word(access.Pointer, 5)), lane = Constant(Word(access.Pointer, 6)), length = Constant(array[3]);
                Need(index != null && lane < 4 && length != null && index < length && index <= (int.MaxValue - 12) / 16);
                return new Prefix("direct-drv0", access.Binding.Set, access.Binding.Binding, 1, 0, access.Binding.Slot,
                    (int)index.Value * 16 + (int)lane.Value * 4, mask, 32);
            }

            private (uint Variable, uint Constant) SplitConstant(Instruction i, Op op)
            {
                Need(i.Op == op && i.Length == 5 && Scalar32(i.Type));
                uint a = Word(i, 3), b = Word(i, 4);
                // LibPack can bitcast the baked unsigned window mask before
                // a signed integer operation. Value preserves all 32 bits.
                if (Constant(Value(b).Result) is uint right) return (a, right);
                uint? left = Constant(Value(a).Result);
                Need(left.HasValue);
                return (b, left.Value);
            }

            private Domain CountDomain(uint count)
            {
                Instruction word = Value(count);
                for (int i = 0; i < 64 && word.Op == Op.OpExtInst; i++)
                {
                    Need(word.Length == 7 && Word(word, 3) == _glsl && Word(word, 4) == 38 && Scalar32(word.Type, unsigned: true));
                    uint a = Word(word, 5), b = Word(word, 6);
                    if (Constant(a).HasValue) (a, b) = (b, a);
                    Need(Constant(b) is > 0);
                    word = Value(a);
                }

                var access = ArrayAccess(word, ssbo: true, indices: 1);
                uint[] array = access.Array;
                Need(Scalar32(word.Type, unsigned: true) && array[2] == word.Type &&
                    FindDecoration(array[1], Decoration.ArrayStride) == 4 &&
                    (Decorated(access.Root, Decoration.NonWritable) || MemberDecorated(access.Block, Decoration.NonWritable)));
                Instruction address = Value(Word(access.Pointer, 5));
                Prefix prefix = null;
                uint unit = 4;
                if (address.Op == Op.OpShiftRightLogical)
                {
                    Need(Constant(Word(address, 4)) == 2 && Scalar32(address.Type));
                    address = Value(Word(address, 3));
                    unit = 1;
                    if (address.Op == Op.OpISub)
                    {
                        // In Z/(2^32), (x+p)-(p&~m) == x+(p&m), including a wrapping first add.
                        var (p, high) = SplitConstant(Value(Word(address, 4)), Op.OpBitwiseAnd);
                        uint low = ~high;
                        Need(low <= 255 && (low & (low + 1)) == 0);
                        prefix = DriverPrefix(Value(p), low);
                        Instruction add = Value(Word(address, 3));
                        Need(add.Op == Op.OpIAdd && Scalar32(add.Type));
                        var a = Value(Word(add, 3));
                        var b = Value(Word(add, 4));
                        if (a.Op == Op.OpLoad && DriverPrefix(a, low) == prefix) address = b;
                        else
                        {
                            Need(b.Op == Op.OpLoad && DriverPrefix(b, low) == prefix);
                            address = a;
                        }
                    }
                }

                uint field = 0, stride = 1, highIndex = 0;
                if (Constant(address.Result) is uint absolute)
                {
                    field = absolute;
                    stride = 1;
                }
                else
                {
                    if (address.Op == Op.OpIAdd)
                    {
                        var part = SplitConstant(address, Op.OpIAdd);
                        field = part.Constant;
                        address = Value(part.Variable);
                    }
                    uint index = address.Result;
                    if (address.Op == Op.OpIMul)
                    {
                        var part = SplitConstant(address, Op.OpIMul);
                        stride = part.Constant;
                        index = Value(part.Variable).Result;
                    }
                    var bounds = _range.Of(index);
                    Need(bounds.HasValue && bounds.Value.Hi < 65536 && (unit != 4 || bounds.Value.Hi <= int.MaxValue));
                    highIndex = (uint)bounds.Value.Hi;
                }
                ulong strideBytes = (ulong)stride * unit, fieldByte = (ulong)field * unit;
                // Domain ends at the actual 32-bit word after flooring. Prove each
                // multiplication/addition fits before applying the final shift.
                ulong maxByte = (ulong)highIndex * strideBytes + fieldByte + (prefix?.Mask ?? 0);
                ulong end = (maxByte & ~3UL) + 4;
                Need(strideBytes > 0 && strideBytes <= uint.MaxValue && strideBytes % 4 == 0 &&
                    fieldByte % 4 == 0 && (highIndex == 0 || fieldByte < strideBytes) &&
                    end <= uint.MaxValue && (unit != 4 || maxByte / 4 <= int.MaxValue));
                if ((Op)(array[0] & 65535) == Op.OpTypeArray)
                {
                    uint? length = Constant(array[3]);
                    Need(length.HasValue && end <= (ulong)length.Value * 4);
                }
                return new Domain(access.Binding.Set, access.Binding.Binding, 1, 0, access.Binding.NvnSlot,
                    (uint)strideBytes, (uint)fieldByte, 0, highIndex, (uint)end, prefix);
            }
        }
    }
}
