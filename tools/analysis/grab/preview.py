"""Half-size .png previews of one frame of a grab set, for looking at.
    python preview.py <set> <frame> <output folder>
"""
import os
import sys

import numpy as np
from PIL import Image

import grab


def tone(x):
    x = np.nan_to_num(np.maximum(x.astype(np.float32), 0.0), posinf=1e4)
    return (x / (1.0 + x)) ** (1 / 2.2)


def save(a, path):
    a = np.clip(a, 0, 1)
    if a.ndim == 2:
        a = np.repeat(a[..., None], 3, axis=2)
    img = Image.fromarray((a[..., :3] * 255 + 0.5).astype(np.uint8))
    img.resize((img.width // 2, img.height // 2), Image.BILINEAR).save(path)


if __name__ == "__main__":
    n, i, out = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
    os.makedirs(out, exist_ok=True)
    f = grab.load_set(n)[i]
    p = f["pictures"]
    tag = f"g{n}_f{i}_{f['eye']}"
    for name in ("colour", "normal", "material", "final"):
        save(p[name][..., :3] / 255.0, os.path.join(out, f"{tag}_{name}.png"))
        save(p[name][..., 3] / 255.0, os.path.join(out, f"{tag}_{name}_alpha.png"))
    save(tone(p["glow"]), os.path.join(out, f"{tag}_glow.png"))
    for name in ("light0", "light1"):
        a = p[name].astype(np.float32)
        # exposure: bring the median of the lit pixels to mid grey
        lum = a[..., :3].mean(axis=2)
        k = 0.4 / max(float(np.median(lum[lum > 0])) if (lum > 0).any() else 1.0, 1e-6)
        save(tone(a[..., :3] * k), os.path.join(out, f"{tag}_{name}.png"))
        save(tone(a[..., 3] * k), os.path.join(out, f"{tag}_{name}_alpha.png"))
        print(name, "exposure x%.3g" % k, "rgb mean", a[..., :3].mean(axis=(0, 1)), "alpha min/mean/max", a[..., 3].min(), a[..., 3].mean(), a[..., 3].max())
    d = p["depth"]["depth"]
    save(np.clip(d * 20.0, 0, 1) ** 0.5, os.path.join(out, f"{tag}_depth.png"))
    st = p["depth"]["stencil"]
    print("stencil values:", {int(v): int(c) for v, c in zip(*np.unique(st, return_counts=True))})
    save(st / max(float(st.max()), 1.0), os.path.join(out, f"{tag}_stencil.png"))
    dx, dy, dz = grab.decode_motion(p["motion"])
    w, h = dx.shape[1], dx.shape[0]
    mx, my = dx * w, dy * h
    print("motion in pixels: x median %.2f (5%%..95%%: %.2f..%.2f), y median %.2f (%.2f..%.2f)" % (
        np.median(mx), np.percentile(mx, 5), np.percentile(mx, 95), np.median(my), np.percentile(my, 5), np.percentile(my, 95)))
    # red = x movement, green = y movement, +-40 px mapped to 0..1
    save(np.stack([0.5 + mx / 80.0, 0.5 + my / 80.0, np.full_like(mx, 0.5)], axis=2), os.path.join(out, f"{tag}_motion.png"))
    print("depth value: min %.5f max %.5f, share of sky (0): %.3f" % (d.min(), d.max(), (d == 0).mean()))
