"""Reads the pictures of fog_strip.rig (other eye): how far the strip at the right is from the same strip drawn, for each mode,
beside the part of the picture next to it. Writes %TEMP%\\anvilvr_runs\\fog_strip.png (the strip in every round's first and last picture)."""
import os, glob, re, collections, numpy as np
from PIL import Image
D = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture"
P = {}
for f in glob.glob(os.path.join(D, "fp_*.bmp")):
    m = re.match(r"fp_(\d+)_(\d)_(\d)", os.path.basename(f))
    P[tuple(map(int, m.groups()))] = np.asarray(Image.open(f).convert("RGB"), dtype=np.float32)
H, W = next(iter(P.values())).shape[:2]
A, B, C = int(W * .62), int(W * 1728 / 2100) + 2, W - 4    # beside the strip, the strip
T, U = int(H * .30), int(H * .66)                           # the far shore, the sea and what is above the wall
def bl(a, n=8):
    h, w = a.shape[0] // n * n, a.shape[1] // n * n
    return a[:h, :w].reshape(h // n, n, w // n, n, 3).mean(axis=(1, 3))
ref = {k: np.mean([v for (r, m, q), v in P.items() if m == 9 and q == k], axis=0) for k in range(4)}
print("round, mode: mean difference from the strip drawn, for pictures 0..3 after looking up: in the strip | beside it")
name = {0: "as before the mend", 1: "mended", 9: "strip drawn"}
for r, m in sorted({(r, m) for r, m, q in P}):
    s = [np.abs(bl(P[r, m, k][T:U, B:C]) - bl(ref[k][T:U, B:C])).mean() for k in range(4)]
    n = [np.abs(bl(P[r, m, k][T:U, A:B - 4]) - bl(ref[k][T:U, A:B - 4])).mean() for k in range(4)]
    print(f"{r} {name[m]:20s}", " ".join(f"{x:5.2f}" for x in s), " | ", " ".join(f"{x:5.2f}" for x in n))
rounds = sorted({(r, m) for r, m, q in P}, key=lambda x: (x[1], x[0]))
w = (C - A); h = U - T
sheet = Image.new("RGB", (len(rounds) * (w // 2 + 4), 2 * (h // 2 + 4)))
for i, (r, m) in enumerate(rounds):
    for j, k in enumerate((0, 3)):
        sheet.paste(Image.fromarray(P[r, m, k][T:U, A:C].astype(np.uint8)).resize((w // 2, h // 2)), (i * (w // 2 + 4), j * (h // 2 + 4)))
sheet.save(os.path.join(os.environ["TEMP"], "anvilvr_runs", "fog_strip.png"))
print("order in the picture:", [f"{name[m]} ({r})" for r, m in rounds])
