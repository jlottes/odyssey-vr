"""Both eyes of a comparison save laid over each other by the depth, picture by picture.

Usage: python twin_align.py <vr_capture folder> <output folder> [set] [width height]

The eyes are level and look the same way, so a point seen at column x in the game's eye (_a) is at
column x - k * (its depth value) in the added eye (_b); k is fitted from the two depth pictures.
For every picture of the scene's size, and of half that size, in the newest save of the set, the added eye's is moved onto the
game's and the two are compared where both eyes see the same surface (the depths agree). What
does not depend on the eye (colour, normals, shadow masks, ambient shadowing) should then differ
by next to nothing; what does (highlights, reflections) by a little. Prints the mean difference
per picture, largest first in a second list, and writes for each a PNG: game's eye | added eye
moved across | difference (red: added eye brighter, blue: darker, black: not seen by both).
"""
import glob
import os
import re
import sys

import numpy as np
from PIL import Image

cap, out = sys.argv[1], sys.argv[2]
cmp_set = int(sys.argv[3]) if len(sys.argv) > 3 else 1
W, H = (int(sys.argv[4]), int(sys.argv[5])) if len(sys.argv) > 5 else (1904, 1762)
os.makedirs(out, exist_ok=True)
pattern = os.path.join(cap, "twincmp%d_*_%dx%d_fmt*_a.bin" % (cmp_set, W, H))
files = [f for f in glob.glob(pattern) if "_ms" not in os.path.basename(f)]
newest = max(os.path.getmtime(f) for f in files)
files = sorted(f for f in files if os.path.getmtime(f) > newest - 30)


