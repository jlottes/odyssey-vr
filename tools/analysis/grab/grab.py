"""Reader for the pictures saved by the mod's diagnostic "Save the game's working pictures of 4 frames"
(extern/vrframework/src/hooks/SceneGrab.cpp): vr_capture\\grab<set>_info.txt and
grab<set>_<frame>_stamp<S>_<L|R>_<name>_<W>x<H>_fmt<F>.bin (raw rows, no padding).

    python grab.py            lists the sets found
    python grab.py 1          summarises set 1
    python grab.py selftest   checks the motion packing against a copy of the game's shader code
"""
import glob
import os
import re
import sys

import numpy as np

CAPTURE = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture"


# ---- the game's motion picture (third picture of the solid-world set, 8-bit RGBA) -------------
# From the listing of material shader f11508ff15d3b732: d = (this pixel's place on screen, depth
# value) - (where the same point was in the previous frame), in screen fractions (x right, y down).
# Each of dx, dy is stored as sign(d) * (5|d|)^(1/4), clamped to [-1, 1], in 12 bits:
#   R = dx code >> 4,  G = (dx code & 15) << 4 | dy code >> 8,  B = dy code & 255
# and the depth change the same way (not clamped), as A = code * 0.5 + 0.5.
def encode_motion(dx, dy, dz):
    def curve(d):
        return np.sign(d) * (5.0 * np.abs(d)) ** 0.25
    cx = np.rint(np.clip(curve(dx), -1, 1) * 2047.0 + 2047.0).astype(np.int64)
    cy = np.rint(np.clip(curve(dy), -1, 1) * 2047.0 + 2047.0).astype(np.int64)
    r = cx >> 4
    g = ((cx & 15) << 4) | (cy >> 8)
    b = cy & 255
    a = np.rint(np.clip(curve(dz) * 0.5 + 0.5, 0, 1) * 255.0).astype(np.int64)
    return np.stack([r, g, b, a], axis=-1).astype(np.uint8)


def decode_motion(rgba):
    """rgba: (..., 4) uint8. Returns dx, dy (screen fractions; previous place = this place - d) and
    dz (change in depth value; coarse: 8 bits)."""
    r = rgba[..., 0].astype(np.int64)
    g = rgba[..., 1].astype(np.int64)
    b = rgba[..., 2].astype(np.int64)
    cx = (r << 4) | (g >> 4)
    cy = ((g & 15) << 8) | b

    def uncurve(e):
        return np.sign(e) * e ** 4 / 5.0
    dx = uncurve((cx - 2047.0) / 2047.0)
    dy = uncurve((cy - 2047.0) / 2047.0)
    dz = uncurve(rgba[..., 3].astype(np.float64) / 255.0 * 2.0 - 1.0)
    return dx, dy, dz


# ---- reading the files ------------------------------------------------------------------------
def _r11g11b10(u):
    def small_float(bits, mant_bits):
        mant = bits & ((1 << mant_bits) - 1)
        exp = bits >> mant_bits
        scale = float(1 << mant_bits)
        normal = (1.0 + mant / scale) * np.exp2(exp.astype(np.float64) - 15.0)
        tiny = (mant / scale) * 2.0 ** -14
        out = np.where(exp == 0, tiny, normal)
        return np.where(exp == 31, np.inf, out).astype(np.float32)
    return np.stack([small_float(u & 0x7FF, 6), small_float((u >> 11) & 0x7FF, 6), small_float((u >> 22) & 0x3FF, 5)], axis=-1)


def read_picture(path, w, h, fmt):
    """Returns an array: 8-bit formats (h, w, 4) uint8; format 10 (h, w, 4) float16; format 26
    (h, w, 3) float32; format 24 (h, w, 4) float32; format 19 a dict with 'depth' (h, w) float32
    and 'stencil' (h, w) uint8."""
    if fmt in (27, 28, 29, 87, 90, 91):
        return np.fromfile(path, np.uint8).reshape(h, w, 4)
    if fmt in (9, 10):
        return np.fromfile(path, np.float16).reshape(h, w, 4)
    if fmt in (19, 20, 21):
        raw = np.fromfile(path, np.dtype([("depth", "<f4"), ("stencil", "u1"), ("pad", "u1", 3)])).reshape(h, w)
        return {"depth": raw["depth"], "stencil": raw["stencil"]}
    if fmt == 26:
        return _r11g11b10(np.fromfile(path, np.uint32).reshape(h, w))
    if fmt in (23, 24):
        u = np.fromfile(path, np.uint32).reshape(h, w)
        return np.stack([(u & 1023) / 1023.0, ((u >> 10) & 1023) / 1023.0, ((u >> 20) & 1023) / 1023.0, (u >> 30) / 3.0], axis=-1).astype(np.float32)
    if fmt in (39, 40, 41):
        return np.fromfile(path, np.float32).reshape(h, w)
    raise ValueError(f"format {fmt} is not handled")


