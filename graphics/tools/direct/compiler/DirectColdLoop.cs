// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.Json;
using static Spv.Specification;

namespace S2A.DirectCompiler
{
    public static partial class DirectColdLoop
    {
        public const string Rule = "s2a-direct-cold-loop-v1";

        public sealed record Prefix(string Source, int Set, int Binding, int DescriptorCount, int Element, int NvnSlot, int ByteOffset, uint Mask, int Width);
        public sealed record Domain(int Set, int Binding, int DescriptorCount, int Element, int NvnSlot, uint StrideBytes, uint FieldByte,
            uint RecordMin, uint RecordMax, uint MaxEndByte, Prefix DriverPrefix);
        public sealed record Edge(uint GuardBlock, uint EnterBlock, uint BypassBlock);
        public sealed record Proof(string Rule, string Stage, string Entry, string OriginalSha256, string VariantSha256,
            string LayoutSha256, Domain CountDomain, IReadOnlyList<Edge> RemovedEntries);
        public sealed record Variant(byte[] Spirv, Proof Certificate);

        // Only valid final Vulkan SPIR-V and its resolved layout enter this analysis.
        // Optional output is independently dispensable. The caller keeps its original module.
        public static Variant TrySpecialize(ReadOnlySpan<byte> spirv, IReadOnlyList<DirectBinding> layout)
        {
            try
            {
                var module = new Module(spirv, layout);
                var candidates = module.Candidates()
                    .GroupBy(c => c.Domain)
                    .Select(group => group.ToArray())
                    .OrderByDescending(group => group.Sum(c => c.Samples))
                    .ThenByDescending(group => group.Sum(c => c.Instructions));
                foreach (Candidate[] group in candidates)
                {
                    byte[] fast = module.Rewrite(group);
                    if (fast == null) continue;
                    return new Variant(fast, new Proof(Rule, "fs", module.EntryName,
                        Convert.ToHexStringLower(Sha256.HashData(spirv)),
                        Convert.ToHexStringLower(Sha256.HashData(fast)), LayoutDigest(layout), group[0].Domain,
                        Array.AsReadOnly(group.Select(c => c.Edge).ToArray())));
                }
                return null;
            }
            catch (Exception error) when (error is Unproved or KeyNotFoundException or IndexOutOfRangeException or OverflowException)
            {
                // A malformed or unsupported optional candidate never invalidates the original.
                return null;
            }
        }

        private static string LayoutDigest(IReadOnlyList<DirectBinding> layout)
        {
            using var bytes = new MemoryStream();
            using (var writer = new Utf8JsonWriter(bytes))
            {
                writer.WriteStartArray();
                foreach (DirectBinding binding in layout.OrderBy(b => b.Set).ThenBy(b => b.Binding).ThenBy(b => b.Stage, StringComparer.Ordinal))
                {
                    writer.WriteStartArray();
                    writer.WriteStringValue(binding.Stage);
                    writer.WriteStringValue(binding.Kind);
                    writer.WriteStringValue(binding.Source);
                    writer.WriteStringValue(binding.Pool);
                    foreach (int value in new[] { binding.Set, binding.Binding, binding.Count, binding.Slot, binding.NvnSlot,
                        binding.CbSlot, binding.CbOffset, binding.UboPtr, binding.UboSlot, binding.UboOffset,
                        binding.SamplerSlot, binding.ConstSampler, binding.SpillBytesPerGroup })
                        writer.WriteNumberValue(value);
                    writer.WriteBooleanValue(binding.Writable);
                    writer.WriteEndArray();
                }
                writer.WriteEndArray();
            }
            return Convert.ToHexStringLower(Sha256.HashData(bytes.ToArray()));
        }

        private sealed class Unproved : Exception { }

        private static void Need(bool condition)
        {
            if (!condition) throw new Unproved();
        }

        private sealed record Candidate(Domain Domain, Edge Edge, Instruction Merge, Instruction Branch, HashSet<uint> Cold,
            int Samples, int Instructions);

        private sealed class Instruction
        {
            public readonly int Offset, Length;
            public readonly Op Op;
            public uint Block, Result, Type;

            public Instruction(int offset, int length, Op op)
            {
                Offset = offset;
                Length = length;
                Op = op;
            }
        }

