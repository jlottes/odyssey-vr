import ctypes, sys
from ctypes import wintypes as w

pdb = sys.argv[1]
offsets = [int(x, 16) for x in sys.argv[2:]]
dbg = ctypes.WinDLL("dbghelp.dll")
h = w.HANDLE(0x1234)
dbg.SymSetOptions.argtypes = [w.DWORD]
dbg.SymSetOptions(0x2 | 0x10)  # UNDNAME | LOAD_LINES
dbg.SymInitializeW.argtypes = [w.HANDLE, w.LPCWSTR, w.BOOL]
assert dbg.SymInitializeW(h, None, False)
dbg.SymLoadModuleExW.argtypes = [w.HANDLE, w.HANDLE, w.LPCWSTR, w.LPCWSTR, ctypes.c_uint64, w.DWORD, ctypes.c_void_p, w.DWORD]
dbg.SymLoadModuleExW.restype = ctypes.c_uint64
base = 0x10000000
r = dbg.SymLoadModuleExW(h, None, pdb, None, base, 0x400000, None, 0)
if not r:
    print("load failed", ctypes.GetLastError())
    sys.exit(1)

class SYMBOL_INFOW(ctypes.Structure):
    _fields_ = [("SizeOfStruct", w.ULONG), ("TypeIndex", w.ULONG), ("Reserved", ctypes.c_uint64 * 2), ("Index", w.ULONG), ("Size", w.ULONG),
                ("ModBase", ctypes.c_uint64), ("Flags", w.ULONG), ("Value", ctypes.c_uint64), ("Address", ctypes.c_uint64), ("Register", w.ULONG),
                ("Scope", w.ULONG), ("Tag", w.ULONG), ("NameLen", w.ULONG), ("MaxNameLen", w.ULONG), ("Name", ctypes.c_wchar * 1024)]

dbg.SymFromAddrW.argtypes = [w.HANDLE, ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint64), ctypes.POINTER(SYMBOL_INFOW)]
for off in offsets:
    si = SYMBOL_INFOW()
    si.SizeOfStruct = 88
    si.MaxNameLen = 1023
    disp = ctypes.c_uint64(0)
    if dbg.SymFromAddrW(h, base + off, ctypes.byref(disp), ctypes.byref(si)):
        print("+0x%x  %s+0x%x" % (off, si.Name, disp.value))
    else:
        print("+0x%x  ? (error %d)" % (off, ctypes.GetLastError()))
