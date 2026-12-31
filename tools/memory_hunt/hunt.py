"""Looks for the places of marked people in the running game's memory. READS ONLY: the process is
opened without the right to write.

  hunt.py ref <vr_capture folder> <out.json>        where the marked people are in the game's world, from
                                                    a saved set of both eyes ("both" of the test rig)
  hunt.py scan <pid> <ref.json> <out.npz>           every three numbers in memory that are such a place
  hunt.py keep <pid> <ref.json> <in.npz> <out.npz>  which of those are still there (after things moved)
  hunt.py who <pid> <in.npz> [n]                    what holds them: the object's class and who points to it
  hunt.py marks <pid>                               the object markers' targets, by their class (what this
                                                    search found on 30 Dec 2026, game version 1.5.6)

The game (as GameCamera.cpp found): an object begins with a pointer to its class's description inside
ACOdyssey.exe, the same in every run but for where the program was loaded.
"""
import ctypes as C, ctypes.wintypes as W, json, struct, sys
from concurrent.futures import ThreadPoolExecutor
import numpy as np

np.set_printoptions(suppress=True, precision=3, linewidth=200)
CHUNK, OVER = 32 << 20, 64


class MBI(C.Structure):
    _fields_ = [("base", C.c_ulonglong), ("alloc", C.c_ulonglong), ("aprot", W.DWORD), ("part", W.WORD), ("size", C.c_ulonglong), ("state", W.DWORD),
                ("prot", W.DWORD), ("type", W.DWORD)]


k32 = C.WinDLL("kernel32", use_last_error=True)
k32.OpenProcess.restype = W.HANDLE
k32.VirtualQueryEx.argtypes = [W.HANDLE, C.c_ulonglong, C.POINTER(MBI), C.c_size_t]
k32.VirtualQueryEx.restype = C.c_size_t
k32.ReadProcessMemory.argtypes = [W.HANDLE, C.c_ulonglong, C.c_void_p, C.c_size_t, C.POINTER(C.c_size_t)]


class Game:
    def __init__(self, pid):
        self.h = k32.OpenProcess(0x0410, False, int(pid))  # PROCESS_QUERY_INFORMATION | PROCESS_VM_READ
        if not self.h:
            sys.exit("cannot open process %s: error %d" % (pid, C.get_last_error()))
        self.regions, self.image = [], None
        a, m = 0x10000, MBI()
        while a < 0x7FFFFFFF0000 and k32.VirtualQueryEx(self.h, a, C.byref(m), C.sizeof(m)):
            if m.state == 0x1000 and not m.prot & 0x501 and m.prot & 0xEE:  # committed, readable, no guard, not the graphics card's (slow to read)
                self.regions.append((m.base, m.size, m.type, m.prot))
            a = m.base + m.size
        psapi = C.WinDLL("psapi")
        mods, need = (W.HMODULE * 1)(), W.DWORD()
        if psapi.EnumProcessModulesEx(W.HANDLE(self.h), mods, C.sizeof(mods), C.byref(need), 3):
            base = mods[0]
            self.image = (base, base + max(r[0] + r[1] - base for r in self.regions if r[2] == 0x1000000 and base <= r[0] < base + (1 << 30)))

    def read(self, a, n):
        buf, got = C.create_string_buffer(n), C.c_size_t()
        k32.ReadProcessMemory(self.h, a, buf, n, C.byref(got))
        return buf.raw[:got.value]

    def chunks(self):
        for base, size, kind, prot in self.regions:
            if kind == 0x20000 or prot & 0xCC:  # private memory, and what can be written of the rest
                for o in range(0, size, CHUNK):
                    yield base + o, min(CHUNK + OVER, size - o)

    def everywhere(self, visit, threads=4):
        """visit(address, bytes as an array) for all of it; what the visits return, joined."""
        def one(c):
            buf, got = np.empty(c[1], np.uint8), C.c_size_t()
            k32.ReadProcessMemory(self.h, c[0], buf.ctypes.data, c[1], C.byref(got))
            return visit(c[0], buf[:got.value & ~7]) if got.value >= 64 else []
        with ThreadPoolExecutor(threads) as pool:
            return [x for part in pool.map(one, self.chunks()) for x in part]


# ---- where the people are, from a saved set

def camera(folder):
    import glob
    raw, p, found = open(glob.glob(folder + r"\twin_uses_*.bin")[0], "rb").read(), 0, []
    while p + 12 <= len(raw):
        _, size = struct.unpack_from("<QI", raw, p)
        if size == 2048:
            f = np.frombuffer(raw, np.float32, 512, p + 12)
            if 0.05 < f[111] < 1 and 0.2 < f[100] < 3 and np.abs(f[4:7]).min() > 1 and abs(np.linalg.norm(f[[20, 24, 28]]) - 1) < 1e-3:
                found.append(f.astype(np.float64))
        p += 12 + size
    f = np.median(np.array(found), 0)
    return f


