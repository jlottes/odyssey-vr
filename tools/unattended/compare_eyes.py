"""Both eyes' pictures of (nearly) the same moment, compared where they should agree: the sky is
too far away for the eyes to differ, so its two pictures should match at every speed-up level.
Reads vr_capture/<name>_L.bmp and <name>_R.bmp (the rig's "shot" with "twin 0" and "twin 1").
For each name: the mean difference and the share of 16x16 blocks that differ by more than 6 of
255, in the top 45% of the picture (sky, mostly) and in the rest (where near things differ by
the eyes' distance anyway).
usage: compare_eyes.py <name> [<name> ...]"""
import sys, os
import numpy as np
from PIL import Image
DIR = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture"
def load(n):
    return np.asarray(Image.open(os.path.join(DIR, n + ".bmp")).convert("RGB"), dtype=np.float32)
def blocks(a, n=16):
    h, w = (a.shape[0] // n) * n, (a.shape[1] // n) * n
    return a[:h, :w].reshape(h // n, n, w // n, n, 3).mean(axis=(1, 3))
print(f"{'pictures':14s} {'sky: mean':>9s} {'sky: blocks>6 %':>15s} {'rest: mean':>10s} {'rest: blocks>6 %':>16s}")
for name in sys.argv[1:]:
    a, b = load(name + "_L"), load(name + "_R")
    cut = int(a.shape[0] * 0.45)
    out = []
    for sl in (slice(0, cut), slice(cut, None)):
        d = np.abs(blocks(a[sl]) - blocks(b[sl])).max(axis=2)
        out += [d.mean(), 100.0 * (d > 6).mean()]
    print(f"{name:14s} {out[0]:9.2f} {out[1]:15.1f} {out[2]:10.2f} {out[3]:16.1f}")
