"""Reads the pictures of speedups_each.rig: how far each eye's picture with one speed-up off is from the ones with all on
taken just before and after, next to how far those two are from each other (the game's own unrest). Only the part of the
picture that eye is shown is looked at. Writes %TEMP%\\anvilvr_runs\\speedups_each.png (pictures and differences x 8)."""
import os, numpy as np
from PIL import Image
D = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture"
W, H = 1312, 1152  # half size, the rows at the top left out
PART = {"L": (0.0, 0.805), "R": (0.195, 1.0)}
def load(n, e):
    a = np.asarray(Image.open(os.path.join(D, f"su_{n}_{e}.bmp")).convert("RGB"), dtype=np.float32)
    a = a[a.shape[0] - H:] if a.shape[0] > H else a  # with the rows at the top drawn the picture is higher
    return a[:, int(PART[e][0] * W) + 4:int(PART[e][1] * W) - 4]
def blocks(a, n=16):
    h, w = a.shape[0] // n * n, a.shape[1] // n * n
    return a[:h, :w].reshape(h // n, n, w // n, n, 3).mean(axis=(1, 3))
def far(a, b):
    b2 = np.abs(blocks(a) - blocks(b)).max(axis=2); d = blocks(b) - blocks(a)
    return f"{np.abs(a - b).mean():6.2f} {100 * (b2 > 4).mean():7.2f} {100 * (b2 > 12).mean():7.2f} {d.mean():+6.2f}"
names = ["clouds", "fog", "sides", "top", "setup", "none"]
print("the eye, what is off    against all on before | after | all on before against after   (mean, % blocks > 4, > 12, brightness)")
sheet = Image.new("RGB", (6 * 330, 4 * 364))
for r, e in enumerate("LR"):
    for i, n in enumerate(names):
        a, x, b = load(f"all{i}", e), load(n, e), load(f"all{i+1}", e)
        print(f"{e} {n:7s} {far(a, x)} | {far(b, x)} | {far(a, b)}")
        for j, p in enumerate((x, np.clip(np.abs(x - b) * 8, 0, 255))):
            sheet.paste(Image.fromarray(p.astype(np.uint8)).resize((326, 360)), (i * 330, (r * 2 + j) * 364))
sheet.save(os.path.join(os.environ["TEMP"], "anvilvr_runs", "speedups_each.png"))
