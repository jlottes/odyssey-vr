"""Reads vr_shader_dump\\all_shaders.bin (every shader the game created; see hooks/ShaderList.hpp),
turns each into a listing with the system's shader compiler library, and pulls out of each
listing: its constant buffers (names, members, offsets), which slot each is bound to, and which
parts of each buffer the code actually reads.

    python shaders.py build      make the listings and the summary (cache: listings.pkl next to the .bin)
    python shaders.py buffers    the constant buffers there are, their slots and sizes
    python shaders.py members <buffer name> [filter]   members of a buffer, and how many shaders read each
    python shaders.py shader <identifier>              one shader's listing
"""
import collections
import ctypes
import os
import pickle
import re
import struct
import sys

DUMP = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_shader_dump"
CACHE = os.path.join(os.environ.get("LOCALAPPDATA", "."), "anvilvr_analysis")


def read_bin(path=None):
    """Yields (kind, identifier, code)."""
    data = open(path or os.path.join(DUMP, "all_shaders.bin"), "rb").read()
    pos = 0
    while pos + 13 <= len(data):
        kind = chr(data[pos])
        ident, size = struct.unpack_from("<QI", data, pos + 1)
        pos += 13
        yield kind, ident, data[pos:pos + size]
        pos += size


_compiler = None