def raw(n, bpp):
    d = np.fromfile(n, dtype=np.uint8)
    return d.reshape(H, d.size // H)[:, :W * bpp]


def values(n, fmt):
    """The picture as floats, H x W x channels, on a scale where 255 is 'white'."""
    if fmt in (26, 28, 29):
        return raw(n, 4).reshape(H, W, 4)[:, :, :3].astype(np.float32)
    if fmt in (23, 24):
        v = raw(n, 4).copy().view(np.uint32).reshape(H, W)
        return np.stack([(v & 1023), ((v >> 10) & 1023), ((v >> 20) & 1023)], axis=2).astype(np.float32) / 4.0
    if fmt == 10:
        v = raw(n, 8).copy().view(np.float16).reshape(H, W, 4)[:, :, :3].astype(np.float32)
        v = np.clip(np.nan_to_num(v, posinf=100.0), 0, None)
        return 255 * (v / (1 + v)) ** (1 / 2.2)
    if fmt == 61:
        return raw(n, 1).reshape(H, W, 1).astype(np.float32)
    return None


def depth_of(n):
    return raw(n, 8).reshape(H, W, 8)[:, :, :4].copy().view(np.float32).reshape(H, W)


depths = [f for f in files if "_fmt19_" in f]
if not depths:
    sys.exit("no depth picture (format 19) in the save")
Za, Zb = depth_of(depths[0]), depth_of(depths[0][:-6] + "_b.bin")
ys, xs = np.mgrid[0:H, 0:W]
best = None
for k in range(400, 900, 4):
    xb = np.clip(np.round(xs[::4, ::4] - k * Za[::4, ::4]).astype(int), 0, W - 1)
    err = np.abs(Zb[ys[::4, ::4], xb] - Za[::4, ::4]).mean()
    if best is None or err < best[0]:
        best = (err, k)
k = best[1]
xb = np.clip(np.round(xs - k * Za).astype(int), 0, W - 1)
seen = (np.abs(Zb[ys, xb] - Za) < 0.02 * np.maximum(Za, 1e-6)) & (Za > 0)
print("depth %s: %d px per unit of depth value; %.1f%% of the picture is seen by both eyes" % (os.path.basename(depths[0]), k, 100.0 * seen.mean()))
def lay_over(w, h, step):
    """Pictures of the scene's size divided by `step`: (file, name, format) and the laying-over for them."""
    found = [f for f in glob.glob(os.path.join(cap, "twincmp%d_*_%dx%d_fmt*_a.bin" % (cmp_set, w, h))) if "_ms" not in os.path.basename(f)]
    found = sorted(f for f in found if os.path.getmtime(f) > newest - 30)
    za, zb = Za[::step, ::step][:h, :w], Zb[::step, ::step][:h, :w]
    yy, xx = np.mgrid[0:h, 0:w]
    xo = np.clip(np.round(xx - (k / step) * za).astype(int), 0, w - 1)
    both = (np.abs(zb[yy, xo] - za) < 0.02 * np.maximum(za, 1e-6)) & (za > 0)
    return found, yy, xo, both


def read(n, fmt, w, h):
    def rawn(bpp):
        d = np.fromfile(n, dtype=np.uint8)
        return d.reshape(h, d.size // h)[:, :w * bpp]
    if fmt in (26, 28, 29):
        return rawn(4).reshape(h, w, 4)[:, :, :3].astype(np.float32)
    if fmt in (23, 24):
        v = rawn(4).copy().view(np.uint32).reshape(h, w)
        return np.stack([(v & 1023), ((v >> 10) & 1023), ((v >> 20) & 1023)], axis=2).astype(np.float32) / 4.0
    if fmt == 10:
        v = rawn(8).copy().view(np.float16).reshape(h, w, 4)[:, :, :3].astype(np.float32)
        v = np.clip(np.nan_to_num(v, posinf=100.0), 0, None)
        return 255 * (v / (1 + v)) ** (1 / 2.2)
    if fmt == 61:
        return rawn(1).reshape(h, w, 1).astype(np.float32)
    if fmt == 49:  # two 8-bit numbers
        v = rawn(2).reshape(h, w, 2).astype(np.float32)
        return np.concatenate([v, v[:, :, :1]], axis=2)
    if fmt == 54:  # one half float: shown over its own range
        v = np.nan_to_num(rawn(2).copy().view(np.float16).reshape(h, w, 1).astype(np.float32))
        return v
    return None


for step in (1, 2):
    w, h = W // step, H // step
    found, yy, xo, both = lay_over(w, h, step)
    print("pictures of %d x %d, in file order:" % (w, h))
    for fa in found:
        m = re.search(r"twincmp\d+_(\d+)(_final|_scene)?_\d+x\d+_fmt(\d+)_a", fa)
        name, fmt = m.group(1) + (m.group(2) or ""), int(m.group(3))
        a = read(fa, fmt, w, h)
        if a is None:
            continue
        b = read(fa[:-6] + "_b.bin", fmt, w, h)[yy, xo]
        if fmt == 54:  # scale to its own range
            hi = max(float(np.percentile(np.abs(a), 99)), 1e-6)
            a, b = 255 * a / hi, 255 * b / hi
        diff = (b - a).mean(axis=2)
        size = float(np.abs(a[both]).mean())
        print("  %-12s fmt%-3d mean |difference| %6.2f (of 255; picture's mean %6.1f); pixels off by more than 8: %5.1f%%; mean difference %+.2f" %
              (name, fmt, float(np.abs(diff[both]).mean()), size, 100 * float((np.abs(diff[both]) > 8).mean()), float(diff[both].mean())))
        img = np.zeros((h, w, 3), np.uint8)
        img[..., 0] = np.clip(128 + diff * 4, 0, 255)
        img[..., 1] = 128
        img[..., 2] = np.clip(128 - diff * 4, 0, 255)
        img[~both] = 0
        a8 = np.clip(a if a.shape[2] == 3 else np.repeat(a, 3, axis=2), 0, 255).astype(np.uint8)
        b8 = np.clip(b if b.shape[2] == 3 else np.repeat(b, 3, axis=2), 0, 255).astype(np.uint8)
        sheet = Image.fromarray(np.concatenate([a8, b8, img], axis=1))
        shrink = 3 // step if step == 1 else 1
        if step == 1:
            sheet = sheet.resize((sheet.width // 3, sheet.height // 3), Image.LANCZOS)
        else:
            sheet = sheet.resize((sheet.width * 2 // 3, sheet.height * 2 // 3), Image.LANCZOS)
        sheet.save(os.path.join(out, "%s_%dx%d_fmt%d.png" % (name, w, h, fmt)))
        np.save(os.path.join(out, "%s_%dx%d_fmt%d_diff.npy" % (name, w, h, fmt)), diff.astype(np.float16))
