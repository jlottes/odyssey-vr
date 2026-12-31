"""dark_frames.py <vr_capture folder>: counts, in the picture series of
tools/unattended/ground_flicker.rig (h<n>m<setting>_<turn>_<shot>.bmp, the simulated head turned
3 degrees to and fro between turns), the frames in which part of the picture's middle band is
much darker than in every nearby frame with the head the same way: something missing for one
frame (26 Dec 2026: the sand outside a hall, with the depth pyramid's gap filling switched off).

Over 1500 points: a dark frame (the sand was about 2000). 400 to 1500: doubtful, mostly the first
frame after a turn. The very first frame of a series can count high for nothing. If the person
moves or is attacked during the series every frame counts: look at the pictures."""
import glob
import os
import re
import sys

import numpy as np
from PIL import Image

d = sys.argv[1]
phases = sorted({re.match(r"(h\d+m\d+)_", os.path.basename(f)).group(1) for f in glob.glob(os.path.join(d, "h*m*_*.bmp"))})
for ph in phases:
    fr = {}
    for f in glob.glob(os.path.join(d, ph + "_*.bmp")):
        m = re.search(r"_(\d+)_(\d)\.bmp", f)
        fr[(int(m.group(1)), int(m.group(2)))] = np.asarray(Image.open(f).convert("L"))[560:800, 200:1110].astype(np.int16)
    keys = sorted(fr)
    res = []
    for (j, s) in keys:
        refs = [fr[(jj, ss)] for jj in (j - 4, j - 2, j + 2, j + 4) for ss in (1, 2, 3) if (jj, ss) in fr]
        refs += [fr[(j, ss)] for ss in (1, 2, 3) if ss != s and (j, ss) in fr]
        res.append(min(int(((r - fr[(j, s)]) > 70).sum()) for r in refs))
    dark = [v for v in res if v > 1500]
    mid = [v for v in res if 400 < v <= 1500]
    print("%s: dark frames %d of %d (%s); doubtful %d; the rest at most %d"
          % (ph, len(dark), len(keys), " ".join(map(str, dark[:12])), len(mid), max([v for v in res if v <= 400] + [0])))
