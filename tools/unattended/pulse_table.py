"""How much the picture changes in time, for the series of pictures pulse.rig takes
(vr_capture\pulse_<new|old>_<L|R>_<nn>.bmp): each picture is cut into 16 x 16 tiles, each tile's
mean brightness followed through the series, and the spread (standard deviation) of each tile
taken; printed: the mean and the largest spread over the tiles, and the spread of the whole
picture's brightness. A pulsating light shows as a larger spread in one eye than in the other."""
import numpy as np, os, glob
from PIL import Image
D = os.path.join(r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey", "vr_capture")
for name in ("new", "old"):
    for eye in ("L", "R"):
        files = sorted(glob.glob(os.path.join(D, "pulse_%s_%s_*.bmp" % (name, eye))))
        if not files:
            continue
        series = []
        for f in files:
            a = np.asarray(Image.open(f).convert("L"), dtype=np.float32)
            h, w = a.shape
            # the part both eyes are shown (the right eye's left strip and the top are not drawn every frame)
            a = a[int(h * 0.20):, int(w * 0.22):int(w * 0.78)]
            h, w = a.shape
            t = a[:h // 16 * 16, :w // 16 * 16].reshape(16, h // 16, 16, w // 16).mean(axis=(1, 3))
            series.append(t)
        s = np.stack(series)
        spread = s.std(axis=0)
        print("%s, %s eye: %d pictures; spread of a tile's brightness in time: mean %.2f, largest %.2f; of the whole picture: %.2f (brightness %.1f)"
              % ("cube maps per eye (as shipped)" if name == "new" else "counted as clouds and fog (as before)", "right" if eye == "R" else "left", len(files),
                 spread.mean(), spread.max(), s.mean(axis=(1, 2)).std(), s.mean()))