def disassemble(code):
    global _compiler
    if _compiler is None:
        _compiler = ctypes.WinDLL("d3dcompiler_47.dll")
        _compiler.D3DDisassemble.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint, ctypes.c_char_p, ctypes.POINTER(ctypes.c_void_p)]
        _compiler.D3DDisassemble.restype = ctypes.c_long
    blob = ctypes.c_void_p()
    if _compiler.D3DDisassemble(code, len(code), 0, None, ctypes.byref(blob)) < 0 or not blob:
        return None
    vtable = ctypes.cast(ctypes.cast(blob, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
    get_pointer = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(vtable[3])
    get_size = ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)(vtable[4])
    release = ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(vtable[2])
    text = ctypes.string_at(get_pointer(blob), get_size(blob)).rstrip(b"\0").decode("latin-1")
    release(blob)
    return text


MEMBER = re.compile(r"^//\s+(?P<type>[\w<>]+(?:\s+\w+)?)\s+(?P<name>\w+)(?P<array>(?:\[\d+\])*);\s*//\s*Offset:\s*(?P<offset>\d+)(?:\s+Size:\s*(?P<size>\d+))?(?P<unused>\s*\[unused\])?")
TYPE_SIZE = {"float": 4, "int": 4, "uint": 4, "bool": 4, "float2": 8, "float3": 12, "float4": 16, "int2": 8, "int3": 12, "int4": 16, "uint2": 8, "uint3": 12,
             "uint4": 16, "float4x4": 64, "float3x4": 48, "float4x3": 64, "float3x3": 44, "float2x4": 32}


def parse(text):
    """Returns dict(buffers={name: [(member, offset, type, array)]}, slots={name: slot}, reads={slot: set(register)},
    textures={name: slot}, dynamic={slot})."""
    buffers, slots, textures = {}, {}, {}
    lines = text.split("\n")
    i = 0
    while i < len(lines):
        m = re.match(r"^// cbuffer (\w+)", lines[i])
        if m:
            name, members, prefix = m.group(1), [], ""
            i += 1
            while i < len(lines) and not re.match(r"^// }\s*$", lines[i]):
                mm = MEMBER.match(lines[i])
                if mm and mm.group("offset") != "4294967292":
                    members.append((mm.group("name"), int(mm.group("offset")), mm.group("type").split()[-1], mm.group("array") or ""))
                i += 1
            # members of a struct are listed with offsets inside the struct; the struct variable
            # itself follows them with its own offset (0 in this game) - drop that entry
            buffers[name] = [x for x in members if not x[2].endswith("_Constants")]
        m = re.match(r"^// (\w+)\s+(cbuffer|texture|sampler|UAV|tbuffer)\s+\S+\s+\S+\s+(cb|t|s|u)(\d+)\s+\d+", lines[i]) if i < len(lines) else None
        if m:
            if m.group(2) == "cbuffer":
                slots[m.group(1)] = int(m.group(4))
            elif m.group(2) == "texture":
                textures[m.group(1)] = int(m.group(4))
        i += 1
    reads, dynamic = collections.defaultdict(set), set()
    for m in re.finditer(r"\bcb(\d+)\[([^\]]+)\]", text):
        slot, index = int(m.group(1)), m.group(2).strip()
        if index.isdigit():
            reads[slot].add(int(index))
        else:
            dynamic.add(slot)
            k = re.search(r"\+\s*(\d+)$", index)
            if k:
                reads[slot].add(int(k.group(1)))
    return {"buffers": buffers, "slots": slots, "reads": {k: sorted(v) for k, v in reads.items()}, "textures": textures, "dynamic": sorted(dynamic)}


def build():
    os.makedirs(CACHE, exist_ok=True)
    out = {}
    listings = open(os.path.join(CACHE, "listings.txt"), "w", encoding="latin-1")
    failed = 0
    for kind, ident, code in read_bin():
        text = disassemble(code)
        if text is None:
            failed += 1
            continue
        info = parse(text)
        info["kind"], info["size"] = kind, len(code)
        out[ident] = info
        listings.write(f"\n===== {kind} {ident:016x} bytes {len(code)} =====\n{text}\n")
    listings.close()
    pickle.dump(out, open(os.path.join(CACHE, "shaders.pkl"), "wb"))
    kinds = collections.Counter(v["kind"] for v in out.values())
    print(f"{len(out)} shaders listed ({dict(kinds)}), {failed} could not be listed; cache in {CACHE}")
    return out


def load():
    return pickle.load(open(os.path.join(CACHE, "shaders.pkl"), "rb"))


def member_at(members, offset):
    """The member that covers a byte offset: (name, offset inside it)."""
    best = None
    for name, off, typ, arr in members:
        if off <= offset and (best is None or off > best[1]):
            best = (name, off, typ, arr)
    return best


if __name__ == "__main__":
    cmd = sys.argv[1] if len(sys.argv) > 1 else "buffers"
    if cmd == "build":
        build()
    elif cmd == "buffers":
        sh = load()
        table = collections.defaultdict(lambda: collections.Counter())
        sizes = collections.defaultdict(int)
        for v in sh.values():
            for name, members in v["buffers"].items():
                table[name][(v["kind"], v["slots"].get(name, -1))] += 1
                if members:
                    last = max(members, key=lambda x: x[1])
                    sizes[name] = max(sizes[name], last[1] + TYPE_SIZE.get(last[2], 16))
        for name, c in sorted(table.items(), key=lambda kv: -sum(kv[1].values()))[:60]:
            print(f"{name:42s} about {sizes[name]:5d} bytes   " + ", ".join(f"{k}:cb{s} x{n}" for (k, s), n in sorted(c.items())))
    elif cmd == "members":
        sh = load()
        name, flt = sys.argv[2], (sys.argv[3].lower() if len(sys.argv) > 3 else "")
        # the fullest version of the layout, and how many shaders read each member
        best = max((v["buffers"][name] for v in sh.values() if name in v["buffers"]), key=len)
        used = collections.Counter()
        for v in sh.values():
            if name not in v["buffers"] or name not in v["slots"]:
                continue
            seen = set()
            for reg in v["reads"].get(v["slots"][name], []):
                m = member_at(v["buffers"][name], reg * 16)
                if m:
                    seen.add((m[0], v["kind"]))
            used.update(seen)
        for mname, off, typ, arr in sorted(best, key=lambda x: x[1]):
            if flt and flt not in mname.lower():
                continue
            by = ", ".join(f"{k} x{used[(mname, k)]}" for k in "vpcghd" if used[(mname, k)])
            print(f"{off:5d}  {typ:10s} {mname + arr:44s} {by}")
    elif cmd == "shader":
        want = sys.argv[2].lower()
        text = open(os.path.join(CACHE, "listings.txt"), encoding="latin-1").read()
        a = text.find(f" {want} bytes")
        a = text.rfind("\n=====", 0, a)
        b = text.find("\n=====", a + 10)
        print(text[a:b])
