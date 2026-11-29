// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

using S2A.DirectCompiler;
using System;
using System.Buffers.Binary;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text.Json;

internal static unsafe partial class Program
{
    private static void SpirvTool(string name, params string[] arguments)
    {
        var start = new ProcessStartInfo(name) { UseShellExecute = false };
        foreach (string argument in arguments) start.ArgumentList.Add(argument);
        using Process process = Process.Start(start);
        process.WaitForExit();
        if (process.ExitCode != 0) throw new InvalidOperationException(name + " exit " + process.ExitCode);
    }

    private static string Loop(string key, string field) => $$"""
        %byte_{{key}} = OpIAdd %uint %record {{field}}
        %word_{{key}} = OpShiftRightLogical %uint %byte_{{key}} %two
        %ptr_{{key}} = OpAccessChain %pword %data %zero %word_{{key}}
        %count_{{key}} = OpLoad %uint %ptr_{{key}}
        %bounded_{{key}} = OpExtInst %uint %glsl UMin %count_{{key}} %seven
        %test_{{key}} = OpINotEqual %bool %bounded_{{key}} %zero
        OpSelectionMerge %merge_{{key}} None
        OpBranchConditional %test_{{key}} %head_{{key}} %merge_{{key}}
        %head_{{key}} = OpLabel
        %i_{{key}} = OpPhi %uint %zero %prev_{{key}} %next_{{key}} %inc_{{key}}
        %active_{{key}} = OpULessThan %bool %i_{{key}} %bounded_{{key}}
        OpLoopMerge %end_{{key}} %inc_{{key}} None
        OpBranchConditional %active_{{key}} %body_{{key}} %end_{{key}}
        %body_{{key}} = OpLabel
        OpBranch %inc_{{key}}
        %inc_{{key}} = OpLabel
        %next_{{key}} = OpIAdd %uint %i_{{key}} %one
        OpBranch %head_{{key}}
        %end_{{key}} = OpLabel
        OpBranch %merge_{{key}}
        %merge_{{key}} = OpLabel
        %result_{{key}} = OpPhi %uint %one %prev_{{key}} %i_{{key}} %end_{{key}}
        """;

    private static string ColdLoopFixture() => """
        OpCapability Shader
        %glsl = OpExtInstImport "GLSL.std.450"
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %out2 %coord
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %out2 Location 1
        OpDecorate %coord BuiltIn FragCoord
        OpDecorate %words ArrayStride 4
        OpDecorate %block Block
        OpMemberDecorate %block 0 Offset 0
        OpMemberDecorate %block 0 NonWritable
        OpDecorate %data DescriptorSet 1
        OpDecorate %data Binding 5
        %void = OpTypeVoid
        %bool = OpTypeBool
        %uint = OpTypeInt 32 0
        %float = OpTypeFloat 32
        %v4 = OpTypeVector %float 4
        %func = OpTypeFunction %void
        %zero = OpConstant %uint 0
        %one = OpConstant %uint 1
        %two = OpConstant %uint 2
        %seven = OpConstant %uint 7
        %stride = OpConstant %uint 32
        %field = OpConstant %uint 20
        %other = OpConstant %uint 8
        %words = OpTypeRuntimeArray %uint
        %block = OpTypeStruct %words
        %pblk = OpTypePointer StorageBuffer %block
        %pword = OpTypePointer StorageBuffer %uint
        %data = OpVariable %pblk StorageBuffer
        %pout = OpTypePointer Output %uint
        %pin = OpTypePointer Input %v4
        %out = OpVariable %pout Output
        %out2 = OpVariable %pout Output
        %coord = OpVariable %pin Input
        %main = OpFunction %void None %func
        %prev_a = OpLabel
        %xy = OpLoad %v4 %coord
        %x = OpCompositeExtract %float %xy 0
        %bits = OpBitcast %uint %x
        %bounded = OpExtInst %uint %glsl UMin %bits %seven
        %record = OpIMul %uint %bounded %stride
        """ + "\n" + Loop("a", "%field") + "\n" + Loop("b", "%field").Replace("%prev_b", "%merge_a") +
        "\n" + Loop("c", "%other").Replace("%prev_c", "%merge_b") + "\n" + """
        %ab = OpIAdd %uint %result_a %result_b
        %rgb = OpIAdd %uint %ab %result_c
        OpStore %out %rgb
        OpStore %out2 %result_c
        OpReturn
        OpFunctionEnd
        """ + "\n";

