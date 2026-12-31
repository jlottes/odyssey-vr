"""What a crash dump of the mod says, without a debugger.

    python dump_fault.py <vrframework_crash.dmp> [module, default dxgi.dll]

Prints the exception, every register (the log has only eight of them), the bytes of code the
dump keeps around the faulting instruction (256 of them: enough to read which loop it was, and
to find the same bytes in a DLL built from the same source), and the stack's addresses that lie
in the mod's DLL.

How the crash of 26 Dec 2026 08:22 was read with it: the bytes at the fault were
`f2 0f 10 0c 81` (movsd xmm1, [rcx + rax*4]) with rax = ffffffff, after `41 8b 00`
(mov eax, [r8]) with r8 four bytes before r14: the last element of a list of 32-bit numbers
used as an index into 4-byte values, then a comparison with 1.0e6. That is the loop over the
light list's records in SceneTwin.cpp's fill_for_other_eye.
"""
import struct
import sys


def main():
    path = sys.argv[1]
    module = (sys.argv[2] if len(sys.argv) > 2 else "dxgi.dll").lower()
    d = open(path, "rb").read()
    sig, _, count, directory = struct.unpack_from("<IIII", d, 0)
    if sig != 0x504D444D:
        sys.exit("not a minidump")
    streams = {}
    for i in range(count):
        kind, size, rva = struct.unpack_from("<III", d, directory + i * 12)
        streams[kind] = (size, rva)

    # The modules (stream 4). The mod's is the one in the game's folder, not Windows' own.
    mods = []
    if 4 in streams:
        rva = streams[4][1]
        for i in range(struct.unpack_from("<I", d, rva)[0]):
            base, size, _, stamp, name_rva = struct.unpack_from("<QIIII", d, rva + 4 + i * 108)
            length = struct.unpack_from("<I", d, name_rva)[0]
            mods.append((base, size, d[name_rva + 4: name_rva + 4 + length].decode("utf-16le"), stamp))

    def where(a):
        for base, size, name, _ in mods:
            if base <= a < base + size:
                return "%s+0x%x" % (name.replace("/", "\\").split("\\")[-1], a - base)
        return "0x%x" % a

    ours = [m for m in mods if m[2].lower().endswith("\\" + module) and "\\windows\\" not in m[2].lower()]
    if ours:
        print("%s: loaded at 0x%x, 0x%x bytes, link time stamp 0x%x" % (ours[0][2], ours[0][0], ours[0][1], ours[0][3]))

    def memory(a, n):
        if 5 in streams:
            rva = streams[5][1]
            for i in range(struct.unpack_from("<I", d, rva)[0]):
                start, size, at = struct.unpack_from("<QII", d, rva + 4 + i * 16)
                if start <= a < start + size:
                    return d[at + (a - start): at + min(size, a - start + n)]
        if 9 in streams:
            rva = streams[9][1]
            n_ranges, at = struct.unpack_from("<QQ", d, rva)
            for i in range(n_ranges):
                start, size = struct.unpack_from("<QQ", d, rva + 16 + i * 16)
                if start <= a < start + size:
                    return d[at + (a - start): at + min(size, a - start + n)]
                at += size
        return None

    if 6 not in streams:
        sys.exit("no exception in this dump")
    rva = streams[6][1]
    thread, _, code, _, _, address, _, _ = struct.unpack_from("<IIIIQQII", d, rva)
    params = struct.unpack_from("<2Q", d, rva + 40)
    ctx_size, ctx_rva = struct.unpack_from("<II", d, rva + 160)
    print("exception 0x%x at %s, thread %d" % (code, where(address), thread))
    if code == 0xC0000005:
        print("  %s address 0x%x" % ({0: "read", 1: "write", 8: "execute"}.get(params[0], "?"), params[1]))
    names = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "rip"]
    regs = dict(zip(names, struct.unpack_from("<17Q", d, ctx_rva + 0x78)))
    for i in range(0, 16, 4):
        print("  " + "  ".join("%-3s = %016x" % (k, regs[k]) for k in names[i:i + 4]))

    for lead in (96, 64, 32, 0):
        code_bytes = memory(address - lead, lead + 64)
        if code_bytes:
            print("code before the fault: " + code_bytes[:lead].hex(" "))
            print("code at the fault:     " + code_bytes[lead:].hex(" "))
            break
    else:
        print("the dump keeps no code around the fault")

    stack = memory(regs["rsp"], 4096)
    if stack and ours:
        base, size = ours[0][0], ours[0][1]
        for i in range(0, len(stack) - 7, 8):
            v = struct.unpack_from("<Q", stack, i)[0]
            if base <= v < base + size:
                print("  stack[%3d] %s" % (i // 8, where(v)))


if __name__ == "__main__":
    main()
