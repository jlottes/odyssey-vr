"""What the game's steps are given that depends on the SHAPE of the view (how far it reaches up and down).

    python view_shape.py <recording a> <recording b> [buffer name part]

Two recordings of the repeated steps (vr_capture\\twin_uses_<n>.*, the rig's `both`) of the same place with
the head still, a and b differing only in the view's shape. Lists each member of each constant buffer
that is steady within both recordings and different between them. (30 Dec 2026, VR_TrimRows: the fog.)
"""
import collections, os, sys
import numpy as np
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "shaders"))
import shaders, uses
from eye_buffers import member_size

a, b, part = int(sys.argv[1]), int(sys.argv[2]), (sys.argv[3] if len(sys.argv) > 3 else "")
sh = shaders.load()
np.set_printoptions(precision=6, suppress=True, linewidth=190)


def gather(n):
    steps, contents, _, _ = uses.load(n)
    out = collections.defaultdict(list)
    for s in steps:
        for c in s["cbs"]:
            h = s["shaders"].get(c["stage"])
            v = sh.get(h)
            if v is None or c["content"] not in contents:
                continue
            for name, slot in v["slots"].items():
                if slot == c["slot"]:
                    out[(name, h)].append(contents[c["content"]])
    return out


A, B = gather(a), gather(b)
done = set()
for key in sorted(set(A) & set(B)):
    name, h = key
    if part not in name or len(A[key]) > 60:
        continue
    v = sh[h]
    reads = set(v["reads"].get(v["slots"][name], []))
    for mname, off, typ, arr in v["buffers"][name]:
        size = min(member_size(typ, arr), 64 if typ == "float4x4" else 16 * 4)
        if (name, mname) in done or not any(r in reads for r in range(off // 16, (off + size + 15) // 16)):
            continue
        kind = np.int32 if typ.startswith(("int", "uint", "bool")) else np.float32
        x = [np.frombuffer(d, kind, size // 4, off).astype(float) for d in A[key] if off + size <= len(d)]
        y = [np.frombuffer(d, kind, size // 4, off).astype(float) for d in B[key] if off + size <= len(d)]
        if not x or not y:
            continue
        x, y = np.nan_to_num(np.array(x)), np.nan_to_num(np.array(y))
        gap = np.abs(np.median(x, 0) - np.median(y, 0))
        own = np.maximum(np.ptp(x, 0), np.ptp(y, 0))
        big = np.maximum(np.abs(x).max(0), np.abs(y).max(0)) + 1e-9
        if ((gap > 3 * own) & (gap / big > 1e-3)).any():
            done.add((name, mname))
            print(f"{name}.{mname}{arr} ({typ}) in {v['kind']} {h:016x}\n    a {np.median(x, 0)}\n    b {np.median(y, 0)}")
