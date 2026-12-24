#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare A840 IR3 and cache files offline. No tablet or boot image required.

Use the NativeMetal checkout prepared by build-baldur-native-metal.py
--air-hoist or --air-occupancy. For the latter, pass --air-occupancy here
as well to compare with the hoist-only build.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
AIR = Path("cpp/air-to-nir")
PATCH = HERE.parent / "patches/native-metal/baldur-air-hoist.patch"


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def shaders():
    # The native probe builds five related programs by concatenating MSL.
    render = re.findall(r'R"msl\((.*?)\)msl"', (HERE / "baldur-native-probe.mm").read_text(), re.S)
    rotate = re.findall(r'R"metal\((.*?)\)metal"', (HERE / "baldur-gpu-rotate.mm").read_text(), re.S)
    check(len(render) == 6 and len(rotate) == 6, "review probe source selection")
    yield "ui", "\n".join(render[:5])
    yield "layers", render[5]
    for i, source in enumerate(rotate):
        yield f"rot{i}", source
        if "TB_REVERSE" in source:
            yield f"rev{i}", "#define TB_REVERSE 1\n" + source

    # The outer varying condition, inner uniform guard and indirect arguments
    # exercise the actual NIR pass. Keeping results live can force spill retries.
    header = "#include <metal_stdlib>\nusing namespace metal;"
    for tag, indirect, keep, wide, counts in (
        ("nested", False, False, False, (2, 8, 16, 24, 30, 40, 48)),
        ("arg", True, False, False, (2, 8, 16, 24, 30, 40, 48)),
        ("kept", True, True, False, (4, 8, 16, 24, 30, 40, 48, 60)),
        ("live", True, True, True, (16, 24, 30, 40, 48, 60)),
    ):
        lines = [header]
        if indirect:
            lines.append("struct Arg {constant float4 *vals [[id(0)]];};")
        arg = "Arg &a" if indirect else "float4 *vals"
        coord = "x" if indirect else "w"
        for n in counts:
            lines += [
                f"fragment float4 {tag}{n}(float4 p [[position]],constant uint &cfg [[buffer(0)]],"
                f"constant {arg} [[buffer(1)]],texture2d<float> pic [[texture(0)]]) {{",
                "constexpr sampler samp(coord::normalized,filter::linear);float4 c=p;",
                f"if (c.{coord}>0.5) {{ c=pic.sample(samp,p.xy,level(0));",
            ]
            for i in range(n):
                vals = "a.vals" if indirect else "vals"
                x, y, op = (2*i, f"a.vals[{2*i+1}]", "+=") if wide else (i, "c.wyyz", "=")
                lines.append(f"if (cfg & {1 << (i % 31)}u) {{c=fma(c,{vals}[{x}],{y});"
                             f"c{op}pic.sample(samp,c.xy,level(0));}}")
                if keep:
                    lines.append(f"float4 tmp{i}=c;")
            lines.append("c=sin(c);")
            if keep:
                lines.extend(f"c=fma(c.wxyz,tmp{i},c.yyyw);" for i in range(n))
            lines.append("} return c;}")
        yield tag, "\n".join(lines)

    lines = [header]
    for n in (4, 12, 24, 32, 42, 64):
        lines.append(f"fragment float4 guarded{n}(float4 p [[position]],constant uint& mask [[buffer(0)]],"
                     "constant float4 *vals [[buffer(1)]]) {float4 c=p;")
        for i in range(n):
            lines.append(f"if ((mask & {1 << (i % 31)}u) && c.x>0.2) {{c=fma(c.yzwx,vals[{i}],c.wyyz);"
                         "c.z=sin(c.x-c.y);}")
        lines.append("return c;}")
    for n in (16, 32, 48):
        lines.append(f"kernel void spill{n}(device float4 *a [[buffer(0)]],device float4 *b [[buffer(1)]],"
                     "uint x [[thread_position_in_grid]]) {")
        lines.extend(f"float4 t{i}=sin(a[{i*1024}+x]);" for i in range(n))
        lines.append("threadgroup_barrier(mem_flags::mem_device);")
        lines.extend(f"b[{i*1024}+x]=t{i};" for i in range(n))
        lines.append("}")
    yield "pressure", "\n".join(lines)

    # Dynamic sampling, a half-precision merge, linear and periodic reads.
    yield "loops", header + """
fragment float4 maskTrail(float4 p [[position]], texture2d<float> m [[texture(0)]],
                          constant float &dx [[buffer(0)]], constant uint &count [[buffer(1)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    float u = p.x / 64.f, y = p.y / 64.f, step = dx, a = 0.f;
    #pragma clang loop unroll(disable)
    for (uint n = count; n != 0u; --n) {
        float w = m.sample(s, float2(u, y), level(0.f)).r;
        a = max(a, w);
        u = fma(p.x, step, u);
    }
    return float4(a, a, a, a);
}
fragment float4 shadowWeight(float4 p [[position]], device const half *mask [[buffer(0)]],
                               constant uint &count [[buffer(1)]]) {
    half weight = half(0.5);
    float a = p.x;
    #pragma clang loop unroll(disable)
    for (uint i = 0; i < count; ++i) {
        if (a < p.y)
            weight = mask[i];
        a = fma(float(weight), a, p.y);
    }
    return float4(a);
}
fragment float4 lineSum(float4 p [[position]], device const float4 *samples [[buffer(0)]],
                        constant uint &count [[buffer(1)]]) {
    float4 acc = p;
    #pragma clang loop unroll(disable)
    for (uint i = 0; i < count; ++i)
        acc += samples[i];
    return acc;
}
kernel void periodicSum(device const float *src [[buffer(0)]],
                       device float *dst [[buffer(1)]],
                       constant uint2 &size [[buffer(2)]],
                       uint x [[thread_position_in_grid]]) {
    float total = 0.0;
    #pragma clang loop unroll(disable)
    for (uint i = x; i < size.y; ++i)
        total += src[(i * (x + 1u)) & 255u];
    dst[x] = total;
}
"""