        private sealed partial class Module
        {
            private readonly uint[] _words;
            private readonly IReadOnlyList<DirectBinding> _layout;
            private readonly List<Instruction> _instructions = new();
            private readonly Dictionary<uint, Instruction> _defs = new();
            private readonly Dictionary<uint, uint[]> _types = new();
            private readonly Dictionary<uint, List<Instruction>> _blocks = new();
            private readonly List<uint> _order = new();
            private readonly Dictionary<uint, uint[]> _succ = new();
            private readonly Dictionary<uint, HashSet<uint>> _pred = new();
            private readonly Dictionary<uint, List<Instruction>> _stores = new();
            private readonly Dictionary<(uint, Decoration), Instruction> _decorations = new();
            private readonly Dictionary<(uint, uint, Decoration), Instruction> _members = new();
            private readonly DirectComputeC0Reads.IndexRange _range;
            private readonly uint _entryBlock, _glsl;
            private readonly HashSet<uint> _reachable;
            public readonly string EntryName;

            public Module(ReadOnlySpan<byte> spirv, IReadOnlyList<DirectBinding> layout)
            {
                Need(spirv.Length >= 20 && spirv.Length <= 4 * 1024 * 1024 && spirv.Length % 4 == 0 && layout != null && layout.All(binding => binding != null));
                _layout = layout;
                _words = new uint[spirv.Length / 4];
                for (int i = 0; i < _words.Length; i++)
                    _words[i] = BinaryPrimitives.ReadUInt32LittleEndian(spirv[(i * 4)..]);
                Need(_words[0] == 0x07230203 && _words[3] > 1 && _words[4] == 0);

                uint entry = 0;
                for (int i = 5; i < _words.Length;)
                {
                    int length = (int)(_words[i] >> 16);
                    Need(length > 0 && length <= _words.Length - i);
                    Op op = (Op)(_words[i] & 65535);
                    var instruction = new Instruction(i, length, op);
                    _instructions.Add(instruction);
                    if (op == Op.OpEntryPoint)
                    {
                        Need(entry == 0 && Word(instruction, 1) == (uint)ExecutionModel.Fragment);
                        entry = Word(instruction, 2);
                        EntryName = Name(instruction, 3);
                    }
                    if (op == Op.OpExtInstImport && Name(instruction, 2) == "GLSL.std.450")
                        _glsl = Word(instruction, 1);
                    if (op >= Op.OpTypeVoid && op <= Op.OpTypeFunction)
                        Need(_types.TryAdd(Word(instruction, 1), _words.AsSpan(i, length).ToArray()));
                    if (op == Op.OpDecorate)
                        Need(_decorations.TryAdd((Word(instruction, 1), (Decoration)Word(instruction, 2)), instruction));
                    if (op == Op.OpMemberDecorate)
                        Need(_members.TryAdd((Word(instruction, 1), Word(instruction, 2), (Decoration)Word(instruction, 3)), instruction));
                    i += length;
                }
                Need(entry != 0);

                uint function = 0, block = 0;
                foreach (Instruction instruction in _instructions)
                {
                    Op op = instruction.Op;
                    // A typed result in a function starts with a type ID. Non-result value
                    // instructions in the admitted Logical dialect start with a value/label ID.
                    bool typed = instruction.Length >= 3 && _types.ContainsKey(Word(instruction, 1)) &&
                        (function != 0 || op is Op.OpFunction or Op.OpConstant or Op.OpVariable or Op.OpConstantNull or
                            Op.OpConstantTrue or Op.OpConstantFalse or Op.OpConstantComposite);
                    if (typed)
                    {
                        instruction.Type = Word(instruction, 1);
                        Define(instruction, Word(instruction, 2));
                    }
                    if (op == Op.OpFunction) function = instruction.Result;
                    if (op == Op.OpFunctionEnd) { function = 0; block = 0; }
                    if (op == Op.OpLabel)
                    {
                        block = Word(instruction, 1);
                        Define(instruction, block);
                        if (function == entry)
                        {
                            Need(_blocks.TryAdd(block, new List<Instruction>()));
                            _order.Add(block);
                        }
                    }
                    instruction.Block = block;
                    if (block != 0 && function == entry) _blocks[block].Add(instruction);
                    if (op == Op.OpStore)
                    {
                        uint pointer = Word(instruction, 1);
                        if (!_stores.TryGetValue(pointer, out var stores)) _stores.Add(pointer, stores = new());
                        stores.Add(instruction);
                    }
                }
                Need(_order.Count > 0 && _order.Count <= 4096);
                _entryBlock = _order[0];
                foreach (uint id in _order) _pred.Add(id, new());
                foreach (uint id in _order)
                {
                    uint[] successors = Successors(_blocks[id][^1]);
                    _succ.Add(id, successors);
                    foreach (uint successor in successors)
                    {
                        Need(_pred.TryGetValue(successor, out var predecessors));
                        predecessors.Add(id);
                    }
                }
                _reachable = Reach(_entryBlock, 0);
                _range = new DirectComputeC0Reads.IndexRange(_words, _types, id => ForwardLocal(Def(id)));
                CheckEffects();
            }

