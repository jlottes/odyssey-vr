"""Reads the pictures of flicker.rig (vr_capture/flick<level>_<n>.bmp: the other eye, a few frames
apart) and prints, for the far right strip of the sky (the part the game's own eye is not shown)
and for the middle of the sky, the brightness of each picture and how much the strip changes
from one picture to the next.
usage: flicker.py <level> [<level> ...]"""
import sys, os, glob
import numpy as np
from PIL import Image

DIR = os.path.join(r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey", "vr_capture")

for lv in sys.argv[1:]:
    files = sorted(glob.glob(os.path.join(DIR, "flick%s_*.bmp" % lv)))
    strip, diffs, mdiffs, prev = [], [], [], None
    for f in files:
        a = np.asarray(Image.open(f).convert("RGB"), dtype=np.float32)
        h, w = a.shape[:2]
        s = a[int(0.13 * h):int(0.45 * h), int(0.89 * w):int(0.99 * w)]
        m = a[int(0.13 * h):int(0.45 * h), int(0.40 * w):int(0.60 * w)]
        strip.append(s.mean())
        if prev is not None:
            diffs.append(np.abs(s - prev[0]).mean())
            mdiffs.append(np.abs(m - prev[1]).mean())
        prev = (s, m)
    print("level %s: %d pictures" % (lv, len(files)))
    print("  far right strip: brightness " + " ".join("%.1f" % x for x in strip))
    print("  far right strip: change from one picture to the next " + " ".join("%.2f" % x for x in diffs))
    print("  middle of the sky: change from one picture to the next " + " ".join("%.2f" % x for x in mdiffs))