def build(tree, source, mesa, temp, occupancy):
    sys.path.insert(0, str(tree / "scripts"))
    plugin = runpy.run_path(str(tree / "scripts/build-native-metal-plugin.py"))
    tools = {name: subprocess.check_output(["xcrun", "--find", name], text=True).strip()
             for name in ("clang", "clang++")}
    tools["sdk"] = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"],
                                            text=True).strip()
    src = plugin["DEFAULT_MESA_SRC"]
    plugin["ensure_host_mesa_compiler_archives"](mesa, src, tools)
    rel = AIR / "src/ir3_pipeline.cpp"
    before = temp / rel
    before.parent.mkdir(parents=True)
    shutil.copyfile(source / rel, before)
    patch = PATCH.with_name("baldur-air-occupancy.patch") if occupancy else PATCH
    subprocess.run(["git", "apply", "--reverse", patch], cwd=temp, check=True)
    check(before.read_bytes() != (source / rel).read_bytes(), f"{patch.name} was not reversed")
    flags = [tools["clang++"], "-isysroot", tools["sdk"], "-std=c++20", "-O3", "-DNDEBUG",
             "-DHAVE_FUNC_ATTRIBUTE_PACKED=1", "-DNM_AIR_HAS_MESA=1", "-DUTIL_ARCH_LITTLE_ENDIAN=1",
             "-DUTIL_ARCH_BIG_ENDIAN=0", "-DHAVE_PTHREAD=1", "-DHAVE_TIMESPEC_GET=1",
             "-DHAVE_STRUCT_TIMESPEC=1", "-I", source / "schema/include",
             "-I", source / AIR / "src", "-I", source / AIR / "include"]
    for root, dirs in [(src, "include src src/compiler src/compiler/nir src/freedreno src/freedreno/common src/freedreno/ir3"),
                       (mesa, "src src/compiler src/compiler/nir src/freedreno/ir3 src/freedreno/isa")]:
        for d in dirs.split():
            flags.extend(["-isystem", root / d])
    archives = [mesa / f for f in plugin["MESA_COMPILER_ARCHIVES"]]
    objects = []
    units = sorted((source / AIR / "src").glob("*.cpp")) + [source / AIR / "tools/nm_air_precompile.cpp"]
    for unit in units:
        if unit == source / rel:
            continue
        obj = temp / (unit.stem + ".o")
        subprocess.run([*flags, "-c", unit, "-o", obj], check=True)
        objects.append(obj)
    for worker, pipeline in [("base", before), ("candidate", source / rel)]:
        subprocess.run([*flags, pipeline, *objects, *archives, "-lpthread", "-lz", "-o", temp / worker],
                       check=True)


def verify(temp):
    libraries = []
    for name, text in shaders():
        msl, lib = temp / (name + ".metal"), temp / (name + ".metallib")
        msl.write_text(text)
        subprocess.run(["xcrun", "-sdk", "macosx", "metal", "-O3", "-std=metal3.1", msl, "-o", lib],
                       check=True)
        libraries.append(lib)

    def hashes(path):
        return {p.relative_to(path): hashlib.sha256(p.read_bytes()).digest()
                for p in path.rglob("*") if p.is_file()}

    for chip, set_one in [("0x44050a31", False), ("0x44050a31", True), ("a740", False), ("a750", False)]:
        total = size = hits = 0
        for lib in libraries:
            expected = {}
            for index, worker in enumerate(("base", "candidate")):
                cache = temp / f"{chip}-{set_one}-{lib.stem}-{index}"
                for turn, exe in enumerate((worker, "candidate" if not index else "base")):
                    args = [temp / exe, lib, "--chip", chip, "--cache-dir", cache]
                    if set_one:
                        args.append("--fs-desc-set-1")
                    result = json.loads(subprocess.check_output(args))
                    count = result.get("pass", 0)
                    check(count and count == result["entries"] == result["pass_fc0"] and
                          result["cache_hits"] == count * turn and result["cache_stores"] == count * (1-turn),
                          (exe, lib.name, result))
                    digest = hashes(cache)
                    if not expected:
                        expected = digest
                        total += count
                        size += result["ir3_bytes"]
                    check(len(digest) == count and digest == expected, (exe, chip, lib.name, "cache drift"))
                    hits += result["cache_hits"]
        check(total == 63 and hits == 2 * total, (chip, total, hits))
        print(f"{chip} set1={int(set_one)} identical={total} ir3_bytes={size} warm={hits}")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--tree", type=Path, required=True)
    cli.add_argument("--source", type=Path, required=True)
    cli.add_argument("--mesa-host", type=Path, help="reuse an existing host build for the same Mesa pin")
    cli.add_argument("--air-occupancy", action="store_true", help="compare against the hoist-only build")
    args = cli.parse_args()
    with tempfile.TemporaryDirectory(prefix="baldur-air-") as folder:
        temp = Path(folder)
        mesa = args.mesa_host.resolve() if args.mesa_host else temp / "mesa"
        build(args.tree.resolve(), args.source.resolve(), mesa, temp, args.air_occupancy)
        verify(temp)


if __name__ == "__main__":
    main()
