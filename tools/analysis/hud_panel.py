# The HUD panel's picture, as "Save both eyes' pictures" writes it since 25 Dec 2026
# (vr_capture\hud_panel<n>_WxH_fmt28.bin, or the test rig's hud_probe<n>_*: the HUD's flat parts, a menu the game lays over the
# world, and the mouse pointer the mod draws there; 4 bytes a pixel, premultiplied by its alpha).
#
#   hud_panel.py <bin> <W> <H> <out.png> [x0 y0 w h]
#       the picture over grey as a PNG; with x0 y0 w h only that part (the part the panel shows
#       is in the log: "[VR] HUD panel: part (x, y) WxH of the picture")
#   hud_panel.py diff <W> <H> <first.bin> <other.bin> [...]
#       where each other picture differs from the first (in rows of the picture), to find what
#       the game lights up under the pointer, and the pointer itself
import sys
import numpy as np
from PIL import Image


def load(path, w, h):
    return np.fromfile(path, dtype=np.uint8).reshape(h, w, 4)


if len(sys.argv) > 1 and sys.argv[1] == 'diff':
    W, H = int(sys.argv[2]), int(sys.argv[3])
    names = sys.argv[4:]
    first = load(names[0], W, H).astype(np.int16)
    for name in names[1:]:
        df = np.abs(load(name, W, H).astype(np.int16) - first).max(axis=2)
        ys, xs = np.nonzero(df > 8)
        print(name, ': pixels differing', len(ys))
        if not len(ys):
            continue
        rows = np.bincount(ys, minlength=H)
        start = None
        for y in range(H + 1):
            on = y < H and rows[y] > 0
            if on and start is None:
                start = y
            if not on and start is not None:
                sel = (ys >= start) & (ys < y)
                print('   rows', start, '-', y - 1, 'columns', int(xs[sel].min()), '-', int(xs[sel].max()), 'pixels', int(sel.sum()))
                start = None
else:
    f, W, H, out = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
    a = load(f, W, H).astype(np.float32)
    alpha = a[:, :, 3:4] / 255.0
    img = np.clip(a[:, :, :3] + 90.0 * (1.0 - alpha), 0, 255).astype(np.uint8)
    ys, xs = np.nonzero(a[:, :, 3] > 0)
    print('drawn on:', len(ys), 'pixels; from', (int(xs.min()), int(ys.min())) if len(ys) else None, 'to', (int(xs.max()), int(ys.max())) if len(ys) else None)
    im = Image.fromarray(img)
    if len(sys.argv) > 8:
        x0, y0, w, h = map(int, sys.argv[5:9])
        im = im.crop((x0, y0, x0 + w, y0 + h))
    im.save(out)