    private static int ColdLoopOps(byte[] spv, int opcode)
    {
        int count = 0;
        for (int offset = 20; offset < spv.Length;)
        {
            uint first = BinaryPrimitives.ReadUInt32LittleEndian(spv.AsSpan(offset));
            if ((first & 65535) == opcode) count++;
            offset += checked((int)(first >> 16) * 4);
        }
        return count;
    }

    private static bool CheckBypassValues(byte[] spv, DirectColdLoop.Proof proof)
    {
        uint[] words = new uint[spv.Length / 4];
        for (int i = 0; i < words.Length; i++) words[i] = BinaryPrimitives.ReadUInt32LittleEndian(spv.AsSpan(i * 4));
        var ones = new System.Collections.Generic.HashSet<uint>();
        var checkedBlocks = new System.Collections.Generic.HashSet<uint>();
        uint block = 0;
        for (int i = 5; i < words.Length;)
        {
            int n = (int)(words[i] >> 16);
            switch (words[i] & 65535)
            {
                case 43 when n == 4 && words[i + 3] == 1:
                    ones.Add(words[i + 2]);
                    break;
                case 248:
                    block = words[i + 1];
                    break;
                case 245:
                    var bypass = proof.RemovedEntries.SingleOrDefault(e => e.BypassBlock == block);
                    if (bypass != null && n == 5 && words[i + 4] == bypass.GuardBlock && ones.Contains(words[i + 3]))
                        checkedBlocks.Add(block);
                    break;
            }
            i += n;
        }
        return checkedBlocks.Count == proof.RemovedEntries.Count;
    }

    // A locally supplied final program can exercise the same production analyzer
    // with the recorded reflection. Private program bytes stay outside the tree.
    private static void CheckColdLoopProgram(string input, string output)
    {
        using var doc = JsonDocument.Parse(File.ReadAllBytes(input));
        JsonElement content = doc.RootElement.GetProperty("content");
        JsonElement fs = content.GetProperty("stages").EnumerateArray().Single(stage => stage.GetProperty("stage").GetString() == "fs");
        byte[] spv = fs.GetProperty("spirv").GetBytesFromBase64();
        int Number(JsonElement binding, string key) => binding.TryGetProperty(key, out var value) ? value.GetInt32() : -1;
        var layout = content.GetProperty("bindings").EnumerateArray().Select(b => new DirectBinding(
            b.GetProperty("stage").GetString(), b.GetProperty("kind").GetString(), b.GetProperty("source").GetString(),
            Number(b, "set"), Number(b, "binding"), Number(b, "count"), Number(b, "slot"))
        {
            NvnSlot = Number(b, "nvnSlot"), CbSlot = Number(b, "cbSlot"), CbOffset = Number(b, "cbOffset"),
            UboPtr = Number(b, "uboPtr"), UboSlot = Number(b, "uboSlot"), UboOffset = Number(b, "uboOffset"),
            SamplerSlot = Number(b, "samp_slot"), ConstSampler = Number(b, "constSampler"),
            SpillBytesPerGroup = b.TryGetProperty("bytesPerGroup", out var spill) ? spill.GetInt32() : 0,
            Pool = b.TryGetProperty("pool", out var pool) ? pool.GetString() : null,
            Writable = b.TryGetProperty("rw", out var writable) && writable.GetBoolean(),
        }).ToArray();
        Directory.CreateDirectory(output);
        string original = Path.Combine(output, "A.spv"), variant = Path.Combine(output, "B.spv");
        File.WriteAllBytes(original, spv);
        SpirvTool("spirv-val", "--target-env", "vulkan1.1", original);
        var candidate = DirectColdLoop.TrySpecialize(spv, layout);
        Check(candidate != null, "final program has a proved domain");
        if (candidate == null) return;
        File.WriteAllBytes(variant, candidate.Spirv);
        SpirvTool("spirv-val", "--target-env", "vulkan1.1", variant);
        string json = JsonSerializer.Serialize(candidate.Certificate, new JsonSerializerOptions { WriteIndented = true });
        File.WriteAllText(Path.Combine(output, "proof.json"), json + "\n");
        Console.WriteLine(json);
    }

    private static string SingleColdLoopFixture()
    {
        string full = ColdLoopFixture();
        return full[..full.IndexOf("%byte_b", StringComparison.Ordinal)] + """
            OpStore %out %result_a
            OpStore %out2 %result_a
            OpReturn
            OpFunctionEnd
            """ + "\n";
    }

