"""Reads the PROFILE tables out of a vrframework.log and prints them summed up.
usage: profile_table.py <log> [rows]"""
import re, sys, collections

log = sys.argv[1]
rows_wanted = int(sys.argv[2]) if len(sys.argv) > 2 else 40
head = re.compile(r"PROFILE: (the other eye's|the game's) lists over (\d+) frames: ([\d.]+) ms a frame in all, ([\d.]+) lists a frame; up to and including each list's first step ([\d.]+) ms")
row = re.compile(r"PROFILE:   ([\d.]+) ms, ([\d.]+) steps a frame: (.*)$")
def read(side):
    tables = []
    on = False
    for line in open(log, encoding="utf-8", errors="replace"):
        m = head.search(line)
        if m:
            on = m.group(1) == side
            if on:
                tables.append({"frames": int(m.group(2)), "all": float(m.group(3)), "lists": float(m.group(4)), "first": float(m.group(5)), "rows": {}})
            continue
        m = row.search(line)
        if m and on and tables:
            tables[-1]["rows"][m.group(3).strip()] = (float(m.group(1)), float(m.group(2)))
    return [t for t in tables if t["frames"] >= 200]

def group(k):
    call = k.split()[0]
    if k.startswith("all the other kinds"):
        return "kinds not listed"
    if " c:" in k:
        return "compute steps"
    m = re.search(r"into (\d+)x(\d+) fmt(\d+)( \(depth\))?", k)
    if not m:
        return "other"
    w, h, d = int(m.group(1)), int(m.group(2)), bool(m.group(4))
    nops = "p:0000000000000000" in k
    size = "full size" if w >= 1500 else ("half size or less" if h < 1000 and abs(w / max(h, 1) - 1.08) < 0.06 else f"other sizes")
    if nops:
        return f"depth only (no pixel shader), {size}"
    if d:
        return f"draws with a depth buffer, {size}"
    return f"draws without a depth buffer, {size}"

for side in ("the game's", "the other eye's"):
    tables = read(side)
    if not tables:
        print(f"no table of 200 frames or more for {side} lists")
        continue
    n = len(tables)
    print()
    print(f"===== {side} lists: {n} tables; all: {sum(t['all'] for t in tables)/n:.2f} ms a frame; lists a frame: {sum(t['lists'] for t in tables)/n:.1f}; "
          f"up to each list's first step: {sum(t['first'] for t in tables)/n:.2f} ms")
    keys = collections.OrderedDict()
    for t in tables:
        for k, (ms, steps) in t["rows"].items():
            a = keys.setdefault(k, [0.0, 0.0])
            a[0] += ms / n
            a[1] += steps / n
    groups = collections.defaultdict(lambda: [0.0, 0.0])
    for k, (ms, steps) in keys.items():
        g = groups[group(k)]
        g[0] += ms
        g[1] += steps
    print("by group:")
    for g, (ms, steps) in sorted(groups.items(), key=lambda x: -x[1][0]):
        print(f"  {ms:6.2f} ms  {steps:8.1f} steps  {g}")
    print("rows:")
    for k, (ms, steps) in sorted(keys.items(), key=lambda x: -x[1][0])[:rows_wanted]:
        per = ms * 1000.0 / steps if steps else 0.0
        print(f"  {ms:6.3f} ms  {steps:7.1f} steps  {per:7.1f} us each  {k}")
