"""What one run of check.rig showed (check.ps1 calls this): the lines of the kept log that say
whether both eyes are being drawn and how, and the two eyes' pictures side by side.

usage: check_report.py <tag> [<tag to compare with>]
Reads %TEMP%\\anvilvr_runs\\<tag>.log and the pictures check.ps1 moved to
%TEMP%\\anvilvr_runs\\<tag>_check_*.bmp; writes %TEMP%\\anvilvr_runs\\<tag>_eyes.png
(left eye | right eye; head level above, head turned below).
With a second tag the same figures of that run are printed beside these."""
import sys, os, re
import numpy as np
from PIL import Image

OUT = os.path.join(os.environ["TEMP"], "anvilvr_runs")

# (what it is, the pattern in the last "[SceneTwin] Repeated last frame" line)
STATUS = [
    ("drawing steps repeated for the other eye", r"Repeated last frame: (\d+) drawing steps"),
    ("compute steps repeated", r"(\d+) compute steps"),
    ("twins alive", r"Twins alive: (\d+)"),
    ("twins copied again from their originals", r"copied again from their originals last frame: (\d+)"),
    ("camera blocks changed to the other eye", r"Camera blocks changed to the other eye last frame: (\d+)"),
    ("second lists played", r"(\d+) second lists played"),
    ("steps of the solid world in them", r"with (\d+) steps of the solid world"),
    ("steps drawn one by one", r"(\d+) steps drawn one by one"),
    ("steps NOT drawn for the other eye", r"steps NOT drawn for the other eye: (\d+)"),
    ("second lists whose eye shift was not known", r"eye shift was not known: (\d+)"),
    ("motion picture put right (times a frame)", r"motion picture put right last frame: (\d+)"),
    ("motion picture not put right when due (so far)", r"so far not done when due: (\d+)"),
    ("small eye-dependent buffers left unchanged", r"left unchanged \(contents not known\): (\d+)"),
    ("planes moved to the other eye", r"moved to the other eye last frame: (\d+)"),
    ("depth-only passes left to one eye (so far)", r"depth-only passes of the scene's size left to one eye: (\d+)"),
    ("shaders altered", r"vertex-stage shaders altered so far: (\d+)"),
    ("shaders not understood", r"not understood: (\d+)"),
    ("graphics-card memory in use (MB)", r"Graphics-card memory in use by the game: (\d+) MB"),
    ("game frame, average (ms)", r"over the last \d+: ([\d.]+) ms on average"),
    ("game frame, longest (ms)", r"longest ([\d.]+) ms"),
]


def figures(tag):
    path = os.path.join(OUT, tag + ".log")
    lines = open(path, "r", encoding="utf-8", errors="replace").read().splitlines()
    f = {}
    f["hooks"] = next((l.split("[FrameLog] ", 1)[1] for l in lines if "[FrameLog]" in l and "functions hooked" in l and "second lists" not in l), "NOT FOUND")
    f["mode"] = next((l.split("[SceneTwin] ", 1)[1] for l in lines if "both eyes every game frame: switched" in l), "NOT FOUND")
    # While the rig's script ran (the frames after "bench: settle"): the last status line.
    start = next((i for i, l in enumerate(lines) if "[Rig] bench: settle" in l), 0)
    status = [l for l in lines[start:] if "[SceneTwin] Repeated last frame" in l]
    last = status[-1] if status else ""
    for name, pat in STATUS:
        m = re.search(pat, last)
        f[name] = m.group(1) if m else "-"
    cmp_line = next((l for l in reversed(lines) if "compare: the finished picture" in l), "")
    m = re.search(r"average difference ([\d.]+)\)\. Of (\d+) twins: (\d+) identical, (\d+) differ, (\d+) waiting to be copied again, (\d+) not compared", cmp_line)
    if m:
        f["comparison: finished pictures, average difference"] = m.group(1)
        f["comparison: twins identical / differ / waiting / not compared"] = "%s / %s / %s / %s (of %s)" % (m.group(3), m.group(4), m.group(5), m.group(6), m.group(2))
    else:
        f["comparison: finished pictures, average difference"] = "-"
        f["comparison: twins identical / differ / waiting / not compared"] = "-"
    # (Builds before 3 Dec 2026 said "moved across ... copied as they are" for the same thing.)
    f["frames in which the other eye got a solid-world picture of the game's eye (should be 0)"] = str(sum(
        1 for l in status if re.search(r"plain copies of the game's eye's last frame \(should be 0\): [1-9]|moved across to the other eye last frame: [1-9]|the shift was not known\): [1-9]", l)))
    # (With the simulated headset there is no real one: those two lines are expected.)
    bad = [l for l in lines if re.search(r"STUCK|FIND: the graphics card has been busy|NOT WORKING|NOT switched on|\[error\]|did not compile", l) and "XR_ERROR_FORM_FACTOR_UNAVAILABLE" not in l]
    crash = [l for l in lines if "[critical]" in l and "first-chance exception" in l]
    f["lines saying stuck / not working / error"] = str(len(bad))
    f["first-chance exceptions noted"] = str(len(crash))
    f["the rig's script finished"] = "yes" if any("[Rig] script finished" in l for l in lines) else "NO"
    # Where the camera stood: two runs can only be compared if this is the same place.
    place = next((re.search(r"camera's place in the game's world: ([-0-9., ]+);", l) for l in reversed(lines) if "camera's place in the game's world" in l), None)
    f["the camera's place at the end"] = place.group(1) if place else "-"
    f["_bad"] = bad[:6]
    return f


