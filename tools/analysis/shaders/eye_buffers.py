"""Which constant buffers of the repeated steps carry values that change from frame to frame.

    python eye_buffers.py <n> [all]

Reads vr_capture\\twin_uses_<n>.txt / .bin (five frames of the repeated steps with the contents of
their constant buffers). Take the recording with the eyes ALTERNATING and the head still: then a
value that differs between the frames is one that depends on the eye (or on the time), and every
such value outside the camera block has to be in the table `k_known` of ShaderList.cpp, or the
added eye is given the game's eye's.

A "site" is one shader reading one buffer slot. Sites used about once a frame belong to steps that
work on the whole view; only those are listed (per-object buffers differ from object to object
anyway; `all` lists them too). For every member the shader really reads and whose value differs
between the recorded contents: its name, how much it differs, and whether `k_known` has it.
Members with "Time", "Frame", "Jitter", "Random", "Noise" or "Index" in the name are left out of the
short list as clocks and counters.
"""
import collections
import os
import re
import sys

import numpy as np

import shaders
import uses

SIZES = {"float4x4": 64, "float4x3": 48, "float3x4": 48, "float3x3": 44, "float4": 16, "int4": 16, "uint4": 16, "float3": 12, "int3": 12,
         "uint3": 12, "float2": 8, "int2": 8, "uint2": 8, "float": 4, "int": 4, "uint": 4, "bool": 4}
CLOCKS = re.compile(r"time|frame|jitter|random|noise|index|seed|dither", re.I)


def known_table():
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "extern", "vrframework", "src", "hooks", "ShaderList.cpp")
    out = set()
    for m in re.finditer(r'\{\s*"(\w+)",\s*"(\w+)",\s*shaderlist::', open(path, encoding="utf-8", errors="replace").read()):
        out.add((m.group(1), m.group(2)))
    return out


def member_size(typ, arr):
    n = SIZES.get(typ, 16)
    count = int(arr.strip("[]")) if arr else 1
    return n if count == 1 else ((n + 15) // 16 * 16) * count


if __name__ == "__main__":
    n = int(sys.argv[1])
    everything = len(sys.argv) > 2 and sys.argv[2] == "all"
    steps, contents, cameras, notes = uses.load(n)
    sh = shaders.load()
    known = known_table()
    frames = max(1, sum(1 for s in steps if s["shaders"].get("ps") == 0xc97c9034d330f64d))
    eyes = collections.Counter(c["eye"] for c in cameras)
    print(f"{len(steps)} steps, about {frames} frames; cameras recorded: {dict(eyes)}")
    if len(cameras) > 1:
        gaps = [float(np.linalg.norm(cameras[i + 1]["world"][3, :3] - cameras[i]["world"][3, :3])) for i in range(len(cameras) - 1)]
        print("the camera moved between frames by %.3f m on average (about 0.06: the eyes alternate; about 0: one eye is kept)" % (sum(gaps) / len(gaps)))
    sites = collections.defaultdict(list)  # (shader, stage, slot) -> contents
    missing = 0
    for s in steps:
        for c in s["cbs"]:
            h = s["shaders"].get(c["stage"])
            if h is None or c["content"] not in contents:
                continue
            if h not in sh:
                missing += 1
                continue
            sites[(h, c["stage"], c["slot"])].append(c["content"])
    print("buffer uses whose shader is not in the listing (run shaders.py build again if many):", missing)
    report = collections.defaultdict(lambda: collections.defaultdict(lambda: [0.0, 0.0, set(), 0]))
    for (h, stage, slot), cs in sites.items():
        v = sh[h]
        names = [k for k, sl in v["slots"].items() if sl == slot]
        if not names or names[0] in ("PassParams_cbuffer", "FrameParams_cbuffer"):
            continue
        name = names[0]
        distinct = list(dict.fromkeys(cs))
        if len(distinct) < 2:
            continue
        per_view = len(cs) <= 3 * frames
        if not per_view and not everything:
            continue
        reads = set(v["reads"].get(slot, []))
        dynamic = slot in v.get("dynamic", [])
        for mname, off, typ, arr in v["buffers"].get(name, []):
            size = member_size(typ, arr)
            regs = range(off // 16, (off + size + 15) // 16)
            if not dynamic and not any(r in reads for r in regs):
                continue
            vals = []
            for d in distinct:
                if off + size <= len(contents[d]):
                    vals.append(np.frombuffer(contents[d], np.float32, size // 4, off).astype(np.float64))
            if len(vals) < 2:
                continue
            vals = np.nan_to_num(np.array(vals), nan=0.0, posinf=0.0, neginf=0.0)
            vals = np.where(np.abs(vals) > 1e30, 0.0, vals)
            spread = float((vals.max(axis=0) - vals.min(axis=0)).max())
            if spread == 0.0:
                continue
            e = report[name][mname + arr]
            e[0] = max(e[0], spread)
            e[1] = max(e[1], float(np.abs(vals).max()))
            e[2].add(f"{stage} {h:016x}")
            e[3] += len(cs)
    print()
    print("buffers (outside the camera block) with members that differ between the recorded frames:")
    for name in sorted(report):
        rows = [(m, e) for m, e in report[name].items() if everything or not CLOCKS.search(m)]
        if not rows:
            continue
        print(f"\n{name}")
        for m, e in sorted(rows, key=lambda x: -x[1][0]):
            mark = "in k_known" if (name, m.split("[")[0]) in known else "NOT in k_known"
            shader_list = ", ".join(sorted(e[2])[:3]) + (" ..." if len(e[2]) > 3 else "")
            print(f"  {m:40s} differs by up to {e[0]:10.4f} (values up to {e[1]:12.3f})  {mark:15s} uses {e[3]:4d}  {shader_list}")
