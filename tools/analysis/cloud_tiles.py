"""Reads vr_capture\\clouds_<n>.txt/.bin (hooks/CloudRecord.hpp): what the game's clouds' compute steps were given.

    python cloud_tiles.py <vr_capture folder> <n> [more n ...]

For every step that sorts out which pieces ("tiles") of the clouds' tables are worked out afresh
(CloudsCullCacheTiles, a5132a8c8ac93e5a): the view volumes it tests against (their opening angles
and where they point), how many tiles it put on its list and how many the list has room for; the
same test done here again, and done with the view the picture is really drawn with.
"""
import collections
import os
import struct
import sys

import numpy as np

CULL = "a5132a8c8ac93e5a"


def read(cap, n):
    raw = open(os.path.join(cap, "clouds_%s.bin" % n), "rb").read()
    things, pos = {}, 0
    while pos + 8 <= len(raw):
        i, size = struct.unpack_from("<II", raw, pos)
        things[i] = raw[pos + 8:pos + 8 + size]
        pos += 8 + size
    steps = []
    for line in open(os.path.join(cap, "clouds_%s.txt" % n)):
        t = line.split()
        if t[0] == "step":
            steps.append({"n": int(t[1]), "frame": int(t[3]), "shader": t[7], "groups": tuple(map(int, t[9:12])), "things": []})
        else:
            e = {"what": t[0], "slot": int(t[1]), "at": t[3], "kept": None}
            if len(t) > 4:
                e["kept"], e["size"], e["format"] = int(t[5]), tuple(map(int, t[7:10])), int(t[11])
            steps[-1]["things"].append(e)
    return things, steps


def of(step, what, slot, things):
    for e in step["things"]:
        if e["what"] == what and e["slot"] == slot and e["kept"] in things:
            return things[e["kept"]]
    return None


def seen(planes, scale, bias, quant, dims):
    """The game's own test, for all tiles: outside if a plane has it wholly on its positive side."""
    z, y, x = np.meshgrid(np.arange(dims[2]), np.arange(dims[1]), np.arange(dims[0]), indexing="ij")
    g = np.stack([x * 4 + 2 + quant[0], y * 4 + 2 + quant[1], z * 4 + 2], -1).astype(np.float64) - 0.5
    centre, half = g * scale + bias, 2.5 * scale
    keep = np.zeros(x.shape, bool)
    for f in planes:
        out = np.zeros(x.shape, bool)
        for p in f:
            corner = centre + np.where(half * p[:3] > 0, -half, half)
            out |= corner @ p[:3] + p[3] > 0
        keep |= ~out
    return keep


def camera(block):
    f = np.frombuffer(block[:2048], np.float32).astype(np.float64)
    return {"eye": f[4:7], "world": f[20:36].reshape(4, 4), "proj": f[100:116].reshape(4, 4)}


def describe(f):
    n = f[:, :3] / np.maximum(np.linalg.norm(f[:, :3], axis=1, keepdims=True), 1e-12)
    pairs = []
    for i in range(6):
        for j in range(i + 1, 6):
            pairs.append("%d-%d %.0f" % (i, j, 180 - np.degrees(np.arccos(np.clip(n[i] @ n[j], -1, 1)))))
    return pairs


def main():
    cap = sys.argv[1]
    for n in sys.argv[2:]:
        things, steps = read(cap, n)
        print("== record %s: %d steps, %d things" % (n, len(steps), len(things)))
        for (frame, shader), k in collections.Counter((s["frame"], s["shader"]) for s in steps).items():
            print("  frame %d %s x%d" % (frame, shader, k))
        cams = []
        for s in steps:
            b = of(s, "cb", 2, things)
            if b and len(b) >= 2048:
                c = camera(b)
                if abs(c["proj"][0, 0]) > 1e-3 and not any(np.allclose(c["proj"], q["proj"]) and np.allclose(c["world"], q["world"]) for q in cams):
                    cams.append(c)
                    p = c["proj"]
                    print("  a camera block (step %d %s): eye %s, half angles %.1f x %.1f deg, forward %s" % (
                        s["n"], s["shader"][:6], np.round(c["eye"], 2), np.degrees(np.arctan(1 / p[0, 0])), np.degrees(np.arctan(1 / p[1, 1])), np.round(-c["world"][:3, 2], 3)))
        for s in steps:
            if s["shader"] != CULL:
                continue
            b = of(s, "cb", 7, things)
            if b is None or len(b) < 3120:
                print("  step %d: its values were not kept" % s["n"])
                continue
            f = np.frombuffer(b[:3072], np.float32).reshape(32, 6, 4).astype(np.float64)
            count = struct.unpack_from("<I", b, 3072)[0]
            scale, bias = np.array(struct.unpack_from("<3f", b, 3076)), np.array(struct.unpack_from("<3f", b, 3088))
            quant, offset, room = struct.unpack_from("<2i", b, 3104), *struct.unpack_from("<2I", b, 3112)
            dims = (s["groups"][0] * 8, s["groups"][1] * 8, s["groups"][2])
            listed = None
            for e in s["things"]:
                if e["what"] == "out" and e["kept"] in things:
                    d = things[e["kept"]]
                    if len(d) >= (offset + 9) * 4:
                        listed = struct.unpack_from("<I", d, (offset + 8) * 4)[0]
            keep = seen(f[:count], scale, bias, quant, dims)
            print("  step %d frame %d: %d view volumes; tiles %s, scale %s bias %s place %s; list at %d with room for %d, the game listed %s; the same test here: %d of %d" % (
                s["n"], s["frame"], count, dims, np.round(scale, 3), np.round(bias, 3), quant, offset, room, listed, keep.sum(), keep.size))
            for i in range(min(count, 8)):
                print("    volume %d planes %s" % (i, " | ".join(" ".join("%.4g" % v for v in p) for p in f[i])))
                print("      angles between planes: %s" % ", ".join(describe(f[i])))


if __name__ == "__main__":
    main()