            private uint Word(Instruction i, int index)
            {
                Need(i != null && index < i.Length);
                return _words[i.Offset + index];
            }

            private string Name(Instruction i, int start)
            {
                var name = new StringBuilder();
                for (int j = start; j < i.Length; j++)
                {
                    uint word = Word(i, j);
                    for (int b = 0; b < 32; b += 8)
                    {
                        byte value = (byte)(word >> b);
                        if (value == 0) return name.ToString();
                        name.Append((char)value);
                    }
                }
                throw new Unproved();
            }

            private void Define(Instruction i, uint id)
            {
                Need(id != 0 && id < _words[3] && _defs.TryAdd(id, i));
                i.Result = id;
            }

            private Instruction Def(uint id)
            {
                Need(_defs.TryGetValue(id, out Instruction i));
                return i;
            }

            private uint[] Successors(Instruction term)
            {
                switch (term.Op)
                {
                    case Op.OpBranch:
                        return new[] { Word(term, 1) };
                    case Op.OpBranchConditional:
                        return new[] { Word(term, 2), Word(term, 3) };
                    case Op.OpSwitch:
                    {
                        // Switch literals may have a different word count from IDs.
                        Instruction selector = Def(Word(term, 1));
                        uint[] type = _types[selector.Type];
                        Need((Op)(type[0] & 65535) == Op.OpTypeInt && type.Length == 4 && type[2] == 32 &&
                            (term.Length - 3) % 2 == 0);
                        var targets = new uint[1 + (term.Length - 3) / 2];
                        targets[0] = Word(term, 2);
                        for (int j = 1; j < targets.Length; j++) targets[j] = Word(term, 2 + j * 2);
                        return targets;
                    }
                    case Op.OpReturn: case Op.OpReturnValue: case Op.OpUnreachable:
                        return Array.Empty<uint>();
                    default:
                        throw new Unproved();
                }
            }

            private HashSet<uint> Reach(uint start, uint stop, uint secondStop = 0)
            {
                var seen = new HashSet<uint>();
                var work = new Stack<uint>();
                work.Push(start);
                while (work.TryPop(out uint next))
                    if (next != stop && next != secondStop && seen.Add(next))
                        foreach (uint target in _succ[next]) work.Push(target);
                return seen;
            }

            private bool Dominates(Instruction first, Instruction last) =>
                first.Block != 0 && _reachable.Contains(first.Block) && _reachable.Contains(last.Block) &&
                (first.Block == last.Block ? first.Offset < last.Offset : !Reach(_entryBlock, first.Block).Contains(last.Block));

            public IEnumerable<Candidate> Candidates()
            {
                foreach (uint guard in _order)
                {
                    if (!_reachable.Contains(guard) || _blocks[guard].Count < 3) continue;
                    List<Instruction> block = _blocks[guard];
                    Instruction merge = block[^2], branch = block[^1];
                    if (branch.Op != Op.OpBranchConditional || merge.Op is not (Op.OpSelectionMerge or Op.OpLoopMerge)) continue;
                    uint exit = Word(merge, 1);
                    uint yes = Word(branch, 2), no = Word(branch, 3);
                    if ((yes == exit) == (no == exit)) continue;
                    Candidate candidate = AnalyzeEdge(guard, yes == exit ? no : yes, exit, merge, branch);
                    if (candidate != null) yield return candidate;
                }
            }

