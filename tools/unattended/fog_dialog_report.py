"""Reads the pictures of fog_dialog.rig (the added eye): in blocks of 16 pixels, how many are off from the same round's picture with a
fog for each eye, without and with the mend. People move a little between pictures: the difference between the two counts is what matters.
Writes %TEMP%\\anvilvr_runs\\fog_dialog.png (round 1: a fog for each eye, the fault, the mend; below, where they are off, brightened)."""
import os, numpy as np
from PIL import Image
D = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture"
def rd(r, m):
    a = np.asarray(Image.open(os.path.join(D, f"fd_{r}_{m}.bmp")).convert("RGB"), dtype=np.float32)
    return a[:a.shape[0] // 16 * 16, :a.shape[1] // 16 * 16]
def bl(a):
    h, w = a.shape[0] // 16, a.shape[1] // 16
    return a.reshape(h, 16, w, 16, 3).mean(axis=(1, 3))
rows = []
for r in range(3):
    ref = rd(r, 9)
    d = {m: np.abs(bl(rd(r, m)) - bl(ref)).max(axis=2) for m in (0, 1)}
    print(f"round {r}: blocks off by more than 4 of 255: the fault {int((d[0] > 4).sum())}, the mend {int((d[1] > 4).sum())}; off with the fault only: {int(((d[0] > 4) & (d[1] < 2)).sum())}, "
          f"with the mend only: {int(((d[1] > 4) & (d[0] < 2)).sum())}")
    if r == 1:
        top = np.concatenate([ref, rd(r, 0), rd(r, 1)], 1)
        low = np.concatenate([ref] + [np.kron(np.clip(d[m] * 12, 0, 255), np.ones((16, 16)))[..., None].repeat(3, 2) for m in (0, 1)], 1)
        a = np.concatenate([255 * np.clip(top / 255, 0, 1) ** 0.6, low], 0).astype(np.uint8)
        im = Image.fromarray(a)
        im.resize((2400, 2400 * a.shape[0] // a.shape[1])).save(os.path.join(os.environ["TEMP"], "anvilvr_runs", "fog_dialog.png"))
