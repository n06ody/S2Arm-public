// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

using S2A.DirectCompiler;
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text.Json;

namespace S2A.DshVkLib
{
    public static class VkColdAssets
    {
        public static void Export(string keysDir, string output, IEnumerable<VkLib.Row> rows)
        {
            string staging = output + ".tmp-" + Guid.NewGuid().ToString("N");
            var ambiguous = new HashSet<string>(StringComparer.Ordinal);
            int sources = 0;
            try
            {
                Directory.CreateDirectory(staging);
                foreach (var row in rows.Where(r => r.Stage == "ps" && r.Status == "ok"))
                {
                    string stage = Path.Combine(keysDir, row.Key);
                    AddModule(File.ReadAllBytes(stage + "_b.json"), File.ReadAllBytes(stage + "_b.spv"));
                    string fout = stage + "_vf.bin";
                    if (!File.Exists(fout)) continue;
                    try { ReadFout(File.ReadAllBytes(fout), AddModule); }
                    catch (InvalidDataException error) { Console.Error.WriteLine($"Cold assets: {row.Key} FOut skipped: {error.Message}"); }
                }
                int count = Directory.EnumerateFiles(staging).Count();
                if (count > 0) Directory.Move(staging, output);
                Console.WriteLine($"Vulkan cold assets: {count} exact fragment modules, {sources} sources, {ambiguous.Count} ambiguous");
            }
            finally
            {
                if (Directory.Exists(staging)) Directory.Delete(staging, true);
            }

            void AddModule(byte[] reflection, byte[] original)
            {
                sources++;
                try
                {
                    foreach (var (name, data) in Prove(reflection, original))
                    {
                        if (ambiguous.Contains(name)) continue;
                        string path = Path.Combine(staging, name);
                        if (!File.Exists(path)) File.WriteAllBytes(path, data);
                        else if (!File.ReadAllBytes(path).AsSpan().SequenceEqual(data))
                        {
                            File.Delete(path);
                            ambiguous.Add(name);
                        }
                    }
                }
                catch (Exception error) when (error is JsonException or InvalidOperationException or KeyNotFoundException)
                {
                    Console.Error.WriteLine($"Cold assets: invalid reflection, optional module skipped ({error.GetType().Name})");
                }
            }
        }

        // DshVk has already assigned set 0 and arg_id × 6 + PS to the module.
        // Mirror the source mappings used by lp_emit_bindings. The analyser
        // independently checks the actual SPIR-V type, array shape and access.
        private static List<DirectBinding> Reflection(JsonElement module)
        {
            if (module.GetProperty("stage").GetString() != "ps") return null;
            var layout = new List<DirectBinding>();
            foreach (JsonElement row in module.GetProperty("bindings").EnumerateArray())
            {
                string kind = row.GetProperty("kind").GetString();
                string name = row.GetProperty("msl_name").GetString();
                if (!row.GetProperty("arg_id").TryGetInt32(out int arg) || arg < 0 || arg > (65535 - 4) / 6) return null;
                int binding = arg * 6 + 4;
                if (kind == "sbuf" && row.TryGetProperty("reg", out var reg) && reg.TryGetInt32(out int slot) &&
                    slot is >= 0 and < 16 && row.TryGetProperty("rw", out var writable) && writable.ValueKind == JsonValueKind.False)
                    layout.Add(new DirectBinding("fs", "storage", name, 0, binding, 1) { NvnSlot = slot });
                else if (kind == "drvcb" && row.TryGetProperty("bank", out var bank) &&
                         bank.TryGetInt32(out int value) && value == 0)
                    layout.Add(new DirectBinding("fs", "uniform", name, 0, binding, 1, 0));
                else
                    layout.Add(new DirectBinding("fs", kind, name, 0, binding, 0));
            }
            return layout.Any(b => b.NvnSlot >= 0) ? layout : null;
        }

