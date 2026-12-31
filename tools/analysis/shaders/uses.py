"""Reads vr_capture\\twin_uses_<n>.txt / .bin (what the repeated steps of the second pass run and
are given; see scenetwin::request_uses) together with the shader summary made by shaders.py.

    python uses.py <n>            which shaders the repeated steps use and which parts of PassParams they read
    python uses.py <n> pass       the different PassParams contents, decoded, with consistency checks
"""
import collections
import os
import struct
import sys

import numpy as np

import shaders

CAPTURE = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture"
STAGES = ("vs", "ps", "gs", "hs", "ds", "cs")


def load(n):
    contents = {}
    data = open(os.path.join(CAPTURE, f"twin_uses_{n}.bin"), "rb").read()
    pos = 0
    while pos + 12 <= len(data):
        h, size = struct.unpack_from("<QI", data, pos)
        contents[h] = data[pos + 12:pos + 12 + size]
        pos += 12 + size
    steps, cameras, notes = [], [], []
    for line in open(os.path.join(CAPTURE, f"twin_uses_{n}.txt"), encoding="latin-1"):
        t = line.split()
        if not t:
            continue
        if t[0] == "#":
            notes.append(line.strip())
        elif t[0] == "camera":
            cameras.append({"frame": int(t[2]), "eye": t[4], "near": float(t[6]), "world": np.array([float(v) for v in t[8:24]]).reshape(4, 4)})
        elif t[0] == "step":
            s = {"seq": int(t[1]), "kind": t[2], "ctx": t[4], "shaders": {}, "cbs": [], "out": line.split(" out ", 1)[1].strip()}
            for st in STAGES:
                if st in t[5:t.index("out")]:
                    s["shaders"][st] = int(t[t.index(st, 5) + 1], 16)
            steps.append(s)
        elif t[0] == "cb":
            steps[-1]["cbs"].append({"stage": t[1], "slot": int(t[2]), "buf": t[4], "size": int(t[6]), "content": int(t[8], 16), "src": int(t[10])})
    return steps, contents, cameras, notes


def pass_layout(sh):
    return sorted(max((v["buffers"]["PassParams_cbuffer"] for v in sh.values() if "PassParams_cbuffer" in v["buffers"]), key=len), key=lambda x: x[1])


def field(data, layout, name):
    for mname, off, typ, arr in layout:
        if mname == name:
            n = {"float4x4": 16, "float4": 4, "float3": 3, "float2": 2, "float": 1}.get(typ, 4)
            v = np.frombuffer(data, np.float32, n, off).astype(np.float64)
            return v.reshape(4, 4) if n == 16 else v
    raise KeyError(name)


if __name__ == "__main__":
    n = int(sys.argv[1])
    steps, contents, cameras, notes = load(n)
    sh = shaders.load()
    layout = pass_layout(sh)
    print("\n".join(notes))
    print(f"{len(steps)} steps, {len(contents)} different contents, {len(cameras)} cameras")
    if len(sys.argv) > 2 and sys.argv[2] == "pass":
        seen = collections.OrderedDict()
        for s in steps:
            for c in s["cbs"]:
                if c["slot"] == 2 and c["content"] in contents:
                    seen.setdefault(c["content"], []).append(s["seq"])
        np.set_printoptions(precision=5, suppress=True, linewidth=160)
        for h, seqs in seen.items():
            d = contents[h]
            print(f"\n=== PassParams contents {h:016x} ({len(d)} bytes), used by steps {seqs[:8]}{'...' if len(seqs) > 8 else ''}")
            for name in ("eyePosition", "eyeDirection", "viewTranslation", "vPosToUV", "ClipZToViewZ", "zFrontBackValue", "projectorPosition"):
                print(f"  {name:22s} {field(d, layout, name)}")
            for name in ("viewToWorld", "worldToView", "projMatrix", "viewProj", "viewNoTranslationProj", "ClipXYZToViewPos", "ClipXYZToWorldPos"):
                print(f"  {name}:\n{field(d, layout, name)}")
            v2w, w2v, proj, vp, vntp = (field(d, layout, k) for k in ("viewToWorld", "worldToView", "projMatrix", "viewProj", "viewNoTranslationProj"))
            print("  checks: |viewToWorld * worldToView - I| =", np.abs(v2w @ w2v - np.eye(4)).max(), " (other order:", np.abs(w2v @ v2w - np.eye(4)).max(), ")")
            for label, m in (("worldToView * proj", w2v @ proj), ("proj * worldToView", proj @ w2v)):
                print(f"  |{label} - viewProj| = {np.abs(m - vp).max():.5g}")
    else:
        used = collections.Counter()
        kinds = collections.Counter()
        unknown = 0
        for s in steps:
            for st, h in s["shaders"].items():
                v = sh.get(h)
                if v is None:
                    unknown += 1
                    continue
                kinds[st] += 1
                slot = v["slots"].get("PassParams_cbuffer")
                if slot is None:
                    continue
                for reg in v["reads"].get(slot, []):
                    m = shaders.member_at(v["buffers"]["PassParams_cbuffer"], reg * 16)
                    if m:
                        used[(m[0], st)] += 1
        print("shader stages seen:", dict(kinds), " not in the listing:", unknown)
        print("members of PassParams read by the repeated steps (times, by stage):")
        for mname, off, typ, arr in layout:
            by = ", ".join(f"{st} x{used[(mname, st)]}" for st in STAGES if used[(mname, st)])
            if by:
                print(f"  {off:5d} {typ:9s} {mname:34s} {by}")
        outs = collections.Counter(s["out"].split(" (")[0] + " [" + s["kind"] + "]" for s in steps)
        print("outputs of the steps:")
        for o, c in outs.most_common(40):
            print(f"  x{c:4d} {o}")