def sets(folder=CAPTURE):
    return sorted(int(re.search(r"grab(\d+)_info", p).group(1)) for p in glob.glob(os.path.join(folder, "grab*_info.txt")))


def load_set(n, folder=CAPTURE, names=None):
    """Returns a list of frames: dict(stamp, eye, filling, lightcopies, world (4x4: rows right,
    forward, up, position) or None, near, frustum (left, right, top, bottom) or None, pictures)."""
    frames = []
    for line in open(os.path.join(folder, f"grab{n}_info.txt")):
        t = line.split()
        if t and t[0] == "frame":
            f = {"index": int(t[1]), "stamp": int(t[3]), "eye": t[5], "filling": t[7] == "1", "lightcopies": int(t[9]), "pictures": {}}
            f["near"] = float(t[13])
            world = np.array([float(v) for v in t[15:31]]).reshape(4, 4)
            f["world"] = world if t[11] == "1" else None
            fr = t.index("frustum")
            f["frustum"] = np.array([float(v) for v in t[fr + 2:fr + 6]]) if t[fr + 1] == "1" else None
            frames.append(f)
    pat = re.compile(rf"grab{n}_(\d+)_stamp(\d+)_([LR])_(\w+?)_(\d+)x(\d+)_fmt(\d+)\.bin$")
    for path in glob.glob(os.path.join(folder, f"grab{n}_*.bin")):
        m = pat.search(os.path.basename(path))
        if not m:
            continue
        i, name, w, h, fmt = int(m.group(1)), m.group(4), int(m.group(5)), int(m.group(6)), int(m.group(7))
        if names is not None and name not in names:
            continue
        frames[i]["pictures"][name] = read_picture(path, w, h, fmt)
    return frames


def selftest():
    rng = np.random.default_rng(1)
    d = np.concatenate([rng.uniform(-0.2, 0.2, 200000), rng.normal(0, 0.003, 200000), [0.0, 1e-5, -1e-5, 0.2, -0.2]])
    dx, dy = d, d[::-1]
    dz = rng.uniform(-0.05, 0.05, d.size)
    back = decode_motion(encode_motion(dx, dy, dz))
    width = 1904.0
    ex = np.abs(back[0] - dx) * width
    ey = np.abs(back[1] - dy) * width
    small = np.abs(dx) < 0.01
    print(f"round trip, in pixels of a {int(width)}-wide picture: worst error {max(ex.max(), ey.max()):.4f}, "
          f"worst error for motion under {0.01 * width:.0f} px: {ex[small].max():.5f}")
    zero = encode_motion(np.zeros(1), np.zeros(1), np.zeros(1))[0]
    print("code for 'no motion':", zero.tolist(), "-> decodes to", [float(v[0]) for v in decode_motion(zero[None])])
    # (12 bits on a fourth-root curve: about 0.04 px for small movements, 0.4 px at the 380 px limit.)
    assert max(ex.max(), ey.max()) < 0.5 and ex[small].max() < 0.05


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "selftest":
        selftest()
    elif len(sys.argv) > 1:
        for f in load_set(int(sys.argv[1])):
            print(f"frame {f['index']} stamp {f['stamp']} eye {f['eye']} filling {f['filling']} camera {'yes' if f['world'] is not None else 'no'}")
            for name, p in f["pictures"].items():
                a = p["depth"] if isinstance(p, dict) else p
                print(f"   {name:9s} {a.shape} {a.dtype} min {np.nanmin(a):.5g} max {np.nanmax(a[np.isfinite(a)]):.5g} mean {np.nanmean(a[np.isfinite(a)]):.5g}")
    else:
        print("sets found:", sets())
