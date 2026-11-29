#!/usr/bin/env bash
# C2 主机验收：合成 VS/FS/CS 走同一 DirectShaderCompiler（测试工程与 CLI 共编一份）。
# 覆盖：布局/反射/依赖、字节一致、附件变体、缺事实/坏 JSON/限额、四 set 分配、NativeAOT C ABI shim。
# 不建 Vulkan/Metal 设备；真实 GPU 语义属于 C3。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
tests="$repo/graphics/tools/direct/tests/compiler"
cli="$repo/graphics/tools/direct/compiler/cli"
out=$(mktemp -d "${TMPDIR:-/tmp}/s2a-direct-c2.XXXXXX")
trap 'rm -rf "$out"' EXIT

echo "== compiler tests =="
(cd "$tests" && dotnet run -c Release) | tee "$out/tests.log"

echo "== CLI request fixtures =="
(cd "$tests" && dotnet run -c Release -- --emit-requests "$out/requests")

echo "== translator closure identity (W2.1) =="
python3 "$repo/graphics/tools/direct/compiler/closure.py" --selftest
dotnet run -c Release --project "$cli" -- identity > "$out/identity-a.json"
dotnet run -c Release --project "$cli" -- identity > "$out/identity-b.json"
cmp "$out/identity-a.json" "$out/identity-b.json"
identity_closure=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["translatorClosure"])' "$out/identity-a.json")
case "$identity_closure" in
    s2a-dc1-*) ;;
    *) echo "identity is not an s2a-dc1 closure: $identity_closure" >&2; exit 1 ;;
esac
# 嵌入值与当前源码必须一致：源码改了没重建时，这里红。
closure_dir="$repo/graphics/tools/direct/compiler/obj/Release/net10.0"
[ -f "$closure_dir/direct-closure-inputs.txt" ] || { echo "closure inputs missing: build the compiler first" >&2; exit 1; }
python3 "$repo/graphics/tools/direct/compiler/closure.py" --root "$repo" \
    --list "$closure_dir/direct-closure-inputs.txt" --check "$closure_dir/DirectBuildIdentity.g.cs"
echo "identity: $identity_closure (CLI, twice identical, embedded == sources)"

echo "== closure input coverage / invalidation (W2.1 v2) =="
grep -q 'S2A.DirectCompiler.csproj' "$closure_dir/direct-closure-inputs.txt" \
    || { echo "closure inputs miss the compiler project file" >&2; exit 1; }
opt_a=$(python3 "$repo/graphics/tools/direct/compiler/closure.py" --root "$repo" \
    --list "$closure_dir/direct-closure-inputs.txt" --print --options "DefineConstants=A")
opt_b=$(python3 "$repo/graphics/tools/direct/compiler/closure.py" --root "$repo" \
    --list "$closure_dir/direct-closure-inputs.txt" --print --options "DefineConstants=B")
[ "$opt_a" != "$opt_b" ] || { echo "build options do not enter the closure identity" >&2; exit 1; }
echo "options invalidation: ok ($opt_a vs $opt_b)"

echo "== closure coverage audit =="
python3 "$repo/graphics/tools/direct/compiler/closure.py" --audit --root "$repo" \
    --project "$repo/graphics/tools/direct/compiler/S2A.DirectCompiler.csproj" \
    --cover "$repo/compat/tree/src/Ryujinx.Graphics.Gpu" \
    --cover "$repo/compat/tree/src/Ryujinx.Graphics.Shader" \
    --cover "$repo/compat/tree/src/Ryujinx.Graphics.GAL" \
    --cover "$repo/compat/tree/src/Ryujinx.Graphics.Texture" \
    --cover "$repo/compat/tree/src/Ryujinx.Graphics.Device" \
    --cover "$repo/compat/tree/src/Ryujinx.Common" \
    --cover "$repo/compat/tree/src/Spv.Generator" \
    --cover "$repo/graphics/tools/direct/compiler" \
    --cover "$repo/graphics/vulkan/cache" \
    --cover "$repo/graphics/widen/shader/SpirvCbufUse.cs"