    private static string WithHeaderTest(string source, bool testAfterBody)
    {
        string enter = """
            OpSelectionMerge %merge_a None
            OpBranchConditional %test_a %head_a %merge_a
            """;
        source = source.Replace(enter, "OpBranch %head_a").Replace(
            "OpBranchConditional %active_a %body_a %end_a",
            testAfterBody ? "OpBranch %body_a" : "OpBranchConditional %test_a %body_a %end_a");
        source = source.Replace("OpBranch %head_a\n%end_a",
            "OpBranchConditional %active_a %head_a %end_a\n%end_a");
        return source.Replace("%result_a = OpPhi %uint %one %prev_a %i_a %end_a",
            "%result_a = OpCopyObject %uint %i_a");
    }

    private static string WithDriverPrefix(string source, bool arrayRoot = false)
    {
        string declarations = """
            %drvvecs = OpTypeArray %v4 %seven
            %drvblock = OpTypeStruct %drvvecs
            %drvptr = OpTypePointer Uniform %drvblock
            %drvword = OpTypePointer Uniform %float
            %drv = OpVariable %drvptr Uniform
            %maskhi = OpConstant %uint 4294967232
            """;
        if (arrayRoot) declarations = declarations.Replace("%drvptr = OpTypePointer Uniform %drvblock",
            "%drv_array = OpTypeArray %drvblock %one\n%drvptr = OpTypePointer Uniform %drv_array");
        return source.Replace("OpDecorate %out Location 0", """
            OpDecorate %out Location 0
            OpDecorate %drv DescriptorSet 0
            OpDecorate %drv Binding 4
            OpDecorate %drvblock Block
            OpMemberDecorate %drvblock 0 Offset 0
            OpDecorate %drvvecs ArrayStride 16
            """).Replace("%main = OpFunction", declarations + "\n%main = OpFunction")
            .Replace("%word_a = OpShiftRightLogical %uint %byte_a %two", $$"""
                %drv_addr = OpAccessChain %drvword %drv {{(arrayRoot ? "%zero " : "")}}%zero %two %one
                %fprefix = OpLoad %float %drv_addr
                %prefix = OpBitcast %uint %fprefix
                %start = OpIAdd %uint %byte_a %prefix
                %high = OpBitwiseAnd %uint %prefix %maskhi
                %normalized = OpISub %uint %start %high
                %word_a = OpShiftRightLogical %uint %normalized %two
                """);
    }

    private static byte[] AssembleColdLoop(string output, string label, string source)
    {
        string assembly = Path.Combine(output, label + ".spvasm"), binary = Path.Combine(output, label + ".spv");
        File.WriteAllText(assembly, source);
        SpirvTool("spirv-as", "--target-env", "vulkan1.1", assembly, "-o", binary);
        SpirvTool("spirv-val", "--target-env", "vulkan1.1", binary);
        return File.ReadAllBytes(binary);
    }