def reference(folder):
    import glob
    f = camera(folder)
    eye, axes = f[[23, 27, 31]], np.array([f[[20, 24, 28]], f[[21, 25, 29]], f[[22, 26, 30]]])  # right, up, back
    W_, H_, DW = 2624, 2752, 2100
    deep = sorted(glob.glob(folder + r"\twincmp*_2100x*_fmt19_a.bin"))
    DH = int(deep[0].split("2100x")[1].split("_")[0])
    load = lambda n: np.fromfile(n, np.uint8)[:DW * DH * 8].reshape(DH, DW, 8)
    z = lambda a: a[..., :4].copy().view(np.float32)[..., 0]
    scene, people = load(deep[0]), load(deep[-1])
    hud = np.fromfile(folder + r"\hud_last_colour_2624x2752_fmt28.bin", np.uint8)[:W_ * H_ * 4].reshape(H_, W_, 4).max(2) > 2
    ray = lambda x, y: np.array([(2 * x / W_ - 1) / f[100], (1 - 2 * y / H_) / f[105], -1.0]) @ axes  # (one metre deep)
    game = eye + 0.0321 * axes[0]  # the game's own camera, the simulated head being straight: half the eyes' distance to the right
    marks, left = [], hud.copy()
    while left.any():
        y, x = [int(v[0]) for v in np.nonzero(left)]
        part = left[max(y - 4, 0):y + 60, max(x - 60, 0):x + 60]
        ys, xs = np.nonzero(part)
        marks.append((max(x - 60, 0) + (xs.min() + xs.max() + 1) / 2, max(y - 4, 0) + (ys.min() + ys.max() + 1) / 2))
        part[:] = False
    out = []
    zs, zp, living = z(scene), z(people), (scene[..., 4] & 0x42) == 0x42
    for x, y in marks:
        u, v = int(x * DW / W_), int(y * DH / H_)
        box = np.s_[v:v + 60, max(u - 20, 0):u + 20]
        for what, d in (("outlined", zp[box][zp[box] > 0]), ("in view", zs[box][living[box] & (zs[box] < f[111] / 5)])):
            if len(d) > 20:
                m = float(f[111] / np.median(d))
                r = ray(x, y)
                p = game + r * m
                out.append({"what": what, "pixel": [x, y], "metres": m, "place": p.tolist(), "ray": (r / np.linalg.norm(r)).tolist()})
                break
    return {"eye": eye.tolist(), "game": game.tolist(), "marks": marks, "people": out}


# ---- memory

def near(a, people, back=2.0, side=0.8):
    """Of these places (n x 3), which are at the people? Person's number or -1, and how far beside the line from the camera."""
    who, beside = np.full(len(a), -1), np.zeros(len(a))
    for i, q in enumerate(people):
        d = a - np.array(q["place"])
        flat = np.array(q["ray"][:2]) / np.linalg.norm(q["ray"][:2])
        s = np.abs(d[:, 0] * flat[1] - d[:, 1] * flat[0])
        ok = (s < side) & (np.abs(d[:, :2] @ flat) < back) & (d[:, 2] > -3.0) & (d[:, 2] < 1.0)
        who[ok], beside[ok] = i, s[ok]
    return who, beside