echo "== enabled profile composition (device caps -> profile) =="
(cd "$tests" && dotnet run -c Release -- --emit-caps "$out/caps")
dotnet run -c Release --project "$cli" -- profile --caps "$out/caps/caps.json" \
    --output "$out/profile-a.json" >/dev/null
dotnet run -c Release --project "$cli" -- profile --caps "$out/caps/caps.json" \
    --output "$out/profile-b.json" >/dev/null
cmp "$out/profile-a.json" "$out/profile-b.json"
if dotnet run -c Release --project "$cli" -- profile --caps "$out/caps/caps.json" \
    --output "$out/profile-a.json" >/dev/null 2>&1; then
    echo "profile CLI overwrote an existing output" >&2; exit 1
fi
python3 - "$out/profile-a.json" "$out/identity-a.json" <<'PY'
import json, sys
p = json.load(open(sys.argv[1], encoding='utf-8'))
i = json.load(open(sys.argv[2], encoding='utf-8'))
assert p['schema'] == 's2a-direct-profile-v1', p['schema']
assert p['translatorClosure'] == i['translatorClosure'], (p['translatorClosure'], i['translatorClosure'])
assert p['profileHash'].startswith('sha256-') and len(p['profileHash']) == 71, p['profileHash']
assert p['supportLayout']['hash'].startswith('sha256-'), p['supportLayout']
assert p['capabilities']['supportsGeometryShader'] is False
print("profile:", p['profileHash'], p['capabilities']['vendorName'],
      "maxTextures=" + str(p['capabilities']['maximumTexturesPerStage']))
PY
echo "profile CLI: two runs byte-identical ($(wc -c < "$out/profile-a.json") bytes)"

echo "== offline CLI determinism =="
dotnet run -c Release --project "$cli" -- compile --request "$out/requests/graphics.json" --output "$out/first" >/dev/null
dotnet run -c Release --project "$cli" -- compile --request "$out/requests/graphics.json" --output "$out/second" >/dev/null
cmp "$out/first/program.json" "$out/second/program.json"
dotnet run -c Release --project "$cli" -- compile --request "$out/requests/graphics.json" --output "$out/optional" --cold-loop >/dev/null
cmp "$out/first/program.json" "$out/optional/program.json"
[ ! -e "$out/optional/cold-loop.json" ] || { echo "noneligible shader emitted a variant" >&2; exit 1; }
echo "offline CLI: two runs byte-identical ($(wc -c < "$out/first/program.json") bytes)"

echo "== CLI failure publishes nothing =="
printf '{"broken":' > "$out/bad.json"
if dotnet run -c Release --project "$cli" -- compile --request "$out/bad.json" --output "$out/bad-out" >/dev/null 2>&1; then
    echo "bad request unexpectedly succeeded" >&2; exit 1
fi
[ ! -e "$out/bad-out" ] || { echo "failed compile left output behind" >&2; exit 1; }
echo "offline CLI: bad request rejected, no output directory"

if command -v spirv-val >/dev/null 2>&1; then
    if command -v spirv-as >/dev/null 2>&1; then
        dotnet run -c Release --project "$tests" -- --cold-loop-fixtures "$out/cold-loop"
        identity=0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20
        python3 - "$out/first/program.json" "$out/cold-loop" <<'PY'
from base64 import b64encode
from hashlib import sha256
import json
from pathlib import Path
import sys

original, work = Path(sys.argv[1]), Path(sys.argv[2])
program = json.loads(original.read_bytes())
content = program['content']
content['stages'][1]['spirv'] = b64encode((work / 'cold-loop.spv').read_bytes()).decode()
content['bindings'] = [{'stage': 'fs', 'kind': 'storage', 'source': 'guestSSBO[2]',
                        'set': 1, 'binding': 5, 'count': 1, 'nvnSlot': 3}]