    private static void CheckColdLoopControls(string output, DirectBinding count, byte[] grouped)
    {
        string source = SingleColdLoopFixture();
        DirectBinding driver = new("fs", "uniform", "guestUBO[0]", 0, 4, 1, 0);
        byte[] ValidateVariant(string label, DirectColdLoop.Variant candidate)
        {
            if (candidate == null) return null;
            string file = Path.Combine(output, label + "-variant.spv");
            File.WriteAllBytes(file, candidate.Spirv);
            SpirvTool("spirv-val", "--target-env", "vulkan1.1", file);
            return candidate.Spirv;
        }
        void Reject(string label, string asm, params DirectBinding[] bindings)
        {
            byte[] data = AssembleColdLoop(output, label, asm);
            Check(DirectColdLoop.TrySpecialize(data, bindings) == null, label + " is refused");
        }

        byte[] direct = AssembleColdLoop(output, "direct-pretest", WithHeaderTest(source, false));
        byte[] directFast = ValidateVariant("direct-pretest", DirectColdLoop.TrySpecialize(direct, [count]));
        Check(directFast != null && ColdLoopOps(directFast, 246) == 0 && ColdLoopOps(directFast, 245) == 1,
            "direct pre-test drops the backedge but preserves the initial value");
        Reject("do-while", WithHeaderTest(source, true), count);

        byte[] prefixed = AssembleColdLoop(output, "masked-prefix", WithDriverPrefix(source));
        var prefix = DirectColdLoop.TrySpecialize(prefixed, [count, driver]);
        Check(ValidateVariant("masked-prefix", prefix) != null &&
            prefix.Certificate.CountDomain is { RecordMax: 7, MaxEndByte: 308,
                DriverPrefix: { Set: 0, Binding: 4, NvnSlot: 0, ByteOffset: 36, Mask: 63, Width: 32, Element: 0 } },
            "masked-prefix modulo identity, floor-to-word and last word");
        string signedMask = WithDriverPrefix(source)
            .Replace("%uint = OpTypeInt 32 0", "%uint = OpTypeInt 32 0\n%int = OpTypeInt 32 1")
            .Replace("%high = OpBitwiseAnd %uint %prefix %maskhi", """
                %prefix_i = OpBitcast %int %prefix
                %mask_i = OpBitcast %int %maskhi
                %high_i = OpBitwiseAnd %int %prefix_i %mask_i
                %high = OpBitcast %uint %high_i
                """);
        var signed = DirectColdLoop.TrySpecialize(AssembleColdLoop(output, "libpack-mask-bitcast", signedMask), [count, driver]);
        Check(ValidateVariant("libpack-mask-bitcast", signed) != null && signed.Certificate.CountDomain == prefix.Certificate.CountDomain,
            "LibPack bitcasts preserve the proved window mask and count domain");
        Check(DirectColdLoop.TrySpecialize(prefixed, [count, new("fs", "uniform", "guestUBO[1]", 0, 4, 1, 1)]) == null,
            "regular UBO cannot provide DRV0 bytes");
        Reject("prefix-array", WithDriverPrefix(source, arrayRoot: true), count, driver);
        Reject("mismatching-prefix", WithDriverPrefix(source).Replace("%high = OpBitwiseAnd %uint %prefix %maskhi",
            "%high = OpBitwiseAnd %uint %bits %maskhi"), count, driver);

        string local = source.Replace("%pout = OpTypePointer", "%localptr = OpTypePointer Function %uint\n%pout = OpTypePointer")
            .Replace("%prev_a = OpLabel", "%prev_a = OpLabel\n%local = OpVariable %localptr Function")
            .Replace("%bounded_a = OpExtInst %uint %glsl UMin %count_a %seven", """
                OpStore %local %count_a
                %local_value = OpLoad %uint %local
                %bounded_a = OpExtInst %uint %glsl UMin %local_value %seven
                """);
        Check(ValidateVariant("local-forward", DirectColdLoop.TrySpecialize(AssembleColdLoop(output, "local-forward", local), [count])) != null,
            "dominating local store is forwarded to the zero test");
        Reject("local-load-before-store", local.Replace("OpStore %local %count_a\n%local_value = OpLoad %uint %local",
            "%local_value = OpLoad %uint %local\nOpStore %local %count_a"), count);
        Reject("local-overwritten", local.Replace("%local_value = OpLoad", "OpStore %local %one\n%local_value = OpLoad"), count);
        string dangerousPhi = source.Replace("%test_a = OpINotEqual %bool %bounded_a %zero", """
            %choose = OpINotEqual %bool %bits %zero
            OpSelectionMerge %test_join None
            OpBranchConditional %choose %positive %test_join
            %positive = OpLabel
            OpBranch %test_join
            %test_join = OpLabel
            %unknown = OpPhi %uint %one %prev_a %bounded_a %positive
            %test_a = OpINotEqual %bool %unknown %zero
            """).Replace("%zero %prev_a %next_a", "%zero %test_join %next_a")
            .Replace("%one %prev_a %i_a", "%one %test_join %i_a");
        Reject("nonzero-incoming-phi", dangerousPhi, count);

        Check(DirectColdLoop.TrySpecialize(grouped, [new("fs", "storage", "guestSSBO[2]", 1, 6, 1) { NvnSlot = 3 }]) == null,
            "reflected binding must identify the same set and binding");
        Check(DirectColdLoop.TrySpecialize(grouped, [new("fs", "storage", "guestSSBO[2]", 1, 5, 2) { NvnSlot = 3 }]) == null,
            "layout descriptorCount greater than one is refused");
        Check(DirectColdLoop.TrySpecialize(grouped, [new("fs", "storage", "guestSSBO[2]", 1, 5, 1)]) == null,
            "translator binding index is not a resolved NVN slot");
        Check(DirectColdLoop.TrySpecialize(grouped, [count, count]) == null, "ambiguous reflected descriptor is refused");
        Reject("volatile-load", source.Replace("OpLoad %uint %ptr_a", "OpLoad %uint %ptr_a Volatile"), count);
        Reject("atomic-load", source.Replace("OpLoad %uint %ptr_a", "OpAtomicLoad %uint %ptr_a %one %zero"), count);
        Reject("alias-decoration", source.Replace("OpDecorate %data Binding 5", "OpDecorate %data Binding 5\nOpDecorate %data Aliased"), count);
        Reject("relaxed-address-width", source.Replace("OpDecorate %data Binding 5",
            "OpDecorate %data Binding 5\nOpDecorate %record RelaxedPrecision"), count);
        Reject("address-overflow", source.Replace("OpConstant %uint 32", "OpConstant %uint 4294967292"), count);
        Reject("declared-array-too-short", source.Replace("OpTypeRuntimeArray %uint", "OpTypeArray %uint %seven"), count);
        Reject("unbounded-index", source.Replace("%bounded %stride", "%bits %stride"), count);
        for (int descriptorCount = 1; descriptorCount <= 2; descriptorCount++)
        {
            for (int element = 0; element < descriptorCount; element++)
            {
                string index = element == 0 ? "%zero" : "%one";
                string length = descriptorCount == 1 ? "%one" : "%two";
                string array = source.Replace("%pblk = OpTypePointer StorageBuffer %block",
                    $"%descriptor_array = OpTypeArray %block {length}\n%pblk = OpTypePointer StorageBuffer %descriptor_array")
                    .Replace("%data %zero %word_a", $"%data {index} %zero %word_a");
                // Even a lying single-element layout must not bless the SPIR-V array root.
                Reject($"descriptor-array-{descriptorCount}-element-{element}", array, count);
            }
        }
    }

