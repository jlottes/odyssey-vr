"""Reads the pictures of corners.rig: in the part of each eye's picture that its lenses do not hide, how far is each way of leaving
out the corners from the picture with nothing left out (beside: how far two of those are from each other)."""
import os, numpy as np
from PIL import Image
D = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture"
PART = {"L": (0.0, 0.805), "R": (0.195, 1.0)}
def load(n): return np.asarray(Image.open(os.path.join(D, n)).convert("RGB"), dtype=np.float32)
def seen(e, H, W):
    x = (np.arange(W) + .5) / W; y = (np.arange(H) + .5) / H
    a, b = PART[e]; X = np.abs((x - (a + b) / 2) / ((b - a) / 2)); Y = np.abs((y - .5) / .5)
    return (X[None, :] ** 3.15 + Y[:, None] ** 3.15) ** (1 / 3.15) < 0.985
def far(a, b, m):
    n = 16; h, w = a.shape[0] // n * n, a.shape[1] // n * n
    q = lambda p: p[:h, :w].reshape(h // n, n, w // n, n, 3).mean(axis=(1, 3))
    s = m[:h, :w].reshape(h // n, n, w // n, n).all(axis=(1, 3)); d = q(b) - q(a); x = np.abs(d).max(axis=2)[s]
    return f"{x.mean():5.2f} {100 * (x > 4).mean():6.2f} {100 * (x > 12).mean():6.2f} {d.mean(axis=2)[s].mean():+5.2f}"
sheet = Image.new("RGB", (6 * 330, 6 * 292)); names = ["01 off", "11 kept empty", "22 squares skipped", "33 mod's placing", "40 off again"]
print("view eye  way: mean difference, % of blocks > 4, > 12, brightness (against off before | off after)")
for v in range(3):
    for k, e in enumerate("LR"):
        P = {t: load(f"cn_{v}_{t}_{e}.bmp") for t in ("00", "11", "22", "33", "40")}; m = seen(e, *P["00"].shape[:2])
        for t, w in (("40", "off again"), ("11", "kept empty"), ("22", "squares skipped"), ("33", "mod's placing")):
            print(v, e, f"{w:16s}", far(P["00"], P[t], m), "|", far(P["40"], P[t], m))
        for i, p in enumerate((P["00"], P["11"], P["22"], np.clip(np.abs(P["22"] - P["40"]) * m[..., None] * 8, 0, 255), np.clip(np.abs(P["11"] - P["40"]) * m[..., None] * 8, 0, 255), np.clip(np.abs(P["00"] - P["40"]) * m[..., None] * 8, 0, 255))):
            sheet.paste(Image.fromarray(p.astype(np.uint8)).resize((326, 288)), (i * 330, (v * 2 + k) * 292))
sheet.save(os.path.join(os.environ["TEMP"], "anvilvr_runs", "corners.png"))
