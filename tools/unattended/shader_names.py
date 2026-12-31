"""What a shader is, by the names it carries: reads vr_shader_dump\\all_shaders.bin (records: kind,
uint64 FNV-1a of the code, uint32 size, the code) and prints, for each identifier given (16 hex
digits; or every identifier found in a text file such as profile_table.py's output), its kind,
size and the names in its description (constant buffers, their members, textures).
usage: shader_names.py <hex or file> ..."""
import re, struct, sys, os

DUMP = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_shader_dump\all_shaders.bin"

def load():
    data = open(DUMP, "rb").read()
    out, p = {}, 0
    while p + 13 <= len(data):
        kind = chr(data[p])
        ident, size = struct.unpack_from("<QI", data, p + 1)
        out.setdefault(ident, (kind, data[p + 13:p + 13 + size]))
        p += 13 + size
    return out

def names(code):
    # DXBC: header 32 bytes, then chunk count and offsets; the RDEF chunk holds the names.
    if code[:4] != b"DXBC":
        return []
    count = struct.unpack_from("<I", code, 28)[0]
    for i in range(count):
        off = struct.unpack_from("<I", code, 32 + 4 * i)[0]
        tag, size = code[off:off + 4], struct.unpack_from("<I", code, off + 4)[0]
        if tag == b"RDEF":
            body = code[off + 8:off + 8 + size]
            found = [s.decode() for s in re.findall(rb"[A-Za-z_][A-Za-z0-9_\[\]\.]{2,}", body)]
            seen, out = set(), []
            for s in found:
                if s not in seen and not s.startswith("Microsoft") and s not in ("HLSL", "Shader", "Compiler", "RD11"):
                    seen.add(s)
                    out.append(s)
            return out
    return []

wanted = []
for a in sys.argv[1:]:
    if os.path.isfile(a):
        for h in re.findall(r"\b[0-9a-f]{16}\b", open(a, encoding="utf-8", errors="replace").read()):
            if h not in wanted and h != "0" * 16:
                wanted.append(h)
    else:
        wanted.append(a.lower())
shaders = load()
print(f"{len(shaders)} shaders in the dump")
for h in wanted:
    s = shaders.get(int(h, 16))
    if s is None:
        print(f"{h}: not in the dump")
        continue
    n = names(s[1])
    print(f"{h}: {s[0]} {len(s[1])} bytes: {' '.join(n[:int(os.environ.get('NAMES', '28'))])}")