    private static void CheckColdLoopFixtures(string output)
    {
        Directory.CreateDirectory(output);
        string assembly = Path.Combine(output, "cold-loop.spvasm");
        string original = Path.Combine(output, "cold-loop.spv");
        string variant = Path.Combine(output, "cold-loop-fast.spv");
        File.WriteAllText(assembly, ColdLoopFixture());
        SpirvTool("spirv-as", "--target-env", "vulkan1.1", assembly, "-o", original);
        SpirvTool("spirv-val", "--target-env", "vulkan1.1", original);
        byte[] spv = File.ReadAllBytes(original);
        DirectBinding count = new("fs", "storage", "guestSSBO[2]", 1, 5, 1) { NvnSlot = 3 };
        DirectColdLoop.Variant candidate = DirectColdLoop.TrySpecialize(spv, [count]);
        Check(candidate != null, "cold loop chooses a proved two-entry domain");
        if (candidate == null) return;
        File.WriteAllBytes(variant, candidate.Spirv);
        SpirvTool("spirv-val", "--target-env", "vulkan1.1", variant);
        var proof = candidate.Certificate;
        Check(proof.RemovedEntries.Count == 2 && proof.CountDomain is
            { Set: 1, Binding: 5, NvnSlot: 3, StrideBytes: 32, FieldByte: 20, RecordMin: 0, RecordMax: 7, MaxEndByte: 248 },
            "cold loop domain, reflective slot and inclusive last word");
        Check(ColdLoopOps(spv, 246) == 3 && ColdLoopOps(candidate.Spirv, 246) == 1,
            "only the two selected loops are removed");
        Check(ColdLoopOps(candidate.Spirv, 245) == 4 && CheckBypassValues(candidate.Spirv, proof),
            "surviving phi nodes keep the original bypass value of 1 and the remaining loop inputs");
        byte[] wrongLiveOut = (byte[])candidate.Spirv.Clone();
        for (int offset = 20; offset < wrongLiveOut.Length;)
        {
            uint instruction = BinaryPrimitives.ReadUInt32LittleEndian(wrongLiveOut.AsSpan(offset));
            if ((instruction & 65535) == 43 && instruction >> 16 == 4 &&
                BinaryPrimitives.ReadUInt32LittleEndian(wrongLiveOut.AsSpan(offset + 12)) == 1)
                BinaryPrimitives.WriteUInt32LittleEndian(wrongLiveOut.AsSpan(offset + 12), 0);
            offset += (int)(instruction >> 16) * 4;
        }
        Check(!CheckBypassValues(wrongLiveOut, proof), "changing the original bypass value fails the live-out check");
        Check(ColdLoopOps(spv, 15) == ColdLoopOps(candidate.Spirv, 15) &&
            ColdLoopOps(spv, 16) == ColdLoopOps(candidate.Spirv, 16) && ColdLoopOps(candidate.Spirv, 62) == 2,
            "both MRT stores, the interface and execution mode survive");
        CheckColdLoopControls(output, count, spv);
    }
}
