# Where does the game take the mouse to be, in a menu it lays over the world (on the HUD's panel)?
#
# The game is up with the simulated headset, the save is loaded and the character stands where a
# key opens such a menu (25 Dec: "Manual Save 12", a message board, key E). For each HUD size asked
# for, this opens the menu, puts Windows' pointer at many places with the test rig ("pointer",
# "probe": TestRig.cpp) and reads from vrframework.log which row of the menu the game lit at each.
# A lit row is a box of changed pixels in the panel's picture; the place of the pointer that lit
# it, set against the place the row is drawn at, gives the rule:
#
#     the game's place = middle + gain x (Windows' pointer - middle), across and down
#
#   python pointer_map.py [-key e] [-check] [width,height ...]
#       width,height: HUD size settings in thousandths (798,558); none: as they are set.
#       -check: after measuring, pictures of the panel with the pointer as the mod draws it by
#               its own rule are kept (vr_capture\hud_probe<n>_*; tools\analysis\hud_panel.py
#               makes a PNG of one).
import os, re, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
GAME = r'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey'
LOG = os.path.join(GAME, 'vrframework.log')
RIG = os.path.join(tempfile.gettempdir(), 'anvilvr_runs', 'pointer_map.rig')
WAIT = 9  # engine frames between putting the pointer somewhere and looking


def ps(script, *args, timeout=900):
    r = subprocess.run(['powershell', '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', os.path.join(HERE, script), *map(str, args)],
                       capture_output=True, text=True, timeout=timeout)
    return r.stdout.strip()


def log_lines(start=0):
    with open(LOG, encoding='utf-8', errors='replace') as f:
        return f.read().splitlines()[start:]


def rig(lines, wait=400):
    start = len(log_lines())
    with open(RIG, 'w', newline='\r\n') as f:
        f.write('\n'.join(lines) + '\n')
    out = ps('rig_more.ps1', '-rig', RIG, '-wait', wait)
    if 'finished: True' not in out:
        print('   the rig script did not finish:', out)
    return log_lines(start)


def probes(lines):
    """[(x, y, boxes)] for each probe answered; a box is (left, right, top, bottom, pixels)."""
    asked, out = {}, []
    for l in lines:
        m = re.search(r"\[Rig\] probe (\d+) asked.*?at (-?\d+), (-?\d+) of", l)
        if m:
            asked[int(m.group(1))] = (int(m.group(2)), int(m.group(3)))
        m = re.search(r"\[Rig\] probe (\d+): the panel's picture differs from the reference in (\d+) pixels, \d+ boxes:(.*)", l)
        if m and int(m.group(1)) in asked:
            boxes = [tuple(map(int, b)) for b in re.findall(r'\[columns (\d+)-(\d+) rows (\d+)-(\d+): (\d+)\]', m.group(3))]
            out.append((*asked[int(m.group(1))], boxes))
    return out


def row_of(boxes, part):
    """The lit row among the boxes: as high as a row of the list is for this HUD height, and wide."""
    ph = part[3]
    rows = [b for b in boxes if 0.055 * ph <= b[3] - b[2] + 1 <= 0.11 * ph and 0.3 * ph <= b[1] - b[0] + 1 <= 0.9 * ph and b[4] >= 300]
    return max(rows, key=lambda b: b[4]) if len(rows) >= 1 else None


def line(points, ref):
    script = ['pointer %d %d' % ref, 'wait 20', 'probe ref', 'wait 3']
    for x, y in points:
        script += ['pointer %d %d' % (x, y), 'wait %d' % WAIT, 'probe']
    return script


def fit(pairs):
    """Least squares p = a + k m; returns k and the middle (where p = m)."""
    n = len(pairs)
    mm = sum(m for m, p in pairs) / n
    pm = sum(p for m, p in pairs) / n
    k = sum((m - mm) * (p - pm) for m, p in pairs) / max(1e-9, sum((m - mm) ** 2 for m, p in pairs))
    a = pm - k * mm
    return k, (a / (1 - k) if abs(1 - k) > 1e-3 else float('nan'))