def scan(game, people):
    def visit(at, raw):
        out = []
        for t, n in ((np.float32, 4), (np.float64, 8)):
            v = raw[:len(raw) // n * n].view(t)
            with np.errstate(all="ignore"):
                for q in people:
                    i = np.nonzero(np.abs(v[:-2] - q["place"][0]) < 2.5)[0]
                    i = i[(np.abs(v[i + 1] - q["place"][1]) < 2.5) & (np.abs(v[i + 2] - q["place"][2]) < 3.5) & (i * n < CHUNK)]
                    out += [(at + int(k) * n, n, float(v[k]), float(v[k + 1]), float(v[k + 2])) for k in i]
        return out
    found = game.everywhere(visit)
    a = np.array(sorted(set(found)), dtype=[("at", "u8"), ("n", "i4"), ("x", "f8"), ("y", "f8"), ("z", "f8")])
    return a


def summary(a, people):
    p = np.stack([a["x"], a["y"], a["z"]], 1) if len(a) else np.zeros((0, 3))
    who, beside = near(p, people)
    for i, q in enumerate(people):
        k = who == i
        print("%s, %.1f m away, about %s: %d places in memory (%d as 8-byte numbers), %d within 5 cm of the marker's line" %
              (q["what"], q["metres"], np.array(q["place"]), k.sum(), (k & (a["n"] == 8)).sum(), (k & (beside < 0.05)).sum()))
        c = {}
        for v in p[k]:
            c[tuple(np.round(v, 2))] = c.get(tuple(np.round(v, 2)), 0) + 1
        for v, m in sorted(c.items(), key=lambda e: -e[1])[:12]:
            print("     %5d x %s" % (m, np.array(v)))
    return who, beside


def who_holds(game, a, top=40):
    lo, hi = game.image
    at = np.array(sorted(set(int(v) for v in a["at"])), np.uint64)
    # The object each place is in: the nearest address before it, at most 0x600 back, that holds a pointer into the program's image.
    held = {}
    for x in at:
        start = int(x) & ~7
        raw = game.read(start - 0x600, 0x608)
        q = np.frombuffer(raw[:len(raw) & ~7], np.uint64)
        k = np.nonzero((q >= lo) & (q < hi))[0]
        if len(raw) == 0x608 and len(k):
            b = start - 0x600 + int(k[-1]) * 8
            held[int(x)] = (b, int(q[k[-1]]) - lo)
    starts = np.array(sorted(set(b for b, _ in held.values())), np.uint64)

    def visit(p, raw):
        v = raw.view(np.uint64)
        if not len(starts):
            return []
        i = np.minimum(np.searchsorted(starts, v), len(starts) - 1)
        k = np.nonzero(starts[i] == v)[0]
        return [(int(v[j]), p + int(j) * 8) for j in k if j * 8 < CHUNK]
    to = {}
    for s, p in game.everywhere(visit):
        to.setdefault(s, set()).add(p)
    kinds = {}
    for x, (b, c) in held.items():
        kinds.setdefault((c, x - b), []).append((x, b))
    val = {int(r["at"]): (r["x"], r["y"], r["z"]) for r in a}
    print("%d places, %d in something with a class; %d kinds of holder" % (len(at), len(held), len(kinds)))
    for (c, o), l in sorted(kinds.items(), key=lambda e: len(e[1]))[:top]:
        x, b = l[0]
        print("  exe+%08x at +0x%03x: %3d of them; e.g. object %x holds %s; pointed to from %d places %s" %
              (c, o, len(l), b, np.array(val[x]), len(to.get(b, ())), " ".join("%x" % q for q in sorted(to.get(b, ()))[:4])))


MARK = 0x442F388  # the class: an object marker's hold on what it marks


def marks(game):
    want = np.uint64(game.image[0] + MARK)
    found = sorted(set(game.everywhere(lambda at, raw: [at + int(i) * 8 for i in np.nonzero(raw.view(np.uint64) == want)[0] if i * 8 < CHUNK])))
    print(len(found), "of them; those in use:")
    for x in found:
        b = game.read(x, 0x180)
        if len(b) == 0x180 and any(struct.unpack_from("<3f", b, 0x110)):
            f = lambda o, n: np.array(struct.unpack_from("<%df" % n, b, o))
            print("  %x target %s = place + %s + %.2f up; hung %.2f m from the camera" % (x, f(0x110, 3), f(0x100, 3), f(0xD8, 1)[0], f(0x160, 1)[0]))


if __name__ == "__main__":
    op, args = sys.argv[1], sys.argv[2:]
    if op == "ref":
        r = reference(args[0])
        json.dump(r, open(args[1], "w"), indent=1)
        print("eye", np.array(r["eye"]), "markers at", r["marks"])
        for q in r["people"]:
            print(q["what"], "%.1f m" % q["metres"], np.array(q["place"]))
    else:
        g = Game(args[0])
        print("reading %.1f GB, program at %x-%x" % (sum(s for _, s, k, p in g.regions if k == 0x20000 or p & 0xCC) / 2**30, *(g.image or (0, 0))))
        if op == "scan":
            people = json.load(open(args[1]))["people"]
            a = scan(g, people)
            w, b = summary(a, people)
            np.savez(args[2], a=a[w >= 0], who=w[w >= 0], beside=b[w >= 0])
        elif op == "keep":
            people, old = json.load(open(args[1]))["people"], np.load(args[2])["a"]
            new = old.copy()
            ok = np.zeros(len(old), bool)
            for i, r in enumerate(old):
                raw = g.read(int(r["at"]), int(r["n"]) * 3)
                if len(raw) == r["n"] * 3:
                    new[i]["x"], new[i]["y"], new[i]["z"] = np.frombuffer(raw, np.float32 if r["n"] == 4 else np.float64)
                    ok[i] = True
            new = new[ok]
            w, b = summary(new, people)
            np.savez(args[3], a=new[w >= 0], who=w[w >= 0], beside=b[w >= 0])
        elif op == "marks":
            marks(g)
        elif op == "who":
            who_holds(g, np.load(args[1])["a"], int(args[2]) if len(args) > 2 else 40)
