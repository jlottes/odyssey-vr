"""The frame time of each stretch of a bench script: reads a vrframework.log and takes the
"[Rig] bench: <name> begins (engine frame N)" / "<name> ends (engine frame M)" lines as the
stretches: the time between the two lines divided by the frames between them. Stretches with
the same name are averaged (and each is listed, to show how far they scatter).
usage: bench_table.py <log>"""
import re, sys, collections

mark = re.compile(r"^\[(\d\d):(\d\d):(\d\d\.\d+)\].*\[Rig\] bench: (.*) (begins|ends) \(engine frame (\d+)\)")
open_at = {}
runs = collections.OrderedDict()
for line in open(sys.argv[1], encoding="utf-8", errors="replace"):
    m = mark.search(line)
    if not m:
        continue
    t = int(m.group(1)) * 3600 + int(m.group(2)) * 60 + float(m.group(3))
    name, what, frame = m.group(4), m.group(5), int(m.group(6))
    if what == "begins":
        open_at[name] = (t, frame)
    elif name in open_at:
        t0, f0 = open_at.pop(name)
        if frame > f0:
            runs.setdefault(name, []).append(1000.0 * (t - t0) / (frame - f0))
base = None
print(f"{'stretch':28s} {'times':>5s} {'ms a frame':>10s} {'against the first':>17s}   each")
for name, v in runs.items():
    mean = sum(v) / len(v)
    if base is None:
        base = mean
    print(f"{name:28s} {len(v):5d} {mean:10.2f} {mean - base:+17.2f}   {' '.join(f'{x:.2f}' for x in v)}")
