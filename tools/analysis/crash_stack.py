import struct, sys, bisect, re

dump = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vrframework_crash.dmp"
mapfile = r"build\bin\Odyssey\dxgi.map"  # (from the repository's folder; of the very build that crashed)
d = open(dump, "rb").read()
sig, ver, nstreams, dir_rva = struct.unpack_from("<IIII", d, 0)
assert sig == 0x504D444D
streams = {}
for i in range(nstreams):
    t, size, rva = struct.unpack_from("<III", d, dir_rva + 12 * i)
    streams[t] = (size, rva)

def wstr(rva):
    n, = struct.unpack_from("<I", d, rva)
    return d[rva + 4: rva + 4 + n].decode("utf-16le")

modules = []
size, rva = streams[4]
n, = struct.unpack_from("<I", d, rva)
for i in range(n):
    o = rva + 4 + 108 * i
    base, sz, chk, ts, name_rva = struct.unpack_from("<QIIII", d, o)
    modules.append((base, sz, wstr(name_rva)))
modules.sort()

def describe(a):
    for base, sz, name in modules:
        if base <= a < base + sz:
            return name, a - base
    return None, 0

# map file
syms = []
pref = None
for line in open(mapfile, "r", errors="replace"):
    m = re.match(r"\s*Preferred load address is ([0-9a-fA-F]+)", line)
    if m:
        pref = int(m.group(1), 16)
    m = re.match(r"\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})\s", line)
    if m:
        syms.append((int(m.group(2), 16) - pref, m.group(1)))
syms.sort()
keys = [s[0] for s in syms]

def sym(off):
    i = bisect.bisect_right(keys, off) - 1
    if i < 0:
        return "?"
    return "%s+0x%x" % (syms[i][1], off - syms[i][0])

ours = [m for m in modules if m[2].lower().endswith("odyssey\\dxgi.dll")]
print("our module:", [(hex(b), hex(s), n) for b, s, n in ours])

size, rva = streams[6]
tid, _al, code, flags, rec, addr, nparam, _al2 = struct.unpack_from("<IIIIQQII", d, rva)
info = struct.unpack_from("<15Q", d, rva + 40)
ctx_size, ctx_rva = struct.unpack_from("<II", d, rva + 40 + 120)
print("exception thread", tid, "code %x" % code, "addr", describe(addr), "info", [hex(x) for x in info[:nparam]])
regs = "rax rcx rdx rbx rsp rbp rsi rdi r8 r9 r10 r11 r12 r13 r14 r15 rip".split()
vals = struct.unpack_from("<17Q", d, ctx_rva + 0x78)
ctx = dict(zip(regs, vals))
print(" ".join("%s=%x" % (k, v) for k, v in ctx.items()))

# memory ranges
ranges = []
if 5 in streams:
    size, rva = streams[5]
    n, = struct.unpack_from("<I", d, rva)
    for i in range(n):
        start, sz, r = struct.unpack_from("<QII", d, rva + 4 + 16 * i)
        ranges.append((start, sz, r))
if 9 in streams:
    size, rva = streams[9]
    n, base_rva = struct.unpack_from("<QQ", d, rva)
    r = base_rva
    for i in range(n):
        start, sz = struct.unpack_from("<QQ", d, rva + 16 + 16 * i)
        ranges.append((start, sz, r))
        r += sz

def read(a, n):
    for start, sz, r in ranges:
        if start <= a and a + n <= start + sz:
            return d[r + (a - start): r + (a - start) + n]
    return None

# threads
size, rva = streams[3]
n, = struct.unpack_from("<I", d, rva)
for i in range(n):
    o = rva + 4 + 48 * i
    t, susp, pc, pr, teb, sstart, ssize, srva, csize, crva = struct.unpack_from("<IIIIQQIIII", d, o)
    if t != tid:
        continue
    print("stack of thread", t, "from %x size %x" % (sstart, ssize))
    rsp = ctx["rsp"]
    limit = int(sys.argv[1]) if len(sys.argv) > 1 else 400
    for k in range(0, limit):
        a = rsp + 8 * k
        if a + 8 > sstart + ssize:
            break
        bb = read(a, 8)
        if bb is None:
            print('  (stack memory missing at %x)' % a)
            break
        v, = struct.unpack('<Q', bb)
        name, off = describe(v)
        if name is None:
            continue
        short = name.split("\\")[-1]
        extra = ""
        if ours and ours[0][0] <= v < ours[0][0] + ours[0][1]:
            extra = "  OURS " + sym(off)
        elif short.lower() not in ("d3d11.dll", "acodyssey.exe", "dxgi.dll", "nvwgf2umx.dll") and "nvwgf" not in short.lower():
            continue
        print("  [%3d] %s+0x%x%s" % (k, short, off, extra))

# what the registers point at
for r_ in ("rax", "rbx", "rcx", "rsi", "rdi"):
    b = read(ctx[r_], 64)
    if b:
        q = struct.unpack("<8Q", b)
        print(r_, "->", " ".join(("%x" % x) + (("(" + describe(x)[0].split("\\")[-1] + "+%x)" % describe(x)[1]) if describe(x)[0] else "") for x in q))
