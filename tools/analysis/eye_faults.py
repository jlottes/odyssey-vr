"""Looks at one saved comparison of the two eyes (vr_capture\\twincmp<n>_*.bin, made by "Save both
eyes' pictures" or the rig's `both`) for two faults that can be counted without looking:

1. Holes: pixels where an eye's depth holds a thing but its colour pictures were never drawn into
   (they still hold the value the game clears them to). Lit, they come out black. The game draws
   many things twice, depth first and colour afterwards only where the depth is EQUAL, so a hole
   means the two passes of that eye did not draw the same things. (reported 10 Dec: single studs on
   a pillar black in the right eye; 28-29 Nov: whole objects, from a copied depth.)
   For the other eye's holes it also says at how many the GAME's eye has something nearer at the
   same pixel. All of them, where over the whole picture it is a quarter: the other eye's
   culling is looking at the game's eye's depth (11 Dec: the picture of last frame's depth that
   the game lays into its depth pyramid; see SceneTwin.cpp, "culling of the eye's own").
2. Sky without clouds: far pixels of an eye in blocks of 32 pixels where the clouds' picture is
   empty. The clouds are worked out once for both eyes, and only in the blocks where something
   far enough can be seen; until 10 Dec that was judged by the game's eye alone, and the other
   eye's sky came out black where it saw past a near thing (reported 10 Dec: a grid in the right
   eye's sky beside a figure). The undrawn rows at the top count too: ignore a steady number
   there and look at how the count changes.

    python eye_faults.py <vr_capture folder> <n> [more n ...]

The twins' numbers differ from run to run, so the pictures are found by their kind: the depth is
the format-19 picture of the largest size, the first colour picture the format-29 one of that
size, the clouds' picture the format-23 one of that size.
"""
import glob
import os
import re
import sys

import numpy as np


def find(cap, n, fmt, eye, size=None):
    out = []
    for f in glob.glob(os.path.join(cap, "twincmp%s_*_fmt%d_%s.bin" % (n, fmt, eye))):
        m = re.search(r"_(\d+)_(\d+)x(\d+)_fmt\d+_", os.path.basename(f))
        if m and (size is None or (int(m.group(2)), int(m.group(3))) == size):
            out.append((int(m.group(2)) * int(m.group(3)), int(m.group(1)), int(m.group(2)), int(m.group(3)), f))
    return sorted(out, reverse=True)


def one(cap, n):
    depths = [d for d in find(cap, n, 19, "a") if find(cap, n, 29, "a", (d[2], d[3]))]
    if not depths:
        print("set %s: no depth picture with a colour picture of its size" % n)
        return
    _, number, w, h, _ = depths[0]
    size = (w, h)
    print("set %s: the scene is %d x %d (depth: twin %d)" % (n, w, h, number))
    kept = {}
    for eye, name in (("a", "the game's eye"), ("b", "the other eye")):
        raw = np.fromfile(find(cap, n, 19, eye, size)[0][4], dtype=np.uint8)[-w * h * 8:].reshape(h, w, 8)
        depth = raw[:, :, :4].copy().view(np.float32)[:, :, 0]
        colour = np.fromfile(find(cap, n, 29, eye, size)[0][4], dtype=np.uint8)[-w * h * 4:].reshape(h, w, 4)
        # The value the game clears the first colour picture to is what the sky's pixels hold.
        far = depth == 0
        if far.any():
            values, counts = np.unique(colour[far].view(np.uint32), return_counts=True)
            clear = values[counts.argmax()]
        else:
            clear = np.uint32(0x03FFFFFF)
        cleared = colour.view(np.uint32)[:, :, 0] == clear
        hole = cleared & ~far
        ys, xs = np.nonzero(hole)
        text = "  %s: %d pixels with a depth but nothing drawn into the colour pictures" % (name, hole.sum())
        if len(ys):
            cells = {}
            for y, x in zip(ys // 40, xs // 40):
                cells[(y, x)] = cells.get((y, x), 0) + 1
            top = sorted(cells.items(), key=lambda kv: -kv[1])[:6]
            text += " (largest groups, x y pixels: " + ", ".join("%d %d %d" % (k[1] * 40, k[0] * 40, v) for k, v in top) + ")"
        print(text)
        kept[eye] = (depth, hole)
        if eye == "b" and "a" in kept:
            own = hole & ~kept["a"][1]
            nearer = kept["a"][0] > depth * 1.05
            if own.any():
                print("  the other eye: at %d of its %d holes that the game's eye does not have too, the game's eye has something nearer at the same pixel (%.0f%%; over the whole picture: %.0f%%)"
                      % ((own & nearer).sum(), own.sum(), 100.0 * (own & nearer).sum() / own.sum(), 100.0 * nearer.mean()))
        # The clouds' picture (format 23, the scene's size; the game's eye's is the one both eyes
        # read while the clouds are worked out once): empty blocks where this eye sees the sky.
        clouds = find(cap, n, 23, "a", size)
        if not clouds:
            print("  %s: the clouds' picture was not saved with this set (it has no twin yet): the sky is not judged" % name)
            continue
        cloud = np.fromfile(clouds[0][4], dtype=np.uint32)[-w * h:].reshape(h, w)
        # (For the other eye the columns at its left that are not drawn at the speed-ups' level 4
        # hold nothing but "far": left out.)
        left = 0
        while left < w and far[:, left].all():
            left += 1
        left = 0 if left == w else left
        pixels = blocks = 0
        for ty in range(0, h, 32):
            for tx in range(left - left % 32 + (32 if left % 32 else 0), w, 32):
                f = far[ty:ty + 32, tx:tx + 32].sum()
                if f and not cloud[ty:ty + 32, tx:tx + 32].any():
                    pixels += f
                    blocks += 1
        print("  %s: %d far pixels in %d blocks of 32 pixels for which the clouds' picture is empty (looked at from column %d)" % (name, pixels, blocks, left))


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    for n in sys.argv[2:]:
        one(sys.argv[1], n)
