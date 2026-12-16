"""dbgeng's own state inside a running adapter, read from outside: who may run, pending steps, its suspend counts.
state(adapter Popen) returns lines of text, or why it can't. Needs the dbgeng.pdb that matches System32\\dbgeng.dll
in C:\\ProgramData\\Dbg\\sym. The thread and target offsets are those of version 10.0.26200 (pdb D3B4B5EB...)."""
import ctypes as C
import glob
from ctypes import wintypes as W

PDB = r"C:\ProgramData\Dbg\sym\dbgeng.pdb\D3B4B5EB03739A9F52354F8E72F8BC471"
GLOBALS = {"g_EngStatus": 4, "g_CmdState": 4, "g_ExecutionStatusRequest": 4, "g_SelectExecutionThread": 4, "g_SelectedThread": 8,
           "g_DeferDefined": 1, "g_EventThread": 8, "g_EventTarget": 8, "g_Targets": 8, "g_EngOptions": 4, "g_LastEventType": 4}
k = C.WinDLL("kernel32", use_last_error=True)
k.ReadProcessMemory.argtypes = [W.HANDLE, C.c_uint64, C.c_void_p, C.c_size_t, C.c_void_p]


def rvas():
    d, h, base = C.WinDLL("dbghelp"), W.HANDLE(0x77), 0x180000000
    d.SymInitializeW.argtypes = [W.HANDLE, W.LPCWSTR, W.BOOL]
    d.SymLoadModuleExW.restype = C.c_uint64
    d.SymLoadModuleExW.argtypes = [W.HANDLE, W.HANDLE, W.LPCWSTR, W.LPCWSTR, C.c_uint64, W.DWORD, C.c_void_p, W.DWORD]
    d.SymFromName.argtypes = [W.HANDLE, C.c_char_p, C.c_void_p]
    d.SymSetOptions(0x2)
    d.SymInitializeW(h, PDB, False)
    d.SymLoadModuleExW(h, None, r"C:\Windows\System32\dbgeng.dll", None, base, 0x900000, None, 0)
    out = {}
    for n in GLOBALS:
        b = C.create_string_buffer(700)
        C.c_uint32.from_buffer(b, 0).value, C.c_uint32.from_buffer(b, 80).value = 88, 500
        if d.SymFromName(h, n.encode(), b):
            out[n] = C.c_uint64.from_buffer(b, 56).value - base
    d.SymCleanup(h)
    return out


RVAS = rvas()


def state(adapter):
    h = W.HANDLE(int(adapter._handle))

    def read(a, n):
        b = C.create_string_buffer(n)
        return int.from_bytes(b.raw, "little") if k.ReadProcessMemory(h, a, b, n, None) else None

    if len(RVAS) < 5:
        return [f"no engine state: only {len(RVAS)} symbols, is {PDB} there?"]
    mods, need = (C.c_uint64 * 512)(), W.DWORD()
    p = C.WinDLL("psapi")
    p.GetModuleFileNameExW.argtypes = [W.HANDLE, C.c_uint64, W.LPWSTR, W.DWORD]
    p.EnumProcessModules(h, mods, C.sizeof(mods), C.byref(need))
    base = 0
    for m in mods[: need.value // 8]:
        n = C.create_unicode_buffer(300)
        p.GetModuleFileNameExW(h, m, n, 300)
        if n.value.lower().endswith("\\dbgeng.dll"):
            base = m
    if not base:
        return ["no engine state: dbgeng.dll not found in the adapter"]
    g = {n: read(base + RVAS[n], GLOBALS[n]) for n in RVAS}
    out = ["engine: " + " ".join(f"{n[2:]}={v:#x}" for n, v in g.items() if v is not None)]
    target = g["g_Targets"]
    while target:
        process = read(target + 0x38, 8)
        while process:
            t = read(process + 0x170, 8)
            while t:
                v = {n: read(t + o, 4) for n, o in (("tid", 0x24), ("flags28", 0x28), ("flags48", 0x48), ("freeze", 0x118), ("suspend", 0x11C), ("skip", 0x120), ("skip2", 0x124))}
                out.append(f"engine thread {v.pop('tid'):#x} at {t:#x}: " + " ".join(f"{n}={x:#x}" for n, x in v.items())
                           + (" SELECTED" if t == g["g_SelectedThread"] else "") + (" EVENT" if t == g["g_EventThread"] else ""))
                t = read(t + 0x18, 8)
            process = read(process + 0x60, 8)
        target = read(target + 0xAC0, 8)
    return out
