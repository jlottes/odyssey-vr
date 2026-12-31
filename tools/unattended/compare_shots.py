"""Compares pictures saved by the rig's "shot" command (vr_capture\\<name>.bmp) without anyone
looking at them: for each pair, how far apart the two are, in whole and by region, next to the
same figures for two pictures taken with nothing changed.
usage: compare_shots.py <reference> <other> [<other> ...]      (names without .bmp)
The scene is never quite still (flames, the character breathing), so the figures to trust are
the ones that are robust to small moving things: the share of 16x16 blocks whose average colour
differs by more than 4 of 255, and the average difference of the top third (sky and clouds)."""
import sys, os
import numpy as np
from PIL import Image

DIR = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture"

# REGION=x0,x1,y0,y1 (parts of the picture, 0..1) in the environment: compare only that part
# (for speed-up level 4: the part the eye is shown, e.g. 0.16,0.97,0.13,0.97 for the right eye).
REGION = [float(x) for x in os.environ["REGION"].split(",")] if os.environ.get("REGION") else None

def load(name):
    a = np.asarray(Image.open(os.path.join(DIR, name + ".bmp")).convert("RGB"), dtype=np.float32)
    if REGION:
        h, w = a.shape[:2]
        a = a[int(REGION[2] * h):int(REGION[3] * h), int(REGION[0] * w):int(REGION[1] * w)]
    return a

def blocks(a, n=16):
    h, w = (a.shape[0] // n) * n, (a.shape[1] // n) * n
    return a[:h, :w].reshape(h // n, n, w // n, n, 3).mean(axis=(1, 3))

def figures(a, b):
    d = np.abs(a - b)
    bd = np.abs(blocks(a) - blocks(b)).max(axis=2)
    third = a.shape[0] // 3
    return {
        "mean": d.mean(),
        "p99": np.percentile(d.max(axis=2), 99),
        "blocks>4": 100.0 * (bd > 4).mean(),
        "blocks>12": 100.0 * (bd > 12).mean(),
        "top third": np.abs(blocks(a[:third]) - blocks(b[:third])).mean(),
        "brightness": b.mean() - a.mean(),
    }

ref = load(sys.argv[1])
print(f"reference {sys.argv[1]}: {ref.shape[1]}x{ref.shape[0]}, mean brightness {ref.mean():.1f}")
print(f"{'picture':12s} {'mean diff':>9s} {'99th pct':>9s} {'blocks>4 %':>10s} {'blocks>12 %':>11s} {'top third':>9s} {'brightness':>10s}")
for name in sys.argv[2:]:
    try:
        f = figures(ref, load(name))
    except Exception as e:
        print(f"{name:12s} could not be compared: {e}")
        continue
    print(f"{name:12s} {f['mean']:9.2f} {f['p99']:9.1f} {f['blocks>4']:10.2f} {f['blocks>12']:11.2f} {f['top third']:9.2f} {f['brightness']:+10.2f}")
