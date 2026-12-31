"""Crops of every full-size picture of the newest comparison save at one place, both eyes side by side.

Usage: python twin_crops.py <vr_capture folder> <output folder> <x0> <x1> <y0> <y1> <shift> [set] [width height]

x0..x1, y0..y1: the place in the game's eye (_a); `shift`: how many columns further left the same
thing is in the added eye (_b) there (about 30 for the ground a few metres away). Writes one PNG
per picture (<twin>_fmt<f>.png: the game's eye left, the added eye right) and prints a sharpness
figure for each eye. A whole-picture figure hides a fault in a small thing (the character's shadow,
29 Nov): choose the place, and look at the crops.

The pictures are those written within 30 seconds of the newest one of the set, so earlier saves
with the same set number are left out.
"""
import glob
import os
import re
import sys

import numpy as np
from PIL import Image

cap, out = sys.argv[1], sys.argv[2]
x0, x1, y0, y1, shift = (int(v) for v in sys.argv[3:8])
cmp_set = int(sys.argv[8]) if len(sys.argv) > 8 else 1
W, H = (int(sys.argv[9]), int(sys.argv[10])) if len(sys.argv) > 10 else (1904, 1762)
os.makedirs(out, exist_ok=True)
pattern = os.path.join(cap, "twincmp%d_*_%dx%d_fmt*_a.bin" % (cmp_set, W, H))
newest = max(os.path.getmtime(f) for f in glob.glob(pattern))


def raw(n, bpp):
    d = np.fromfile(n, dtype=np.uint8)
    return d.reshape(H, d.size // H)[:, :W * bpp]


def grey(v):
    return np.stack([v, v, v], axis=2)


def show(n, fmt):
    if fmt in (26, 28, 29):  # 8 bits a channel
        return raw(n, 4).reshape(H, W, 4)[:, :, :3]
    if fmt in (23, 24):  # 10 bits a channel
        v = raw(n, 4).copy().view(np.uint32).reshape(H, W)
        return np.stack([(v & 1023) >> 2, ((v >> 10) & 1023) >> 2, ((v >> 20) & 1023) >> 2], axis=2).astype(np.uint8)
    if fmt == 10:  # half floats: lit pictures
        v = raw(n, 8).copy().view(np.float16).reshape(H, W, 4)[:, :, :3].astype(np.float32)
        v = np.clip(np.nan_to_num(v, posinf=100.0), 0, None)
        return (255 * (v / (1 + v)) ** (1 / 2.2)).astype(np.uint8)
    if fmt == 61:  # one number, 8 bits
        return grey(raw(n, 1))
    if fmt == 41:  # one float: stretched over the crop
        v = np.nan_to_num(raw(n, 4).copy().view(np.float32).reshape(H, W))
        lo, hi = np.percentile(v[y0:y1, x0:x1], [1, 99])
        return grey((255 * np.clip((v - lo) / max(hi - lo, 1e-9), 0, 1)).astype(np.uint8))
    return None


def sharpness(p):
    p = p.astype(np.float32).mean(axis=2)
    return np.abs(np.diff(p, axis=1)).mean() + np.abs(np.diff(p, axis=0)).mean()


for fa in sorted(glob.glob(pattern)):
    if os.path.getmtime(fa) < newest - 30:
        continue
    m = re.search(r"twincmp\d+_(\d+)(_final|_scene)?_\d+x\d+_fmt(\d+)_a", fa)
    name, fmt = m.group(1) + (m.group(2) or ""), int(m.group(3))
    a, b = show(fa, fmt), show(fa[:-6] + "_b.bin", fmt)
    if a is None:
        print("%s fmt%d: format not shown" % (name, fmt))
        continue
    ca, cb = a[y0:y1, x0:x1], b[y0:y1, x0 - shift:x1 - shift]
    Image.fromarray(np.concatenate([ca, np.zeros((y1 - y0, 6, 3), np.uint8), cb], axis=1)).save(os.path.join(out, "%s_fmt%d.png" % (name, fmt)))
    sa, sb = sharpness(ca), sharpness(cb)
    print("%s fmt%d: sharpness game's %.2f, added eye %.2f (ratio %.2f); mean %.1f / %.1f" % (name, fmt, sa, sb, sb / max(sa, 1e-6), ca.mean(), cb.mean()))
