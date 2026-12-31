"""Reads the last run of speedups_time.rig out of vrframework.log (or the file named): ms a frame with each speed-up off, against all on just before and after."""
import re, sys, collections
p = sys.argv[1] if len(sys.argv) > 1 else r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vrframework.log"
rows, start = [], None
for l in open(p, encoding="utf-8", errors="replace"):
    m = re.match(r"\[(\d+):(\d+):([\d.]+)\].*\[Rig\] ST (\w+) (begin|end) \(engine frame (\d+)\)", l)
    if m:
        t, f = int(m[1]) * 3600 + int(m[2]) * 60 + float(m[3]), int(m[6])
        if m[5] == "begin": start = (t, f)
        else: rows.append((m[4], 1000 * (t - start[0]) / (f - start[1])))
rows = rows[-13:]
off = collections.defaultdict(list)
for i, (n, ms) in enumerate(rows):
    if n != "all": off[n].append((ms, ms - (rows[i - 1][1] + rows[i + 1][1]) / 2))
print("all on:", " ".join(f"{ms:.2f}" for n, ms in rows if n == "all"))
for n, v in off.items(): print(f"{n:7s} off: " + "  ".join(f"{a:.2f} ({d:+.2f})" for a, d in v))
