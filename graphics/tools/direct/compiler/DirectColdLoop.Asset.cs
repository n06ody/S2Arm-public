// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

using System;
using System.Buffers.Binary;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;

namespace S2A.DirectCompiler
{
    public static partial class DirectColdLoop
    {
        // S2ACOLD2 in android/native/nvn/nvn_vk_cold_asset.h.
        private const int AssetHeader = 264;
        private const int AssetLimit = 16 * 1024 * 1024;

        public static byte[] EncodeFsAsset(Variant variant) =>
            EncodeAsset(variant, Convert.FromHexString(variant.Certificate.OriginalSha256));

        public static byte[] EncodeAsset(Variant variant, ReadOnlySpan<byte> programIdentity)
        {
            Proof proof = variant.Certificate;
            Domain domain = proof.CountDomain;
            Prefix prefix = domain.DriverPrefix;
            if (programIdentity.Length != 32 || programIdentity.IndexOfAnyExcept((byte)0) < 0 ||
                variant.Spirv.Length < 20 || (variant.Spirv.Length & 3) != 0 ||
                variant.Spirv.Length > AssetLimit - AssetHeader ||
                proof.Rule != Rule || proof.Stage != "fs" || proof.Entry != "main" ||
                proof.RemovedEntries.Count == 0 ||
                domain.DescriptorCount != 1 || domain.Element != 0 ||
                domain.Set is < 0 or > 255 || domain.Binding is < 0 or > 65535 ||
                domain.NvnSlot is < 0 or >= 16)
                return null;
            if (prefix != null && (prefix.Source != "direct-drv0" || prefix.DescriptorCount != 1 || prefix.Element != 0 ||
                prefix.Set is < 0 or > 255 || prefix.Binding is < 0 or > 65535 ||
                prefix.NvnSlot != 0 || prefix.ByteOffset < 0 || prefix.ByteOffset > 0xA00 - 4 ||
                (prefix.ByteOffset & 3) != 0 || prefix.Width != 32)) return null;

            var bytes = new byte[AssetHeader + variant.Spirv.Length];
            "S2ACOLD2"u8.CopyTo(bytes);
            BinaryPrimitives.WriteInt32LittleEndian(bytes.AsSpan(8), variant.Spirv.Length);
            programIdentity.CopyTo(bytes.AsSpan(16));
            Convert.FromHexString(proof.OriginalSha256).CopyTo(bytes, 48);
            var variantSha = SHA256.HashData(variant.Spirv);
            if (Convert.ToHexStringLower(variantSha) != proof.VariantSha256) return null;
            variantSha.CopyTo(bytes, 80);

            uint[] fields = [
                (uint)domain.Set, (uint)domain.Binding, (uint)domain.NvnSlot, domain.RecordMin, domain.RecordMax,
                domain.StrideBytes, domain.FieldByte, domain.MaxEndByte,
                (uint)(prefix?.Set ?? 0), (uint)(prefix?.Binding ?? 0), (uint)(prefix?.NvnSlot ?? 0),
                (uint)(prefix?.ByteOffset ?? 0), prefix?.Mask ?? 0, (uint)(prefix?.Width ?? 0),
            ];
            for (int index = 0; index < fields.Length; index++)
                BinaryPrimitives.WriteUInt32LittleEndian(bytes.AsSpan(112 + index * 4), fields[index]);

            Convert.FromHexString(proof.LayoutSha256).CopyTo(bytes, 168);
            byte[] certificate = JsonSerializer.SerializeToUtf8Bytes(proof,
                new JsonSerializerOptions { PropertyNamingPolicy = JsonNamingPolicy.CamelCase });
            SHA256.HashData(certificate).CopyTo(bytes, 200);
            variant.Spirv.CopyTo(bytes, AssetHeader);
            using var hash = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
            hash.AppendData(bytes.AsSpan(0, AssetHeader - 32));
            hash.AppendData(bytes.AsSpan(AssetHeader));
            hash.GetHashAndReset().CopyTo(bytes, AssetHeader - 32);
            return bytes;
        }

        // For APK provisioning from an already compiled or sealed program.
        // All address facts are re-proved on the selected final module and its own reflection.
        public static Variant SpecializeProgram(byte[] program, out byte[] original)
        {
            original = null;
            using var json = JsonDocument.Parse(program);
            JsonElement root = json.RootElement;
            string schema = root.GetProperty("schema").GetString();
            if (schema is not ("s2a-direct-program-v1" or "s2a-direct-program-v2"))
                throw new JsonException("unsupported direct program schema");
            JsonElement content = root.GetProperty("content");
            string digest = "sha256-" + Convert.ToHexStringLower(SHA256.HashData(Encoding.UTF8.GetBytes(content.GetRawText())));
            if (root.GetProperty("contentHash").GetString() != digest)
                throw new JsonException("direct program content digest differs");
            var stages = content.GetProperty("stages").EnumerateArray().ToArray();
            if (stages.Length != 2 || stages[0].GetProperty("stage").GetString() != "vs" ||
                stages[1].GetProperty("stage").GetString() != "fs") return null;

            static int Value(JsonElement b, string key, int fallback = -1) =>
                b.TryGetProperty(key, out var value) ? value.GetInt32() : fallback;
            var layout = content.GetProperty("bindings").EnumerateArray().Select(b => new DirectBinding(
                b.GetProperty("stage").GetString(), b.GetProperty("kind").GetString(), b.GetProperty("source").GetString(),
                b.GetProperty("set").GetInt32(), b.GetProperty("binding").GetInt32(), b.GetProperty("count").GetInt32(), Value(b, "slot"))
            {
                NvnSlot = Value(b, "nvnSlot"), CbSlot = Value(b, "cbSlot"), CbOffset = Value(b, "cbOffset"),
                UboPtr = Value(b, "uboPtr"), UboSlot = Value(b, "uboSlot"), UboOffset = Value(b, "uboOffset"),
                SamplerSlot = Value(b, "samp_slot"), ConstSampler = Value(b, "constSampler"),
                SpillBytesPerGroup = Value(b, "bytesPerGroup", 0),
                Pool = b.TryGetProperty("pool", out var pool) ? pool.GetString() : null,
                Writable = b.TryGetProperty("rw", out var writable) && writable.GetBoolean(),
            }).ToArray();
            original = stages[1].GetProperty("spirv").GetBytesFromBase64();
            return TrySpecialize(original, layout);
        }
    }
}
