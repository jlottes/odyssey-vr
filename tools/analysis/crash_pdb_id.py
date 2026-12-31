import struct, sys
d = open(r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vrframework_crash.dmp", "rb").read()
sig, ver, nstreams, dir_rva = struct.unpack_from("<IIII", d, 0)
for i in range(nstreams):
    t, size, rva = struct.unpack_from("<III", d, dir_rva + 12 * i)
    if t != 4: continue
    n, = struct.unpack_from("<I", d, rva)
    for j in range(n):
        o = rva + 4 + 108 * j
        base, sz, chk, ts, name_rva = struct.unpack_from("<QIIII", d, o)
        ln, = struct.unpack_from("<I", d, name_rva)
        name = d[name_rva + 4: name_rva + 4 + ln].decode("utf-16le")
        if not name.lower().endswith("system32\\d3d11.dll"): continue
        cvsize, cvrva = struct.unpack_from("<II", d, o + 24 + 52)
        cv = d[cvrva: cvrva + cvsize]
        assert cv[:4] == b"RSDS"
        g = cv[4:20]
        d1, d2, d3 = struct.unpack("<IHH", g[:8])
        guid = "%08X%04X%04X%s" % (d1, d2, d3, g[8:].hex().upper())
        age, = struct.unpack("<I", cv[20:24])
        pdb = cv[24:].split(b"\0")[0].decode()
        vi = struct.unpack_from("<13I", d, o + 24)
        print(name, hex(base), hex(sz), "ts %x" % ts, pdb, guid + "%X" % age, "ver %d.%d.%d.%d" % (vi[2] >> 16, vi[2] & 0xffff, vi[3] >> 16, vi[3] & 0xffff))