            private Candidate AnalyzeEdge(uint guard, uint enter, uint exit, Instruction merge, Instruction branch)
            {
                try
                {
                    // For a direct header test, backedges reconverge at the retained guard.
                    HashSet<uint> cold = Reach(enter, exit, merge.Op == Op.OpLoopMerge ? guard : 0);
                    Need(!cold.Contains(guard) && cold.All(id =>
                        _pred[id].All(p => p == guard || cold.Contains(p)) &&
                        _succ[id].Length != 0 && _succ[id].All(s => s == exit || cold.Contains(s) ||
                            (s == guard && merge.Op == Op.OpLoopMerge))));
                    int loops = cold.Sum(id => _blocks[id].Count(i => i.Op == Op.OpLoopMerge));
                    Need(loops != 0 || merge.Op == Op.OpLoopMerge);
                    // A loop whose only zero test follows the first body iteration has no such edge.
                    if (merge.Op == Op.OpLoopMerge) Need(cold.Contains(Word(merge, 2)));
                    uint count = CountOnBypass(Word(branch, 1), Word(branch, 2) == exit);
                    Domain domain = CountDomain(count);
                    int samples = cold.Sum(id => _blocks[id].Count(i =>
                        i.Op >= Op.OpImageSampleImplicitLod && i.Op <= Op.OpImageSampleProjDrefExplicitLod));
                    return new Candidate(domain, new Edge(guard, enter, exit), merge, branch, cold, samples,
                        cold.Sum(id => _blocks[id].Count));
                }
                catch (Unproved)
                {
                    return null;
                }
            }

            public byte[] Rewrite(Candidate[] candidates)
            {
                var edits = new Dictionary<int, uint>();
                var deadBlocks = new HashSet<uint>();
                foreach (Candidate candidate in candidates)
                {
                    if (deadBlocks.Overlaps(candidate.Cold)) return null;
                    deadBlocks.UnionWith(candidate.Cold);
                    edits.Add(candidate.Merge.Offset, 0);
                    edits.Add(candidate.Branch.Offset, candidate.Edge.BypassBlock);
                }
                if (candidates.Any(c => deadBlocks.Contains(c.Edge.GuardBlock) || deadBlocks.Contains(c.Edge.BypassBlock))) return null;
                var deadIds = _instructions.Where(i => deadBlocks.Contains(i.Block) && i.Result != 0).Select(i => i.Result).ToHashSet();
                var result = new List<uint>(_words.AsSpan(0, 5).ToArray());
                foreach (Instruction i in _instructions)
                {
                    if (deadBlocks.Contains(i.Block)) continue;
                    if (edits.TryGetValue(i.Offset, out uint target))
                    {
                        if (target != 0) { result.Add((2u << 16) | (uint)Op.OpBranch); result.Add(target); }
                        continue;
                    }
                    if (i.Op is Op.OpName or Op.OpDecorate && deadIds.Contains(Word(i, 1))) continue;
                    if (i.Op is Op.OpLoopMerge or Op.OpSelectionMerge)
                        if (deadBlocks.Contains(Word(i, 1)) || (i.Op == Op.OpLoopMerge && deadBlocks.Contains(Word(i, 2)))) return null;
                    if (i.Block != 0 && _blocks.TryGetValue(i.Block, out var block) && i == block[^1])
                        if (_succ[i.Block].Any(deadBlocks.Contains)) return null;
                    if (i.Op == Op.OpPhi)
                    {
                        int header = result.Count;
                        result.Add(0);
                        result.Add(Word(i, 1));
                        result.Add(Word(i, 2));
                        for (int j = 3; j < i.Length; j += 2)
                        {
                            if (deadBlocks.Contains(Word(i, j + 1))) continue;
                            if (deadIds.Contains(Word(i, j))) return null;
                            result.Add(Word(i, j));
                            result.Add(Word(i, j + 1));
                        }
                        int length = result.Count - header;
                        if (length < 5) return null;
                        result[header] = ((uint)length << 16) | (uint)Op.OpPhi;
                    }
                    else
                    {
                        for (int j = 0; j < i.Length; j++) result.Add(_words[i.Offset + j]);
                    }
                }
                byte[] bytes = new byte[result.Count * 4];
                for (int i = 0; i < result.Count; i++) BinaryPrimitives.WriteUInt32LittleEndian(bytes.AsSpan(i * 4), result[i]);
                return bytes;
            }
        }
    }
}
