"""Tests vr/MarkerPaint.cpp on this PC's graphics card, with the real depth and the real finished
pictures of a "Save both eyes' pictures" set and markers made up here.

    python test.py <folder for the program and the pictures>

For markers in many places: does every one arrive in one piece; is it moved as far as the scene under
it (worked out here from the depth, and, independently, measured between the two eyes' finished
pictures); is a large thing left alone; does a marker glide when what is under it changes.
The set is that of 29 Dec 2026 in vr_capture\\volcano: change the names for another.
"""
import glob, os, re, struct, subprocess, sys
import numpy as np
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.abspath(sys.argv[1])
CAP = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture\volcano"
SPDLOG = os.path.abspath(os.path.join(HERE, r"..\..\extern\deps\spdlog\include"))
W, H, DW, DH = 2624, 2752, 2100, 2200
os.makedirs(OUT, exist_ok=True)
r = subprocess.run(["cmd", "/c", os.path.join(HERE, "build.bat"), OUT, SPDLOG], capture_output=True, text=True, stdin=subprocess.DEVNULL)
if r.returncode != 0:
    sys.exit(r.stdout + r.stderr)

depth_file = glob.glob(CAP + r"\twincmp1_*_2100x2200_fmt19_a.bin")[0]
Z = np.fromfile(depth_file, np.uint8)[:DW * DH * 8].reshape(DH, DW, 8)[..., :4].copy().view(np.float32)[..., 0]
eye = {e: np.fromfile(glob.glob(CAP + rf"\twincmp1_*_final_*_{e}.bin")[0], np.uint8)[:W * H * 4].reshape(H, W, 4)[..., :3] for e in "ab"}

# The lens of that frame, from the game's camera block as it was saved with it.
raw = open(CAP + r"\twin_uses_1.bin", "rb").read()
lens = near = LENS_Y = None
p = 0
while p + 12 <= len(raw):
    _, size = struct.unpack_from("<QI", raw, p)
    if size == 2048:
        f = np.frombuffer(raw, np.float32, 512, p + 12)
        if np.abs(f[4:7]).max() > 1 and 0.05 < f[111] < 1 and 0.2 < f[100] < 3:
            lens, LENS_Y, near = float(f[100]), float(f[105]), float(f[111])
    p += 12 + size
SHIFT = -0.064 * lens / (2 * near)  # (0.064 m between the eyes, in that log)
print("lens %.3f, nearest depth %.3f: something 1 m away moves %.1f pixels" % (lens, near, SHIFT * W * near))


def marker(draw, x, y, text):
    """An icon, a frame round it with a gap, and a text below with a gap."""
    draw.polygon([(x, y - 14), (x + 14, y), (x, y + 14), (x - 14, y)], fill=(230, 180, 40, 230))
    draw.rectangle([x - 22, y - 22, x + 22, y + 22], outline=(255, 255, 255, 255))
    draw.text((x - 12, y + 34), text, fill=(255, 255, 255, 255))


