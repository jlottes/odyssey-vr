"""dark_runs.py <prefix> <count>: for the window pictures <prefix>-01.png ... of
tools/unattended/tilt_sweep.ps1, the longest level run of near-black pixels in each that has
bright picture right above it and picture below it (so not the window's black border): where a
thing that should be lit is black, and at which steps of the sweep.

26 Dec 2026: a far wall seen through a gap went black from step 16 to 25 of 44 with the mod, and
at no step without it."""
import sys
import numpy as np
from PIL import Image

prefix, count = sys.argv[1], int(sys.argv[2])
for i in range(1, count + 1):
    a = np.asarray(Image.open("%s-%02d.png" % (prefix, i)).convert("RGB")).astype(int)
    mx = a.max(axis=2)
    dark = mx < 26
    bright_above = np.zeros_like(dark)
    bright_above[4:] = mx[:-4] > 110
    below = np.zeros_like(dark)
    below[:-6] = mx[6:] > 60
    cand = dark & bright_above & below
    best = (0, 0, 0)
    for y in np.nonzero(cand.any(axis=1))[0]:
        d = np.diff(np.concatenate(([0], cand[y].view(np.int8), [0])))
        s = np.nonzero(d == 1)[0]
        e = np.nonzero(d == -1)[0]
        if len(s):
            k = int(np.argmax(e - s))
            if e[k] - s[k] > best[0]:
                best = (int(e[k] - s[k]), int(s[k]), int(y))
    print("%02d: run %3d at x %4d y %4d" % (i, best[0], best[1], best[2]), end="   " if i % 4 else "\n")
print()