        public static IEnumerable<(string Name, byte[] Data)> Prove(byte[] reflection, byte[] original)
        {
            using var json = JsonDocument.Parse(reflection);
            JsonElement module = json.RootElement;
            var layout = Reflection(module);
            if (layout == null) yield break;
            int maskAt = 0;
            if (module.TryGetProperty("ssbo_window_mask", out var mask))
            {
                if (!module.TryGetProperty("ssbo_window_abi", out var abi) || !abi.TryGetInt32(out int version) ||
                    version != 1 || !mask.TryGetUInt32(out uint id)) yield break;
                maskAt = WindowMaskOffset(original, id);
                if (maskAt == 0) yield break;
            }
            // Every emitted key is the actual A after runtime alignment baking.
            // Phase 1 admits low-bit masks through 255. Unsupported alignments
            // can only miss an asset and use the original fragment module.
            uint maxAlignment = maskAt == 0 ? 1u : 256u;
            for (uint alignment = 1; alignment <= maxAlignment; alignment *= 2)
            {
                byte[] spv = original;
                if (maskAt != 0)
                {
                    spv = (byte[])original.Clone();
                    BinaryPrimitives.WriteUInt32LittleEndian(spv.AsSpan(maskAt), (4u << 16) | 43u); // OpConstant
                    BinaryPrimitives.WriteUInt32LittleEndian(spv.AsSpan(maskAt + 12), 0u - alignment);
                }
                var variant = DirectColdLoop.TrySpecialize(spv, layout);
                if (variant != null && DirectColdLoop.EncodeFsAsset(variant) is byte[] asset)
                    yield return ("fs-" + variant.Certificate.OriginalSha256 + ".bin", asset);
            }
        }

        private static int WindowMaskOffset(byte[] spv, uint id)
        {
            if (spv.Length < 20 || (spv.Length & 3) != 0 || !spv.AsSpan(0, 4).SequenceEqual(new byte[] {3, 2, 35, 7}))
                return 0;
            int offset = 0;
            for (int i = 20; i < spv.Length;)
            {
                uint instruction = BinaryPrimitives.ReadUInt32LittleEndian(spv.AsSpan(i));
                int bytes = (int)(instruction >> 16) * 4;
                if (bytes == 0 || bytes > spv.Length - i) return 0;
                if (instruction == ((4u << 16) | 50u) && // OpSpecConstant
                    BinaryPrimitives.ReadUInt32LittleEndian(spv.AsSpan(i + 8)) == id)
                {
                    if (offset != 0 || BinaryPrimitives.ReadUInt32LittleEndian(spv.AsSpan(i + 12)) != uint.MaxValue) return 0;
                    offset = i;
                }
                i += bytes;
            }
            return offset;
        }

        private static void ReadFout(byte[] bundle, Action<byte[], byte[]> consume)
        {
            ReadOnlySpan<byte> bytes = bundle;
            if (bytes.Length < 12 || !bytes[..8].SequenceEqual("S2AVFO1\0"u8))
                throw new InvalidDataException("invalid Vulkan FOut header");
            uint count = BinaryPrimitives.ReadUInt32LittleEndian(bytes[8..]);
            bytes = bytes[12..];
            for (uint i = 0; i < count; i++)
            {
                if (bytes.Length < 12) throw new InvalidDataException("truncated Vulkan FOut row");
                int json = BinaryPrimitives.ReadInt32LittleEndian(bytes[4..]);
                int spv = BinaryPrimitives.ReadInt32LittleEndian(bytes[8..]);
                bytes = bytes[12..];
                if (json <= 0 || spv <= 0 || json > bytes.Length || spv > bytes.Length - json)
                    throw new InvalidDataException("invalid Vulkan FOut row size");
                consume(bytes[..json].ToArray(), bytes.Slice(json, spv).ToArray());
                bytes = bytes[(json + spv)..];
            }
            if (!bytes.IsEmpty) throw new InvalidDataException("trailing Vulkan FOut bytes");
        }
    }
}