def expected(x0, x1, y0, y1):
    i = np.arange(64)
    ax = x0 + (i % 8 + 0.5) / 8 * (x1 - x0 + 1)
    ay = y0 + (i // 8 + 0.5) / 8 * (y1 - y0 + 1)
    v = np.sort(Z[(ay * DH / H).astype(int), (ax * DW / W).astype(int)])[::-1]
    return float(np.clip(v[15] * SHIFT * W, -W * 0.05, W * 0.05))


# Without the marks of living things: here only "what the marker covers" is looked at.
bare = np.fromfile(depth_file, np.uint8)[:DW * DH * 8].reshape(-1, 8).copy()
bare[:, 4:] = 0
bare.tofile(OUT + r"\bare_depth.bin")


def run(pictures, frames, depth=OUT + r"\bare_depth.bin", dh=DH, outlined="-", drawn_from=(0, 0, 0), other=(0.064, 0, 0), both=False):
    with open(OUT + r"\markers.rgba", "wb") as f:
        for q in pictures:
            f.write(q.tobytes())
    r = subprocess.run([OUT + r"\markerpaint_test.exe", OUT + r"\markers.rgba", str(W), str(H), depth, str(DW), str(dh), outlined, str(frames), OUT + r"\moved.rgba",
                        repr(lens), repr(LENS_Y), repr(near)] + [str(v) for v in (*drawn_from, *other)],
                       capture_output=True, text=True)
    print(r.stdout.strip())
    if r.returncode != 0:
        sys.exit("the program failed: %d" % r.returncode)
    all_of_them = np.fromfile(OUT + r"\moved.rgba", np.uint8).reshape(frames, 2, H, W, 4)
    return all_of_them if both else all_of_them[:, 1]


def scene_moves(x, y, half=40, far=110):
    """How far the scene itself moves here between the two finished pictures."""
    a = eye["a"][y - half:y + half, x - half:x + half].astype(np.float32).mean(2)
    if a.std() < 4:
        return None
    a = (a - a.mean()) / a.std()
    best = []
    for s in range(-far, 11):
        if x - half + s < 520 * 0 or x + half + s > W or x - half + s < 0:
            continue
        b = eye["b"][y - half:y + half, x - half + s:x + half + s].astype(np.float32).mean(2)
        if b.std() > 1:
            best.append((float((a * (b - b.mean()) / b.std()).mean()), s))
    best.sort(reverse=True)
    return best[0][1] if best and best[0][0] > 0.85 else None


bad = 0
# 1. Markers all over the picture.
places = [(x, y) for y in range(620, 2500, 230) for x in range(640, 2560, 210)]
picture = Image.new("RGBA", (W, H))
draw = ImageDraw.Draw(picture)
for i, (x, y) in enumerate(places):
    marker(draw, x, y, "%dm" % (i + 1))
src = np.array(picture)
moved = run([src], 3)[-1]
print("  place          moved   by depth   by the two pictures")
off = []
for x, y in places:
    box = src[y - 60:y + 60, x - 60:x + 60]
    ys, xs = np.nonzero(box.max(2) > 2)
    want = expected(x - 60 + xs.min(), x - 60 + xs.max(), y - 60 + ys.min(), y - 60 + ys.max())
    s = int(np.floor(want + 0.5))
    found = None
    for t in sorted(range(-140, 141), key=lambda t: abs(t - s)):
        x0 = x - 60 + t
        if x0 >= 0 and x0 + 120 <= W:
            there = moved[y - 60:y + 60, x0:x0 + 120]
            m = box.max(2) > 2
            if (there[m] == box[m]).all():
                found = t
                break
    scene = scene_moves(x, y)
    ok = found is not None and abs(found - want) <= 1.01
    bad += not ok
    if scene is not None and found is not None:
        off.append(found - scene)
    if not ok or (x, y) in places[::9]:
        print("  %4d %4d   %8s   %8.1f   %s%s" % (x, y, found, want, scene, "" if ok else "   <-- WRONG"))
print("%d markers, %d wrong; against what the two finished pictures show (%d places that could be matched): middle difference %.1f px, nine in ten within %.1f"
      % (len(places), bad, len(off), np.median(off), np.percentile(np.abs(off), 90)))
left = int((src.max(2) > 2).sum()) - int((moved.max(2) > 2).sum())
print("pixels lost: %d" % left)

# Both eyes with their markers, side by side.
sheet = []
for e, m in (("a", src), ("b", moved)):
    alpha = m[..., 3:4].astype(np.float32) / 255
    sheet.append((eye[e] * (1 - alpha) + m[..., :3] * alpha).clip(0, 255).astype(np.uint8)[500:2500])
Image.fromarray(np.concatenate(sheet, 1)).resize((W, 1000), Image.LANCZOS).save(OUT + r"\both_eyes.png")

# 2. Something as large as the view is no marker: it stays, and a marker away from it still moves.
picture = Image.new("RGBA", (W, H))
draw = ImageDraw.Draw(picture)
draw.rectangle([300, 700, 2300, 720], fill=(200, 0, 0, 200))
marker(draw, 1312, 2200, "9m")
src = np.array(picture)
moved = run([src], 3)[-1]
stays = (moved[690:730] == src[690:730]).all()
goes = not (moved[2100:2300] == src[2100:2300]).all()
print("large thing stays: %s; marker beside it moves: %s" % (stays, goes))
bad += (not stays) + (not goes)

# 3. A marker that slides from a far to a near place: how its shift goes from frame to frame.
want = {q: expected(q[0] - 22, q[0] + 22, q[1] - 22, q[1] + 45) for q in places}
row = max(range(620, 2500, 230), key=lambda y: max(want[q] for q in places if q[1] == y) - min(want[q] for q in places if q[1] == y))
steps = []
for i in range(40):
    picture = Image.new("RGBA", (W, H))
    marker(ImageDraw.Draw(picture), 700 + i * 12, row, "5m")
    steps.append(np.array(picture))
moved = run(steps, 40)
path = [int(np.nonzero(moved[i][..., 3].max(0) > 2)[0].min() - np.nonzero(steps[i][..., 3].max(0) > 2)[0].min()) for i in range(40)]
aim = [round(expected(700 + i * 12 - 22, 700 + i * 12 + 22, row - 22, row + 45)) for i in range(40)]
print("sliding along row %d:\n  scene  %s\n  marker %s" % (row, aim, path))
# 4. The game's own markers over two people, the head leaning (vr_capture\\mk1, 30 Dec 2026): 0.04 m to
# the left, 0.1 down, 0.4 back, and the eye 0.032 left of the middle. In that frame they were drawn
# for the eye; here they are first put back to where the game's camera has them (they hang HANG metres
# from it), then the mod's steps place them for both eyes. Is each right above its person?
MK = CAP[:CAP.rindex("\\")] + r"\mk1"
FROM, OTHER, HANG = np.array([0.072, 0.1, -0.4]) * 1.003, np.array([0.064, 0, 0]) * 1.003, 2.76 # (2.76: measured in another frame, markers)
fx, fy = lens * W / 2, LENS_Y * H / 2
scene_file, people_file = MK + r"\twincmp1_0007_2100x2198_fmt19_a.bin", MK + r"\twincmp1_0179_2100x2198_fmt19_a.bin"
load = lambda n: np.fromfile(n, np.uint8)[:DW * 2198 * 8].reshape(2198, DW, 8)
hud = np.fromfile(MK + r"\hud_last_colour_2624x2752_fmt28.bin", np.uint8)[:W * H * 4].reshape(H, W, 4)


def people_in(e):
    """(middle, top, metres) of everyone outlined or marked as living, in the finished
    picture's pixels; not the player and the eagle, who are nearer than 5 m."""
    out = []
    a, b = load(scene_file.replace("_a.bin", "_%s.bin" % e)), load(people_file.replace("_a.bin", "_%s.bin" % e))
    za, zb = (v[..., :4].copy().view(np.float32)[..., 0] for v in (a, b))
    for m, z in ((zb > 0, zb), (((a[..., 4] & 0x42) == 0x42) & (za < near / 5), za)):
        seen = m.copy()
        for y, x in zip(*np.nonzero(m)):
            if not seen[y, x]:
                continue
            ys, xs = np.nonzero(seen[y:y + 70, max(x - 25, 0):x + 25])
            seen[y:y + 70, max(x - 25, 0):x + 25] = False
            if len(ys) > 60:
                top = ys < ys.min() + 6
                out.append(((xs[top].mean() + max(x - 25, 0)) * W / DW, (y + ys.min()) * H / 2198, near / float(np.median(z[y:y + 70, max(x - 25, 0):x + 25][ys, xs]))))
    return out


def blobs(p):
    on = p.max(2) > 2
    out = []
    while on.any():
        y, x = [int(v[0]) for v in np.nonzero(on)]
        y0, x0 = max(y - 4, 0), max(x - 60, 0)
        part = on[y0:y + 90, x0:x + 60]
        ys, xs = np.nonzero(part)
        out.append((x0 + xs.min(), x0 + xs.max(), y0 + ys.min(), y0 + ys.max()))
        part[:] = False
    return out


from_game = np.zeros_like(hud)
for x0, x1, y0, y1 in blobs(hud):
    t = np.array([((x0 + x1) / 2 - W / 2) / fx, -((y0 + y1) / 2 - H / 2) / fy, -1.0])
    # the point on this line that is HANG metres from the game's camera
    a, b, c = t @ t, -2 * t @ FROM, FROM @ FROM - HANG ** 2
    p = t * (-b + np.sqrt(b * b - 4 * a * c)) / (2 * a) - FROM
    nx, ny = int(round(p[0] / -p[2] * fx + W / 2 - (x0 + x1) / 2)), int(round(-p[1] / -p[2] * fy + H / 2 - (y0 + y1) / 2))
    from_game[y0 + ny:y1 + ny + 1, x0 + nx:x1 + nx + 1] = hud[y0:y1 + 1, x0:x1 + 1]
pictures = run([from_game], 12, scene_file, 2198, people_file, FROM, OTHER, True)[-1]
for e, p in (("game's eye", hud), ("game's eye", pictures[0]), ("other eye", pictures[1])):
    who = people_in("b" if e == "other eye" else "a")
    print("%s, %s:" % (e, "as it was" if p is hud else "now"))
    for x0, x1, y0, y1 in blobs(p):
        x, y = (x0 + x1) / 2, y1
        q = min(who, key=lambda q: abs(q[0] - x) + abs(q[1] - y))
        print("   marker at %6.1f, foot %4d; nearest person %5.1f m away at %6.1f, head %4d: %+.1f px beside" % (x, y, q[2], q[0], q[1], x - q[0]))
        hidden = abs(q[0] - x) > 150 and e == "other eye" # (the player's arm is in front of that person in this eye)
        if hidden:
            print("      (nobody to be seen there in this eye)")
        elif p is not hud:
            bad += abs(x - q[0]) > 8 or not 0 < q[1] - y < 40
sheet = []
for e, m in (("a", hud), ("a", pictures[0]), ("b", pictures[1])):
    back = np.fromfile(MK + r"\twincmp1_0001_final_2624x2752_fmt28_%s.bin" % e, np.uint8)[:W * H * 4].reshape(H, W, 4)[..., :3]
    alpha = m[..., 3:4].astype(np.float32) / 255
    sheet.append((back * (1 - alpha) + m[..., :3] * alpha).clip(0, 255).astype(np.uint8)[1100:1420, 500:1900])
Image.fromarray(np.concatenate(sheet, 0)).save(OUT + r"\people.png")

print("ALL WELL" if bad == 0 else "%d THINGS WRONG" % bad)
sys.exit(bad != 0)