def eyes(tag):
    """The two eyes' pictures compared (as compare_eyes.py does) and put side by side."""
    rows, text = [], []
    for name in ("check_level", "check_up"):
        p = [os.path.join(OUT, "%s_%s_%s.bmp" % (tag, name, e)) for e in ("L", "R")]
        if not all(os.path.exists(x) for x in p):
            text.append("%-12s pictures missing" % name)
            continue
        a, b = [Image.open(x).convert("RGB") for x in p]
        fa, fb = np.asarray(a, dtype=np.float32), np.asarray(b, dtype=np.float32)
        n = 16
        h, w = (fa.shape[0] // n) * n, (fa.shape[1] // n) * n
        d = np.abs(fa[:h, :w].reshape(h // n, n, w // n, n, 3).mean(axis=(1, 3)) - fb[:h, :w].reshape(h // n, n, w // n, n, 3).mean(axis=(1, 3))).max(axis=2)
        text.append("%-12s L mean %.1f, R mean %.1f of 255; blocks of 16 that differ between the eyes by more than 6: %.1f%%; identical pictures: %s" %
                    (name, fa.mean(), fb.mean(), 100.0 * (d > 6).mean(), "YES (the right eye is not its own)" if np.array_equal(fa, fb) else "no"))
        scale = 760.0 / a.width
        size = (760, int(a.height * scale))
        row = Image.new("RGB", (size[0] * 2 + 8, size[1]), (255, 255, 255))
        row.paste(a.resize(size, Image.LANCZOS), (0, 0))
        row.paste(b.resize(size, Image.LANCZOS), (size[0] + 8, 0))
        rows.append(row)
    if rows:
        sheet = Image.new("RGB", (rows[0].width, sum(r.height for r in rows) + 8 * (len(rows) - 1)), (255, 255, 255))
        y = 0
        for r in rows:
            sheet.paste(r, (0, y))
            y += r.height + 8
        out = os.path.join(OUT, tag + "_eyes.png")
        sheet.save(out)
        text.append("pictures side by side (left eye | right eye): " + out)
    return text


def main():
    tags = sys.argv[1:3]
    if not tags:
        print(__doc__)
        return
    fs = [figures(t) for t in tags]
    for t, f in zip(tags, fs):
        print("%s: %s" % (t, f["hooks"]))
        print("%s: %s" % (t, f["mode"]))
    print()
    print("%-78s %s" % ("", "".join("%-26s" % t for t in tags)))
    for key in fs[0]:
        if key in ("hooks", "mode", "_bad"):
            continue
        print("%-78s %s" % (key, "".join("%-26s" % f.get(key, "-") for f in fs)))
    for t, f in zip(tags, fs):
        for l in f["_bad"]:
            print("%s: %s" % (t, l[:220]))
    print()
    for t in tags:
        for l in eyes(t):
            print("%s: %s" % (t, l))


main()
