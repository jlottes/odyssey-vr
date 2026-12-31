"""Reads the pictures of corners_turn.rig: just after a turn of the head, the rim just inside the corners and the rest of the seen
part, with the corners left out against without (beside: how far two pictures without are from each other)."""
import os, numpy as np
from PIL import Image
D = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture"
load = lambda n: np.asarray(Image.open(os.path.join(D, n + ".bmp")).convert("RGB"), dtype=np.float32)
def reach(e, H, W):
    a, b = ((0, .805), (.195, 1))[e]; x = (np.arange(W) + .5) / W; y = (np.arange(H) + .5) / H
    return (np.abs((x - (a + b) / 2) / ((b - a) / 2))[None, :] ** 3.15 + np.abs((y - .5) / .5)[:, None] ** 3.15) ** (1 / 3.15)
S = Image.new("RGB", (6 * 330, 2 * 292))
print("turn frames eye | rim: change, brightness (two without) | rest: change, brightness (two without)")
for n in (1, 2, 4):
    for d in (44, 36):
        for e in (0, 1):
            a, b, z = (load(f"ct_{k}_{d}_{n}_{e}") for k in (0, 1, 2)); q = reach(e, *a.shape[:2]); rim = (q > .93) & (q < .99); rest = q < .93
            t = lambda m: f"{np.abs(b - z)[m].mean():5.2f} {(b - z)[m].mean():+5.2f} ({np.abs(a - z)[m].mean():5.2f} {(a - z)[m].mean():+5.2f})"
            print(d, n, e, "|", t(rim), "|", t(rest))
            if n == 1:
                for j, p in enumerate((b, np.clip(np.abs(b - z) * (q < .99)[..., None] * 8, 0, 255), np.clip(np.abs(a - z) * (q < .99)[..., None] * 8, 0, 255))):
                    S.paste(Image.fromarray(p.astype(np.uint8)).resize((326, 288)), (j * 330 + (d == 36) * 990, e * 292))
S.save(os.path.join(os.environ["TEMP"], "anvilvr_runs", "turn.png"))
