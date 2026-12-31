"""The game's motion picture in both eyes of a comparison save (vr_capture\\twincmp<set>_*).

Usage: python twin_motion.py <vr_capture folder> <set> <twin number of the motion picture> <twin number of the depth> [width height]

The motion picture is the third of the solid world's set (format 28); the depth is the format-19
picture next to it. Prints, in pixels, how far the game says things moved since the previous
frame, for the game's eye (_a) and the added eye (_b), by depth value. With the head still both
should be near zero; a value in the added eye that grows with nearness is the distance between
the eyes left in (or put in twice).
"""
import os
import sys

import numpy as np

cap, cmp_set, motion_twin, depth_twin = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
W, H = (int(sys.argv[5]), int(sys.argv[6])) if len(sys.argv) > 6 else (1904, 1762)


def raw(name, bpp):
    d = np.fromfile(os.path.join(cap, name), dtype=np.uint8)
    return d.reshape(H, d.size // H)[:, :W * bpp]


def motion(eye):
    v = raw("twincmp%d_%04d_%dx%d_fmt28_%s.bin" % (cmp_set, motion_twin, W, H, eye), 4).reshape(H, W, 4).astype(np.int32)
    ex = (((v[:, :, 0] << 4) | (v[:, :, 1] >> 4)) - 2047.0) / 2047.0
    ey = ((((v[:, :, 1] & 15) << 8) | v[:, :, 2]) - 2047.0) / 2047.0
    return np.sign(ex) * ex ** 4 / 5.0 * W, np.sign(ey) * ey ** 4 / 5.0 * H


def depth(eye):
    return raw("twincmp%d_%04d_%dx%d_fmt19_%s.bin" % (cmp_set, depth_twin, W, H, eye), 8).reshape(H, W, 8)[:, :, :4].copy().view(np.float32).reshape(H, W)


(ax, ay), (bx, by), za, zb = motion("a"), motion("b"), depth("a"), depth("b")
print("whole picture: game's eye x median %+.2f px, y %+.2f | added eye x median %+.2f px, y %+.2f" %
      (np.median(ax[za > 0]), np.median(ay[za > 0]), np.median(bx[zb > 0]), np.median(by[zb > 0])))
for lo, hi in ((0.0, 0.002), (0.002, 0.005), (0.005, 0.01), (0.01, 0.02), (0.02, 0.1), (0.1, 1.0)):
    ma, mb = (za > lo) & (za <= hi), (zb > lo) & (zb <= hi)
    if ma.sum() > 1000 and mb.sum() > 1000:
        print("  depth value %.3f..%.3f: game's eye x %+.2f px | added eye x %+.2f px" % (lo, hi, np.median(ax[ma]), np.median(bx[mb])))
