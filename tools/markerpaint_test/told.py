"""Tests vr/MarkerPaint.cpp with what the game itself says a marker marks (scenetwin::note_marker).

    python told.py <folder for the program and the pictures>

The frame is vr_capture\\hunt1b (30 Dec 2026): the game's idle camera has moved in close behind the
player, whose arm is under the marker of a person 30 m away; the target is that of the marker's object
in the game's memory at that moment. Judged by the picture alone the marker lands on the arm; told, it
must stand above the person in both eyes, and a mark that belongs to no marker must change nothing.
"""
import os, subprocess, sys
import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, r"..\memory_hunt"))
import hunt

OUT = os.path.abspath(sys.argv[1])
CAP = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture\hunt1b"
TARGET = np.array([-1356.857, -1507.888, 208.628])
W, H, DW, DH = 2624, 2752, 2100, 2198
os.makedirs(OUT, exist_ok=True)
r = subprocess.run(["cmd", "/c", os.path.join(HERE, "build.bat"), OUT, os.path.abspath(os.path.join(HERE, r"..\..\extern\deps\spdlog\include"))],
                   capture_output=True, text=True, stdin=subprocess.DEVNULL)
if r.returncode != 0:
    sys.exit(r.stdout + r.stderr)

f = hunt.camera(CAP)
lens_x, lens_y, near = f[100], f[105], f[111]
eye, axes = f[[23, 27, 31]], np.array([f[[20, 24, 28]], f[[21, 25, 29]], f[[22, 26, 30]]])
FROM, OTHER = np.array([0.0321, 0, 0]), np.array([0.0642, 0, 0])


def pixel(place, camera):
    c = axes @ (place - eye) - camera
    return np.array([W / 2 + c[0] / -c[2] * lens_x * W / 2, H / 2 - c[1] / -c[2] * lens_y * H / 2])


def mark(target):
    at = pixel(target, FROM)  # drawn on the line from the game's camera to its target
    return [*at, *(pixel(target, np.zeros(3)) - at), *(pixel(target, OTHER) - at), near / -(axes @ (target - eye))[2], 0]


def box(p):
    ys, xs = np.nonzero(p.max(2) > 2)
    return np.array([(xs.min() + xs.max() + 1) / 2, (ys.min() + ys.max() + 1) / 2]), len(xs)


hud_file = CAP + r"\hud_last_colour_2624x2752_fmt28.bin"
hud = np.fromfile(hud_file, np.uint8)[:W * H * 4].reshape(H, W, 4)
hud.tofile(OUT + r"\markers.rgba")


def run(marks):
    np.array(marks, np.float32).tofile(OUT + r"\marks.bin")
    r = subprocess.run([OUT + r"\markerpaint_test.exe", OUT + r"\markers.rgba", str(W), str(H), CAP + r"\twincmp2_0007_2100x2198_fmt19_a.bin", str(DW), str(DH), "-", "8",
                        OUT + r"\moved.rgba"] + [repr(float(v)) for v in (lens_x, lens_y, near, *FROM, *OTHER)] + [OUT + r"\marks.bin"], capture_output=True, text=True)
    print("  " + r.stdout.strip().replace("\n", "\n  "))
    if r.returncode != 0:
        sys.exit("the program failed: %d" % r.returncode)
    return np.fromfile(OUT + r"\moved.rgba", np.uint8).reshape(-1, 2, H, W, 4)[-1]


at, size = box(hud)
target = mark(TARGET)
want = [at + target[2:4], at + target[4:6]]
stray = mark(TARGET + axes[0] * 6)  # another thing's, 6 m beside: no marker of it is drawn
bad = 0
print("the marker is drawn at %s, its target seen at %s; it belongs %.1f px apart in the two eyes" % (at, np.round(target[:2], 1), want[1][0] - want[0][0]))
for name, marks, told in (("by the picture alone", [], False), ("told", [target], True), ("told, with a stray mark first", [stray, target], True), ("a stray mark only", [stray], False)):
    print(name)
    two = run(marks)
    got = [box(p) for p in two]
    apart = got[1][0][0] - got[0][0][0]
    off = max(np.abs(got[e][0] - want[e]).max() for e in (0, 1))
    whole = got[0][1] == got[1][1] == size
    print("    %.1f px apart; at most %.1f px from where it belongs; in one piece: %s" % (apart, off, whole))
    bad += not whole or (off > 1.01 if told else False)
    if marks and not told:
        bad += not (two == alone).all()
    if not marks:
        alone = two
    if marks == [target]:
        sheet = []
        for e, p in zip("ab", two):
            back = np.fromfile(CAP + r"\twincmp2_0001_final_2624x2752_fmt28_%s.bin" % e, np.uint8)[:W * H * 4].reshape(H, W, 4)[..., :3]
            alpha = p[..., 3:4].astype(np.float32) / 255
            sheet.append((back * (1 - alpha) + p[..., :3] * alpha).clip(0, 255).astype(np.uint8)[1000:1500, 1200:2000])
        Image.fromarray(np.concatenate(sheet, 1)).save(OUT + r"\told.png")
print("ALL WELL" if bad == 0 else "%d THINGS WRONG" % bad)
sys.exit(bad != 0)