def measure(size, key, check):
    print('HUD size', size if size else 'as set')
    pre = ['gain 1000 1000']
    if size:
        pre += ['hud %d %d' % size]
    rig(pre + ['wait 90', 'log pointer map: menu to be opened'], 60)
    start = len(log_lines())
    ps('drive.ps1', 'focus')
    ps('drive.ps1', 'key', key, 120, 1)
    time.sleep(4)
    part = None
    for l in log_lines(start):
        m = re.search(r'the panel shows the part \((-?\d+), (-?\d+)\) (\d+) x (\d+)', l)
        if m:
            part = tuple(map(int, m.groups()))
    if not part:
        print('   the game did not show its pointer with the world in view: no menu?')
        return None
    px, py, pw, ph = part
    cx, cy = px + pw / 2, py + ph / 2
    ref = (int(cx + 0.3 * pw), max(py - 80, 300))
    print('   the panel shows the part', part)

    # 1a: across, at several heights, until a row lights.
    hot = []
    for dy in (-5, 12, -0.15 * ph, 0.15 * ph, -0.3 * ph, 0.3 * ph):
        y = int(cy + dy)
        xs = [int(px + 4 + i * (pw - 8) / 89) for i in range(90)]
        got = probes(rig(line([(x, y) for x in xs], ref)))
        hot = [(x, row_of(b, part)) for x, _, b in got if row_of(b, part)]
        print('   across at y %d: %d of %d places lit a row' % (y, len(hot), len(got)))
        if len(hot) >= 2:
            break
    if len(hot) < 2:
        print('   no row lit anywhere: nothing measured')
        return None
    x_mid = (hot[0][0] + hot[-1][0]) // 2
    y_line = y
    x_step = (pw - 8) / 89

    # 1b: down, coarse.
    ys = [int(py + 2 + i * (ph - 4) / 99) for i in range(100)]
    got = probes(rig(line([(x_mid, yy) for yy in ys], ref)))
    lit = [(yy, row_of(b, part)) for _, yy, b in got if row_of(b, part)]
    print('   down at x %d: %d of %d places lit a row' % (x_mid, len(lit), len(got)))
    if len(lit) < 2:
        return None
    y_step = (ph - 4) / 99
    y0, y1 = lit[0][0], lit[-1][0]

    # 2: fine. Down through all rows; across at the two ends.
    step = max(1, round((y1 - y0 + 2 * y_step) / 200))
    ys = list(range(int(y0 - y_step - 3), int(y1 + y_step + 4), step))
    got = probes(rig(line([(x_mid, yy) for yy in ys], ref), 600))
    fine = [(yy, row_of(b, part)) for _, yy, b in got]
    rows = {}
    for yy, r in fine:
        if r:
            # (The same row's box comes out a pixel higher or lower now and then.)
            same = [k for k in rows if abs(k[0] - r[2]) <= 5]
            rows.setdefault(same[0] if same else (r[2], r[3]), []).append(yy)
    order = sorted(rows)
    pairs = []
    for a, b in zip(order, order[1:]):
        pairs.append(((max(rows[a]) + min(rows[b])) / 2, (a[1] + b[0]) / 2))
    ends = [(min(rows[order[0]]) - step / 2, order[0][0]), (max(rows[order[-1]]) + step / 2, order[-1][1])]
    print('   rows lit (drawn rows top-bottom: pointer from-to):', '; '.join('%d-%d: %d-%d' % (r[0], r[1], min(rows[r]), max(rows[r])) for r in order))
    ky, my = fit(pairs) if len(pairs) >= 2 else fit(ends)
    ky_ends, my_ends = fit(ends)
    panes = [(yy, max(b, key=lambda q: q[4])) for (_, yy, b), (_, r) in zip(got, fine) if r and b]
    y_in = (min(rows[order[len(order) // 2]]) + max(rows[order[len(order) // 2]])) // 2

    xl, xr = hot[0][0], hot[-1][0]
    xs = list(range(int(xl - x_step - 3), int(xl + 4))) + list(range(int(xr - 3), int(xr + x_step + 4)))
    got = probes(rig(line([(x, y_in) for x in xs], ref), 600))
    litx = [(x, row_of(b, part)) for x, _, b in got if row_of(b, part)]
    if len(litx) >= 2:
        box = litx[len(litx) // 2][1]
        edges = [(litx[0][0] - 0.5, box[0]), (litx[-1][0] + 0.5, box[1])]
        # From the row's left edge alone, about the part's middle: the row answers a little beyond
        # its right edge (9 to 18 pixels of the picture on 25 Dec), and that edge is near the middle.
        kx, mx = (box[0] - cx) / (litx[0][0] - 0.5 - cx), cx
        kx_both, mx_both = fit(edges)
        print('   across at y %d: lit from %d to %d; the row is drawn at columns %d-%d (from both edges: gain %.4f, middle %.1f)'
              % (y_in, litx[0][0], litx[-1][0], box[0], box[1], kx_both, mx_both))
    else:
        kx, mx = float('nan'), float('nan')
    print('   RESULT part %s  gain across %.4f (middle %.1f; the part\'s %.1f)  down %.4f (middle %.1f; the part\'s %.1f); down from the outer edges alone %.4f (middle %.1f)'
          % (part, kx, mx, cx, ky, my, cy, ky_ends, my_ends))
    if panes:
        print('   the largest box (the details pane) at the first and last lit place: pointer y %d: rows %d-%d; pointer y %d: rows %d-%d'
              % (panes[0][0], panes[0][1][2], panes[0][1][3], panes[-1][0], panes[-1][1][2], panes[-1][1][3]))

    if check and kx == kx:
        # The mod draws the pointer by its own rule ("gain 0 0"): is its tip inside the row the
        # game lights? (The pictures kept show it; the sum here is by the gain just measured.)
        pts = [(int(litx[len(litx) // 2][0]), (min(rows[r]) + max(rows[r])) // 2) for r in (order[0], order[len(order) // 2], order[-1])]
        script = ['gain 0 0', 'pointer %d %d' % ref, 'wait 20', 'probe ref', 'wait 3']
        for x, yy in pts:
            script += ['pointer %d %d' % (x, yy), 'wait %d' % (WAIT + 6), 'probe save', 'wait 6']
        got = probes(rig(script, 120))
        for (x, yy, b) in got:
            r = row_of(b, part)
            dx, dy = cx + kx * (x - cx), cy + ky * (yy - cy)
            print('   check: Windows\' pointer %d, %d; drawn at %.0f, %.0f; lit row columns %s rows %s: %s'
                  % (x, yy, dx, dy, r and '%d-%d' % r[:2], r and '%d-%d' % r[2:4], 'INSIDE' if r and r[0] <= dx <= r[1] and r[2] <= dy <= r[3] else 'NOT inside'))
    ps('drive.ps1', 'key', 'esc', 120, 1)
    time.sleep(3)
    return part, kx, ky


def main():
    args = sys.argv[1:]
    key = 'e'
    if '-key' in args:
        i = args.index('-key')
        key = args[i + 1]
        del args[i:i + 2]
    check = '-check' in args
    sizes = [tuple(map(int, a.split(','))) for a in args if ',' in a] or [None]
    results = [(s, measure(s, key, check)) for s in sizes]
    rig(['hud 0 0', 'gain 0 0', 'wait 30'], 60)
    for s, r in results:
        print(s, r)


if __name__ == '__main__':
    main()