compact = lambda value: json.dumps(value, separators=(',', ':'))
program['contentHash'] = 'sha256-' + sha256(compact(content).encode()).hexdigest()
(work / 'program.json').write_text(compact(program))
content['bindings'][0]['nvnSlot'] = 4
(work / 'changed-program.json').write_text(compact(program))
PY
        dotnet run -c Release --no-build --project "$cli" -- cold-asset --program "$out/cold-loop/program.json" \
            --program-identity "$identity" --output "$out/asset"
        if dotnet run -c Release --no-build --project "$cli" -- cold-asset --program "$out/cold-loop/changed-program.json" \
            --program-identity "$identity" --output "$out/changed-asset" >/dev/null 2>&1; then
            echo "cold asset accepted changed program content" >&2; exit 1
        fi
        [ ! -e "$out/changed-asset" ] || { echo "rejected cold asset left output behind" >&2; exit 1; }
        python3 - "$out/asset" "$identity" "$out/cold-loop" <<'PY'
from hashlib import sha256
import json
from pathlib import Path
import struct
import sys

emitted, identity, source = Path(sys.argv[1]), sys.argv[2], Path(sys.argv[3])
record = (emitted / 's2a-cold-guard-v1' / (identity + '.bin')).read_bytes()
original = (source / 'cold-loop.spv').read_bytes()
variant = (source / 'cold-loop-fast.spv').read_bytes()
certificate = json.loads((emitted / 'cold-loop.json').read_bytes())['certificate']
assert record[:8] == b'S2ACOLD2' and record[16:48].hex() == identity
assert record[48:80] == sha256(original).digest() and record[80:112] == sha256(variant).digest()
assert struct.unpack_from('<14I', record, 112) == (1, 5, 3, 0, 7, 32, 20, 248, 0, 0, 0, 0, 0, 0)
assert record[168:200].hex() == certificate['layoutSha256']
assert record[200:232] == sha256(json.dumps(certificate, separators=(',', ':')).encode()).digest()
assert record[232:264] == sha256(record[:232] + variant).digest() and record[264:] == variant
print("PASS cold asset CLI authenticated program, certificate, reflected domain and SPIR-V")
PY
    else
        echo "cold loop IR fixtures: skipped (spirv-as unavailable)"
    fi
    (cd "$tests" && dotnet run -c Release -- --emit-gs "$out/geometry")
    for stage in vs gs fs gs-Points gs-Lines gs-Triangles; do
        spirv-val --target-env vulkan1.1 "$out/geometry/$stage.spv"
    done
    echo "spirv-val: v2 VS/GS/FS and GS input topologies 6/6"
    python3 - "$out/first/program.json" "$out" <<'PY'
import base64, json, subprocess, sys
document = json.load(open(sys.argv[1], encoding='utf-8'))
for stage in document['content']['stages']:
    path = f"{sys.argv[2]}/{stage['stage']}.spv"
    open(path, 'wb').write(base64.b64decode(stage['spirv']))
    subprocess.run(['spirv-val', '--target-env', 'vulkan1.1', path], check=True)
print("spirv-val: vulkan1.1 clean for", ", ".join(s['stage'] for s in document['content']['stages']))
PY
else
    echo "spirv-val: NOT RUN (tool absent); structural SPIR-V checks only"
fi

python3 - "$out/first/program.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1], encoding='utf-8'))
c = d['content']
print("content hash:", d['contentHash'])
print("stages:", ", ".join(s['stage'] for s in c['stages']))
print("bindings:", ", ".join(f"{b['kind']}@{b['set']}:{b['binding']}" for b in c['bindings']))
print("dependencies:", len(c['dependencies']), "support layout:", c['supportLayout']['requiredSize'], "bytes")
PY
echo "direct compiler C2 check: ok"
